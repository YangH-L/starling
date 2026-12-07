// P3.a2:mentalizing 7 API 的后三个(二阶查询 / 预测依据 / 承诺查询)。
#include "starling/tom/mentalizing.hpp"

#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace starling::tom::mentalizing {

using persistence::StmtHandle;
using persistence::detail::bind_sv;
using persistence::detail::make_sqlite_error;

namespace {

constexpr const char* kCols =
    "id, tenant_id, holder_id, holder_perspective, subject_kind, subject_id, "
    "predicate, object_kind, object_value, canonical_object_hash, modality, "
    "polarity, confidence, observed_at, valid_from, valid_to, "
    "consolidation_state, review_status, evidence_json";

retrieval::StatementRow row_from(sqlite3_stmt* raw, int base = 0) {
    auto t = [&](int i) -> std::string {
        const unsigned char* p = sqlite3_column_text(raw, base + i);
        return p ? std::string(reinterpret_cast<const char*>(p)) : std::string{};
    };
    retrieval::StatementRow r;
    r.id = t(0); r.tenant_id = t(1); r.holder_id = t(2);
    r.holder_perspective = t(3); r.subject_kind = t(4); r.subject_id = t(5);
    r.predicate = t(6); r.object_kind = t(7); r.object_value = t(8);
    r.canonical_object_hash = t(9); r.modality = t(10); r.polarity = t(11);
    r.confidence = sqlite3_column_double(raw, base + 12);
    r.observed_at = t(13); r.valid_from = t(14); r.valid_to = t(15);
    r.consolidation_state = t(16); r.review_status = t(17);
    r.evidence_json = t(18);
    return r;
}

constexpr const char* kStableTail =
    "   AND consolidation_state IN ('consolidated','archived')"
    "   AND review_status NOT IN ('rejected','pending_review')";

std::string escape_like(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (const char ch : raw) {
        if (ch == '\\' || ch == '%' || ch == '_') {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    return out;
}

bool json_array_has_member(std::string_view json_text, std::string_view target, bool* non_empty_out) {
    if (non_empty_out != nullptr) *non_empty_out = false;
    if (json_text.empty()) return false;
    const auto parsed = nlohmann::json::parse(json_text, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array() || parsed.empty()) return false;
    if (non_empty_out != nullptr) *non_empty_out = true;
    for (const auto& item : parsed) {
        if (item.is_string() && item.get_ref<const std::string&>() == target) {
            return true;
        }
    }
    return false;
}

bool evidence_is_visible(std::string_view evidence_json,
                         const std::unordered_set<std::string>& visible) {
    if (evidence_json.empty() || visible.empty()) {
        return false;
    }
    const auto refs = nlohmann::json::parse(evidence_json, nullptr, /*allow_exceptions=*/false);
    if (!refs.is_array()) {
        return false;
    }
    for (const auto& ref : refs) {
        if (!ref.is_object()) {
            continue;
        }
        std::string engram_id;
        if (const auto ref_it = ref.find("engram_ref");
            ref_it != ref.end() && ref_it->is_string() &&
            !ref_it->get_ref<const std::string&>().empty()) {
            engram_id = ref_it->get_ref<const std::string&>();
        } else if (const auto id_it = ref.find("engram_id");
                   id_it != ref.end() && id_it->is_string() &&
                   !id_it->get_ref<const std::string&>().empty()) {
            engram_id = id_it->get_ref<const std::string&>();
        }
        if (!engram_id.empty() && visible.contains(engram_id)) {
            return true;
        }
    }
    return false;
}

bool any_evidence_erased(sqlite3* db, std::string_view tenant, std::string_view evidence_json) {
    if (evidence_json.empty() || !persistence::detail::table_exists(db, "engrams")) {
        return false;
    }
    const auto refs = nlohmann::json::parse(evidence_json, nullptr, /*allow_exceptions=*/false);
    if (!refs.is_array()) return false;
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            db,
            "SELECT 1 FROM engrams WHERE tenant_id = ?1 AND id = ?2 "
            "AND erased_at IS NOT NULL LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle h(raw);
    for (const auto& ref : refs) {
        if (!ref.is_object()) continue;
        std::string eng;
        if (const auto it = ref.find("engram_ref");
            it != ref.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) {
            eng = it->get_ref<const std::string&>();
        } else if (const auto it2 = ref.find("engram_id");
                   it2 != ref.end() && it2->is_string() && !it2->get_ref<const std::string&>().empty()) {
            eng = it2->get_ref<const std::string&>();
        }
        if (eng.empty()) continue;
        sqlite3_reset(h.get());
        sqlite3_clear_bindings(h.get());
        bind_sv(h.get(), 1, tenant);
        bind_sv(h.get(), 2, eng);
        if (sqlite3_step(h.get()) == SQLITE_ROW) {
            return true;
        }
    }
    return false;
}

bool evidence_is_frontier_tracked(sqlite3* db, std::string_view tenant, std::string_view evidence_json) {
    if (evidence_json.empty()) return false;
    const auto refs = nlohmann::json::parse(evidence_json, nullptr, /*allow_exceptions=*/false);
    if (!refs.is_array()) return false;
    for (const auto& ref : refs) {
        if (!ref.is_object()) continue;
        if (const auto it = ref.find("engram_ref");
            it != ref.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) {
            return true;
        }
        const auto id_it = ref.find("engram_id");
        if (id_it == ref.end() || !id_it->is_string() || id_it->get_ref<const std::string&>().empty()) {
            continue;
        }
        const std::string& eng = id_it->get_ref<const std::string&>();
        auto check_table = [&](const char* sql) -> bool {
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) return false;
            StmtHandle h(raw);
            bind_sv(h.get(), 1, tenant);
            bind_sv(h.get(), 2, eng);
            return sqlite3_step(h.get()) == SQLITE_ROW;
        };
        if (check_table("SELECT 1 FROM engrams WHERE tenant_id=?1 AND id=?2 LIMIT 1") ||
            check_table("SELECT 1 FROM cognizer_presence_log WHERE tenant_id=?1 AND engram_id=?2 LIMIT 1") ||
            check_table("SELECT 1 FROM cognizer_frontier_facts WHERE tenant_id=?1 AND source_engram_id=?2 LIMIT 1") ||
            (persistence::detail::table_exists(db, "source_unit_meta") &&
             check_table("SELECT 1 FROM source_unit_meta WHERE tenant_id=?1 AND engram_ref=?2 LIMIT 1"))) {
            return true;
        }
    }
    return false;
}

struct DerefRow {
    bool found = false;
    retrieval::StatementRow row;
    std::string perceived_by_json;
    bool time_ok = false;
};

DerefRow fetch_deref_row_by_id(sqlite3* db,
                               std::string_view tenant,
                               const std::string& id,
                               std::string_view as_of) {
    const std::string sql = std::string("SELECT ") + kCols +
        ", COALESCE(perceived_by_json, '[]'), "
        "(CASE WHEN (observed_at IS NULL OR observed_at = '') THEN 1 "
        "      WHEN julianday(observed_at) IS NOT NULL AND julianday(?3) IS NOT NULL "
        "      THEN julianday(observed_at) <= julianday(?3) "
        "      ELSE observed_at <= ?3 END) AS obs_ok, "
        "(CASE WHEN (valid_from IS NULL OR valid_from = '') THEN 1 "
        "      WHEN julianday(valid_from) IS NOT NULL AND julianday(?3) IS NOT NULL "
        "      THEN julianday(valid_from) <= julianday(?3) "
        "      ELSE valid_from <= ?3 END) AS vf_ok, "
        "(CASE WHEN (valid_to IS NULL OR valid_to = '') THEN 1 "
        "      WHEN julianday(valid_to) IS NOT NULL AND julianday(?3) IS NOT NULL "
        "      THEN julianday(valid_to) > julianday(?3) "
        "      ELSE valid_to > ?3 END) AS vt_ok "
        "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "what_does_X_think_Y_believes: prepare inner");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, id);
    bind_sv(h.get(), 2, tenant);
    bind_sv(h.get(), 3, as_of);
    DerefRow out;
    if (sqlite3_step(h.get()) == SQLITE_ROW) {
        out.found = true;
        out.row = row_from(h.get(), 0);
        const unsigned char* pb = sqlite3_column_text(h.get(), 19);
        out.perceived_by_json = pb ? reinterpret_cast<const char*>(pb) : "[]";
        out.time_ok = sqlite3_column_int(h.get(), 20) != 0 &&
                      sqlite3_column_int(h.get(), 21) != 0 &&
                      sqlite3_column_int(h.get(), 22) != 0;
    }
    return out;
}

}  // namespace

std::vector<NestedBelief> what_does_X_think_Y_believes(
    persistence::SqliteAdapter& adapter,
    std::string_view x,
    std::string_view y,
    std::string_view tenant,
    std::string_view as_of,
    int max_unwrap,
    bool include_volatile)
{
    auto& conn = adapter.connection();
    sqlite3* db = conn.raw();

    // ── Pass 1: anchor outer rows ────────────────────────────────────────────
    // holder=X 对 Y 的嵌套信念(stored nesting_depth>=1,object_kind='statement',
    // 过稳定态/时态过滤)。每个 outer 取全列以填 NestedBelief.outer。
    const char* state_clause = include_volatile
        ? "  AND o.consolidation_state IN ('volatile','consolidated','archived') "
        : "  AND o.consolidation_state IN ('consolidated','archived') ";
    const std::string outer_sql =
        std::string("SELECT ") +
        "o.id, o.tenant_id, o.holder_id, o.holder_perspective, o.subject_kind, "
        "o.subject_id, o.predicate, o.object_kind, o.object_value, "
        "o.canonical_object_hash, o.modality, o.polarity, o.confidence, "
        "o.observed_at, o.valid_from, o.valid_to, o.consolidation_state, "
        "o.review_status, o.evidence_json "
        "FROM statements o "
        "WHERE o.tenant_id = ?1 AND o.holder_id = ?2 AND o.subject_id = ?3 "
        "  AND o.object_kind = 'statement' AND o.nesting_depth >= 1 "
        "  AND (o.observed_at IS NULL OR o.observed_at = '' OR "
        "       (CASE WHEN julianday(o.observed_at) IS NOT NULL AND julianday(?4) IS NOT NULL "
        "             THEN julianday(o.observed_at) <= julianday(?4) ELSE o.observed_at <= ?4 END)) "
        "  AND (o.valid_from IS NULL OR o.valid_from = '' OR "
        "       (CASE WHEN julianday(o.valid_from) IS NOT NULL AND julianday(?4) IS NOT NULL "
        "             THEN julianday(o.valid_from) <= julianday(?4) ELSE o.valid_from <= ?4 END)) "
        "  AND (o.valid_to IS NULL OR o.valid_to = '' OR "
        "       (CASE WHEN julianday(o.valid_to) IS NOT NULL AND julianday(?4) IS NOT NULL "
        "             THEN julianday(o.valid_to) > julianday(?4) ELSE o.valid_to > ?4 END)) " +
        state_clause +
        "  AND o.review_status NOT IN ('rejected','pending_review') "
        "ORDER BY o.observed_at DESC";

    std::vector<NestedBelief> candidates;
    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, outer_sql.c_str(), -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "what_does_X_think_Y_believes: prepare outer");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant);
        bind_sv(h.get(), 2, x);
        bind_sv(h.get(), 3, y);
        bind_sv(h.get(), 4, as_of);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            NestedBelief nb;
            nb.outer = row_from(h.get(), 0);
            candidates.push_back(std::move(nb));
        }
    }

    // ── Pass 2: per-level verified unwrap of the nested-belief chain ────────
    // Every dereferenced statement must satisfy lifecycle, temporal, erasure, and
    // witness/frontier checks from X's perspective before being appended to chain/inner.
    // An outer whose immediate inner (level 1) is ineligible is excluded completely.
    const int cap = max_unwrap > 0 ? max_unwrap
                                   : nesting_depth_writer::kDefaultMaxNestingDepth;
    cognizer::KnowledgeFrontier frontier(adapter);
    std::optional<std::unordered_set<std::string>> visible;
    auto is_inner_eligible = [&](const DerefRow& d) -> bool {
        if (!d.found || !d.time_ok) return false;
        const auto& r = d.row;
        if (r.consolidation_state == "forgotten") return false;
        if (!include_volatile &&
            r.consolidation_state != "consolidated" &&
            r.consolidation_state != "archived") {
            return false;
        }
        if (r.review_status == "rejected" || r.review_status == "pending_review") {
            return false;
        }
        if (any_evidence_erased(db, tenant, r.evidence_json)) {
            return false;
        }
        if (r.holder_id == x) {
            return true;
        }
        bool non_empty_pb = false;
        const bool in_pb = json_array_has_member(d.perceived_by_json, x, &non_empty_pb);
        if (non_empty_pb && !in_pb) {
            return false;
        }
        const bool tracked = evidence_is_frontier_tracked(db, tenant, r.evidence_json);
        if (tracked) {
            if (!visible.has_value()) {
                visible = frontier.visible_engrams_at(tenant, x, as_of);
            }
            if (!evidence_is_visible(r.evidence_json, *visible)) {
                return false;
            }
        } else if (!in_pb) {
            // Bare non-tracked SQL fixture compatibility: reject if explicit non-empty
            // perceived_by omitted x (checked above), otherwise allow only bare fixtures.
            return !non_empty_pb;
        }
        return true;
    };

    std::vector<NestedBelief> out;
    out.reserve(candidates.size());
    for (auto& nb : candidates) {
        std::string curr_id = nb.outer.object_value;
        bool inner_set = false;
        for (int level = 1; level <= cap && !curr_id.empty(); ++level) {
            const DerefRow d = fetch_deref_row_by_id(db, tenant, curr_id, as_of);
            if (!is_inner_eligible(d)) {
                break;
            }
            if (level == 1) {
                nb.inner = d.row;
                inner_set = true;
            }
            ChainLevel cl;
            cl.level        = level;
            cl.id           = d.row.id;
            cl.holder_id    = d.row.holder_id;
            cl.subject_id   = d.row.subject_id;
            cl.predicate    = d.row.predicate;
            cl.object_kind  = d.row.object_kind;
            cl.object_value = d.row.object_value;
            const bool follow_next = (cl.object_kind == "statement");
            std::string next_id = cl.object_value;
            nb.chain.push_back(std::move(cl));
            if (!follow_next) {
                break;
            }
            curr_id = std::move(next_id);
        }
        if (inner_set) {
            out.push_back(std::move(nb));
        }
    }
    return out;
}

