#include "starling/memory/memory_events.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <format>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#include <nlohmann/json.hpp>

#include "starling/crypto/sha256.hpp"
#include "starling/evidence/uuid_v4.hpp"
#include "starling/extractor/claim_contract.hpp"
#include "starling/extractor/extractor.hpp"
#include "starling/governance/write_gate.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include "starling/retrieval/source_retriever.hpp"

namespace starling::memoryops {

namespace {

// 读一列 TEXT;NULL 当空串，并保留嵌入 NUL 字节防止身份截断。
std::string column_string(sqlite3_stmt* stmt, int col) {
    return persistence::detail::column_text_exact(stmt, col);
}

// A keyed replay skips every channel. The old event row only holds aggregate
// statement IDs, so do not infer original per-channel results/counts from it.
void report_replay(RememberOutcome& out, std::string_view reason) {
    for (const auto* name : {"belief", "general_fact", "episodic"}) {
        auto& channel = out.channel_outcomes[name];
        channel.status = "idempotent";
        channel.skip_reason = reason;
    }
}

// events 表里一条行的全部字段(写侧用)。found=false 表示这个 key 还没有行。
struct EventRow {
    bool found = false;
    std::string state;
    std::string text;
    std::string text_sha256;
    std::string engram_ref;              // 列可空,NULL 读成空串
    std::string statement_ids_json = "[]";
    std::int64_t seq = 0;
    std::string interlocutor;            // 首次写入时的说话对象;重试以它为准
    std::string incarnation;             // 行身份(迁移 0040):INSERT 时写随机值,删掉再建一定不同;旧行为 ''
    std::string audience_json;           // 迁移 0041:权威受众 JSON;空串表示未指定
};

EventRow read_event(persistence::Connection& conn, std::string_view tenant,
                    std::string_view holder, std::string_view key) {
    persistence::Stmt stmt(conn.raw(),
                           "SELECT state, text, text_sha256, COALESCE(engram_ref,''), "
                           "statement_ids_json, seq, interlocutor, incarnation, "
                           "COALESCE(audience_json,'') "
                           "FROM events WHERE tenant_id=?1 AND holder_id=?2 AND key=?3");
    stmt.bind(tenant, holder, key);
    EventRow row;
    if (!stmt.step_row()) {
        return row;
    }
    row.found              = true;
    row.state              = column_string(stmt.raw(), 0);
    row.text               = column_string(stmt.raw(), 1);
    row.text_sha256        = column_string(stmt.raw(), 2);
    row.engram_ref         = column_string(stmt.raw(), 3);
    row.statement_ids_json = column_string(stmt.raw(), 4);
    row.seq                = sqlite3_column_int64(stmt.raw(), 5);
    row.interlocutor       = column_string(stmt.raw(), 6);
    row.incarnation        = column_string(stmt.raw(), 7);
    row.audience_json      = column_string(stmt.raw(), 8);
    return row;
}

// 按 (tenant, holder, key) 读行;读不到再找 (tenant, '', key) 的无主旧行(迁移 0039 回填
// 不出 holder 的那些),找到就把它的 holder_id 改成本次的 holder,再当作自己的行返回
// (设计源 §4.3 的认领规则:旧库都是一库一 holder,第一个碰到它的 holder 就是它的主人)。
// 必须在调用方的写事务里调:认领与随后的状态机判断同进同退——状态机抛 EventConflict
// 时事务回滚,认领也一并撤销,被拒绝的调用不在库里留下任何改动。
// 两个调用方都先经 require_holder 拒绝了空 holder;下面的 holder.empty() 只是防御。
EventRow read_or_claim_event(persistence::Connection& conn, std::string_view tenant,
                             std::string_view holder, std::string_view key) {
    EventRow row = read_event(conn, tenant, holder, key);
    if (row.found || holder.empty()) {
        return row;
    }
    row = read_event(conn, tenant, /*holder=*/"", key);
    if (!row.found) {
        return row;
    }
    persistence::Stmt claim(conn.raw(),
                            "UPDATE events SET holder_id=?1 "
                            "WHERE tenant_id=?2 AND holder_id='' AND key=?3");
    claim.bind(holder, tenant, key);
    claim.step_done();
    return row;
}

std::vector<std::string> parse_statement_ids(const std::string& json_text) {
    std::vector<std::string> ids;
    const auto parsed = nlohmann::json::parse(json_text, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) {
        return ids;   // 列被外部写坏时当空,不崩
    }
    for (const auto& item : parsed) {
        if (item.is_string()) {
            ids.push_back(item.get<std::string>());
        }
    }
    return ids;
}

// 事件时钟:epoch_iso 加 seq 秒(设计源 4.3——时刻由事件行的 seq 推出,
// 所以同一 key 重试时时戳不漂移)。解析不出来就原样返回,坏时戳不致崩。
std::string add_seconds_to_iso(std::string_view epoch_iso, std::int64_t seconds) {
    // 非 const:const 的串在 return 时无法自动移动(performance-no-automatic-move)。
    const std::string iso = extractor::normalize_explicit_utc_time(epoch_iso).value_or(
        std::string(epoch_iso));
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    std::string frac;
    const auto dot = iso.find('.');
    if (dot != std::string::npos && iso.ends_with('Z')) {
        frac = iso.substr(dot, iso.size() - dot - 1);
    }
    // 有意用 sscanf 且不改 strtol:返回值 != 6 即解析失败,失败就原样返回坏时戳(见上方
    // 注释),字段在失败时保持初值 0、不被使用,所以「不报转换错误」在这里不是缺陷。
    // NOLINTNEXTLINE(cert-err34-c,bugprone-unchecked-string-to-number-conversion,cppcoreguidelines-pro-type-vararg)
    if (std::sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d", &year, &month, &day, &hour, &minute,
                    &second) != 6 || !iso.ends_with('Z')) {
        return iso;
    }
    std::tm parts{};
    parts.tm_year = year - 1900;
    parts.tm_mon = month - 1;
    parts.tm_mday = day;
    parts.tm_hour = hour;
    parts.tm_min = minute;
    parts.tm_sec = second;
    const std::time_t epoch = timegm(&parts) + static_cast<std::time_t>(seconds);
    std::tm out{};
    gmtime_r(&epoch, &out);
    return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}{}Z",
                       out.tm_year + 1900, out.tm_mon + 1, out.tm_mday,
                       out.tm_hour, out.tm_min, out.tm_sec, frac);
}

// 本租户来源身份为 (adapter_name, source_item_id) 的 engram id;没有则空串。来源身份的
// 唯一索引 idx_engrams_source_identity 还含 source_version 与 chunk_index,remember_prepare
// 把这两项固定为 "1" 与 0,这里同样绑定,与索引一致。
std::string engram_with_source_item_id(persistence::Connection& conn,
                                       std::string_view tenant,
                                       std::string_view adapter_name,
                                       std::string_view source_item_id) {
    persistence::Stmt stmt(conn.raw(),
                           "SELECT id FROM engrams WHERE tenant_id=?1 AND adapter_name=?2 "
                           "AND source_item_id=?3 AND source_version='1' AND chunk_index=0 "
                           "ORDER BY rowid ASC LIMIT 1");
    stmt.bind(tenant, adapter_name, source_item_id);
    return stmt.step_row() ? column_string(stmt.raw(), 0) : std::string();
}

// evidence_json 指向 engram_id、holder 相同的语句 id,按 rowid 升序。匹配写法与
// src/bus/statement_writer.cpp 的 find_existing_in_chunk 一致(LIKE 扫 "engram_ref":"<id>")。
std::vector<std::string> statements_for_engram(persistence::Connection& conn,
                                               std::string_view tenant,
                                               std::string_view holder,
                                               std::string_view engram_id) {
    persistence::Stmt stmt(conn.raw(),
                           "SELECT id FROM statements WHERE tenant_id=?1 AND holder_id=?2 "
                           "AND evidence_json LIKE ?3 ORDER BY rowid ASC");
    const std::string like_pat =
        std::string(R"(%"engram_ref":")") + std::string(engram_id) + "\"%";
    stmt.bind(tenant, holder, like_pat);
    std::vector<std::string> ids;
    while (stmt.step_row()) {
        ids.push_back(column_string(stmt.raw(), 0));
    }
    return ids;
}

// holder 为空一律拒绝(裁定 R15),在任何 DB 读写之前。'' 是迁移 0039 给回填不出主人的
// 旧行留的标记:拿 '' 当 holder,read_or_claim_event 第一步就读到无主旧行,把它当成自己
// 的行去重试或放弃,认领规则形同虚设。与 remember_holders 对空 holder 的拒绝同一口径
// (那里逐个回 holder_identity_failure,这里是单个调用,直接抛)。
void require_holder(std::string_view holder, const char* caller) {
    if (holder.empty() || persistence::detail::has_disallowed_control_bytes(holder)) {
        throw std::invalid_argument(std::string(caller) + ": holder must be nonempty and valid");
    }
    if (holder.starts_with("__system_tenant__:")) {
        throw std::invalid_argument(std::string(caller) + ": holder uses reserved prefix");
    }
}

// 本租户里记着这个 key 的 holder,按 holder_id 升序。abandon_event 在 (holder, key) 与
// ('', key) 都找不到时用它写消息:key 在别的 holder 名下,多半是调用方用错了句柄。
std::vector<std::string> holders_owning_key(persistence::Connection& conn,
                                            std::string_view tenant, std::string_view key) {
    persistence::Stmt stmt(conn.raw(),
                           "SELECT holder_id FROM events WHERE tenant_id=?1 AND key=?2 "
                           "ORDER BY holder_id");
    stmt.bind(tenant, key);
    std::vector<std::string> owners;
    while (stmt.step_row()) {
        owners.push_back(column_string(stmt.raw(), 0));
    }
    return owners;
}

// abandon_event 找不到行时的消息。key 在别的 holder 名下就点名它们(裁定 R14):rise 的
// 世界级短连接以 agent "world" 放弃事件,只说 "no such key" 会让人以为 key 拼错了。
std::string missing_key_message(persistence::Connection& conn, std::string_view tenant,
                                std::string_view holder, std::string_view key) {
    const auto owners = holders_owning_key(conn, tenant, key);
    if (owners.empty()) {
        return "abandon_event: no such key (key=" + std::string(key) + ")";
    }
    std::string names;
    for (const auto& owner : owners) {
        if (!names.empty()) {
            names += ", ";
        }
        names += owner;
    }
    return "abandon_event: key '" + std::string(key) + "' is recorded under holder(s) " +
           names + ", not '" + std::string(holder) + "'";
}

// 第 3 段收尾的 UPDATE 只许改 state='pending' 的行,改完必须查受影响行数。零行只有
// 两种成因,都发生在第 2 段(抽取走网络,事务外):abandon_event 把这行改成了终态
// 'abandoned',或 clear_tenant 把这行删了。两种都不能静默收尾——
//   · 静默提交会把 'abandoned' 翻回 'committed',让一个已判终局的 key 复活
//     (设计源 §8:放弃是终局)。rise 的触发路径是会话清理放弃了某实例的 pending
//     事件,而这一轮的写入还在途中。
//   · 静默跳过(行已被删)则让调用方以为收据写成了,而库里压根没有这行。
// 故抛 EventConflict。语句可能已经落库了(第 2 段先于本段),消息里说清这一点。
// 受影响行数照全仓既有写法取 sqlite3_changes(连接):见 pipeline_run_store.cpp 的
// claim、pipeline_ledger.cpp 的 record_attempt、commitment_engine.cpp。
void require_pending_row_updated(persistence::Connection& conn, std::string_view key) {
    if (sqlite3_changes(conn.raw()) != 0) {
        return;
    }
    // 调用方都在同一个事务里先读到了 pending(remember_event_finish):抛出时事务回滚,语句与收据都不写。
    throw EventConflict(
        "remember_event: key was abandoned or removed while the write was in flight; "
        "nothing was written (key=" + std::string(key) + ")");
}

std::string trim_ascii(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
        value.remove_suffix(1);
    }
    return std::string(value);
}

std::vector<std::string> parse_audience_json(std::string_view json_text) {
    if (json_text.empty()) {
        return {};
    }
    const auto parsed = nlohmann::json::parse(json_text, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) {
        return {};
    }
    std::vector<std::string> raw;
    raw.reserve(parsed.size());
    for (const auto& item : parsed) {
        if (item.is_string()) {
            raw.push_back(item.get_ref<const std::string&>());
        }
    }
    return extractor::canonicalize_audience(raw);
}

bool is_lower_hex(std::string_view text) {
    return std::ranges::all_of(text, [](unsigned char chr) {
        return (chr >= '0' && chr <= '9') || (chr >= 'a' && chr <= 'f');
    });
}

