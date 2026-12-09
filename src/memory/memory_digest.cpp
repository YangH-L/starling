#include "starling/memory/memory_digest.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "starling/crypto/sha256.hpp"
#include "starling/extractor/claim_contract.hpp"
#include "starling/extractor/extractor.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/retrieval/source_retriever.hpp"
#include "starling/schema/canonicalize.hpp"

namespace starling::memoryops {

namespace {

using Json = nlohmann::json;

// 下面三个列名名单都做成函数内 static const,不用命名空间级的全局:set 的构造会分配
// 内存、可能抛异常,放在静态存储期里抛了就没人接得住(cert-err58-cpp)。函数内静态
// 首次调用才构造,抛了就是一次普通的异常,线程安全由 C++ 的局部静态初始化保证。
using NameSet = std::set<std::string, std::less<>>;

// 簿记列:同一段内容在两个库里这些列必然不同(自增计数、墙钟、批次 id),或者是
// 行身份本身(id / stmt_id——身份正是摘要要换掉的东西)。设计源 4.5 节的清单。
// tenant_id 也排除:查询已用 WHERE tenant_id=?1 划定了作用域,若再把它折进每一行,
// 摘要就绑在 tenant 的名字上,同一段内容换个 tenant 名就成了另一个摘要。
// 排除是白名单的反面:这里没列到的列一律进摘要,包括将来新加的列。漏算一列会让
// 两个不同的库共用一个 config_hash;多算一列只会多判一次「不是同一个实验」。
// incarnation(events,迁移 0040)是行身份,与 id 同类:INSERT 时取随机值,两个库写入相同内容时这一列必然不同;
// 0040 之前的行是 '',排除它也让迁移前后同一个库的摘要不变。
const NameSet& excluded_columns() {
    static const NameSet columns = {
        "id", "stmt_id", "created_at", "updated_at", "last_accessed", "access_count",
        "last_replayed", "replay_count", "last_replay_batch_id", "retry_count",
        "last_attempt_at", "embedded_at", "inferred_at", "tenant_id", "incarnation",
    };
    return columns;
}

// 内容里嵌了 engram UUID 的语句列。键为 engram_ref / evidence_engram_ref 的值要换成
// engram 的 content_hash,否则两个库写同一段话也摘要不同(探针:这两列加
// events.engram_ref 是同内容两库间唯一剩下的差异)。
const NameSet& statement_json_columns() {
    static const NameSet columns = {
        "evidence_json", "source_spans_json", "semantic_claim_json",
        "confidence_history_json",
    };
    return columns;
}

// 引用列:指向另一条语句。不进内容 id(否则沿取代链递归,被指向行的内容 id 又要先
// 算出来),由摘要那一层加回来、UUID 换成被指向行的内容 id。
const NameSet& reference_columns() {
    static const NameSet columns = {
        "supersedes_id", "derived_from_json",
    };
    return columns;
}

// 生命周期列:语句写下之后后台还会改的状态——在线回放巩固(consolidation_state)、复核
// (review_status)、置信度修正(confidence 与它的历史)、显著性继承(salience、affect_json)、
// 巩固摘要。语句说的事没变,所以不进内容 id:内容 id 会写进调用方的 prompt 与轨迹,同一条
// 语句巩固前后必须是同一个 id(否则第三次写入触发在线回放后,召回给出的 id 就与写入时返回的
// 对不上)。但它们影响召回与排序,所以照旧进摘要,由摘要那一层与引用列一起加回来。
// 只有这些列被单列;没列到的列默认仍进内容 id,与排除清单「漏一列宁可过敏」同一口径。
const NameSet& lifecycle_columns() {
    static const NameSet columns = {
        "consolidation_state", "review_status", "confidence", "confidence_history_json",
        "salience", "affect_json", "consolidation_summary",
    };
    return columns;
}

bool in_set(const NameSet& columns, std::string_view name) {
    return columns.contains(name);
}

// obj[key] = value 的等价写法,但不经 operator[](cppcoreguidelines-pro-bounds-avoid-
// unchecked-container-access 对任何类的 operator[] 一律报)。键已存在就覆盖,不存在就插入,
// 与 operator[] 的语义一致。
void set_field(Json& obj, std::string key, Json value) {
    if (const auto found = obj.find(key); found != obj.end()) {
        *found = std::move(value);
    } else {
        obj.emplace(std::move(key), std::move(value));
    }
}

// 小写十六进制,逐字节两个字符:高半字节在前。先转成 unsigned 再移位/掩码——unsigned
// char 直接参与 >> 会先提升成 int,按有符号数做位运算(bugprone-signed-bitwise)。
std::string hex_lower(std::span<const unsigned char> bytes) {
    constexpr std::string_view kDigits = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const unsigned char byte : bytes) {
        const unsigned value = byte;
        out.push_back(kDigits.at(value >> 4U));
        out.push_back(kDigits.at(value & 0x0FU));
    }
    return out;
}

// 一个单元格 → JSON 值。NULL → null,INTEGER → 整数,REAL → 浮点原样,
// BLOB → 小写十六进制串(向量是 float32 紧凑小端,逐字节比),其余按 TEXT。
Json cell_to_json(sqlite3_stmt* stmt, int col) {
    switch (sqlite3_column_type(stmt, col)) {
        case SQLITE_NULL:
            return nullptr;
        case SQLITE_INTEGER:
            return sqlite3_column_int64(stmt, col);
        case SQLITE_FLOAT:
            return sqlite3_column_double(stmt, col);
        case SQLITE_BLOB: {
            const auto len = static_cast<std::size_t>(sqlite3_column_bytes(stmt, col));
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-cstyle-cast)
            const auto* raw = static_cast<const unsigned char*>(sqlite3_column_blob(stmt, col));
            return raw != nullptr ? hex_lower(std::span<const unsigned char>(raw, len))
                                  : std::string();
        }
        default: {
            return persistence::detail::column_text_exact(stmt, col);
        }
    }
}