PredictionBasis predict_X_would(
    persistence::SqliteAdapter& adapter,
    std::string_view x,
    std::string_view situation_keyword,
    std::string_view tenant,
    std::string_view as_of)
{
    auto& conn = adapter.connection();
    sqlite3* db = conn.raw();
    PredictionBasis basis;
    const std::string like = "%" + std::string(situation_keyword) + "%";

    auto run = [&](const std::string& extra,
                   std::vector<retrieval::StatementRow>& sink,
                   bool with_like) {
        const std::string sql = std::string("SELECT ") + kCols +
            " FROM statements WHERE tenant_id = ?1 AND holder_id = ?2 " +
            extra + kStableTail +
            "   AND (observed_at IS NULL OR observed_at = '' OR "
            "        (CASE WHEN julianday(observed_at) IS NOT NULL AND julianday(?3) IS NOT NULL "
            "              THEN julianday(observed_at) <= julianday(?3) ELSE observed_at <= ?3 END))"
            "   AND (valid_from IS NULL OR valid_from = '' OR "
            "        (CASE WHEN julianday(valid_from) IS NOT NULL AND julianday(?3) IS NOT NULL "
            "              THEN julianday(valid_from) <= julianday(?3) ELSE valid_from <= ?3 END))"
            "   AND (valid_to IS NULL OR valid_to = '' OR "
            "        (CASE WHEN julianday(valid_to) IS NOT NULL AND julianday(?3) IS NOT NULL "
            "              THEN julianday(valid_to) > julianday(?3) ELSE valid_to > ?3 END))"
            " ORDER BY observed_at DESC LIMIT 20";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "predict_X_would: prepare");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant);
        bind_sv(h.get(), 2, x);
        bind_sv(h.get(), 3, as_of);
        if (with_like) bind_sv(h.get(), 4, like);
        while (sqlite3_step(h.get()) == SQLITE_ROW)
            sink.push_back(row_from(h.get()));
    };
    // 信念:situation 关键词命中 object_value 或 subject_id。
    run(" AND (object_value LIKE ?4 OR subject_id LIKE ?4) "
        " AND predicate NOT IN ('prefers') ", basis.beliefs, true);
    // 偏好:全量(行为预测的稳定底色)。
    run(" AND predicate = 'prefers' ", basis.preferences, false);
    // 活跃承诺语句。
    run(" AND id IN (SELECT stmt_id FROM commitments WHERE tenant_id = ?1 "
        "             AND state IN ('ACTIVE','created')) ",
        basis.commitments, false);
    return basis;
}