struct SharedSourceEventRow {
    bool found = false;
    std::string payload_sha256;
    std::string request_sha256;
    std::int64_t seq = 0;
    std::string engram_refs_json = "[]";
    std::string unit_content_ids_json = "[]";
    std::string resolved_audience_json;
    int receipt_version = 1;
    std::size_t documents = 0;
    std::size_t turns = 0;
    std::size_t audience_rows = 0;
    std::string created_at;
};

SharedSourceEventRow read_shared_source_event(persistence::Connection& conn,
                                              std::string_view tenant,
                                              std::string_view key) {
    const bool has_v2 =
        persistence::detail::column_exists(conn.raw(), "shared_source_events", "receipt_version") &&
        persistence::detail::column_exists(conn.raw(), "shared_source_events", "resolved_audience_json");
    const bool has_req_sha =
        has_v2 &&
        persistence::detail::column_exists(conn.raw(), "shared_source_events", "request_sha256");
    const char* sql = nullptr;
    if (has_req_sha) {
        sql =
            "SELECT payload_sha256, seq, engram_refs_json, unit_content_ids_json, "
            "documents, turns, audience_rows, created_at, "
            "COALESCE(resolved_audience_json,''), COALESCE(receipt_version,1), "
            "COALESCE(request_sha256,'') "
            "FROM shared_source_events WHERE tenant_id=?1 AND event_key=?2";
    } else if (has_v2) {
        sql =
            "SELECT payload_sha256, seq, engram_refs_json, unit_content_ids_json, "
            "documents, turns, audience_rows, created_at, "
            "COALESCE(resolved_audience_json,''), COALESCE(receipt_version,1), '' "
            "FROM shared_source_events WHERE tenant_id=?1 AND event_key=?2";
    } else {
        sql =
            "SELECT payload_sha256, seq, engram_refs_json, unit_content_ids_json, "
            "documents, turns, audience_rows, created_at, '', 1, '' "
            "FROM shared_source_events WHERE tenant_id=?1 AND event_key=?2";
    }
    persistence::Stmt stmt(conn.raw(), sql);
    stmt.bind(tenant, key);
    SharedSourceEventRow row;
    if (!stmt.step_row()) {
        return row;
    }
    row.found = true;
    row.payload_sha256 = column_string(stmt.raw(), 0);
    row.seq = sqlite3_column_int64(stmt.raw(), 1);
    row.engram_refs_json = column_string(stmt.raw(), 2);
    row.unit_content_ids_json = column_string(stmt.raw(), 3);
    row.documents = static_cast<std::size_t>(std::max<std::int64_t>(0, sqlite3_column_int64(stmt.raw(), 4)));
    row.turns = static_cast<std::size_t>(std::max<std::int64_t>(0, sqlite3_column_int64(stmt.raw(), 5)));
    row.audience_rows = static_cast<std::size_t>(std::max<std::int64_t>(0, sqlite3_column_int64(stmt.raw(), 6)));
    row.created_at = column_string(stmt.raw(), 7);
    row.resolved_audience_json = column_string(stmt.raw(), 8);
    row.receipt_version = sqlite3_column_int(stmt.raw(), 9);
    row.request_sha256 = column_string(stmt.raw(), 10);
    return row;
}

bool is_permissive_observation_ts(std::string_view timestamp) {
    return timestamp.size() != 10U && persistence::canonical_utc_timestamp_key(timestamp).has_value();
}

std::string normalize_ts_preserving_legacy(std::string_view timestamp) {
    if (timestamp.empty()) {
        return {};
    }
    if (const auto norm = persistence::normalize_utc_timestamp(timestamp, /*require_tz=*/false)) {
        return *norm;
    }
    return std::string(timestamp);
}

std::string truncate_utc_to_microseconds(std::string_view utc_ts, bool pad_to_six) {
    if (utc_ts.empty() || !utc_ts.ends_with('Z')) {
        return std::string(utc_ts);
    }
    const std::size_t dot = utc_ts.find('.');
    if (dot == std::string_view::npos) {
        if (pad_to_six) {
            return std::string(utc_ts.substr(0, utc_ts.size() - 1)) + ".000000Z";
        }
        return std::string(utc_ts);
    }
    const std::string_view frac = utc_ts.substr(dot + 1, utc_ts.size() - dot - 2);
    std::string kept(frac.substr(0, std::min<std::size_t>(6U, frac.size())));
    if (pad_to_six) {
        if (kept.size() < 6U) {
            kept.append(6U - kept.size(), '0');
        }
        return std::string(utc_ts.substr(0, dot + 1)) + kept + "Z";
    }
    while (!kept.empty() && kept.back() == '0') {
        kept.pop_back();
    }
    if (kept.empty()) {
        return std::string(utc_ts.substr(0, dot)) + "Z";
    }
    return std::string(utc_ts.substr(0, dot + 1)) + kept + "Z";
}

void record_max_ts(std::map<std::string, std::string>& holder_ts,
                   const std::string& holder,
                   std::string_view candidate_ts) {
    if (holder.empty() || candidate_ts.empty()) {
        return;
    }
    const std::string norm = normalize_ts_preserving_legacy(candidate_ts);
    if (!persistence::canonical_utc_timestamp_key(norm).has_value()) {
        return;
    }
    const auto found = holder_ts.find(holder);
    if (found == holder_ts.end()) {
        holder_ts.emplace(holder, norm);
        return;
    }
    const auto cmp = persistence::try_compare_timestamps(norm, found->second);
    if (cmp.has_value() && *cmp > 0) {
        found->second = norm;
    }
}

void upsert_holder_read_cutoffs(persistence::Connection& conn,
                                std::string_view tenant_id,
                                const std::map<std::string, std::string>& holder_ts) {
    if (holder_ts.empty() || !persistence::detail::table_exists(conn.raw(), "holder_read_cutoffs")) {
        return;
    }
    persistence::Stmt upsert(
        conn.raw(),
        "INSERT INTO holder_read_cutoffs(tenant_id, holder_id, cutoff_ts) VALUES(?1, ?2, ?3) "
        "ON CONFLICT(tenant_id, holder_id) DO UPDATE SET cutoff_ts = excluded.cutoff_ts "
        "WHERE starling_ts_key(excluded.cutoff_ts) IS NOT NULL "
        "  AND (starling_ts_key(holder_read_cutoffs.cutoff_ts) IS NULL "
        "       OR starling_ts_key(excluded.cutoff_ts) > starling_ts_key(holder_read_cutoffs.cutoff_ts))");
    for (const auto& [holder, cutoff_ts] : holder_ts) {
        if (!persistence::canonical_utc_timestamp_key(cutoff_ts).has_value()) {
            continue;
        }
        sqlite3_reset(upsert.raw());
        sqlite3_clear_bindings(upsert.raw());
        upsert.bind(tenant_id, holder, cutoff_ts);
        upsert.step_done();
    }
}

void collect_committed_recipients_from_engrams(
    persistence::Connection& conn,
    std::string_view tenant_id,
    const std::vector<std::string>& engram_refs,
    std::string_view fallback_ts,
    std::vector<std::string>& union_out,
    std::map<std::string, std::string>& max_ts_out) {
    std::set<std::string> union_set;
    if (persistence::detail::table_exists(conn.raw(), "source_unit_meta")) {
        persistence::Stmt meta_stmt(
            conn.raw(),
            "SELECT COALESCE(audience_json,'[]'), COALESCE(observed_at,'') "
            "FROM source_unit_meta WHERE tenant_id=?1 AND engram_ref=?2");
        for (const auto& eng : engram_refs) {
            if (eng.empty()) {
                continue;
            }
            sqlite3_reset(meta_stmt.raw());
            sqlite3_clear_bindings(meta_stmt.raw());
            meta_stmt.bind(tenant_id, eng);
            while (meta_stmt.step_row()) {
                const auto aud = parse_audience_json(column_string(meta_stmt.raw(), 0));
                const std::string obs = column_string(meta_stmt.raw(), 1);
                for (const auto& member : aud) {
                    union_set.insert(member);
                    record_max_ts(max_ts_out, member, fallback_ts);
                    record_max_ts(max_ts_out, member, obs);
                }
            }
        }
    }
    if (union_set.empty() && persistence::detail::table_exists(conn.raw(), "source_documents")) {
        persistence::Stmt doc_stmt(
            conn.raw(),
            "SELECT COALESCE(holder_id,''), COALESCE(registered_at,'') "
            "FROM source_documents WHERE tenant_id=?1 AND engram_ref=?2");
        for (const auto& eng : engram_refs) {
            if (eng.empty()) {
                continue;
            }
            sqlite3_reset(doc_stmt.raw());
            sqlite3_clear_bindings(doc_stmt.raw());
            doc_stmt.bind(tenant_id, eng);
            while (doc_stmt.step_row()) {
                const std::string holder = column_string(doc_stmt.raw(), 0);
                const std::string reg = column_string(doc_stmt.raw(), 1);
                if (!holder.empty()) {
                    union_set.insert(holder);
                    record_max_ts(max_ts_out, holder, fallback_ts);
                    record_max_ts(max_ts_out, holder, reg);
                }
            }
        }
    }
    union_out.assign(union_set.begin(), union_set.end());
}