std::string column_text(sqlite3_stmt* stmt, int col) {
    return persistence::detail::column_text_exact(stmt, col);
}

// engram UUID → "engram:<content_hash>",本租户没这个 engram 时 → kMissingRef。
// 懒查并缓存:一行的几个 JSON 列通常指向同一个 engram,一条事件行也指向它。
class EngramRefs {
public:
    EngramRefs(persistence::Connection& conn, std::string_view tenant)
        : conn_(&conn), tenant_(tenant) {}

    const std::string& ref_for(const std::string& engram_id) {
        if (const auto found = cache_.find(engram_id); found != cache_.end()) {
            return found->second;
        }
        // 空串原样留着:它不是一个指不到的引用,而是「还没填引用」(claim_contract 建
        // 证据时先写 ""、由 extractor 回填 engram id)。把它也折成 missing 就把两种状态
        // 混成一个值了。
        std::string value = engram_id.empty() ? std::string() : std::string(kMissingRef);
        if (!engram_id.empty()) {
            persistence::Stmt stmt(conn_->raw(),
                                   "SELECT content_hash FROM engrams "
                                   "WHERE tenant_id=?1 AND id=?2");
            stmt.bind(tenant_, engram_id);
            if (stmt.step_row()) {
                value = "engram:" + column_text(stmt.raw(), 0);
            }
        }
        return cache_.emplace(engram_id, std::move(value)).first->second;
    }

private:
    persistence::Connection* conn_;  // 不拥有、非空;用指针是因为引用成员会让类不可赋值
    std::string tenant_;
    std::map<std::string, std::string> cache_;
};

// 递归把 engram_ref / evidence_engram_ref 的字符串值换成 engram 的 content_hash 引用。
// 只认这两个键名(设计源与探针认定的两处);其余键原样递归。
void substitute_engram_refs(Json& node, EngramRefs& refs) {
    if (node.is_object()) {
        for (const auto& item : node.items()) {
            const std::string& key = item.key();
            Json& value = item.value();
            if ((key == "engram_ref" || key == "evidence_engram_ref") && value.is_string()) {
                value = refs.ref_for(value.get<std::string>());
            } else {
                substitute_engram_refs(value, refs);
            }
        }
    } else if (node.is_array()) {
        for (auto& value : node) {
            substitute_engram_refs(value, refs);
        }
    }
}

// confidence_history_json 每项带一个墙钟 ts(src/bus/bus.cpp 的 system_clock::now(),
// 以及 src/reconsolidation/arbitration.cpp 传进来的 now_iso)。设计源 4.5 节的排除清单
// 没写这一条,是探针发现的:不去掉,两个库写同一段话、走同一条弱修正路径,摘要也不同。
void drop_history_timestamps(Json& history) {
    if (!history.is_array()) {
        return;
    }
    for (auto& entry : history) {
        if (entry.is_object()) {
            entry.erase("ts");
        }
    }
}

// 列值 → 规范化后的 JSON。JSON 列解析后做 engram 替换(并顺带把对象键归一成字典序,
// nlohmann 的对象天然有序);解析不出来(列被外部写坏)就保留原串,不崩。
Json normalize_cell(sqlite3_stmt* stmt, int col, std::string_view name, EngramRefs& refs) {
    Json value = cell_to_json(stmt, col);
    if (!in_set(statement_json_columns(), name) || !value.is_string()) {
        return value;
    }
    Json parsed = Json::parse(value.get_ref<const std::string&>(), nullptr,
                              /*allow_exceptions=*/false);
    if (parsed.is_discarded()) {
        return value;
    }
    substitute_engram_refs(parsed, refs);
    if (name == "confidence_history_json") {
        drop_history_timestamps(parsed);
    }
    return parsed;
}