std::vector<CommitmentFact> who_committed(
    persistence::SqliteAdapter& adapter,
    std::string_view about,
    std::string_view tenant,
    std::string_view as_of)
{
    auto& conn = adapter.connection();
    sqlite3* db = conn.raw();
    const std::string like = "%" + std::string(about) + "%";
    const std::string sql = std::string("SELECT ") +
        "s.id, s.tenant_id, s.holder_id, s.holder_perspective, s.subject_kind, "
        "s.subject_id, s.predicate, s.object_kind, s.object_value, "
        "s.canonical_object_hash, s.modality, s.polarity, s.confidence, "
        "s.observed_at, s.valid_from, s.valid_to, s.consolidation_state, "
        "s.review_status, s.evidence_json, c.state, COALESCE(c.deadline,'') "
        "FROM commitments c JOIN statements s "
        "  ON s.id = c.stmt_id AND s.tenant_id = c.tenant_id "
        "WHERE c.tenant_id = ?1 AND c.state IN ('ACTIVE','created') "
        "  AND s.object_value LIKE ?2 "
        "  AND s.consolidation_state <> 'forgotten' "
        "  AND s.review_status NOT IN ('rejected','pending_review') "
        "  AND (s.observed_at IS NULL OR s.observed_at = '' OR "
        "       (CASE WHEN julianday(s.observed_at) IS NOT NULL AND julianday(?3) IS NOT NULL "
        "             THEN julianday(s.observed_at) <= julianday(?3) ELSE s.observed_at <= ?3 END)) "
        "  AND (s.valid_from IS NULL OR s.valid_from = '' OR "
        "       (CASE WHEN julianday(s.valid_from) IS NOT NULL AND julianday(?3) IS NOT NULL "
        "             THEN julianday(s.valid_from) <= julianday(?3) ELSE s.valid_from <= ?3 END)) "
        "  AND (s.valid_to IS NULL OR s.valid_to = '' OR "
        "       (CASE WHEN julianday(s.valid_to) IS NOT NULL AND julianday(?3) IS NOT NULL "
        "             THEN julianday(s.valid_to) > julianday(?3) ELSE s.valid_to > ?3 END)) "
        "ORDER BY c.deadline ASC";
    std::vector<CommitmentFact> out;
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "who_committed: prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, tenant);
    bind_sv(h.get(), 2, like);
    bind_sv(h.get(), 3, as_of);
    while (sqlite3_step(h.get()) == SQLITE_ROW) {
        CommitmentFact f;
        f.stmt = row_from(h.get(), 0);
        const unsigned char* st = sqlite3_column_text(h.get(), 19);
        const unsigned char* dl = sqlite3_column_text(h.get(), 20);
        f.state = st ? reinterpret_cast<const char*>(st) : "";
        f.deadline = dl ? reinterpret_cast<const char*>(dl) : "";
        out.push_back(std::move(f));
    }
    return out;
}