std::string blob_or_text_string(sqlite3_stmt* stmt, int col) {
    const void* bytes = sqlite3_column_blob(stmt, col);
    const int len = sqlite3_column_bytes(stmt, col);
    if (bytes == nullptr || len <= 0) {
        return {};
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    return {static_cast<const char*>(bytes), static_cast<std::size_t>(len)};
}

struct ExtractedUnitMeta {
    std::string text;
    std::string turn_id;
};

std::optional<ExtractedUnitMeta> extract_unit_meta(
    std::string_view payload,
    std::string_view clause_id,
    const std::string& engram_ref,
    std::unordered_map<std::string, nlohmann::json>& cache) {
    auto cache_it = cache.find(engram_ref);
    if (cache_it == cache.end()) {
        try {
            auto parsed = nlohmann::json::parse(extractor::claim_source_units(payload));
            cache_it = cache.emplace(engram_ref, std::move(parsed)).first;
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }
    for (const auto& unit : cache_it->second) {
        if (unit.value("clause_id", std::string()) != clause_id) {
            continue;
        }
        ExtractedUnitMeta out;
        out.text = unit.value("utterance", std::string());
        if (out.text.empty()) {
            out.text = unit.value("text", std::string());
        }
        if (unit.contains("turn_id") && unit["turn_id"].is_string()) {
            out.turn_id = unit["turn_id"].get<std::string>();
        }
        return out;
    }
    return std::nullopt;
}

std::optional<std::string> extract_unit_text(
    std::string_view payload,
    std::string_view clause_id,
    const std::string& engram_ref,
    std::unordered_map<std::string, nlohmann::json>& cache) {
    auto meta = extract_unit_meta(payload, clause_id, engram_ref, cache);
    if (!meta.has_value()) {
        return std::nullopt;
    }
    return std::move(meta->text);
}

std::optional<std::string> normalize_audit_ts_key(std::string_view timestamp) {
    if (timestamp.size() == 19U && timestamp[10] == ' ') {
        std::string iso(timestamp);
        iso[10] = 'T';
        iso.push_back('Z');
        return persistence::canonical_utc_timestamp_key(iso);
    }
    return persistence::canonical_utc_timestamp_key(timestamp);
}

}  // namespace

std::int64_t next_seq(persistence::Connection& conn, std::string_view tenant) {
    if (!persistence::detail::table_exists(conn.raw(), "shared_source_events")) {
        persistence::Stmt stmt(
            conn.raw(),
            "SELECT COALESCE((SELECT MAX(seq) + 1 FROM events WHERE tenant_id=?1), 0)");
        stmt.bind(tenant);
        stmt.step_row();
        return sqlite3_column_int64(stmt.raw(), 0);
    }
    persistence::Stmt stmt(
        conn.raw(),
        "SELECT MAX("
        "COALESCE((SELECT MAX(seq) + 1 FROM events WHERE tenant_id=?1), 0),"
        "COALESCE((SELECT MAX(seq) + 1 FROM shared_source_events WHERE tenant_id=?1), 0))");
    stmt.bind(tenant);
    stmt.step_row();
    return sqlite3_column_int64(stmt.raw(), 0);
}

std::vector<PendingEventRow> pending_events(persistence::Connection& conn,
                                            std::string_view tenant) {
    persistence::Stmt stmt(conn.raw(),
                           "SELECT key, text, interlocutor, seq, failure_category, holder_id "
                           "FROM events WHERE tenant_id=?1 AND state='pending' "
                           "ORDER BY seq ASC");
    stmt.bind(tenant);
    std::vector<PendingEventRow> rows;
    while (stmt.step_row()) {
        PendingEventRow row;
        row.key = column_string(stmt.raw(), 0);
        row.text = column_string(stmt.raw(), 1);
        row.interlocutor = column_string(stmt.raw(), 2);
        row.seq = sqlite3_column_int64(stmt.raw(), 3);
        row.failure_category = column_string(stmt.raw(), 4);
        row.holder = column_string(stmt.raw(), 5);
        rows.push_back(std::move(row));
    }
    return rows;
}

RememberEventBegun remember_event_begin(persistence::SqliteAdapter& adapter,
                                        const RememberParams& base,
                                        std::string_view key,
                                        std::string_view text,
                                        std::string_view epoch_iso) {
    RememberEventBegun begun;
    begun.key = std::string(key);
    if (persistence::detail::has_embedded_nul(base.tenant_id) ||
        persistence::detail::has_embedded_nul(base.holder_id) ||
        persistence::detail::has_embedded_nul(base.interlocutor) ||
        persistence::detail::has_embedded_nul(key)) {
        throw std::invalid_argument("remember_event: invalid NUL byte in identifiers");
    }
    const std::string clean_tenant = trim_ascii(base.tenant_id);
    const std::string clean_holder = trim_ascii(base.holder_id);
    const std::string clean_interlocutor = trim_ascii(base.interlocutor);
    require_holder(clean_holder, "remember_event");   // 零 DB 读写
    if (clean_tenant.empty() ||
        persistence::detail::has_disallowed_control_bytes(clean_tenant) ||
        persistence::detail::has_disallowed_control_bytes(clean_holder) ||
        persistence::detail::has_disallowed_control_bytes(clean_interlocutor) ||
        persistence::detail::has_disallowed_control_bytes(key)) {
        throw std::invalid_argument("remember_event: invalid control bytes in identifiers");
    }
    const std::vector<std::string> base_audience =
        extractor::canonicalize_audience(base.audience, /*reject_empty=*/true);
    if (!base_audience.empty() &&
        !std::ranges::binary_search(base_audience, clean_holder)) {
        throw std::invalid_argument("remember_event: holder_id must be in audience");
    }
    RememberParams normalized_base = base;
    normalized_base.tenant_id = clean_tenant;
    normalized_base.holder_id = clean_holder;
    normalized_base.interlocutor = clean_interlocutor;
    normalized_base.audience = base_audience;
    const std::string audience_json =
        base_audience.empty() ? std::string{} : nlohmann::json(base_audience).dump();
    governance::require_write_admission(adapter);   // 门前抛 = 零 DB 写
    auto& conn = adapter.connection();
    const std::string text_sha = crypto::sha256_hex(text);

    // ── 第 1 段:短事务,读收据行(按 holder,必要时认领无主旧行),无行则占位。
    //    事务在本段末尾结束。 ──
    EventRow row;
    bool retrying_pending = false;   // 只有重试已存在的 pending 行才进补齐分支
    {
        persistence::TransactionGuard txn(conn);
        row = read_or_claim_event(conn, normalized_base.tenant_id, normalized_base.holder_id, key);
        if (row.found) {
            if (row.state == "abandoned") {
                throw EventConflict(
                    "remember_event: key already abandoned; pick a new key (key=" +
                    std::string(key) + ")");
            }
            if (row.text_sha256 != text_sha) {
                throw EventConflict(
                    "remember_event: key already records a different text (key=" +
                    std::string(key) + ")");
            }
            if (row.state == "committed") {
                // 已提交:取行里存的结果,一次 LLM 都不调(第 2、3 段都不走)。
                RememberOutcome done;
                done.holder_id     = normalized_base.holder_id;
                done.engram_ref    = row.engram_ref;
                done.statement_ids = parse_statement_ids(row.statement_ids_json);
                done.outcome       = "idempotent";
                done.source_preserved = !row.engram_ref.empty();
                done.structured_claims_persisted = !done.statement_ids.empty();
                report_replay(done, "event_replay");
                txn.commit();
                begun.done = std::move(done);
                return begun;
            }
            // state == "pending":重试,用行里原来的 seq、原文与说话对象,不另分配序号。
            // interlocutor 决定抽取出的语句落在哪个 scope_parties 下,而 key 的契约是
            // 「标识一次写入」:同 key 换了说话对象是调用方的 bug(重入时说话对象来自当时
            // 的会话上下文,不是从库里读的),静默沿用任何一边都会把它藏起来。与 text 不一致
            // 同一口径:拒绝,并让消息一眼能和文本不一致、已放弃区分开。
            if (row.interlocutor != normalized_base.interlocutor) {
                throw EventConflict(
                    "remember_event: key already records a different interlocutor "
                    "(key=" + std::string(key) + ", stored=\"" + row.interlocutor +
                    "\", given=\"" + normalized_base.interlocutor + "\")");
            }
            const auto stored_aud = parse_audience_json(row.audience_json);
            const std::string stored_aud_json =
                stored_aud.empty() ? std::string{} : nlohmann::json(stored_aud).dump();
            if (stored_aud_json != audience_json) {
                throw EventConflict(
                    "remember_event: key already records a different audience "
                    "(key=" + std::string(key) + ", stored=\"" + stored_aud_json +
                    "\", given=\"" + audience_json + "\")");
            }
            // 迁移 0040 之前写下的行(或旧二进制在 0040 之后写下的行)incarnation 是 '':在这个事务里就地补一个随机值,之后
            // 按新值处理,finish 就能认出这一行是不是被删掉重建过。只补交给 finish 的这一行(pending 重试);committed 直接返回、
            // 抛出的各支随事务回滚,都不会走到 finish,不补。WHERE 带 incarnation='',不覆写已有的身份。
            if (row.incarnation.empty()) {
                row.incarnation = evidence::generate_uuid_v4();
                persistence::Stmt fill(conn.raw(),
                                       "UPDATE events SET incarnation=?1 "
                                       "WHERE tenant_id=?2 AND holder_id=?3 AND key=?4 AND incarnation=''");
                fill.bind(row.incarnation, normalized_base.tenant_id, normalized_base.holder_id, key);
                fill.step_done();
            }
            retrying_pending = true;
        } else {
            row.found         = true;
            row.state         = "pending";
            row.text          = std::string(text);
            row.interlocutor  = normalized_base.interlocutor;
            row.text_sha256   = text_sha;
            row.seq           = next_seq(conn, normalized_base.tenant_id);
            row.incarnation   = evidence::generate_uuid_v4();   // 行身份(迁移 0040,裁定 R118)
            row.audience_json = audience_json;
            persistence::Stmt ins(
                conn.raw(),
                "INSERT INTO events(tenant_id,holder_id,key,text,interlocutor,text_sha256,"
                "seq,state,incarnation,audience_json) VALUES(?1,?2,?3,?4,?5,?6,?7,'pending',?8,?9)");
            ins.bind(normalized_base.tenant_id, normalized_base.holder_id, key, row.text,
                     row.interlocutor, text_sha, row.seq, row.incarnation, row.audience_json);
            ins.step_done();
        }
        txn.commit();
    }

    // ── 第 2 段:事务外。抽取要走网络,这里绝不持写事务。 ──
    // payload 用行里存的原文(重试时与首次一致),key 作为前缀(设计源 4.3)。
    // interlocutor 同样取行里的值,而不是 base 的:此刻两者必然相等(不等的重试已在第 1
    // 段抛了),显式取行里的,是让「重试沿用首次写入的说话对象」这件事不依赖那个前提,
    // 以后谁改了上面的比对,这里也不会悄悄退回到用本次调用的值。
    // 来源身份按 holder 分开(设计源 §4.3,裁定 R6):engram 按 source_prefix + sha256(payload)
    // 去重,不带 holder 时两个 holder 写同一段话会共用一个 engram,后写者被当成重入、
    // 抽取的 span key 也撞上先写者的,一条语句都写不出来。带上 holder,各得各的 engram。
    const std::string payload_text = "[" + std::string(key) + "] " + row.text;
    RememberParams params = normalized_base;
    params.interlocutor = row.interlocutor;
    params.audience = parse_audience_json(row.audience_json);
    params.source_prefix = normalized_base.source_prefix + "h:" + normalized_base.holder_id + ":";
    params.payload.assign(payload_text.begin(), payload_text.end());
    params.created_at_iso8601 = add_seconds_to_iso(epoch_iso, row.seq);

    RememberOutcome result;
    // 补齐分支(只在重试已有 pending 行时走):② 落了语句、③ 没写成。按来源身份找回
    // 上次的 engram,挂在它上面、holder 相同的语句就是上次抽取的成果——直接拿来用,不再
    // 抽取一次。不按 content_hash 找:同一段话写进几个 holder 名下就有几个 engram,内容
    // 相同,按内容找会拿到别的 holder 的 engram(设计源 §4.3)。
    // 依次试两个来源身份,第一个挂着本 holder 语句的 engram 就是结果:先试带 holder 的
    // 身份;它没有 engram、或 engram 上没有本 holder 的语句时,再试旧身份
    // base.source_prefix + sha256(payload)[:16](0039 之前的写入不带 holder,在那时崩溃的
    // pending 行的语句挂在旧身份的 engram 上;裁定 R9)。两处都只收本 holder 的语句。
    // 带 holder 的 engram 可能存在却是空的(首次抽取失败时第 ② 段已把它建好),这时也要
    // 试旧身份,否则旧身份上已落库的语句会被重抽一遍。
    // 新 key 不进这里:哪怕同一段文本早先被裸 remember 写过,新 key 也该照自己的前缀
    // 走一遍(不认领别人写的语句)。
    if (retrying_pending) {
        for (const auto& prefix : {params.source_prefix, normalized_base.source_prefix}) {
            const std::string engram_id = engram_with_source_item_id(
                conn, normalized_base.tenant_id, normalized_base.adapter_name,
                engram_source_item_id(prefix, params.payload));
            if (engram_id.empty()) {
                continue;
            }
            auto ids = statements_for_engram(conn, normalized_base.tenant_id, normalized_base.holder_id, engram_id);
            if (ids.empty()) {
                continue;
            }
            result.holder_id     = base.holder_id;
            result.engram_ref    = engram_id;
            result.statement_ids = std::move(ids);
            result.outcome       = "idempotent";
            result.source_preserved = true;
            result.structured_claims_persisted = true;
            report_replay(result, "event_recovered");
            begun.completed = std::move(result);
            break;
        }
    }
    // 补齐不成(或不是重试):照 remember_all 的第一步写 engram;抽取与 commit 留给 extract / finish。
    if (!begun.completed) {
        begun.prepared = remember_prepare(adapter, params);
    }
    begun.params = std::move(params);
    begun.text_sha256 = row.text_sha256;   // 第 1 段读到或写下的那一行(裁定 R96 M1、R118:finish 据此认出同一行)
    begun.seq = row.seq;
    begun.incarnation = row.incarnation;   // 新行写下的、或旧行刚补上的,不会是 ''
    return begun;
}

RememberLlmBundle remember_event_extract(persistence::SqliteAdapter& adapter,
                                         extractor::LLMAdapter& llm,
                                         const RememberEventBegun& begun,
                                         const RememberPrompts& prompts,
                                         const extractor::ValidationPolicy& policy) {
    if (!begun.needs_extraction()) {
        return {};
    }
    return remember_extract_all(adapter, llm, begun.params, prompts, policy);
}

RememberOutcome remember_event_finish(persistence::SqliteAdapter& adapter,
                                      extractor::LLMAdapter& llm,
                                      const RememberEventBegun& begun,
                                      const RememberLlmBundle& extracted,
                                      const extractor::ValidationPolicy& policy) {
    if (begun.done) {
        return *begun.done;
    }
    auto& conn = adapter.connection();
    const RememberParams& base = begun.params;           // tenant_id / holder_id 与调用方给的相同
    const std::string_view key = begun.key;

    // ── 第 3 段:一个事务。先重读收据行,再决定提交还是放弃(修复轮 2 N1)。 ──
    // begin 与 finish 之间(引擎锁外的抽取)同一个 key 可能被别的调用改过:
    //   - 客户端超时后按 key 重放,重放的那次先跑完、行已 committed;
    //   - abandon_event 把行改成终态,或 clear_tenant 把行删掉。
    // 先提交语句、再用 AND state='pending' 围栏写收据,会在前一种情形留下孤儿语句并回 EventConflict,在后一种情形把语句留在
    // 一个已放弃的 key 下面。所以这里在同一个事务里先读行:committed → 返回行里存的结果,bundle 不提交;abandoned 或行不在
    // → 零写入,抛 EventConflict;仍 pending → 提交语句与收据。remember_commit_all 自己的 TransactionGuard 嵌在这里成了
    // SAVEPOINT,写后泵的各订阅者本来就各在一个 SAVEPOINT 里(subscriber_pump.cpp run_isolated),都不需要在外层提交之后才跑。
    persistence::TransactionGuard txn(conn);
    const EventRow row = read_event(conn, base.tenant_id, base.holder_id, key);
    if (!row.found || row.state == "abandoned") {
        throw EventConflict(
            "remember_event: key was abandoned or removed while the write was in flight; "
            "nothing was written (key=" + std::string(key) + ")");
    }
    // 认出行不是 begin 时那一行(clear_tenant 删掉之后同一个 key 又被重建)就不收尾,零写入,抛 EventConflict。
    // 主判据是行身份 incarnation(迁移 0040,裁定 R102、R118):begin 记下的值与重读到的不同,这一行就是删掉后重建的。committed
    // 与 pending 两支都比;重建的行若是旧二进制写的(incarnation=''),begin 记下的值不会是 '',同样不等。
    if (row.incarnation != begun.incarnation) {
        throw EventConflict(
            "remember_event: key was removed and recreated while the write was in flight "
            "(the row's incarnation changed); nothing was written (key=" + std::string(key) + ")");
    }
    // 原有的两项比对保留作双保险(裁定 R96 M1):committed 时比文本摘要,pending 时比 seq。
    if ((row.state == "committed" && row.text_sha256 != begun.text_sha256) ||
        (row.state == "pending" && row.seq != begun.seq)) {
        throw EventConflict(
            "remember_event: key was removed and recreated while the write was in flight; "
            "nothing was written (key=" + std::string(key) + ")");
    }
    if (row.state == "committed") {
        // 另一个调用(同一个 key、同一段文本:上面已比对过 text_sha256)先提交了。照 begin 的 committed 分支返回。
        RememberOutcome done;
        done.holder_id     = base.holder_id;
        done.engram_ref    = row.engram_ref;
        done.statement_ids = parse_statement_ids(row.statement_ids_json);
        done.outcome       = "idempotent";
        done.source_preserved = !row.engram_ref.empty();
        done.structured_claims_persisted = !done.statement_ids.empty();
        report_replay(done, "event_replay");
        txn.commit();                                    // 只读:提交与回滚等价
        return done;
    }

    RememberOutcome result;
    if (begun.completed) {
        result = *begun.completed;
    } else if (!begun.prepared.should_extract) {
        // 与 remember_all 的短路一致:no_store / rejected 不抽取、不 commit。
        result = {.holder_id = base.holder_id,
                  .engram_ref = begun.prepared.engram_ref,
                  .statement_ids = {},
                  .outcome = begun.prepared.outcome,
                  .extraction_failed = false,};
    } else {
        // 抛异常时整个事务回滚(语句与收据一起),行留 pending,异常原样上抛。
        result = remember_commit_all(adapter, llm, base, begun.prepared, extracted, policy);
    }

    // 只有「证据真入库了」且「抽取没失败」才算提交。只看 extraction_failed 不够:
    // no_store / rejected 在 remember_commit 之前就早退,source_missing 返回默认构造的
    // RememberOutcome,三者的 extraction_failed 都是 false(这个标记的含义只是「证据已
    // 入库但抽取 LLM 失败」,见 memory_ops.hpp 的注释)。若据此标 committed,这个 key
    // 以后每次调用都回 idempotent + 空语句,记忆静默丢失(设计源 §9 禁止)。stored 的
    // 判据与 memory_ops.cpp 里 converse_commit 算 remember_ok 的那一处一致。
    // 两条 UPDATE 仍带 AND state='pending' 并查受影响行数(require_pending_row_updated)。上面已在本事务里读到 pending,
    // BEGIN IMMEDIATE 持着写锁,这道围栏在这里只是兜底:绝不把 'abandoned' 覆写回 'committed'。
    const bool stored = (result.outcome == "accepted" || result.outcome == "idempotent");
    if (!stored || result.extraction_failed) {
        // 行留 pending:下次调用照原 seq 重试,不另分配序号。本支不因失败而抛——留着
        // pending 行才让 rise 看得见(pending_events 带 failure_category,门②据此记 T2
        // 失败);只有行已不是 pending(被放弃或删了)才抛。
        const std::string category = result.extraction_failed
            ? result.failure_category : ("not_stored:" + result.outcome);
        // 返回值也带上这个原因:未入库时 remember_all 的 failure_category 是空的
        // (那条路径不填),只记进行里会让调用方拿到一个空原因——又是一种静默。
        // 行里记什么就返回什么,与抽取失败那一支的既有不变式一致。
        if (result.failure_category.empty()) {
            result.failure_category = category;
        }
        persistence::Stmt upd(conn.raw(),
                              "UPDATE events SET failure_category=?1, "
                              "engram_ref=COALESCE(NULLIF(?2,''), engram_ref) "
                              "WHERE tenant_id=?3 AND holder_id=?4 AND key=?5 "
                              "AND state='pending'");
        upd.bind(category, result.engram_ref, base.tenant_id, base.holder_id, key);
        upd.step_done();
        require_pending_row_updated(conn, key);
    } else {
        persistence::Stmt upd(conn.raw(),
                              "UPDATE events SET state='committed', engram_ref=?1, "
                              "statement_ids_json=?2, failure_category='' "
                              "WHERE tenant_id=?3 AND holder_id=?4 AND key=?5 "
                              "AND state='pending'");
        upd.bind(result.engram_ref,
                 nlohmann::json(result.statement_ids).dump(),
                 base.tenant_id, base.holder_id, key);
        upd.step_done();
        require_pending_row_updated(conn, key);
    }
    txn.commit();
    return result;
}

RememberOutcome remember_event(persistence::SqliteAdapter& adapter,
                               extractor::LLMAdapter& llm,
                               const RememberParams& base,
                               const RememberPrompts& prompts,
                               std::string_view key,
                               std::string_view text,
                               std::string_view epoch_iso,
                               const extractor::ValidationPolicy& policy) {
    // 三段依次调(单一语义源):Memory 门面与服务端的分相调用走的是同一套代码。
    const auto begun = remember_event_begin(adapter, base, key, text, epoch_iso);
    if (begun.done) {
        return *begun.done;
    }
    const auto extracted = remember_event_extract(adapter, llm, begun, prompts, policy);
    return remember_event_finish(adapter, llm, begun, extracted, policy);
}

void abandon_event(persistence::SqliteAdapter& adapter,
                   std::string_view tenant,
                   std::string_view holder,
                   std::string_view key) {
    require_holder(holder, "abandon_event");        // 零 DB 读写
    governance::require_write_admission(adapter);   // 门前抛 = 零 DB 写
    auto& conn = adapter.connection();

    // 读状态与改状态在同一个事务里:TransactionGuard 的最外层是 BEGIN IMMEDIATE,
    // 读到 pending 之后别的写者插不进来改成 committed。两条抛出路径都没 commit,
    // 守卫析构时回滚,什么都不留(无主旧行的认领也一并撤销)。
    persistence::TransactionGuard txn(conn);
    const EventRow row = read_or_claim_event(conn, tenant, holder, key);
    if (!row.found) {
        // 仍是 out_of_range(绑定译成 KeyError);key 在别的 holder 名下时消息点名它们。
        throw std::out_of_range(missing_key_message(conn, tenant, holder, key));
    }
    if (row.state == "committed") {
        throw EventConflict(
            "abandon_event: key already committed, cannot abandon (key=" +
            std::string(key) + ")");
    }
    if (row.state == "pending") {
        persistence::Stmt upd(conn.raw(),
                              "UPDATE events SET state='abandoned' "
                              "WHERE tenant_id=?1 AND holder_id=?2 AND key=?3 "
                              "AND state='pending'");
        upd.bind(tenant, holder, key);
        upd.step_done();
    }
    // state == "abandoned":已是终态,什么都不改(幂等)。
    //
    // 本函数只改事件行,不碰 statements 与 engrams。注意:pending 行并不保证没有语句。
    // 第 2 段(抽取与入库)跑完、第 3 段写收据前崩溃时,语句与 engram 已经落了库,而行
    // 还是 pending。放弃这样一行,那批语句就留在 library 里,而它的 key 已经死了:
    // 之后 remember_event 一律抛 EventConflict,再也不会走补齐分支把它收成 committed。
    // 清掉这些语句不在本函数的职责里(要另设计一条回收路径),调用方需知道这个后果。
    txn.commit();
}

SharedSourceEventOutcome retain_shared_source_event(
    persistence::SqliteAdapter& adapter,
    std::string_view tenant_id,
    std::string_view key,
    const std::vector<std::string>& allowed_holders,
    std::string_view turns_json,
    std::string_view created_at,
    std::string_view epoch_iso,
    bool allow_observer_only,
    std::string_view required_holder,
    bool advance_holder_cutoff,
    bool legacy_v1_replay_only) {
    if (tenant_id.empty() || persistence::detail::has_disallowed_control_bytes(tenant_id)) {
        throw std::invalid_argument("retain_shared_source_event: tenant_id must be nonempty and valid");
    }
    if (key.empty() || persistence::detail::has_disallowed_control_bytes(key)) {
        throw std::invalid_argument("retain_shared_source_event: key must be nonempty and valid");
    }
    if (persistence::detail::has_disallowed_control_bytes(required_holder)) {
        throw std::invalid_argument("retain_shared_source_event: required_holder invalid");
    }
    if (allowed_holders.empty() ||
        std::ranges::any_of(allowed_holders, [](const std::string& holder_name) {
            return holder_name.empty() || holder_name.starts_with("__system_tenant__:") ||
                   persistence::detail::has_disallowed_control_bytes(holder_name);
        })) {
        throw std::invalid_argument(
            "retain_shared_source_event: allowed_holders must be nonempty valid holders");
    }
    if (!created_at.empty() && !is_permissive_observation_ts(created_at)) {
        throw std::invalid_argument(
            "retain_shared_source_event: created_at must be a valid ISO timestamp");
    }
    if (created_at.empty() && !is_permissive_observation_ts(epoch_iso)) {
        throw std::invalid_argument(
            "retain_shared_source_event: epoch_iso must be a valid ISO timestamp");
    }

    const std::set<std::string> allowed(allowed_holders.begin(), allowed_holders.end());
    if (!required_holder.empty() &&
        (required_holder.starts_with("group:") ||
         required_holder.starts_with("__system_tenant__:") ||
         !allowed.contains(std::string(required_holder)))) {
        throw std::invalid_argument(
            "retain_shared_source_event: required_holder outside allowed_holders");
    }
    governance::require_write_admission(adapter);

    nlohmann::json input;
    try {
        input = extractor::claim_strict_json(turns_json);
    } catch (const std::exception& err) {
        throw std::invalid_argument(
            std::string("retain_shared_source_event: invalid turns_json: ") + err.what());
    }
    if (!input.is_array() || input.empty()) {
        throw std::invalid_argument(
            "retain_shared_source_event: turns_json must be a non-empty JSON array");
    }
    for (const auto& turn : input) {
        if (!turn.is_object()) {
            throw std::invalid_argument("retain_shared_source_event: each turn must be an object");
        }
        if (!turn.contains("audience") || !turn["audience"].is_array() ||
            turn["audience"].empty()) {
            throw std::invalid_argument(
                "retain_shared_source_event: audience must be a non-empty array");
        }
    }

    auto& conn = adapter.connection();
    persistence::TransactionGuard txn(conn);

    // P1 #7: Inspect existing receipt FIRST inside BEGIN IMMEDIATE so legacy (60d6c19c / R1)
    // receipt retries are validated under their original grammar instead of being rejected early.
    const SharedSourceEventRow existing = read_shared_source_event(conn, tenant_id, key);
    if (legacy_v1_replay_only) {
        if (!existing.found) {
            throw EventConflict(
                "retain_shared_source_event: legacy_v1_replay_only requires an existing v1 receipt (key=" +
                std::string(key) + ")");
        }
        if (existing.receipt_version != 1 || !existing.request_sha256.empty()) {
            throw EventConflict(
                "retain_shared_source_event: key already records a v2 payload (key=" +
                std::string(key) + ")");
        }
    }
    const bool strict_v2 = !existing.found || existing.receipt_version >= 2;

    std::string norm_created_at;
    if (!created_at.empty()) {
        const auto norm = extractor::normalize_explicit_utc_time(created_at);
        if (strict_v2 && !norm.has_value()) {
            throw std::invalid_argument(
                "retain_shared_source_event: created_at must be an explicit UTC timestamp");
        }
        norm_created_at = norm.value_or(std::string(created_at));
    }
    std::string norm_epoch;
    if (created_at.empty()) {
        const auto norm = extractor::normalize_explicit_utc_time(epoch_iso);
        if (strict_v2 && !norm.has_value()) {
            throw std::invalid_argument(
                "retain_shared_source_event: epoch_iso must be an explicit UTC timestamp");
        }
        norm_epoch = norm.value_or(std::string(epoch_iso));
    } else if (const auto norm = extractor::normalize_explicit_utc_time(epoch_iso)) {
        norm_epoch = *norm;
    } else {
        norm_epoch = std::string(epoch_iso);
    }

    const std::int64_t seq = existing.found ? existing.seq : next_seq(conn, tenant_id);
    std::string effective_created_at;
    if (existing.found) {
        effective_created_at = existing.created_at;
    } else if (norm_created_at.empty()) {
        effective_created_at = add_seconds_to_iso(norm_epoch, seq);
    } else {
        effective_created_at = norm_created_at;
    }
    if (const auto norm = extractor::normalize_explicit_utc_time(effective_created_at)) {
        effective_created_at = *norm;
    }

    cognizer::KnowledgeFrontier frontier(adapter);
    nlohmann::json request_turns = nlohmann::json::array();
    nlohmann::json canonical_turns = nlohmann::json::array();
    nlohmann::json legacy_turns = nlohmann::json::array();
    nlohmann::json micro_trim_turns = nlohmann::json::array();
    nlohmann::json micro_pad_turns = nlohmann::json::array();
    std::vector<bool> turn_has_group;
    std::vector<std::optional<std::string>> turn_norm_obs;
    std::vector<std::optional<std::string>> turn_raw_obs;
    std::vector<std::set<std::string>> turn_explicit_members;
    std::vector<std::vector<std::string>> turn_group_ids;
    std::set<std::string> union_audience;
    std::map<std::string, std::string> incoming_holder_max_ts;
    bool any_turn_has_group = false;
    std::string deferred_expansion_error;

    for (const auto& turn : input) {
        std::string when = effective_created_at;
        std::optional<std::string> norm_obs;
        std::optional<std::string> raw_obs_str;
        if (turn.contains("observed_at") && !turn["observed_at"].is_null()) {
            if (!turn["observed_at"].is_string()) {
                throw std::invalid_argument("retain_shared_source_event: invalid observed_at");
            }
            const auto& raw_obs = turn["observed_at"].get_ref<const std::string&>();
            if (!raw_obs.empty()) {
                raw_obs_str = raw_obs;
                norm_obs = extractor::normalize_explicit_utc_time(raw_obs);
                if (strict_v2 && !norm_obs.has_value()) {
                    throw std::invalid_argument(
                        "retain_shared_source_event: observed_at must have an explicit timezone");
                }
                if (!norm_obs.has_value()) {
                    if (!is_permissive_observation_ts(raw_obs)) {
                        throw std::invalid_argument(
                            "retain_shared_source_event: invalid observed_at");
                    }
                    norm_obs = raw_obs;
                }
                when = *norm_obs;
            }
        }
        std::set<std::string> raw_tokens;
        std::set<std::string> members;
        std::set<std::string> explicit_members;
        std::vector<std::string> group_ids;
        bool has_group = false;
        for (const auto& raw_member : turn.at("audience")) {
            if (!raw_member.is_string()) {
                throw std::invalid_argument("audience entries must be strings");
            }
            const std::string raw_str = raw_member.get<std::string>();
            const std::string who = trim_ascii(raw_str);
            if (persistence::detail::has_disallowed_control_bytes(raw_str) &&
                persistence::detail::has_disallowed_control_bytes(who)) {
                throw std::invalid_argument("audience entries must not contain control bytes");
            }
            if (persistence::detail::has_embedded_nul(raw_str)) {
                throw std::invalid_argument("audience entries must not contain control bytes");
            }
            if (who.empty() || who.starts_with("__system_tenant__:")) {
                throw std::invalid_argument("audience entries must be valid non-empty strings");
            }
            raw_tokens.insert(who);
            if (who.starts_with("group:")) {
                has_group = true;
                any_turn_has_group = true;
                const std::string group_id = trim_ascii(std::string_view(who).substr(6));
                if (group_id.empty()) {
                    throw std::invalid_argument("audience group token must be nonempty");
                }
                group_ids.push_back(group_id);
                for (const auto& member : frontier.group_members_at(tenant_id, group_id, when)) {
                    members.insert(member);
                }
            } else {
                members.insert(who);
                explicit_members.insert(who);
            }
        }
        if (deferred_expansion_error.empty()) {
            if (members.empty()) {
                deferred_expansion_error = "audience expands to no members";
            } else {
                for (const auto& member : members) {
                    if (persistence::detail::has_disallowed_control_bytes(member) ||
                        !allowed.contains(member)) {
                        deferred_expansion_error = "audience member outside allowed_holders";
                        break;
                    }
                }
                if (deferred_expansion_error.empty() && !required_holder.empty() &&
                    !members.contains(std::string(required_holder))) {
                    deferred_expansion_error =
                        "retain_shared_source_event: handle holder outside expanded audience";
                }
            }
        }
        for (const auto& member : members) {
            union_audience.insert(member);
            record_max_ts(incoming_holder_max_ts, member, effective_created_at);
            record_max_ts(incoming_holder_max_ts, member, when);
        }

        nlohmann::json req_turn = turn;
        req_turn["audience"] = std::vector<std::string>(raw_tokens.begin(), raw_tokens.end());
        if (!req_turn.contains("turn_id")) {
            req_turn["turn_id"] = nullptr;
        }
        if (!norm_obs.has_value()) {
            req_turn["observed_at"] = nullptr;
        } else {
            req_turn["observed_at"] = *norm_obs;
        }
        if (!req_turn.contains("provenance") || req_turn["provenance"].is_null() ||
            (req_turn["provenance"].is_string() &&
             req_turn["provenance"].get<std::string>().empty())) {
            req_turn["provenance"] = !norm_obs.has_value() ? "ingest_clock" : "source_time";
        }
        request_turns.push_back(std::move(req_turn));
        turn_has_group.push_back(has_group);
        turn_norm_obs.push_back(norm_obs);
        turn_raw_obs.push_back(raw_obs_str);
        turn_explicit_members.push_back(std::move(explicit_members));
        turn_group_ids.push_back(std::move(group_ids));

        nlohmann::json canonical = turn;
        canonical["audience"] = std::vector<std::string>(members.begin(), members.end());
        if (!canonical.contains("turn_id")) {
            canonical["turn_id"] = nullptr;
        }
        nlohmann::json legacy = canonical;
        if (!raw_obs_str.has_value()) {
            legacy["observed_at"] = nullptr;
        } else {
            legacy["observed_at"] = *raw_obs_str;
        }
        if (!norm_obs.has_value()) {
            canonical["observed_at"] = nullptr;
        } else {
            canonical["observed_at"] = *norm_obs;
        }
        if (!canonical.contains("provenance") || canonical["provenance"].is_null() ||
            (canonical["provenance"].is_string() &&
             canonical["provenance"].get<std::string>().empty())) {
            canonical["provenance"] = !norm_obs.has_value() ? "ingest_clock" : "source_time";
            legacy["provenance"] = !raw_obs_str.has_value() ? "ingest_clock" : "source_time";
        }
        nlohmann::json micro_trim = canonical;
        nlohmann::json micro_pad = canonical;
        if (norm_obs.has_value()) {
            micro_trim["observed_at"] = truncate_utc_to_microseconds(*norm_obs, /*pad_to_six=*/false);
            micro_pad["observed_at"] = truncate_utc_to_microseconds(*norm_obs, /*pad_to_six=*/true);
        }
        canonical_turns.push_back(std::move(canonical));
        legacy_turns.push_back(std::move(legacy));
        micro_trim_turns.push_back(std::move(micro_trim));
        micro_pad_turns.push_back(std::move(micro_pad));
    }

    const nlohmann::json req_sha_doc = {
        {"allow_observer_only", allow_observer_only},
        {"created_at", norm_created_at},
        {"epoch_iso", norm_epoch},
        {"turns", request_turns},
    };
    const std::string request_sha256 = "req-v1:" + crypto::sha256_hex(req_sha_doc.dump());

    const nlohmann::json sha_doc = {
        {"allow_observer_only", allow_observer_only},
        {"created_at", norm_created_at},
        {"epoch_iso", norm_epoch},
        {"turns", canonical_turns},
    };
    const std::string norm_sha = crypto::sha256_hex(sha_doc.dump());
    const std::string versioned_sha = "v2:" + norm_sha;

    if (existing.found) {
        const auto engram_refs = parse_statement_ids(existing.engram_refs_json);
        std::vector<std::string> committed_audience = parse_audience_json(existing.resolved_audience_json);
        std::map<std::string, std::string> committed_holder_max_ts;
        std::vector<std::string> reconstructed_audience;
        collect_committed_recipients_from_engrams(
            conn, tenant_id, engram_refs, effective_created_at,
            reconstructed_audience, committed_holder_max_ts);
        if (committed_audience.empty()) {
            committed_audience = !reconstructed_audience.empty()
                ? reconstructed_audience
                : std::vector<std::string>(union_audience.begin(), union_audience.end());
        }

        // Collect per-(session_id, turn_index) committed audiences for both replay
        // authorization checks and group:* retry reconstruction, preserving ALL
        // turns sharing (session_id, turn_index) in (engram_refs, clause) order.
        struct CommittedTurnUnit {
            std::string engram_ref;
            std::string clause_id;
            std::string speaker;
            std::string observed_at;
            std::optional<std::string> canonical_observed_key;
            std::string payload_inline;
            std::vector<std::string> audience;
        };
        std::map<std::pair<std::string, std::int64_t>, std::vector<CommittedTurnUnit>>
            turn_committed_units;
        std::vector<std::vector<std::string>> all_committed_turn_audiences;
        if (!engram_refs.empty() &&
            persistence::detail::table_exists(conn.raw(), "source_unit_meta")) {
            const bool has_engrams = persistence::detail::table_exists(conn.raw(), "engrams");
            const char* sq_sql = has_engrams
                ? "SELECT COALESCE(m.session_id,''), COALESCE(m.turn_index, -1), "
                  "       COALESCE(m.audience_json,'[]'), COALESCE(m.clause_id,''), "
                  "       COALESCE(m.speaker,''), e.payload_inline, COALESCE(m.observed_at,'') "
                  "FROM source_unit_meta AS m "
                  "LEFT JOIN engrams AS e ON e.id = m.engram_ref AND e.tenant_id = m.tenant_id "
                  "WHERE m.tenant_id=?1 AND m.engram_ref=?2 "
                  "ORDER BY m.rowid ASC"
                : "SELECT COALESCE(m.session_id,''), COALESCE(m.turn_index, -1), "
                  "       COALESCE(m.audience_json,'[]'), COALESCE(m.clause_id,''), "
                  "       COALESCE(m.speaker,''), NULL, COALESCE(m.observed_at,'') "
                  "FROM source_unit_meta AS m "
                  "WHERE m.tenant_id=?1 AND m.engram_ref=?2 "
                  "ORDER BY m.rowid ASC";
            persistence::Stmt unit_stmt(conn.raw(), sq_sql);
            for (const auto& eng : engram_refs) {
                if (eng.empty()) {
                    continue;
                }
                sqlite3_reset(unit_stmt.raw());
                sqlite3_clear_bindings(unit_stmt.raw());
                unit_stmt.bind(tenant_id, eng);
                while (unit_stmt.step_row()) {
                    const std::string sess = column_string(unit_stmt.raw(), 0);
                    const std::int64_t tidx = sqlite3_column_int64(unit_stmt.raw(), 1);
                    auto aud = parse_audience_json(column_string(unit_stmt.raw(), 2));
                    if (!aud.empty()) {
                        all_committed_turn_audiences.push_back(aud);
                        if (!sess.empty()) {
                            CommittedTurnUnit unit;
                            unit.engram_ref = eng;
                            unit.clause_id = column_string(unit_stmt.raw(), 3);
                            unit.speaker = column_string(unit_stmt.raw(), 4);
                            unit.payload_inline = blob_or_text_string(unit_stmt.raw(), 5);
                            unit.observed_at = column_string(unit_stmt.raw(), 6);
                            unit.canonical_observed_key =
                                persistence::canonical_utc_timestamp_key(unit.observed_at);
                            unit.audience = std::move(aud);
                            turn_committed_units[{sess, tidx}].push_back(std::move(unit));
                        }
                    }
                }
            }
        }

        std::vector<const std::vector<std::string>*> resolved_turn_committed_aud(
            canonical_turns.size(), nullptr);
        {
            std::map<std::pair<std::string, std::int64_t>, std::vector<bool>> consumed_by_key;
            std::unordered_map<std::string, nlohmann::json> payload_cache;
            for (std::size_t i = 0; i < canonical_turns.size(); ++i) {
                const auto& turn_obj = canonical_turns[i];
                const std::string sess = turn_obj.value("session_id", std::string());
                const std::int64_t tidx =
                    (turn_obj.contains("turn_index") && turn_obj["turn_index"].is_number_integer())
                        ? turn_obj["turn_index"].get<std::int64_t>()
                        : -1;
                if (!sess.empty()) {
                    const auto units_it = turn_committed_units.find({sess, tidx});
                    if (units_it != turn_committed_units.end() && !units_it->second.empty()) {
                        auto& units = units_it->second;
                        auto& consumed = consumed_by_key[{sess, tidx}];
                        if (consumed.empty()) {
                            consumed.assign(units.size(), false);
                        }
                        std::optional<std::size_t> matched_idx;
                        if (units.size() > 1U) {
                            const bool has_turn_spk =
                                turn_obj.contains("speaker") && turn_obj["speaker"].is_string();
                            const std::string turn_spk =
                                has_turn_spk ? turn_obj["speaker"].get<std::string>() : std::string();
                            const std::string turn_txt = turn_obj.value("text", std::string());
                            const std::string turn_tid =
                                (turn_obj.contains("turn_id") && turn_obj["turn_id"].is_string())
                                    ? turn_obj["turn_id"].get<std::string>()
                                    : std::string();
                            std::optional<std::string> turn_obs_key;
                            if (turn_obj.contains("observed_at") && turn_obj["observed_at"].is_string()) {
                                turn_obs_key = persistence::canonical_utc_timestamp_key(
                                    turn_obj["observed_at"].get_ref<const std::string&>());
                            } else {
                                turn_obs_key = normalize_audit_ts_key(effective_created_at);
                            }

                            for (int pass = 1; pass <= 3 && !matched_idx.has_value(); ++pass) {
                                for (std::size_t unit_idx = 0; unit_idx < units.size(); ++unit_idx) {
                                    if (consumed[unit_idx]) {
                                        continue;
                                    }
                                    if (has_turn_spk && units[unit_idx].speaker != turn_spk) {
                                        continue;
                                    }
                                    std::optional<ExtractedUnitMeta> umeta;
                                    if (!units[unit_idx].payload_inline.empty()) {
                                        umeta = extract_unit_meta(
                                            units[unit_idx].payload_inline, units[unit_idx].clause_id,
                                            units[unit_idx].engram_ref, payload_cache);
                                        if (!turn_txt.empty() && umeta.has_value() &&
                                            umeta->text != turn_txt) {
                                            continue;
                                        }
                                    }
                                    if (pass <= 2 &&
                                        (!turn_obs_key.has_value() ||
                                         units[unit_idx].canonical_observed_key != turn_obs_key)) {
                                        continue;
                                    }
                                    if (pass == 1) {
                                        const std::string unit_tid =
                                            umeta.has_value() ? umeta->turn_id : std::string();
                                        if (unit_tid != turn_tid) {
                                            continue;
                                        }
                                    }
                                    matched_idx = unit_idx;
                                    break;
                                }
                            }
                        }
                        if (!matched_idx.has_value()) {
                            for (std::size_t unit_idx = 0; unit_idx < units.size(); ++unit_idx) {
                                if (!consumed[unit_idx]) {
                                    matched_idx = unit_idx;
                                    break;
                                }
                            }
                        }
                        if (matched_idx.has_value()) {
                            consumed[*matched_idx] = true;
                            resolved_turn_committed_aud[i] = &units[*matched_idx].audience;
                            continue;
                        }
                    }
                }
                if ((engram_refs.empty() || turn_committed_units.empty()) &&
                    !committed_audience.empty()) {
                    resolved_turn_committed_aud[i] = &committed_audience;
                }
            }
        }

        std::optional<std::string> v43_applied_key;
        if (persistence::detail::table_exists(conn.raw(), "schema_migrations")) {
            persistence::Stmt mig_stmt(
                conn.raw(),
                "SELECT COALESCE(applied_at, '') FROM schema_migrations WHERE version=43 LIMIT 1");
            if (mig_stmt.step_row()) {
                v43_applied_key = normalize_audit_ts_key(column_string(mig_stmt.raw(), 0));
            }
        }
        std::optional<std::string> receipt_wall_end_key;
        if (!engram_refs.empty() &&
            persistence::detail::table_exists(conn.raw(), "bus_events")) {
            persistence::Stmt bus_stmt(
                conn.raw(),
                "SELECT COALESCE(created_at, '') FROM bus_events "
                "WHERE tenant_id=?1 AND event_type='evidence.appended' AND primary_id=?2");
            for (const auto& eng : engram_refs) {
                if (eng.empty()) {
                    continue;
                }
                sqlite3_reset(bus_stmt.raw());
                sqlite3_clear_bindings(bus_stmt.raw());
                bus_stmt.bind(tenant_id, eng);
                while (bus_stmt.step_row()) {
                    const std::string raw_ts = column_string(bus_stmt.raw(), 0);
                    auto ts_key = normalize_audit_ts_key(raw_ts);
                    if (!ts_key.has_value()) {
                        continue;
                    }
                    if (raw_ts.find('.') == std::string::npos &&
                        ts_key->size() == 30U &&
                        ts_key->compare(19U, 11U, ".000000000Z") == 0) {
                        ts_key->replace(19U, 11U, ".999999999Z");
                    }
                    if (!receipt_wall_end_key.has_value() || *ts_key > *receipt_wall_end_key) {
                        receipt_wall_end_key = std::move(*ts_key);
                    }
                }
            }
        }
        auto is_compatible_legacy_group_turn = [&](std::size_t idx,
                                                   const std::vector<std::string>& comm_aud) -> bool {
            if (idx >= turn_explicit_members.size() || idx >= turn_group_ids.size() ||
                comm_aud.empty() || turn_group_ids[idx].empty()) {
                return false;
            }
            const std::set<std::string> comm_set(comm_aud.begin(), comm_aud.end());
            for (const auto& exp_m : turn_explicit_members[idx]) {
                if (!comm_set.contains(exp_m)) {
                    return false;
                }
            }
            if (!persistence::detail::table_exists(conn.raw(), "cognizer_group_membership")) {
                return false;
            }
            const std::string turn_when =
                (idx < turn_norm_obs.size() && turn_norm_obs[idx].has_value())
                    ? *turn_norm_obs[idx]
                    : effective_created_at;
            const auto turn_obs_key = normalize_audit_ts_key(turn_when);
            std::set<std::string> group_hist_members;
            struct GroupMembershipRow {
                std::string member;
                std::string joined_at;
                std::string left_at;
                std::string recorded_at;
            };
            auto row_covers_turn = [&](const GroupMembershipRow& row) -> bool {
                if (!turn_obs_key.has_value()) {
                    return false;
                }
                const auto join_key =
                    persistence::canonical_utc_timestamp_key(row.joined_at);
                const auto left_key = row.left_at.empty()
                    ? std::optional<std::string>{}
                    : persistence::canonical_utc_timestamp_key(row.left_at);
                return join_key.has_value() &&
                       *join_key <= *turn_obs_key &&
                       (row.left_at.empty() ||
                        (left_key.has_value() && *left_key > *turn_obs_key));
            };
            auto row_joined_le_turn = [&](const GroupMembershipRow& row) -> bool {
                if (!turn_obs_key.has_value()) {
                    return false;
                }
                const auto join_key =
                    persistence::canonical_utc_timestamp_key(row.joined_at);
                return join_key.has_value() && *join_key <= *turn_obs_key;
            };
            persistence::Stmt mem_stmt(
                conn.raw(),
                "SELECT cognizer_id, joined_at, COALESCE(left_at, ''), COALESCE(recorded_at, '') "
                "FROM cognizer_group_membership "
                "WHERE tenant_id=?1 AND group_id=?2");
            for (const auto& gid : turn_group_ids[idx]) {
                sqlite3_reset(mem_stmt.raw());
                sqlite3_clear_bindings(mem_stmt.raw());
                mem_stmt.bind(tenant_id, gid);
                std::vector<GroupMembershipRow> gid_rows;
                while (mem_stmt.step_row()) {
                    std::string member_name = column_string(mem_stmt.raw(), 0);
                    if (member_name.empty()) {
                        continue;
                    }
                    gid_rows.push_back(GroupMembershipRow{
                        .member = std::move(member_name),
                        .joined_at = column_string(mem_stmt.raw(), 1),
                        .left_at = column_string(mem_stmt.raw(), 2),
                        .recorded_at = column_string(mem_stmt.raw(), 3),
                    });
                }
                bool gid_matched_comm = false;
                struct MemberRecKeys {
                    bool has_joined_le = false;
                    std::optional<std::string> min_joined_le;
                    std::optional<std::string> min_any;
                };
                std::map<std::string, MemberRecKeys> comm_member_recs;
                auto fold_min = [](std::optional<std::string>& dst, const std::string& val) {
                    if (!dst.has_value() || val < *dst) {
                        dst = val;
                    }
                };
                auto fold_max = [](std::optional<std::string>& dst, const std::string& val) {
                    if (!dst.has_value() || val > *dst) {
                        dst = val;
                    }
                };
                for (const auto& row : gid_rows) {
                    group_hist_members.insert(row.member);
                    if (comm_set.contains(row.member)) {
                        gid_matched_comm = true;
                        auto& mrec = comm_member_recs[row.member];
                        const bool joined_le = row_joined_le_turn(row);
                        if (joined_le) {
                            mrec.has_joined_le = true;
                        }
                        const auto rec_key = normalize_audit_ts_key(row.recorded_at);
                        if (rec_key.has_value()) {
                            fold_min(mrec.min_any, *rec_key);
                            if (joined_le) {
                                fold_min(mrec.min_joined_le, *rec_key);
                            }
                        }
                    }
                }
                if (!gid_matched_comm) {
                    return false;
                }
                std::optional<std::string> max_comm_rec_key;
                for (const auto& [member_id, mrec] : comm_member_recs) {
                    (void)member_id;
                    const auto& chosen =
                        mrec.has_joined_le ? mrec.min_joined_le : mrec.min_any;
                    if (chosen.has_value()) {
                        fold_max(max_comm_rec_key, *chosen);
                    }
                }
                if (turn_obs_key.has_value()) {
                    for (const auto& row : gid_rows) {
                        if (comm_set.contains(row.member)) {
                            continue;
                        }
                        if (row_covers_turn(row)) {
                            const auto rec_key = normalize_audit_ts_key(row.recorded_at);
                            if (!rec_key.has_value()) {
                                return false;
                            }
                            if (max_comm_rec_key.has_value() && *rec_key <= *max_comm_rec_key) {
                                return false;
                            }
                            const bool after_v43 =
                                v43_applied_key.has_value() && *rec_key > *v43_applied_key;
                            const bool after_receipt_wall =
                                receipt_wall_end_key.has_value() && *rec_key > *receipt_wall_end_key;
                            if (!after_v43 && !after_receipt_wall) {
                                return false;
                            }
                        }
                    }
                }
            }
            return std::ranges::all_of(comm_set, [&](const std::string& member_id) {
                return turn_explicit_members[idx].contains(member_id) ||
                       group_hist_members.contains(member_id);
            });
        };

        bool can_substitute_legacy_groups =
            any_turn_has_group && existing.request_sha256.empty() && !committed_audience.empty();
        if (can_substitute_legacy_groups) {
            for (std::size_t i = 0; i < canonical_turns.size(); ++i) {
                if (i >= turn_has_group.size() || !turn_has_group[i]) {
                    continue;
                }
                const auto* comm_turn = resolved_turn_committed_aud[i];
                if (comm_turn == nullptr || !is_compatible_legacy_group_turn(i, *comm_turn)) {
                    can_substitute_legacy_groups = false;
                    break;
                }
            }
        }

        auto build_substituted_turns = [&](const nlohmann::json& base_turns) {
            nlohmann::json sub = base_turns;
            for (std::size_t i = 0; i < sub.size(); ++i) {
                if (i >= turn_has_group.size() || !turn_has_group[i]) {
                    continue;
                }
                if (i < resolved_turn_committed_aud.size() &&
                    resolved_turn_committed_aud[i] != nullptr) {
                    sub[i]["audience"] = *resolved_turn_committed_aud[i];
                }
            }
            return sub;
        };

        bool hash_matches = false;
        if (!existing.request_sha256.empty()) {
            hash_matches = (existing.request_sha256 == request_sha256);
        } else {
            hash_matches =
                (existing.payload_sha256 == versioned_sha || existing.payload_sha256 == norm_sha);

            auto matches_doc_variants = [&](const nlohmann::json& turns_arr, bool v1_ts_variants) {
                auto check_pair = [&](std::string_view c_ts, std::string_view e_ts) {
                    const nlohmann::json doc = {
                        {"allow_observer_only", allow_observer_only},
                        {"created_at", std::string(c_ts)},
                        {"epoch_iso", std::string(e_ts)},
                        {"turns", turns_arr},
                    };
                    const std::string digest_hex = crypto::sha256_hex(doc.dump());
                    return existing.payload_sha256 == digest_hex ||
                           existing.payload_sha256 == ("v2:" + digest_hex);
                };
                if (check_pair(norm_created_at, norm_epoch)) {
                    return true;
                }
                if (!v1_ts_variants) {
                    return false;
                }
                std::vector<std::string> c_opts;
                std::vector<std::string> e_opts;
                auto push_uniq = [](std::vector<std::string>& vec, std::string val) {
                    if (std::ranges::find(vec, val) == vec.end()) {
                        vec.push_back(std::move(val));
                    }
                };
                push_uniq(c_opts, norm_created_at);
                push_uniq(c_opts, std::string(created_at));
                push_uniq(c_opts, truncate_utc_to_microseconds(norm_created_at, false));
                push_uniq(c_opts, truncate_utc_to_microseconds(norm_created_at, true));
                push_uniq(e_opts, norm_epoch);
                push_uniq(e_opts, std::string(epoch_iso));
                push_uniq(e_opts, truncate_utc_to_microseconds(norm_epoch, false));
                push_uniq(e_opts, truncate_utc_to_microseconds(norm_epoch, true));
                for (const auto& c_ts : c_opts) {
                    for (const auto& e_ts : e_opts) {
                        if (check_pair(c_ts, e_ts)) {
                            return true;
                        }
                    }
                }
                return false;
            };

            if (!hash_matches && can_substitute_legacy_groups) {
                hash_matches = matches_doc_variants(
                    build_substituted_turns(canonical_turns), existing.receipt_version == 1);
            }
            if (!hash_matches && existing.receipt_version == 1) {
                std::vector<nlohmann::json> candidate_turns = {
                    legacy_turns, canonical_turns, micro_trim_turns, micro_pad_turns,
                };
                if (can_substitute_legacy_groups) {
                    candidate_turns.push_back(build_substituted_turns(legacy_turns));
                    candidate_turns.push_back(build_substituted_turns(micro_trim_turns));
                    candidate_turns.push_back(build_substituted_turns(micro_pad_turns));
                }
                for (const auto& t_arr : candidate_turns) {
                    if (matches_doc_variants(t_arr, /*v1_ts_variants=*/true)) {
                        hash_matches = true;
                        break;
                    }
                }
                if (!hash_matches) {
                    constexpr std::size_t kMaxV1ObsCombos = 4096U;
                    std::vector<std::vector<std::string>> per_turn_obs(canonical_turns.size());
                    std::size_t combo_count = 1U;
                    for (std::size_t i = 0; i < canonical_turns.size(); ++i) {
                        auto push_obs = [&](const std::string& val) {
                            if (std::ranges::find(per_turn_obs[i], val) == per_turn_obs[i].end()) {
                                per_turn_obs[i].push_back(val);
                            }
                        };
                        if (i < turn_norm_obs.size() && turn_norm_obs[i].has_value()) {
                            push_obs(*turn_norm_obs[i]);
                            if (i < turn_raw_obs.size() && turn_raw_obs[i].has_value()) {
                                push_obs(*turn_raw_obs[i]);
                            }
                            push_obs(truncate_utc_to_microseconds(*turn_norm_obs[i], false));
                            push_obs(truncate_utc_to_microseconds(*turn_norm_obs[i], true));
                        }
                        if (per_turn_obs[i].size() > 1U) {
                            if (combo_count > kMaxV1ObsCombos / per_turn_obs[i].size()) {
                                combo_count = kMaxV1ObsCombos + 1U;
                                break;
                            }
                            combo_count *= per_turn_obs[i].size();
                        }
                    }
                    if (combo_count > 1U && combo_count <= kMaxV1ObsCombos) {
                        auto check_obs_combos = [&](const nlohmann::json& base_turns) {
                            nlohmann::json work = base_turns;
                            std::vector<std::size_t> active_indices;
                            for (std::size_t i = 0; i < per_turn_obs.size(); ++i) {
                                if (per_turn_obs[i].size() > 1U) {
                                    active_indices.push_back(i);
                                }
                            }
                            std::vector<std::size_t> choices(active_indices.size(), 0U);
                            for (;;) {
                                for (std::size_t k = 0; k < active_indices.size(); ++k) {
                                    const std::size_t tidx = active_indices[k];
                                    work[tidx]["observed_at"] = per_turn_obs[tidx][choices[k]];
                                }
                                if (matches_doc_variants(work, /*v1_ts_variants=*/true)) {
                                    return true;
                                }
                                std::size_t pos = active_indices.size();
                                while (pos > 0U) {
                                    --pos;
                                    const std::size_t tidx = active_indices[pos];
                                    if (choices[pos] + 1U < per_turn_obs[tidx].size()) {
                                        ++choices[pos];
                                        break;
                                    }
                                    choices[pos] = 0U;
                                }
                                if (pos == 0U &&
                                    (active_indices.empty() || choices[0] == 0U)) {
                                    break;
                                }
                            }
                            return false;
                        };
                        if ((can_substitute_legacy_groups &&
                             check_obs_combos(build_substituted_turns(canonical_turns))) ||
                            check_obs_combos(canonical_turns)) {
                            hash_matches = true;
                        }
                    }
                }
            }
        }
        if (!hash_matches) {
            throw EventConflict(
                "retain_shared_source_event: key already records a different payload (key=" +
                std::string(key) + ")");
        }

        const nlohmann::json validation_turns =
            any_turn_has_group
                ? build_substituted_turns(canonical_turns)
                : canonical_turns;
        try {
            (void)extractor::claim_source_turn_payload(
                validation_turns.dump(), /*preserve_invalid_time=*/false,
                allow_observer_only, /*require_explicit_tz=*/strict_v2);
        } catch (const std::runtime_error& err) {
            throw std::invalid_argument(err.what());
        }

        // P1 #6: Replay must enforce BOTH allowed_holders AND per-turn required_holder
        // against every committed turn's audience (not just the event-wide union).
        std::vector<std::vector<std::string>> effective_turn_audiences = all_committed_turn_audiences;
        if (effective_turn_audiences.empty()) {
            for (const auto& vturn : validation_turns) {
                if (vturn.contains("audience") && vturn["audience"].is_array()) {
                    std::vector<std::string> turn_aud;
                    for (const auto& member_val : vturn["audience"]) {
                        if (member_val.is_string()) {
                            turn_aud.push_back(member_val.get<std::string>());
                        }
                    }
                    if (!turn_aud.empty()) {
                        effective_turn_audiences.push_back(std::move(turn_aud));
                    }
                }
            }
            if (effective_turn_audiences.empty() && !committed_audience.empty()) {
                effective_turn_audiences.push_back(committed_audience);
            }
        }
        for (const auto& member : committed_audience) {
            if (!allowed.contains(member)) {
                throw std::invalid_argument(
                    "retain_shared_source_event: committed audience member outside allowed_holders");
            }
        }
        for (const auto& turn_aud : effective_turn_audiences) {
            for (const auto& member : turn_aud) {
                if (!allowed.contains(member)) {
                    throw std::invalid_argument(
                        "retain_shared_source_event: committed audience member outside allowed_holders");
                }
            }
            if (!required_holder.empty() &&
                std::ranges::find(turn_aud, std::string(required_holder)) == turn_aud.end()) {
                throw std::invalid_argument(
                    "retain_shared_source_event: handle holder outside committed turn audience");
            }
        }
        if (!required_holder.empty() && !committed_audience.empty() &&
            std::ranges::find(committed_audience, std::string(required_holder)) ==
                committed_audience.end()) {
            throw std::invalid_argument(
                "retain_shared_source_event: handle holder outside committed audience");
        }
        if (committed_holder_max_ts.empty()) {
            committed_holder_max_ts = std::move(incoming_holder_max_ts);
        }
        if (advance_holder_cutoff) {
            upsert_holder_read_cutoffs(conn, tenant_id, committed_holder_max_ts);
        }

        SharedSourceEventOutcome out;
        out.outcome = "idempotent";
        out.engram_refs = engram_refs;
        out.unit_content_ids = parse_statement_ids(existing.unit_content_ids_json);
        out.resolved_audience = std::move(committed_audience);
        out.documents = existing.documents;
        out.turns = existing.turns;
        out.audience_rows = existing.audience_rows;
        out.seq = existing.seq;
        out.created_at = existing.created_at;
        txn.commit();
        return out;
    }

    if (!deferred_expansion_error.empty()) {
        throw std::invalid_argument(deferred_expansion_error);
    }

    try {
        (void)extractor::claim_source_turn_payload(
            canonical_turns.dump(), /*preserve_invalid_time=*/false,
            allow_observer_only, /*require_explicit_tz=*/true);
    } catch (const std::runtime_error& err) {
        throw std::invalid_argument(err.what());
    }

    nlohmann::json clock_turns = canonical_turns;
    for (auto& turn : clock_turns) {
        if (turn["observed_at"].is_null()) {
            turn["observed_at"] = effective_created_at;
            turn["provenance"] = "ingest_clock";
        }
    }

    const auto stats = retrieval::retain_preexpanded_source_turns_stats(
        adapter, std::string(tenant_id), allowed_holders, clock_turns.dump(),
        effective_created_at, /*preserve_invalid_time=*/false, allow_observer_only,
        std::string(required_holder));

    if (advance_holder_cutoff) {
        upsert_holder_read_cutoffs(conn, tenant_id, incoming_holder_max_ts);
    }

    const std::vector<std::string> resolved_audience_vec(
        union_audience.begin(), union_audience.end());
    const std::string resolved_audience_json = nlohmann::json(resolved_audience_vec).dump();
    const std::string engram_refs_json = nlohmann::json(stats.engram_refs).dump();
    const std::string unit_cids_json = nlohmann::json(stats.unit_content_ids).dump();
    const bool has_v2 =
        persistence::detail::column_exists(conn.raw(), "shared_source_events", "receipt_version") &&
        persistence::detail::column_exists(conn.raw(), "shared_source_events", "resolved_audience_json");
    const bool has_req_sha =
        has_v2 &&
        persistence::detail::column_exists(conn.raw(), "shared_source_events", "request_sha256");
    if (has_req_sha) {
        persistence::Stmt ins(
            conn.raw(),
            "INSERT INTO shared_source_events("
            "tenant_id,event_key,payload_sha256,seq,engram_refs_json,unit_content_ids_json,"
            "documents,turns,audience_rows,created_at,resolved_audience_json,receipt_version,request_sha256) "
            "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,2,?12)");
        ins.bind(tenant_id, key, versioned_sha, seq, engram_refs_json, unit_cids_json,
                 static_cast<std::int64_t>(stats.documents),
                 static_cast<std::int64_t>(stats.turns),
                 static_cast<std::int64_t>(stats.audience_rows),
                 effective_created_at, resolved_audience_json, request_sha256);
        ins.step_done();
    } else if (has_v2) {
        persistence::Stmt ins(
            conn.raw(),
            "INSERT INTO shared_source_events("
            "tenant_id,event_key,payload_sha256,seq,engram_refs_json,unit_content_ids_json,"
            "documents,turns,audience_rows,created_at,resolved_audience_json,receipt_version) "
            "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,2)");
        ins.bind(tenant_id, key, versioned_sha, seq, engram_refs_json, unit_cids_json,
                 static_cast<std::int64_t>(stats.documents),
                 static_cast<std::int64_t>(stats.turns),
                 static_cast<std::int64_t>(stats.audience_rows),
                 effective_created_at, resolved_audience_json);
        ins.step_done();
    } else {
        persistence::Stmt ins(
            conn.raw(),
            "INSERT INTO shared_source_events("
            "tenant_id,event_key,payload_sha256,seq,engram_refs_json,unit_content_ids_json,"
            "documents,turns,audience_rows,created_at) "
            "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10)");
        ins.bind(tenant_id, key, versioned_sha, seq, engram_refs_json, unit_cids_json,
                 static_cast<std::int64_t>(stats.documents),
                 static_cast<std::int64_t>(stats.turns),
                 static_cast<std::int64_t>(stats.audience_rows),
                 effective_created_at);
        ins.step_done();
    }
    txn.commit();

    SharedSourceEventOutcome out;
    out.outcome = "accepted";
    out.engram_refs = stats.engram_refs;
    out.unit_content_ids = stats.unit_content_ids;
    out.resolved_audience = resolved_audience_vec;
    out.documents = stats.documents;
    out.turns = stats.turns;
    out.audience_rows = stats.audience_rows;
    out.seq = seq;
    out.created_at = effective_created_at;
    return out;
}

std::map<std::string, std::optional<ResolvedSourceUnit>> resolve_source_units(
    persistence::SqliteAdapter& adapter,
    cognizer::KnowledgeFrontier& frontier,
    std::string_view tenant_id,
    std::string_view holder,
    const std::vector<std::string>& content_ids,
    std::string_view as_of_iso8601,
    bool use_holder_cutoff) {
    if (tenant_id.empty() || persistence::detail::has_disallowed_control_bytes(tenant_id)) {
        throw std::invalid_argument("resolve_source_units: tenant_id must be nonempty and valid");
    }
    if (holder.empty() || persistence::detail::has_disallowed_control_bytes(holder)) {
        throw std::invalid_argument("resolve_source_units: holder must be nonempty and valid");
    }
    const auto norm_as_of_opt = extractor::normalize_explicit_utc_time(as_of_iso8601);
    if (!norm_as_of_opt.has_value()) {
        throw std::invalid_argument(
            "resolve_source_units: as_of_iso8601 must be an explicit UTC timestamp");
    }
    auto& conn = adapter.connection();
    const std::string effective_as_of = persistence::apply_holder_read_cutoff(
        conn.raw(), tenant_id, holder, *norm_as_of_opt, use_holder_cutoff);

    std::map<std::string, std::optional<ResolvedSourceUnit>> out;
    for (const auto& cid : content_ids) {
        out.emplace(cid, std::nullopt);
    }
    if (out.empty() || holder.starts_with("__system_tenant__:")) {
        return out;
    }

    const auto visible = frontier.visible_engrams_at(tenant_id, holder, effective_as_of);
    if (visible.empty()) {
        return out;
    }

    if (!persistence::detail::table_exists(conn.raw(), "source_unit_meta")) {
        return out;
    }
    const bool has_content_id =
        persistence::detail::column_exists(conn.raw(), "source_unit_meta", "content_id");

    std::unordered_map<std::string, nlohmann::json> payload_cache;

    struct RankedUnit {
        ResolvedSourceUnit unit;
        int rank = 1;  // 0 = direct canonical content_id match, 1 = alias match
    };
    struct RequestMatches {
        bool is_exact = false;
        bool is_prefix = false;
        std::set<std::string> distinct_matching_hashes;
        std::set<std::pair<std::string, std::string>> seen_unit_keys;
        std::vector<RankedUnit> candidates;
    };
    std::map<std::string, RequestMatches> by_req;
    bool has_valid_requests = false;
    bool has_prefix_requests = false;
    for (const auto& [req_id, unused_unit] : out) {
        (void)unused_unit;
        const bool is_exact = req_id.size() == 64U && is_lower_hex(req_id);
        const bool is_prefix = req_id.size() == 12U && is_lower_hex(req_id);
        if (is_exact || is_prefix) {
            by_req.emplace(req_id, RequestMatches{.is_exact = is_exact, .is_prefix = is_prefix});
            has_valid_requests = true;
            has_prefix_requests = has_prefix_requests || is_prefix;
        }
    }
    if (!has_valid_requests) {
        return out;
    }

    // Phase 1: Indexed exact and range prefix queries first — zero unrelated payload decoding.
    bool any_unmatched = !has_content_id;
    if (has_content_id) {
        persistence::Stmt exact_stmt(
            conn.raw(),
            "SELECT m.content_id, m.engram_ref, m.clause_id, m.speaker, "
            "COALESCE(m.observed_at,''), m.provenance, e.payload_inline "
            "FROM source_unit_meta AS m "
            "JOIN engrams AS e ON e.id = m.engram_ref AND e.tenant_id = m.tenant_id "
            "WHERE m.tenant_id=?1 AND m.content_id=?2 "
            "AND e.erased_at IS NULL AND e.retention_mode='audit_retain' "
            "AND e.payload_inline IS NOT NULL "
            "AND starling_ts_key(?3) IS NOT NULL "
            "AND starling_ts_key(e.created_at) IS NOT NULL "
            "AND starling_ts_key(e.created_at) <= starling_ts_key(?3) "
            "AND (m.observed_at IS NULL OR m.observed_at='' "
            "     OR (starling_ts_key(m.observed_at) IS NOT NULL "
            "         AND starling_ts_key(m.observed_at) <= starling_ts_key(?3))) "
            "ORDER BY m.engram_ref ASC, m.clause_id ASC");

        persistence::Stmt prefix_stmt(
            conn.raw(),
            "SELECT m.content_id, m.engram_ref, m.clause_id, m.speaker, "
            "COALESCE(m.observed_at,''), m.provenance, e.payload_inline "
            "FROM source_unit_meta AS m "
            "JOIN engrams AS e ON e.id = m.engram_ref AND e.tenant_id = m.tenant_id "
            "WHERE m.tenant_id=?1 AND m.content_id >= ?2 AND m.content_id < ?3 "
            "AND e.erased_at IS NULL AND e.retention_mode='audit_retain' "
            "AND e.payload_inline IS NOT NULL "
            "AND starling_ts_key(?4) IS NOT NULL "
            "AND starling_ts_key(e.created_at) IS NOT NULL "
            "AND starling_ts_key(e.created_at) <= starling_ts_key(?4) "
            "AND (m.observed_at IS NULL OR m.observed_at='' "
            "     OR (starling_ts_key(m.observed_at) IS NOT NULL "
            "         AND starling_ts_key(m.observed_at) <= starling_ts_key(?4))) "
            "ORDER BY m.content_id ASC, m.engram_ref ASC, m.clause_id ASC");

        for (auto& [req_id, state] : by_req) {
            persistence::Stmt* stmt = state.is_exact ? &exact_stmt : &prefix_stmt;
            sqlite3_reset(stmt->raw());
            sqlite3_clear_bindings(stmt->raw());
            if (state.is_exact) {
                stmt->bind(tenant_id, req_id, effective_as_of);
            } else {
                std::string upper = req_id;
                upper.back() = static_cast<char>(upper.back() + 1);
                stmt->bind(tenant_id, req_id, upper, effective_as_of);
            }
            while (stmt->step_row()) {
                const std::string engram_ref = column_string(stmt->raw(), 1);
                if (!visible.contains(engram_ref)) {
                    continue;
                }
                const std::string cid = column_string(stmt->raw(), 0);
                const std::string clause_id = column_string(stmt->raw(), 2);
                const std::string payload = blob_or_text_string(stmt->raw(), 6);
                const auto text = extract_unit_text(payload, clause_id, engram_ref, payload_cache);
                if (!text.has_value()) {
                    continue;
                }
                state.seen_unit_keys.emplace(engram_ref, clause_id);
                state.distinct_matching_hashes.insert(cid);
                if (state.is_prefix && state.distinct_matching_hashes.size() > 1U) {
                    throw std::invalid_argument("ambiguous_source_prefix");
                }
                state.candidates.push_back(RankedUnit{
                    .unit = ResolvedSourceUnit{
                        .content_id = cid,
                        .engram_ref = engram_ref,
                        .clause_id = clause_id,
                        .speaker = column_string(stmt->raw(), 3),
                        .text = *text,
                        .observed_at = column_string(stmt->raw(), 4),
                        .provenance = column_string(stmt->raw(), 5),
                    },
                    .rank = 0,
                });
            }
            if (state.candidates.empty()) {
                any_unmatched = true;
            }
        }
    }

    // Phase 2: Targeted alias fallback ONLY if needed (schema <41, unmatched request, or prefix check
    // with genuinely exceptional legacy spellings filtered via case-sensitive SQLite GLOB).
    const bool need_alias_scan = !has_content_id || any_unmatched || has_prefix_requests;
    if (need_alias_scan) {
        const std::string legacy_sql = std::string(
            "SELECT m.engram_ref, m.clause_id, m.speaker, m.session_id, "
            "COALESCE(m.audience_json,'[]'), COALESCE(m.turn_index, -1), "
            "COALESCE(m.observed_at,''), COALESCE(m.provenance,'source_time'), "
            "e.payload_inline, ") +
            (has_content_id ? "COALESCE(m.content_id,'') " : "'' ") +
            "FROM source_unit_meta AS m "
            "JOIN engrams AS e ON e.id = m.engram_ref AND e.tenant_id = m.tenant_id "
            "WHERE m.tenant_id=?1 " +
            (has_content_id
                ? "AND (m.content_id IS NULL OR m.content_id='' "
                  "     OR (m.observed_at IS NOT NULL AND m.observed_at<>'' "
                  "         AND (m.observed_at GLOB '*+*' "
                  "              OR (length(m.observed_at) >= 12 AND substr(m.observed_at, 12) GLOB '*-*') "
                  "              OR m.observed_at GLOB '*.*0[Zz]' "
                  "              OR m.observed_at GLOB '* *'"
                  "              OR m.observed_at GLOB '*t*'"
                  "              OR m.observed_at GLOB '*z*' "
                  "              OR (m.observed_at NOT GLOB '*Z' AND m.observed_at NOT GLOB '*z')))) "
                : "") +
            "AND e.erased_at IS NULL AND e.retention_mode='audit_retain' "
            "AND e.payload_inline IS NOT NULL "
            "AND starling_ts_key(?2) IS NOT NULL "
            "AND starling_ts_key(e.created_at) IS NOT NULL "
            "AND starling_ts_key(e.created_at) <= starling_ts_key(?2) "
            "AND (m.observed_at IS NULL OR m.observed_at='' "
            "     OR (starling_ts_key(m.observed_at) IS NOT NULL "
            "         AND starling_ts_key(m.observed_at) <= starling_ts_key(?2))) "
            "ORDER BY m.engram_ref ASC, m.clause_id ASC";
        persistence::Stmt legacy_stmt(conn.raw(), legacy_sql.c_str());
        legacy_stmt.bind(tenant_id, effective_as_of);
        while (legacy_stmt.step_row()) {
            const std::string engram_ref = column_string(legacy_stmt.raw(), 0);
            if (!visible.contains(engram_ref)) {
                continue;
            }
            const std::string clause_id = column_string(legacy_stmt.raw(), 1);
            const std::string payload = blob_or_text_string(legacy_stmt.raw(), 8);
            const auto text = extract_unit_text(payload, clause_id, engram_ref, payload_cache);
            if (!text.has_value()) {
                continue;
            }
            const std::string speaker = column_string(legacy_stmt.raw(), 2);
            const std::string session_id = column_string(legacy_stmt.raw(), 3);
            const std::string audience_json = column_string(legacy_stmt.raw(), 4);
            const std::int64_t turn_index = sqlite3_column_int64(legacy_stmt.raw(), 5);
            const std::string observed_at = column_string(legacy_stmt.raw(), 6);
            const std::string provenance = column_string(legacy_stmt.raw(), 7);
            const std::string stored_cid = column_string(legacy_stmt.raw(), 9);
            const auto aud = parse_audience_json(audience_json);
            const std::string canonical_cid = retrieval::source_unit_content_id(
                session_id, turn_index, speaker, *text, aud, observed_at, provenance);
            const std::string legacy_cid = retrieval::legacy_raw_source_unit_content_id(
                session_id, turn_index, speaker, *text, aud, observed_at, provenance);
            const std::string primary_cid = !stored_cid.empty() ? stored_cid : canonical_cid;

            ResolvedSourceUnit unit{
                .content_id = primary_cid,
                .engram_ref = engram_ref,
                .clause_id = clause_id,
                .speaker = speaker,
                .text = *text,
                .observed_at = observed_at,
                .provenance = provenance,
            };

            for (auto& [req_id, state] : by_req) {
                if (state.seen_unit_keys.contains({engram_ref, clause_id})) {
                    continue;
                }
                auto id_matches = [&](const std::string& candidate) -> bool {
                    if (candidate.empty()) {
                        return false;
                    }
                    return state.is_exact ? (candidate == req_id) : candidate.starts_with(req_id);
                };
                std::string matched_hash;
                int rank = 1;
                if (id_matches(canonical_cid)) {
                    matched_hash = canonical_cid;
                    rank = (!stored_cid.empty() && stored_cid == canonical_cid) ? 0 : 1;
                } else if (id_matches(primary_cid)) {
                    matched_hash = primary_cid;
                    rank = (!stored_cid.empty() &&
                            (stored_cid == canonical_cid || stored_cid == matched_hash))
                        ? 0
                        : 1;
                } else if (id_matches(legacy_cid)) {
                    matched_hash = legacy_cid;
                    rank = (!stored_cid.empty() &&
                            (stored_cid == canonical_cid || stored_cid == matched_hash))
                        ? 0
                        : 1;
                } else {
                    continue;
                }
                state.seen_unit_keys.emplace(engram_ref, clause_id);
                state.distinct_matching_hashes.insert(matched_hash);
                if (state.is_prefix && state.distinct_matching_hashes.size() > 1U) {
                    throw std::invalid_argument("ambiguous_source_prefix");
                }
                state.candidates.push_back(RankedUnit{.unit = unit, .rank = rank});
            }
        }
    }

    for (auto& [req_id, state] : by_req) {
        if (state.candidates.empty()) {
            continue;
        }
        std::ranges::sort(state.candidates, [](const RankedUnit& lhs, const RankedUnit& rhs) {
            return std::tie(lhs.rank, lhs.unit.engram_ref, lhs.unit.clause_id, lhs.unit.content_id) <
                   std::tie(rhs.rank, rhs.unit.engram_ref, rhs.unit.clause_id, rhs.unit.content_id);
        });
        out[req_id] = std::move(state.candidates.front().unit);
    }
    return out;
}

}  // namespace starling::memoryops