// 一条语句行的规范化结果。content 不含引用列与生命周期列,它的 dump 的 sha256 就是
// 内容 id;refs 是引用列的原值(UUID 还没映射),等全部内容 id 都算出来后由摘要层映射;
// lifecycle 是生命周期列的规范化值,摘要层原样并回行里。
struct StatementNorm {
    std::string id;
    std::string content_id;
    Json content   = Json::object();
    Json refs      = Json::object();
    Json lifecycle = Json::object();
};

StatementNorm read_one_statement_row(sqlite3_stmt* raw, EngramRefs& refs) {
    StatementNorm row;
    const int columns = sqlite3_column_count(raw);
    for (int col = 0; col < columns; ++col) {
        const char* raw_name = sqlite3_column_name(raw, col);
        const std::string_view name = raw_name != nullptr ? raw_name : "";
        if (name == "id") {
            row.id = column_text(raw, col);
        }
        if (in_set(excluded_columns(), name)) {
            continue;
        }
        if (name == "audience_authoritative" &&
            sqlite3_column_type(raw, col) == SQLITE_INTEGER &&
            sqlite3_column_int64(raw, col) == 0) {
            continue;
        }
        if (in_set(reference_columns(), name)) {
            set_field(row.refs, std::string(name), cell_to_json(raw, col));
            continue;
        }
        if (in_set(lifecycle_columns(), name)) {
            set_field(row.lifecycle, std::string(name),
                      normalize_cell(raw, col, name, refs));
            continue;
        }
        set_field(row.content, std::string(name),
                  normalize_cell(raw, col, name, refs));
    }
    return row;
}

// 本租户的语句行规范化。ids 为空 optional 表示全表;给了就只读这些 id(召回命中补
// content_id 的批量路径走这条,不必规范化整库)。statement-valued object_value 及其
// canonical_object_hash 均归一化到内层语句的稳定 content_id。
std::vector<StatementNorm> read_statements(persistence::Connection& conn,
                                           std::string_view tenant,
                                           EngramRefs& refs,
                                           const std::optional<std::vector<std::string>>& ids,
                                           bool normalize_statement_objects = true) {
    std::vector<StatementNorm> out;
    // SELECT * 的结果列名就是 PRAGMA table_info 的列名(表声明的那些列,声明顺序),
    // 所以新加的列自动进摘要,无需在这里登记。
    std::string sql = "SELECT * FROM statements WHERE tenant_id=?1";
    if (ids.has_value()) {
        sql += " AND id IN (";
        for (std::size_t i = 0; i < ids->size(); ++i) {
            sql += (i == 0 ? "?" : ",?");
        }
        sql += ')';
    }
    persistence::Stmt stmt(conn.raw(), sql.c_str());
    int idx = 0;
    persistence::detail::bind_sv(stmt.raw(), ++idx, tenant);
    if (ids.has_value()) {
        for (const auto& stmt_id : *ids) {
            persistence::detail::bind_sv(stmt.raw(), ++idx, stmt_id);
        }
    }
    std::unordered_map<std::string, StatementNorm> by_id;
    std::vector<std::string> ordered_ids;
    std::vector<std::string> pending_targets;
    while (stmt.step_row()) {
        StatementNorm row = read_one_statement_row(stmt.raw(), refs);
        if (row.content.value("object_kind", std::string()) == "statement" &&
            row.content.contains("object_value") && row.content["object_value"].is_string()) {
            pending_targets.push_back(row.content["object_value"].get<std::string>());
        }
        ordered_ids.push_back(row.id);
        by_id.emplace(row.id, std::move(row));
    }

    if (ids.has_value()) {
        for (std::size_t cursor = 0; cursor < pending_targets.size(); ++cursor) {
            const std::string target_id = pending_targets[cursor];
            if (target_id.empty() || by_id.contains(target_id)) {
                continue;
            }
            persistence::Stmt sub(conn.raw(),
                                  "SELECT * FROM statements WHERE tenant_id=?1 AND id=?2 LIMIT 1");
            persistence::detail::bind_sv(sub.raw(), 1, tenant);
            persistence::detail::bind_sv(sub.raw(), 2, target_id);
            if (!sub.step_row()) {
                continue;
            }
            StatementNorm sub_row = read_one_statement_row(sub.raw(), refs);
            if (sub_row.content.value("object_kind", std::string()) == "statement" &&
                sub_row.content.contains("object_value") &&
                sub_row.content["object_value"].is_string()) {
                pending_targets.push_back(sub_row.content["object_value"].get<std::string>());
            }
            by_id.emplace(sub_row.id, std::move(sub_row));
        }
    }

    std::unordered_set<std::string> finalized;
    std::unordered_set<std::string> visiting;
    std::function<std::string(const std::string&)> resolve = [&](const std::string& sid) -> std::string {
        auto found = by_id.find(sid);
        if (found == by_id.end()) {
            return std::string(kMissingRef);
        }
        if (finalized.contains(sid)) {
            return found->second.content_id;
        }
        if (!visiting.insert(sid).second) {
            return std::string(kMissingRef);
        }
        auto& content = found->second.content;
        if (normalize_statement_objects &&
            content.value("object_kind", std::string()) == "statement" &&
            content.contains("object_value") && content["object_value"].is_string()) {
            const std::string target_id = content["object_value"].get<std::string>();
            const std::string mapped_cid = resolve(target_id);
            set_field(content, "object_value", mapped_cid);
            set_field(content, "canonical_object_hash",
                      schema::canonicalize_object(schema::CanonicalInput{mapped_cid}).sha256_hex);
        }
        found->second.content_id = crypto::sha256_hex(content.dump());
        finalized.insert(sid);
        visiting.erase(sid);
        return found->second.content_id;
    };

    out.reserve(ordered_ids.size());
    for (const auto& sid : ordered_ids) {
        (void)resolve(sid);
    }
    for (const auto& sid : ordered_ids) {
        out.push_back(std::move(by_id.at(sid)));
    }
    return out;
}

