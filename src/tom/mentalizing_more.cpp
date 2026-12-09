// P3.a2:mentalizing 7 API 的后三个(二阶查询 / 预测依据 / 承诺查询)。
#include "starling/tom/mentalizing.hpp"

#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include "starling/prospective/commitment_engine.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <algorithm>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace starling::tom::mentalizing {

using persistence::StmtHandle;
using persistence::detail::bind_sv;
using persistence::detail::column_text_exact;
using persistence::detail::make_sqlite_error;

namespace {

constexpr const char* kCols =
    "id, tenant_id, holder_id, holder_perspective, subject_kind, subject_id, "
    "predicate, object_kind, object_value, canonical_object_hash, modality, "
    "polarity, confidence, observed_at, valid_from, valid_to, "
    "consolidation_state, review_status, evidence_json";

retrieval::StatementRow row_from(sqlite3_stmt* raw, int base = 0) {
    auto t = [&](int i) -> std::string {
        return column_text_exact(raw, base + i);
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
    for (const char chr : raw) {
        if (chr == '\\' || chr == '%' || chr == '_') {
            out.push_back('\\');
        }
        out.push_back(chr);
    }
    return out;
}

bool json_array_has_member(std::string_view json_text, std::string_view target, bool* non_empty_out) {
    if (non_empty_out != nullptr) {
        *non_empty_out = false;
    }
    if (json_text.empty()) {
        return false;
    }
    const auto parsed = nlohmann::json::parse(json_text, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array() || parsed.empty()) {
        return false;
    }
    if (non_empty_out != nullptr) {
        *non_empty_out = true;
    }
    return std::ranges::any_of(parsed, [target](const nlohmann::json& item) {
        return item.is_string() && item.get_ref<const std::string&>() == target;
    });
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

bool any_evidence_erased(sqlite3* raw_db, std::string_view tenant, std::string_view evidence_json) {
    if (evidence_json.empty() || !persistence::detail::table_exists(raw_db, "engrams")) {
        return false;
    }
    const auto refs = nlohmann::json::parse(evidence_json, nullptr, /*allow_exceptions=*/false);
    if (!refs.is_array()) {
        return false;
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            raw_db,
            "SELECT 1 FROM engrams WHERE tenant_id = ?1 AND id = ?2 "
            "AND erased_at IS NOT NULL LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle stmt(raw);
    for (const auto& ref : refs) {
        if (!ref.is_object()) {
            continue;
        }
        std::string eng;
        if (const auto ref_it = ref.find("engram_ref");
            ref_it != ref.end() && ref_it->is_string() &&
            !ref_it->get_ref<const std::string&>().empty()) {
            eng = ref_it->get_ref<const std::string&>();
        } else if (const auto id_it = ref.find("engram_id");
                   id_it != ref.end() && id_it->is_string() &&
                   !id_it->get_ref<const std::string&>().empty()) {
            eng = id_it->get_ref<const std::string&>();
        }
        if (eng.empty()) {
            continue;
        }
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_sv(stmt.get(), 1, tenant);
        bind_sv(stmt.get(), 2, eng);
        if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            return true;
        }
    }
    return false;
}

bool evidence_has_engram_ref(std::string_view evidence_json) {
    if (evidence_json.empty()) {
        return false;
    }
    const auto refs = nlohmann::json::parse(evidence_json, nullptr, /*allow_exceptions=*/false);
    if (!refs.is_array()) {
        return false;
    }
    return std::ranges::any_of(refs, [](const nlohmann::json& ref) {
        if (!ref.is_object()) {
            return false;
        }
        if (const auto ref_it = ref.find("engram_ref");
            ref_it != ref.end() && ref_it->is_string() &&
            !ref_it->get_ref<const std::string&>().empty()) {
            return true;
        }
        const auto id_it = ref.find("engram_id");
        return id_it != ref.end() && id_it->is_string() &&
               !id_it->get_ref<const std::string&>().empty();
    });
}

struct DerefRow {
    bool found = false;
    retrieval::StatementRow row;
    std::string perceived_by_json;
    bool time_ok = false;
};

DerefRow fetch_deref_row_by_id(sqlite3* raw_db,
                               std::string_view tenant,
                               const std::string& stmt_id,
                               std::string_view as_of) {
    const std::string sql = std::string("SELECT ") + kCols +
        ", COALESCE(perceived_by_json, '[]'), "
        "(CASE WHEN (observed_at IS NULL OR observed_at = '') THEN 1 "
        "      WHEN (?3 = '') THEN 1 "
        "      ELSE COALESCE(starling_ts_key(observed_at) <= starling_ts_key(?3), 0) END) AS obs_ok, "
        "(CASE WHEN (valid_from IS NULL OR valid_from = '') THEN 1 "
        "      WHEN (?3 = '') THEN 1 "
        "      ELSE COALESCE(starling_ts_key(valid_from) <= starling_ts_key(?3), 0) END) AS vf_ok, "
        "(CASE WHEN (valid_to IS NULL OR valid_to = '') THEN 1 "
        "      WHEN (?3 = '') THEN 1 "
        "      ELSE COALESCE(starling_ts_key(valid_to) > starling_ts_key(?3), 0) END) AS vt_ok "
        "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(raw_db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(raw_db, "what_does_X_think_Y_believes: prepare inner");
    }
    StmtHandle stmt(raw);
    bind_sv(stmt.get(), 1, stmt_id);
    bind_sv(stmt.get(), 2, tenant);
    bind_sv(stmt.get(), 3, as_of);
    DerefRow out;
    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        out.found = true;
        out.row = row_from(stmt.get(), 0);
        out.perceived_by_json = column_text_exact(stmt.get(), 19);
        if (out.perceived_by_json.empty()) {
            out.perceived_by_json = "[]";
        }
        out.time_ok = sqlite3_column_int(stmt.get(), 20) != 0 &&
                      sqlite3_column_int(stmt.get(), 21) != 0 &&
                      sqlite3_column_int(stmt.get(), 22) != 0;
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
    bool include_volatile,
    bool use_holder_cutoff)
{
    auto& conn = adapter.connection();
    sqlite3* db = conn.raw();
    std::string validated_as_of;
    if (!as_of.empty()) {
        const auto norm = persistence::normalize_utc_timestamp(as_of, /*require_tz=*/true);
        if (!norm.has_value()) {
            throw std::invalid_argument("what_does_X_think_Y_believes: invalid as_of timestamp");
        }
        validated_as_of = *norm;
    }
    const std::string effective_as_of = persistence::apply_holder_read_cutoff(
        db, tenant, x, validated_as_of, use_holder_cutoff);

    // ── Pass 1: anchor outer rows ────────────────────────────────────────────
    const char* state_clause = include_volatile
        ? "  AND o.consolidation_state IN ('volatile','consolidated','archived') "
        : "  AND o.consolidation_state IN ('consolidated','archived') ";
    const std::string outer_sql =
        std::string("SELECT ") +
        "o.id, o.tenant_id, o.holder_id, o.holder_perspective, o.subject_kind, "
        "o.subject_id, o.predicate, o.object_kind, o.object_value, "
        "o.canonical_object_hash, o.modality, o.polarity, o.confidence, "
        "o.observed_at, o.valid_from, o.valid_to, o.consolidation_state, "
        "o.review_status, o.evidence_json, COALESCE(o.perceived_by_json, '[]') "
        "FROM statements o "
        "WHERE o.tenant_id = ?1 AND o.holder_id = ?2 AND o.subject_id = ?3 "
        "  AND o.object_kind = 'statement' AND o.nesting_depth >= 1 "
        "  AND (o.observed_at IS NULL OR o.observed_at = '' OR ?4 = '' OR "
        "       starling_ts_key(o.observed_at) <= starling_ts_key(?4)) "
        "  AND (o.valid_from IS NULL OR o.valid_from = '' OR ?4 = '' OR "
        "       starling_ts_key(o.valid_from) <= starling_ts_key(?4)) "
        "  AND (o.valid_to IS NULL OR o.valid_to = '' OR ?4 = '' OR "
        "       starling_ts_key(o.valid_to) > starling_ts_key(?4)) " +
        state_clause +
        "  AND o.review_status NOT IN ('rejected','pending_review') "
        "ORDER BY starling_ts_key(o.observed_at) DESC, o.observed_at DESC";

    std::vector<NestedBelief> candidates;
    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, outer_sql.c_str(), -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "what_does_X_think_Y_believes: prepare outer");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant);
        bind_sv(h.get(), 2, x);
        bind_sv(h.get(), 3, y);
        bind_sv(h.get(), 4, effective_as_of);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            NestedBelief nb;
            nb.outer = row_from(h.get(), 0);
            const std::string outer_pb = column_text_exact(h.get(), 19);
            bool outer_non_empty_pb = false;
            const bool outer_in_pb = json_array_has_member(outer_pb, x, &outer_non_empty_pb);
            if ((outer_non_empty_pb && !outer_in_pb) ||
                any_evidence_erased(db, tenant, nb.outer.evidence_json)) {
                continue;
            }
            candidates.push_back(std::move(nb));
        }
    }

    // ── Pass 2: per-level verified unwrap of the nested-belief chain ────────
    // Every foreign dereference requires affirmative visibility evidence: either X
    // appears in non-empty perceived_by_json, or tracked evidence_json references
    // an engram visible to X via KnowledgeFrontier at as_of.
    const int cap = max_unwrap > 0 ? max_unwrap
                                   : nesting_depth_writer::kDefaultMaxNestingDepth;
    cognizer::KnowledgeFrontier frontier(adapter);
    std::optional<std::unordered_set<std::string>> visible;
    auto is_inner_eligible = [&](const DerefRow& deref) -> bool {
        if (!deref.found || !deref.time_ok) {
            return false;
        }
        const auto& row = deref.row;
        if (row.consolidation_state == "forgotten") {
            return false;
        }
        if (!include_volatile &&
            row.consolidation_state != "consolidated" &&
            row.consolidation_state != "archived") {
            return false;
        }
        if (row.review_status == "rejected" || row.review_status == "pending_review") {
            return false;
        }
        if (any_evidence_erased(db, tenant, row.evidence_json)) {
            return false;
        }
        bool non_empty_pb = false;
        const bool in_pb = json_array_has_member(deref.perceived_by_json, x, &non_empty_pb);
        if (non_empty_pb && !in_pb) {
            return false;
        }
        if (row.holder_id == x) {
            return true;
        }
        if (evidence_has_engram_ref(row.evidence_json)) {
            if (!visible.has_value()) {
                visible = frontier.visible_engrams_at(tenant, x, effective_as_of);
            }
            return evidence_is_visible(row.evidence_json, *visible);
        }
        return in_pb;
    };

    std::vector<NestedBelief> out;
    out.reserve(candidates.size());
    for (auto& belief : candidates) {
        std::string curr_id = belief.outer.object_value;
        bool inner_set = false;
        for (int level = 1; level <= cap && !curr_id.empty(); ++level) {
            const DerefRow deref = fetch_deref_row_by_id(db, tenant, curr_id, effective_as_of);
            if (!is_inner_eligible(deref)) {
                // Redact the terminal child statement ID on deeper truncation caused by
                // ineligibility so no private target UUID is disclosed to the caller.
                if (!belief.chain.empty()) {
                    belief.chain.back().object_value = "[redacted]";
                    if (belief.chain.size() == 1U) {
                        belief.inner.object_value = "[redacted]";
                    }
                }
                break;
            }
            if (level == 1) {
                belief.inner = deref.row;
                inner_set = true;
            }
            ChainLevel chain_level;
            chain_level.level        = level;
            chain_level.id           = deref.row.id;
            chain_level.holder_id    = deref.row.holder_id;
            chain_level.subject_id   = deref.row.subject_id;
            chain_level.predicate    = deref.row.predicate;
            chain_level.object_kind  = deref.row.object_kind;
            chain_level.object_value = deref.row.object_value;
            const bool follow_next = (chain_level.object_kind == "statement");
            std::string next_id = chain_level.object_value;
            if (follow_next && level == cap && !next_id.empty()) {
                // P2 #1: redact unresolved terminal statement child UUID at max_unwrap
                // so capped statement chains never leak a deeper internal statement reference.
                chain_level.object_value = "[redacted]";
                if (level == 1) {
                    belief.inner.object_value = "[redacted]";
                }
            }
            belief.chain.push_back(std::move(chain_level));
            if (!follow_next) {
                break;
            }
            curr_id = std::move(next_id);
        }
        if (inner_set) {
            out.push_back(std::move(belief));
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
            "   AND (?3 = '' OR starling_ts_key(?3) IS NOT NULL) "
            "   AND (observed_at IS NULL OR observed_at = '' OR ?3 = '' OR "
            "        starling_ts_key(observed_at) <= starling_ts_key(?3))"
            "   AND (valid_from IS NULL OR valid_from = '' OR ?3 = '' OR "
            "        starling_ts_key(valid_from) <= starling_ts_key(?3))"
            "   AND (valid_to IS NULL OR valid_to = '' OR ?3 = '' OR "
            "        starling_ts_key(valid_to) > starling_ts_key(?3))"
            "   AND (perceived_by_json IS NULL OR perceived_by_json = '' OR "
            "        (json_valid(perceived_by_json) AND json_type(perceived_by_json) = 'array' "
            "         AND (json_array_length(perceived_by_json) = 0 "
            "              OR EXISTS (SELECT 1 FROM json_each(perceived_by_json) AS _pb WHERE _pb.value = ?2)))) "
            " ORDER BY starling_ts_key(observed_at) DESC, observed_at DESC LIMIT 20";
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
    run(" AND (object_value LIKE ?4 OR subject_id LIKE ?4) "
        " AND predicate NOT IN ('prefers') ", basis.beliefs, true);
    run(" AND predicate = 'prefers' ", basis.preferences, false);
    run(" AND id IN (SELECT c.stmt_id FROM commitments c WHERE c.tenant_id = ?1 "
        "             AND " + prospective::active_commitment_at_sql(db, "c", "?3") + ") ",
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
    const std::string deadline_expr = as_of.empty()
        ? "COALESCE(c.deadline,'')"
        : prospective::commitment_deadline_at_sql(db, "c", "?3");
    const std::string sql = std::string("SELECT ") +
        "s.id, s.tenant_id, s.holder_id, s.holder_perspective, s.subject_kind, "
        "s.subject_id, s.predicate, s.object_kind, s.object_value, "
        "s.canonical_object_hash, s.modality, s.polarity, s.confidence, "
        "s.observed_at, s.valid_from, s.valid_to, s.consolidation_state, "
        "s.review_status, s.evidence_json, "
        "CASE WHEN (?3 = '' OR c.state IN ('ACTIVE','created')) THEN c.state ELSE 'ACTIVE' END, "
        + deadline_expr + " "
        "FROM commitments c JOIN statements s "
        "  ON s.id = c.stmt_id AND s.tenant_id = c.tenant_id "
        "WHERE c.tenant_id = ?1 "
        "  AND " + prospective::active_commitment_at_sql(db, "c", "?3") + " "
        "  AND s.object_value LIKE ?2 "
        "  AND s.consolidation_state <> 'forgotten' "
        "  AND s.review_status NOT IN ('rejected','pending_review') "
        "  AND (s.observed_at IS NULL OR s.observed_at = '' OR ?3 = '' OR "
        "       starling_ts_key(s.observed_at) <= starling_ts_key(?3)) "
        "  AND (s.valid_from IS NULL OR s.valid_from = '' OR ?3 = '' OR "
        "       starling_ts_key(s.valid_from) <= starling_ts_key(?3)) "
        "  AND (s.valid_to IS NULL OR s.valid_to = '' OR ?3 = '' OR "
        "       starling_ts_key(s.valid_to) > starling_ts_key(?3)) "
        "ORDER BY starling_ts_key(" + deadline_expr + "), " + deadline_expr + " ASC";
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
        f.state = column_text_exact(h.get(), 19);
        f.deadline = column_text_exact(h.get(), 20);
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
    bool include_volatile,
    bool use_holder_cutoff)
{
    if (holder.empty()) {
        return {};
    }
    auto& conn = adapter.connection();
    sqlite3* raw_db = conn.raw();
    std::string validated_as_of;
    if (!as_of.empty()) {
        const auto norm = persistence::normalize_utc_timestamp(as_of, /*require_tz=*/true);
        if (!norm.has_value()) {
            throw std::invalid_argument("who_committed_visible: invalid as_of timestamp");
        }
        validated_as_of = *norm;
    }
    const std::string effective_as_of = persistence::apply_holder_read_cutoff(
        raw_db, tenant, holder, validated_as_of, use_holder_cutoff);
    const std::string deadline_expr = effective_as_of.empty()
        ? "COALESCE(c.deadline,'')"
        : prospective::commitment_deadline_at_sql(raw_db, "c", "?2");
    std::string sql = std::string("SELECT ") +
        "s.id, s.tenant_id, s.holder_id, s.holder_perspective, s.subject_kind, "
        "s.subject_id, s.predicate, s.object_kind, s.object_value, "
        "s.canonical_object_hash, s.modality, s.polarity, s.confidence, "
        "s.observed_at, s.valid_from, s.valid_to, s.consolidation_state, "
        "s.review_status, s.evidence_json, "
        "CASE WHEN (?2 = '' OR c.state IN ('ACTIVE','created')) THEN c.state ELSE 'ACTIVE' END, "
        + deadline_expr + ", "
        "COALESCE(s.perceived_by_json, '[]') "
        "FROM commitments c JOIN statements s "
        "  ON s.id = c.stmt_id AND s.tenant_id = c.tenant_id "
        "WHERE c.tenant_id = ?1 "
        "  AND " + prospective::active_commitment_at_sql(raw_db, "c", "?2") + " "
        "  AND (s.observed_at IS NULL OR s.observed_at = '' OR ?2 = '' OR "
        "       starling_ts_key(s.observed_at) <= starling_ts_key(?2)) "
        "  AND (s.valid_from IS NULL OR s.valid_from = '' OR ?2 = '' OR "
        "       starling_ts_key(s.valid_from) <= starling_ts_key(?2)) "
        "  AND (s.valid_to IS NULL OR s.valid_to = '' OR ?2 = '' OR "
        "       starling_ts_key(s.valid_to) > starling_ts_key(?2)) "
        "  AND s.review_status NOT IN ('rejected','pending_review') ";
    sql += include_volatile
        ? "  AND s.consolidation_state IN ('volatile','consolidated','archived') "
        : "  AND s.consolidation_state IN ('consolidated','archived') ";
    std::string like_pattern;
    if (!about.empty()) {
        like_pattern = "%" + escape_like(about) + "%";
        sql += "  AND s.object_value LIKE ?3 ESCAPE '\\' ";
    }
    sql += "ORDER BY starling_ts_key(" + deadline_expr + "), " + deadline_expr + " ASC";

    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(raw_db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(raw_db, "who_committed_visible: prepare");
    }
    StmtHandle stmt(raw);
    bind_sv(stmt.get(), 1, tenant);
    bind_sv(stmt.get(), 2, effective_as_of);
    if (!about.empty()) {
        bind_sv(stmt.get(), 3, like_pattern);
    }

    std::vector<CommitmentFact> out;
    std::optional<std::unordered_set<std::string>> visible;
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        CommitmentFact fact;
        fact.stmt = row_from(stmt.get(), 0);
        fact.state = column_text_exact(stmt.get(), 19);
        fact.deadline = column_text_exact(stmt.get(), 20);
        const std::string perceived_by_json = column_text_exact(stmt.get(), 21);
        if (any_evidence_erased(raw_db, tenant, fact.stmt.evidence_json)) {
            continue;
        }
        bool non_empty_pb = false;
        const bool in_pb = json_array_has_member(perceived_by_json, holder, &non_empty_pb);
        if (non_empty_pb && !in_pb) {
            continue;
        }
        if (fact.stmt.holder_id == holder) {
            out.push_back(std::move(fact));
            continue;
        }
        if (!visible.has_value()) {
            visible = frontier.visible_engrams_at(tenant, holder, effective_as_of);
        }
        if (evidence_is_visible(fact.stmt.evidence_json, *visible)) {
            out.push_back(std::move(fact));
        }
    }
    return out;
}

}  // namespace starling::tom::mentalizing