std::vector<CommitmentFact> who_committed_visible(
    persistence::SqliteAdapter& adapter,
    cognizer::KnowledgeFrontier& frontier,
    std::string_view holder,
    std::string_view about,
    std::string_view tenant,
    std::string_view as_of,
    bool include_volatile)
{
    if (holder.empty()) {
        return {};
    }
    auto& conn = adapter.connection();
    sqlite3* db = conn.raw();
    std::string sql = std::string("SELECT ") +
        "s.id, s.tenant_id, s.holder_id, s.holder_perspective, s.subject_kind, "
        "s.subject_id, s.predicate, s.object_kind, s.object_value, "
        "s.canonical_object_hash, s.modality, s.polarity, s.confidence, "
        "s.observed_at, s.valid_from, s.valid_to, s.consolidation_state, "
        "s.review_status, s.evidence_json, c.state, COALESCE(c.deadline,'') "
        "FROM commitments c JOIN statements s "
        "  ON s.id = c.stmt_id AND s.tenant_id = c.tenant_id "
        "WHERE c.tenant_id = ?1 AND c.state IN ('ACTIVE','created') "
        "  AND (s.observed_at IS NULL OR s.observed_at = '' OR "
        "       (CASE WHEN julianday(s.observed_at) IS NOT NULL AND julianday(?2) IS NOT NULL "
        "             THEN julianday(s.observed_at) <= julianday(?2) ELSE s.observed_at <= ?2 END)) "
        "  AND (s.valid_from IS NULL OR s.valid_from = '' OR "
        "       (CASE WHEN julianday(s.valid_from) IS NOT NULL AND julianday(?2) IS NOT NULL "
        "             THEN julianday(s.valid_from) <= julianday(?2) ELSE s.valid_from <= ?2 END)) "
        "  AND (s.valid_to IS NULL OR s.valid_to = '' OR "
        "       (CASE WHEN julianday(s.valid_to) IS NOT NULL AND julianday(?2) IS NOT NULL "
        "             THEN julianday(s.valid_to) > julianday(?2) ELSE s.valid_to > ?2 END)) "
        "  AND s.review_status NOT IN ('rejected','pending_review') ";
    sql += include_volatile
        ? "  AND s.consolidation_state IN ('volatile','consolidated','archived') "
        : "  AND s.consolidation_state IN ('consolidated','archived') ";
    std::string like_pattern;
    if (!about.empty()) {
        like_pattern = "%" + escape_like(about) + "%";
        sql += "  AND s.object_value LIKE ?3 ESCAPE '\\' ";
    }
    sql += "ORDER BY c.deadline ASC";

    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(db, "who_committed_visible: prepare");
    }
    StmtHandle h(raw);
    bind_sv(h.get(), 1, tenant);
    bind_sv(h.get(), 2, as_of);
    if (!about.empty()) {
        bind_sv(h.get(), 3, like_pattern);
    }

    std::vector<CommitmentFact> out;
    std::optional<std::unordered_set<std::string>> visible;
    while (sqlite3_step(h.get()) == SQLITE_ROW) {
        CommitmentFact f;
        f.stmt = row_from(h.get(), 0);
        const unsigned char* st = sqlite3_column_text(h.get(), 19);
        const unsigned char* dl = sqlite3_column_text(h.get(), 20);
        f.state = st ? reinterpret_cast<const char*>(st) : "";
        f.deadline = dl ? reinterpret_cast<const char*>(dl) : "";
        if (f.stmt.holder_id == holder) {
            out.push_back(std::move(f));
            continue;
        }
        if (!visible.has_value()) {
            visible = frontier.visible_engrams_at(tenant, holder, as_of);
        }
        if (evidence_is_visible(f.stmt.evidence_json, *visible)) {
            out.push_back(std::move(f));
        }
    }
    return out;
}

}  // namespace starling::tom::mentalizing