// 一个指向语句的 UUID → 被指向行的内容 id;不在本租户时 → kMissingRef。NULL 原样留
// null:「没有取代谁」与「取代的那行不见了」是两件事,不该混成一个值。
Json map_statement_ref(const Json& value,
                       const std::map<std::string, std::string>& content_by_id) {
    if (!value.is_string()) {
        return value;
    }
    const auto found = content_by_id.find(value.get_ref<const std::string&>());
    return found != content_by_id.end() ? Json(found->second) : Json(std::string(kMissingRef));
}

// derived_from_json:字符串数组,每个 UUID 换成内容 id,原顺序不动(顺序是内容的
// 一部分——父语句的次序决定 derived_depth 的来源)。解析不出来就原样留着。
Json map_statement_ref_array(const Json& value,
                             const std::map<std::string, std::string>& content_by_id) {
    if (!value.is_string()) {
        return value;
    }
    Json parsed = Json::parse(value.get_ref<const std::string&>(), nullptr,
                              /*allow_exceptions=*/false);
    if (!parsed.is_array()) {
        return value;
    }
    for (auto& item : parsed) {
        item = map_statement_ref(item, content_by_id);
    }
    return parsed;
}

// 排序键 (最多 3 个主排序键, 规范化串) → 行对象。所有键都相同的两行本身可互换,
// 所以这个序完全确定,不留任何由插入顺序(rowid)决定的并列。
struct SortEntry {
    std::array<std::string, 3> keys;
    std::string dumped;
    Json row;
};
using SortedRows = std::vector<SortEntry>;

Json finish(SortedRows& rows) {
    std::ranges::sort(rows, [](const SortEntry& lhs, const SortEntry& rhs) {
        return std::tie(lhs.keys, lhs.dumped) < std::tie(rhs.keys, rhs.dumped);
    });
    Json out = Json::array();
    for (auto& entry : rows) {
        out.push_back(std::move(entry.row));
    }
    return out;
}

void append(SortedRows& rows, std::array<std::string, 3> keys, Json row) {
    std::string dumped = row.dump();
    rows.push_back(SortEntry{.keys = std::move(keys),
                             .dumped = std::move(dumped),
                             .row = std::move(row)});
}

void append(SortedRows& rows, std::string key, Json row) {
    append(rows, std::array<std::string, 3>{std::move(key), {}, {}}, std::move(row));
}

bool table_exists(sqlite3* dbh, std::string_view name) {
    persistence::Stmt query(
        dbh, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1");
    query.bind(name);
    return query.step_row();
}

bool has_tenant_rows(persistence::Connection& conn, std::string_view table,
                     std::string_view tenant) {
    if (!table_exists(conn.raw(), table)) {
        return false;
    }
    const std::string sql =
        "SELECT EXISTS(SELECT 1 FROM " + std::string(table) + " WHERE tenant_id=?1)";
    persistence::Stmt query(conn.raw(), sql.c_str());
    query.bind(tenant);
    return query.step_row() && sqlite3_column_int(query.raw(), 0) != 0;
}

Json map_engram_ref_array(const Json& value, EngramRefs& refs) {
    if (!value.is_string()) {
        return value;
    }
    Json parsed = Json::parse(value.get_ref<const std::string&>(), nullptr,
                              /*allow_exceptions=*/false);
    if (!parsed.is_array()) {
        return value;
    }
    for (auto& item : parsed) {
        if (item.is_string()) {
            item = refs.ref_for(item.get_ref<const std::string&>());
        }
    }
    return parsed;
}

enum class LeftBrainSort : std::uint8_t {
    kEventKey,
    kEngramClause,
    kPresence,
    kHolderCutoff,
};

enum class DigestMode : std::uint8_t {
    kCanonical,
    kLegacyV40ThreeKey,
    kLegacyV41RawContentId,
    kLegacyV42Original9c701693,
    kLegacyV42OmitContentId,
};

Json read_left_brain_rows(persistence::Connection& conn, std::string_view tenant,
                          std::string_view table, const char* sql,
                          LeftBrainSort sort_mode, EngramRefs& refs,
                          DigestMode mode = DigestMode::kCanonical) {
    SortedRows rows;
    if (!table_exists(conn.raw(), table)) {
        return finish(rows);
    }
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> clause_text_cache;
    persistence::Stmt stmt(conn.raw(), sql);
    stmt.bind(tenant);
    while (stmt.step_row()) {
        Json entry = Json::object();
        std::string event_key;
        std::string raw_engram_ref;
        std::string engram_ref_hash;
        std::string clause_id;
        std::string speaker;
        std::string session_id;
        std::string audience_json = "[]";
        std::int64_t turn_index = -1;
        std::string provenance = "source_time";
        std::string stored_content_id;
        std::string cognizer_id;
        std::string observed_at;
        std::string holder_id;
        const int columns = sqlite3_column_count(stmt.raw());
        for (int col = 0; col < columns; ++col) {
            const char* raw_name = sqlite3_column_name(stmt.raw(), col);
            const std::string_view name = raw_name != nullptr ? raw_name : "";
            if (name == "event_key") {
                event_key = column_text(stmt.raw(), col);
            } else if (name == "engram_ref") {
                raw_engram_ref = column_text(stmt.raw(), col);
            } else if (name == "clause_id") {
                clause_id = column_text(stmt.raw(), col);
            } else if (name == "speaker") {
                speaker = column_text(stmt.raw(), col);
            } else if (name == "session_id") {
                session_id = column_text(stmt.raw(), col);
            } else if (name == "audience_json" &&
                       sqlite3_column_type(stmt.raw(), col) != SQLITE_NULL) {
                audience_json = column_text(stmt.raw(), col);
            } else if (name == "turn_index" &&
                       sqlite3_column_type(stmt.raw(), col) == SQLITE_INTEGER) {
                turn_index = sqlite3_column_int64(stmt.raw(), col);
            } else if (name == "provenance" &&
                       sqlite3_column_type(stmt.raw(), col) != SQLITE_NULL) {
                provenance = column_text(stmt.raw(), col);
            } else if (name == "content_id") {
                stored_content_id = column_text(stmt.raw(), col);
            } else if (name == "cognizer_id") {
                cognizer_id = column_text(stmt.raw(), col);
            } else if (name == "observed_at") {
                observed_at = column_text(stmt.raw(), col);
            } else if (name == "holder_id") {
                holder_id = column_text(stmt.raw(), col);
            }
            if (in_set(excluded_columns(), name)) {
                continue;
            }
            Json value = cell_to_json(stmt.raw(), col);
            if (table == "shared_source_events") {
                if (name == "resolved_audience_json" && value.is_string() &&
                    (value.get_ref<const std::string&>().empty() ||
                     value.get_ref<const std::string&>() == "[]")) {
                    continue;
                }
                if (name == "receipt_version" && value.is_number_integer() &&
                    value.get<std::int64_t>() == 1) {
                    continue;
                }
                if (name == "request_sha256" && value.is_string() &&
                    value.get_ref<const std::string&>().empty()) {
                    continue;
                }
            }
            if (mode != DigestMode::kLegacyV42Original9c701693 &&
                table == "cognizer_presence_log" && name == "witness_provenance" &&
                value.is_string() &&
                (value.get_ref<const std::string&>() == "legacy" ||
                 value.get_ref<const std::string&>() == "authoritative")) {
                continue;
            }
            if (mode == DigestMode::kLegacyV42OmitContentId &&
                table == "source_unit_meta" && name == "content_id") {
                continue;
            }
            if ((name == "engram_ref" || name == "engram_id") && value.is_string()) {
                engram_ref_hash = refs.ref_for(value.get_ref<const std::string&>());
                value = engram_ref_hash;
            } else if (sort_mode == LeftBrainSort::kEventKey &&
                       name == "engram_refs_json") {
                value = map_engram_ref_array(value, refs);
            }
            set_field(entry, std::string(name), std::move(value));
        }
        if (mode == DigestMode::kCanonical &&
            table == "source_unit_meta" && stored_content_id.empty()) {
            std::string computed_cid;
            if (!raw_engram_ref.empty() && !clause_id.empty()) {
                auto cache_it = clause_text_cache.find(raw_engram_ref);
                if (cache_it == clause_text_cache.end()) {
                    std::unordered_map<std::string, std::string> decoded;
                    persistence::Stmt payload_stmt(
                        conn.raw(),
                        "SELECT payload_inline FROM engrams WHERE tenant_id=?1 AND id=?2 LIMIT 1");
                    payload_stmt.bind(tenant, raw_engram_ref);
                    if (payload_stmt.step_row()) {
                        const void* bytes = sqlite3_column_blob(payload_stmt.raw(), 0);
                        const int nbytes = sqlite3_column_bytes(payload_stmt.raw(), 0);
                        if (bytes != nullptr && nbytes > 0) {
                            const std::string payload(
                                static_cast<const char*>(bytes),
                                static_cast<std::size_t>(nbytes));
                            try {
                                const auto parsed =
                                    Json::parse(extractor::claim_source_units(payload));
                                if (parsed.is_array()) {
                                    for (const auto& unit : parsed) {
                                        if (!unit.is_object()) {
                                            continue;
                                        }
                                        const std::string cid_key =
                                            unit.value("clause_id", std::string());
                                        if (cid_key.empty()) {
                                            continue;
                                        }
                                        std::string txt = unit.value("utterance", std::string());
                                        if (txt.empty()) {
                                            txt = unit.value("text", std::string());
                                        }
                                        decoded.emplace(cid_key, std::move(txt));
                                    }
                                }
                            } catch (const std::exception&) {
                                decoded.clear();
                            }
                        }
                    }
                    cache_it = clause_text_cache.emplace(raw_engram_ref, std::move(decoded)).first;
                }
                if (const auto txt_it = cache_it->second.find(clause_id);
                    txt_it != cache_it->second.end()) {
                    std::vector<std::string> raw_aud;
                    const auto parsed_aud =
                        Json::parse(audience_json, nullptr, /*allow_exceptions=*/false);
                    if (parsed_aud.is_array()) {
                        for (const auto& item : parsed_aud) {
                            if (item.is_string()) {
                                raw_aud.push_back(item.get<std::string>());
                            }
                        }
                    }
                    const auto sorted_aud = extractor::canonicalize_audience(raw_aud);
                    computed_cid = retrieval::legacy_raw_source_unit_content_id(
                        session_id, turn_index, speaker, txt_it->second, sorted_aud,
                        observed_at, provenance);
                }
            }
            set_field(entry, "content_id", std::move(computed_cid));
        }
        std::array<std::string, 3> keys;
        switch (sort_mode) {
            case LeftBrainSort::kEventKey:
                keys = {std::move(event_key), {}, {}};
                break;
            case LeftBrainSort::kEngramClause:
                keys = {std::move(engram_ref_hash), std::move(clause_id), {}};
                break;
            case LeftBrainSort::kPresence:
                keys = {std::move(cognizer_id), std::move(engram_ref_hash),
                        std::move(observed_at)};
                break;
            case LeftBrainSort::kHolderCutoff:
                keys = {std::move(holder_id), {}, {}};
                break;
        }
        append(rows, std::move(keys), std::move(entry));
    }
    return finish(rows);
}

std::string digest_with_mode(persistence::Connection& conn,
                             std::string_view tenant,
                             DigestMode mode) {
    EngramRefs refs(conn, tenant);

    // ① 语句行:先全部算出内容 id,引用列才有东西可指。
    const bool normalize_stmt_objects = (mode != DigestMode::kLegacyV40ThreeKey);
    auto statements = read_statements(conn, tenant, refs, std::nullopt, normalize_stmt_objects);
    std::map<std::string, std::string> content_by_id;
    for (const auto& row : statements) {
        content_by_id.emplace(row.id, row.content_id);
    }

    // ② 语句行 = 内容 id 的规范化行 + 引用列(UUID → 被指向行的内容 id)+ 生命周期列。
    SortedRows statement_rows;
    for (auto& row : statements) {
        Json entry = std::move(row.content);
        for (const auto& item : row.refs.items()) {
            set_field(entry, item.key(),
                      item.key() == "derived_from_json"
                          ? map_statement_ref_array(item.value(), content_by_id)
                          : map_statement_ref(item.value(), content_by_id));
        }
        for (const auto& item : row.lifecycle.items()) {
            set_field(entry, item.key(), item.value());
        }
        append(statement_rows, row.content_id, std::move(entry));
    }

    // ③ 向量行:stmt_id 在排除清单里,改挂一个键 stmt,值是所属语句的内容 id。
    SortedRows vector_rows;
    {
        persistence::Stmt stmt(conn.raw(), "SELECT * FROM statement_vectors WHERE tenant_id=?1");
        stmt.bind(tenant);
        while (stmt.step_row()) {
            Json entry = Json::object();
            std::string stmt_id;
            const int columns = sqlite3_column_count(stmt.raw());
            for (int col = 0; col < columns; ++col) {
                const char* raw_name = sqlite3_column_name(stmt.raw(), col);
                const std::string_view name = raw_name != nullptr ? raw_name : "";
                if (name == "stmt_id") {
                    stmt_id = column_text(stmt.raw(), col);
                }
                if (in_set(excluded_columns(), name)) {
                    continue;
                }
                set_field(entry, std::string(name), cell_to_json(stmt.raw(), col));
            }
            const auto found = content_by_id.find(stmt_id);
            const std::string stmt_ref =
                found != content_by_id.end() ? found->second : std::string(kMissingRef);
            set_field(entry, "stmt", stmt_ref);
            append(vector_rows, stmt_ref, std::move(entry));
        }
    }

    // ④ 事件行:engram_ref 换成 engram 引用,statement_ids_json 按原顺序换成内容 id。
    // state='abandoned' 只留 {key, state}:放弃是终局,行里留着的原文、seq 与失败原因
    // 只是事后查原因用的痕迹,对「这个库里有什么记忆」没有贡献——两个库各放弃过一个
    // 同 key 不同文本的事件,记忆内容是一样的。
    SortedRows event_rows;
    {
        persistence::Stmt stmt(conn.raw(), "SELECT * FROM events WHERE tenant_id=?1");
        stmt.bind(tenant);
        while (stmt.step_row()) {
            Json entry = Json::object();
            std::string key;
            std::string state;
            const int columns = sqlite3_column_count(stmt.raw());
            for (int col = 0; col < columns; ++col) {
                const char* raw_name = sqlite3_column_name(stmt.raw(), col);
                const std::string_view name = raw_name != nullptr ? raw_name : "";
                if (name == "key") {
                    key = column_text(stmt.raw(), col);
                }
                if (name == "state") {
                    state = column_text(stmt.raw(), col);
                }
                if (in_set(excluded_columns(), name)) {
                    continue;
                }
                Json value = cell_to_json(stmt.raw(), col);
                if (name == "audience_json" && value.is_string() &&
                    value.get_ref<const std::string&>().empty()) {
                    continue;
                }
                if (name == "engram_ref" && value.is_string()) {
                    value = refs.ref_for(value.get<std::string>());
                } else if (name == "statement_ids_json" && value.is_string()) {
                    Json parsed = Json::parse(value.get_ref<const std::string&>(), nullptr,
                                              /*allow_exceptions=*/false);
                    if (parsed.is_array()) {
                        for (auto& item : parsed) {
                            item = map_statement_ref(item, content_by_id);
                        }
                        value = std::move(parsed);
                    }
                }
                set_field(entry, std::string(name), std::move(value));
            }
            if (state == "abandoned") {
                entry = Json::object({{"key", key}, {"state", state}});
            }
            append(event_rows, key, std::move(entry));
        }
    }

    // ⑤ 兼容门控: 仅当 shared_source_events、source_unit_meta 与 holder_read_cutoffs 均为空时
    // 维持 3 键格式, 保证全部 per_holder / 历史世界摘要逐字节零变化(不以 cognizer_presence_log 门控)。
    if (mode == DigestMode::kLegacyV40ThreeKey) {
        const Json library = {
            {"events", finish(event_rows)},
            {"statements", finish(statement_rows)},
            {"statement_vectors", finish(vector_rows)},
        };
        return crypto::sha256_hex(library.dump());
    }
    const bool include_cutoffs =
        (mode != DigestMode::kLegacyV41RawContentId &&
         mode != DigestMode::kLegacyV42Original9c701693);
    const bool has_shared_events = has_tenant_rows(conn, "shared_source_events", tenant);
    const bool has_source_units = has_tenant_rows(conn, "source_unit_meta", tenant);
    const bool has_cutoffs = include_cutoffs && has_tenant_rows(conn, "holder_read_cutoffs", tenant);
    if (!has_shared_events && !has_source_units && !has_cutoffs) {
        const Json library = {
            {"events", finish(event_rows)},
            {"statements", finish(statement_rows)},
            {"statement_vectors", finish(vector_rows)},
        };
        return crypto::sha256_hex(library.dump());
    }

    Json library = {
        {"events", finish(event_rows)},
        {"shared_source_events",
         read_left_brain_rows(conn, tenant, "shared_source_events",
                              "SELECT * FROM shared_source_events WHERE tenant_id=?1",
                              LeftBrainSort::kEventKey, refs, mode)},
        {"source_presence",
         table_exists(conn.raw(), "source_unit_meta")
             ? read_left_brain_rows(
                   conn, tenant, "cognizer_presence_log",
                   "SELECT * FROM cognizer_presence_log "
                   "WHERE tenant_id=?1 "
                   "AND engram_id IN (SELECT DISTINCT engram_ref FROM source_unit_meta "
                   "WHERE tenant_id=?1)",
                   LeftBrainSort::kPresence, refs, mode)
             : Json::array()},
        {"source_units",
         read_left_brain_rows(conn, tenant, "source_unit_meta",
                              "SELECT * FROM source_unit_meta WHERE tenant_id=?1",
                              LeftBrainSort::kEngramClause, refs, mode)},
        {"source_vectors",
         read_left_brain_rows(conn, tenant, "source_unit_vectors",
                              "SELECT * FROM source_unit_vectors WHERE tenant_id=?1",
                              LeftBrainSort::kEngramClause, refs, mode)},
        {"statements", finish(statement_rows)},
        {"statement_vectors", finish(vector_rows)},
    };
    if (has_cutoffs) {
        set_field(library, "holder_read_cutoffs",
                  read_left_brain_rows(conn, tenant, "holder_read_cutoffs",
                                       "SELECT * FROM holder_read_cutoffs WHERE tenant_id=?1",
                                       LeftBrainSort::kHolderCutoff, refs, mode));
    }
    return crypto::sha256_hex(library.dump());
}

}  // namespace

std::string digest(persistence::Connection& conn, std::string_view tenant) {
    return digest_with_mode(conn, tenant, DigestMode::kCanonical);
}

bool matches_compatible_legacy_digest(persistence::Connection& conn,
                                      std::string_view tenant,
                                      std::string_view expected_digest) {
    if (expected_digest.empty() || !table_exists(conn.raw(), "schema_migrations")) {
        return false;
    }
    int max_version = 0;
    {
        persistence::Stmt version_stmt(
            conn.raw(), "SELECT COALESCE(MAX(version), 0) FROM schema_migrations");
        if (version_stmt.step_row()) {
            max_version = sqlite3_column_int(version_stmt.raw(), 0);
        }
    }
    if (max_version >= 43) {
        return false;
    }
    if (max_version <= 40) {
        return digest_with_mode(conn, tenant, DigestMode::kLegacyV40ThreeKey) == expected_digest;
    }
    if (max_version == 41) {
        return digest_with_mode(conn, tenant, DigestMode::kLegacyV41RawContentId) == expected_digest;
    }
    // max_version == 42
    std::string v42_checksum;
    {
        persistence::Stmt checksum_stmt(
            conn.raw(),
            "SELECT COALESCE(checksum, '') FROM schema_migrations WHERE version=42 LIMIT 1");
        if (checksum_stmt.step_row()) {
            v42_checksum = column_text(checksum_stmt.raw(), 0);
        }
    }
    constexpr std::string_view kRound3V42OriginalChecksum =
        "6b035b09c195c03964ffb89f0916ed5ea6628ea816835a575b34bd1e7813bdc4";
    constexpr std::string_view kRound4V42Checksum =
        "753aa066328c309a3179eae4e8dcfe47cb4883e05d15533e2008612e6c34de4b";
    if (v42_checksum == kRound3V42OriginalChecksum) {
        return digest_with_mode(conn, tenant, DigestMode::kLegacyV42Original9c701693) ==
               expected_digest;
    }
    if (v42_checksum == kRound4V42Checksum) {
        return digest_with_mode(conn, tenant, DigestMode::kLegacyV42OmitContentId) ==
               expected_digest;
    }
    return false;
}

namespace detail {

std::string legacy_v42_original_digest_for_test(persistence::Connection& conn,
                                                std::string_view tenant) {
    return digest_with_mode(conn, tenant, DigestMode::kLegacyV42Original9c701693);
}

}  // namespace detail

std::map<std::string, std::string> content_ids(persistence::Connection& conn,
                                               std::string_view tenant,
                                               const std::vector<std::string>& stmt_ids) {
    std::map<std::string, std::string> out;
    for (const auto& stmt_id : stmt_ids) {
        out.emplace(stmt_id, std::string(kMissingRef));
    }
    if (out.empty()) {
        return out;
    }

    // 分批查,一次一个 IN:SQLITE_MAX_VARIABLE_NUMBER 在老 SQLite 上只有 999。
    constexpr std::size_t kChunk = 400;
    EngramRefs refs(conn, tenant);
    std::vector<std::string> chunk;
    chunk.reserve(kChunk);
    const auto flush = [&] {
        if (chunk.empty()) {
            return;
        }
        for (const auto& row : read_statements(conn, tenant, refs, chunk)) {
            out[row.id] = row.content_id;
        }
        chunk.clear();
    };
    for (const auto& entry : out) {
        chunk.push_back(entry.first);
        if (chunk.size() == kChunk) {
            flush();
        }
    }
    flush();
    return out;
}

}  // namespace starling::memoryops
