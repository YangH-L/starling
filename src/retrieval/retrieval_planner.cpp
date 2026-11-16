#include "starling/retrieval/retrieval_planner.hpp"
#include "starling/retrieval/claim_evidence.hpp"
#include "starling/retrieval/source_retriever.hpp"

#include <algorithm>
#include <ranges>
#include <chrono>
#include <cstdio>
#include <limits>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "starling/bus/bus_event.hpp"
#include "starling/bus/outbox_writer.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include "starling/prospective/commitment_engine.hpp"
#include "starling/tom/common_ground.hpp"
#include "starling/vector/source_vector_index.hpp"
#include "starling/extractor/claim_contract.hpp"

#include <sstream>

namespace starling::retrieval {

using persistence::StmtHandle;
using persistence::detail::bind_sv;
using persistence::detail::make_sqlite_error;

namespace {

// 候选行 + planner 需要、StatementRow 不含的三列。
struct FetchedRow {
    StatementRow row;
    double salience = 0.0;
    double activation = 0.0;
    std::string provenance;
    double base = 1.0;   // 结构化路径=1.0;语义路径=cosine
};

constexpr const char* kSelectCols =
    "SELECT id, tenant_id, holder_id, holder_perspective, subject_kind, "
    "subject_id, predicate, object_kind, object_value, canonical_object_hash, "
    "modality, polarity, confidence, observed_at, valid_from, valid_to, "
    "consolidation_state, review_status, evidence_json, affect_json, "
    "salience, activation, provenance, semantic_claim_json, source_spans_json, nesting_depth FROM statements ";

FetchedRow read_row(sqlite3_stmt* st) {
    auto txt = [&](int i) {
        return persistence::detail::column_text_exact(st, i);
    };
    FetchedRow f;
    auto& r = f.row;
    r.id = txt(0); r.tenant_id = txt(1); r.holder_id = txt(2);
    r.holder_perspective = txt(3); r.subject_kind = txt(4); r.subject_id = txt(5);
    r.predicate = txt(6); r.object_kind = txt(7); r.object_value = txt(8);
    r.canonical_object_hash = txt(9); r.modality = txt(10); r.polarity = txt(11);
    r.confidence = sqlite3_column_double(st, 12);
    r.observed_at = txt(13); r.valid_from = txt(14); r.valid_to = txt(15);
    r.consolidation_state = txt(16); r.review_status = txt(17);
    r.evidence_json = txt(18); r.affect_json = txt(19);
    f.salience = sqlite3_column_double(st, 20);
    f.activation = sqlite3_column_double(st, 21);
    f.provenance = txt(22);
    r.provenance = f.provenance;
    r.semantic_claim_json = txt(23); r.source_spans_json = txt(24);
    r.nesting_depth = sqlite3_column_int(st, 25);
    return f;
}

// Stable visibility and [valid_from, valid_to) bounds are shared by every path.
// SQL NULL and empty strings both represent an unbounded endpoint.
constexpr const char* kStableStateClause =
    " AND consolidation_state IN ('consolidated','archived')";
constexpr const char* kVolatileStateClause =
    " AND consolidation_state IN ('volatile','consolidated','archived')";
constexpr const char* kPerceivedByViewerClause =
    " AND (?10 = '' OR perceived_by_json IS NULL OR perceived_by_json = ''"
    "      OR (json_valid(perceived_by_json) AND json_type(perceived_by_json) = 'array'"
    "          AND (json_array_length(perceived_by_json) = 0"
    "               OR (EXISTS (SELECT 1 FROM json_each(perceived_by_json) AS _pb"
    "                           WHERE _pb.value = ?10)"
    "                   AND EXISTS (SELECT 1 FROM json_each(perceived_by_json) AS _pb_owner"
    "                               WHERE _pb_owner.value = holder_id))))) ";
constexpr const char* kReviewAndValidTail =
    " AND review_status NOT IN ('rejected','pending_review')"
    " AND starling_ts_key(?9) IS NOT NULL"
    " AND (observed_at IS NULL OR observed_at = ''"
    "      OR (starling_ts_key(observed_at) IS NOT NULL AND starling_ts_key(observed_at) <= starling_ts_key(?9)))"
    " AND (valid_from IS NULL OR valid_from = ''"
    "      OR (starling_ts_key(valid_from) IS NOT NULL AND starling_ts_key(valid_from) <= starling_ts_key(?9)))"
    " AND (valid_to   IS NULL OR valid_to   = ''"
    "      OR (starling_ts_key(valid_to)   IS NOT NULL AND starling_ts_key(valid_to)   >  starling_ts_key(?9)))"
    " AND (?10 = '' OR perceived_by_json IS NULL OR perceived_by_json = ''"
    "      OR (json_valid(perceived_by_json) AND json_type(perceived_by_json) = 'array'"
    "          AND (json_array_length(perceived_by_json) = 0"
    "               OR (EXISTS (SELECT 1 FROM json_each(perceived_by_json) AS _pb"
    "                           WHERE _pb.value = ?10)"
    "                   AND EXISTS (SELECT 1 FROM json_each(perceived_by_json) AS _pb_owner"
    "                               WHERE _pb_owner.value = holder_id))))) ";

const char* state_clause(bool include_volatile) {
    return include_volatile ? kVolatileStateClause : kStableStateClause;
}

std::string visibility_tail(bool include_volatile) {
    return std::string(state_clause(include_volatile)) + kReviewAndValidTail;
}

bool json_array_has_member_exact(std::string_view json_text,
                                 std::string_view target,
                                 bool* non_empty_out = nullptr) {
    if (non_empty_out != nullptr) {
        *non_empty_out = false;
    }
    if (json_text.empty()) {
        return false;
    }
    const auto parsed = nlohmann::json::parse(json_text, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) {
        if (non_empty_out != nullptr) {
            *non_empty_out = true;
        }
        return false;
    }
    if (parsed.empty()) {
        return false;
    }
    if (non_empty_out != nullptr) {
        *non_empty_out = true;
    }
    return std::ranges::any_of(parsed, [&](const nlohmann::json& item) {
        return item.is_string() && item.get_ref<const std::string&>() == target;
    });
}

bool planner_evidence_erased(sqlite3* raw_db,
                             std::string_view tenant_id,
                             std::string_view evidence_json) {
    if (evidence_json.empty()) {
        return false;
    }
    const auto refs = nlohmann::json::parse(evidence_json, nullptr, /*allow_exceptions=*/false);
    if (!refs.is_array()) {
        return false;
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            raw_db,
            "SELECT 1 FROM engrams WHERE tenant_id = ?1 AND id = ?2 AND erased_at IS NOT NULL LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle handle(raw);
    for (const auto& ref : refs) {
        if (!ref.is_object()) {
            continue;
        }
        std::string engram_id;
        if (const auto ref_it = ref.find("engram_ref");
            ref_it != ref.end() && ref_it->is_string()) {
            engram_id = ref_it->get_ref<const std::string&>();
        } else if (const auto id_it = ref.find("engram_id");
                   id_it != ref.end() && id_it->is_string()) {
            engram_id = id_it->get_ref<const std::string&>();
        }
        if (engram_id.empty()) {
            continue;
        }
        sqlite3_reset(handle.get());
        sqlite3_clear_bindings(handle.get());
        bind_sv(handle.get(), 1, tenant_id);
        bind_sv(handle.get(), 2, engram_id);
        if (sqlite3_step(handle.get()) == SQLITE_ROW) {
            return true;
        }
    }
    return false;
}

bool statement_active_at(const StatementRow& row, std::string_view as_of) {
    const auto as_of_key = persistence::canonical_utc_timestamp_key(as_of);
    if (!as_of_key.has_value()) {
        return false;
    }
    auto check_le = [&](std::string_view timestamp) {
        if (timestamp.empty()) {
            return true;
        }
        const auto cmp = persistence::try_compare_timestamps(timestamp, as_of);
        return cmp.has_value() && *cmp <= 0;
    };
    if (!check_le(row.observed_at)) {
        return false;
    }
    if (!check_le(row.valid_from)) {
        return false;
    }
    if (!row.valid_to.empty()) {
        const auto cmp = persistence::try_compare_timestamps(row.valid_to, as_of);
        if (!cmp.has_value() || *cmp <= 0) {
            return false;
        }
    }
    return true;
}

bool has_future_visible_sources_after(
    persistence::SqliteAdapter& adapter,
    sqlite3* raw_db,
    std::string_view tenant_id,
    std::string_view perspective,
    std::string_view effective_as_of,
    const std::unordered_set<std::string>& source_visible,
    bool include_unknown_time) {
    if (effective_as_of.empty() || perspective.empty() ||
        !persistence::canonical_utc_timestamp_key(effective_as_of).has_value() ||
        !persistence::detail::table_exists(raw_db, "source_unit_meta") ||
        !persistence::detail::table_exists(raw_db, "engrams")) {
        return false;
    }

    auto ts_gt = [](std::string_view lhs, std::string_view rhs) -> bool {
        const auto cmp = persistence::try_compare_timestamps(lhs, rhs);
        return cmp.has_value() && *cmp > 0;
    };
    auto ts_le = [](std::string_view lhs, std::string_view rhs) -> bool {
        const auto cmp = persistence::try_compare_timestamps(lhs, rhs);
        return cmp.has_value() && *cmp <= 0;
    };

    cognizer::KnowledgeFrontier frontier(adapter);
    const auto max_visible = frontier.visible_engrams_at(
        tenant_id, perspective, "9999-12-31T23:59:59.999999999Z");

    std::unordered_set<std::string> future_denied_engrams;
    const bool has_frontier_facts =
        persistence::detail::table_exists(raw_db, "cognizer_frontier_facts");
    if (has_frontier_facts) {
        sqlite3_stmt* den_raw = nullptr;
        if (sqlite3_prepare_v2(
                raw_db,
                "SELECT DISTINCT source_engram_id FROM cognizer_frontier_facts "
                "WHERE tenant_id = ?1 AND cognizer_id = ?2 "
                "  AND fact_kind = 'explicit_not_told' "
                "  AND source_engram_id IS NOT NULL "
                "  AND starling_ts_key(?3) IS NOT NULL "
                "  AND starling_ts_key(asserted_at) IS NOT NULL "
                "  AND starling_ts_key(asserted_at) > starling_ts_key(?3)",
                -1, &den_raw, nullptr) == SQLITE_OK) {
            StmtHandle den_h(den_raw);
            bind_sv(den_h.get(), 1, tenant_id);
            bind_sv(den_h.get(), 2, perspective);
            bind_sv(den_h.get(), 3, effective_as_of);
            while (sqlite3_step(den_h.get()) == SQLITE_ROW) {
                std::string eng = persistence::detail::column_text_exact(den_h.get(), 0);
                if (!eng.empty()) {
                    future_denied_engrams.insert(std::move(eng));
                }
            }
        }
    }
    if (max_visible.empty() && future_denied_engrams.empty()) {
        return false;
    }

    const bool has_presence_log =
        persistence::detail::table_exists(raw_db, "cognizer_presence_log");
    const bool has_presence_prov = has_presence_log &&
        persistence::detail::column_exists(raw_db, "cognizer_presence_log", "witness_provenance");

    const char* sql =
        "SELECT DISTINCT m.engram_ref, COALESCE(m.observed_at, ''), COALESCE(e.created_at, '') "
        "FROM source_unit_meta m "
        "JOIN engrams e ON e.id = m.engram_ref AND e.tenant_id = m.tenant_id "
        "WHERE m.tenant_id = ?1 "
        "  AND e.erased_at IS NULL "
        "  AND e.retention_mode = 'audit_retain' "
        "  AND e.payload_inline IS NOT NULL "
        "  AND starling_ts_key(e.created_at) IS NOT NULL "
        "  AND (starling_ts_key(m.observed_at) IS NOT NULL "
        "       OR (?2 = 1 AND (m.observed_at IS NULL OR m.observed_at = '')))";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(raw_db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle handle(raw);
    bind_sv(handle.get(), 1, tenant_id);
    sqlite3_bind_int(handle.get(), 2, include_unknown_time ? 1 : 0);

    while (sqlite3_step(handle.get()) == SQLITE_ROW) {
        const std::string engram_ref = persistence::detail::column_text_exact(handle.get(), 0);
        const std::string observed_at = persistence::detail::column_text_exact(handle.get(), 1);
        const std::string created_at = persistence::detail::column_text_exact(handle.get(), 2);
        if (engram_ref.empty()) {
            continue;
        }
        const bool not_visible_now =
            !source_visible.contains(engram_ref) ||
            (!observed_at.empty() && ts_gt(observed_at, effective_as_of)) ||
            ts_gt(created_at, effective_as_of);
        if (!not_visible_now) {
            continue;
        }
        if (max_visible.contains(engram_ref)) {
            return true;
        }
        if (!future_denied_engrams.contains(engram_ref)) {
            continue;
        }

        // An explicit_not_told denial occurs strictly after effective_as_of for
        // this engram. Collect every candidate grant/unit timestamp > effective_as_of
        // and test exact visibility via KnowledgeFrontier::visible_engrams_at.
        std::set<std::string> candidate_ts;
        auto add_clamped_candidate = [&](std::string_view raw_ts) {
            std::string candidate(raw_ts);
            if (!observed_at.empty() && ts_gt(observed_at, candidate)) {
                candidate = observed_at;
            }
            if (ts_gt(created_at, candidate)) {
                candidate = created_at;
            }
            if (ts_gt(candidate, effective_as_of)) {
                candidate_ts.insert(std::move(candidate));
            }
        };
        add_clamped_candidate(effective_as_of);

        if (has_presence_log) {
            const char* psql = has_presence_prov
                ? "SELECT observed_at FROM cognizer_presence_log "
                  "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND engram_id = ?3 "
                  "  AND COALESCE(witness_provenance, 'authoritative') <> 'statement_inferred' "
                  "  AND starling_ts_key(?4) IS NOT NULL "
                  "  AND starling_ts_key(observed_at) IS NOT NULL "
                  "  AND starling_ts_key(observed_at) > starling_ts_key(?4)"
                : "SELECT observed_at FROM cognizer_presence_log "
                  "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND engram_id = ?3 "
                  "  AND starling_ts_key(?4) IS NOT NULL "
                  "  AND starling_ts_key(observed_at) IS NOT NULL "
                  "  AND starling_ts_key(observed_at) > starling_ts_key(?4)";
            sqlite3_stmt* presence_raw = nullptr;
            if (sqlite3_prepare_v2(raw_db, psql, -1, &presence_raw, nullptr) == SQLITE_OK) {
                StmtHandle presence_handle(presence_raw);
                bind_sv(presence_handle.get(), 1, tenant_id);
                bind_sv(presence_handle.get(), 2, perspective);
                bind_sv(presence_handle.get(), 3, engram_ref);
                bind_sv(presence_handle.get(), 4, effective_as_of);
                while (sqlite3_step(presence_handle.get()) == SQLITE_ROW) {
                    const std::string obs = persistence::detail::column_text_exact(presence_handle.get(), 0);
                    if (!obs.empty()) {
                        add_clamped_candidate(obs);
                    }
                }
            }
        }
        if (has_frontier_facts) {
            sqlite3_stmt* fact_raw = nullptr;
            if (sqlite3_prepare_v2(
                    raw_db,
                    "SELECT asserted_at FROM cognizer_frontier_facts "
                    "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND source_engram_id = ?3 "
                    "  AND fact_kind IN ('explicit_told','accessible_source','membership') "
                    "  AND starling_ts_key(?4) IS NOT NULL "
                    "  AND starling_ts_key(asserted_at) IS NOT NULL "
                    "  AND starling_ts_key(asserted_at) > starling_ts_key(?4)",
                    -1, &fact_raw, nullptr) == SQLITE_OK) {
                StmtHandle fact_handle(fact_raw);
                bind_sv(fact_handle.get(), 1, tenant_id);
                bind_sv(fact_handle.get(), 2, perspective);
                bind_sv(fact_handle.get(), 3, engram_ref);
                bind_sv(fact_handle.get(), 4, effective_as_of);
                while (sqlite3_step(fact_handle.get()) == SQLITE_ROW) {
                    const std::string ast = persistence::detail::column_text_exact(fact_handle.get(), 0);
                    if (!ast.empty()) {
                        add_clamped_candidate(ast);
                    }
                }
            }
            sqlite3_stmt* etr = nullptr;
            if (sqlite3_prepare_v2(
                    raw_db,
                    "SELECT COALESCE(statement_id, ''), COALESCE(asserted_at, '') "
                    "FROM cognizer_frontier_facts "
                    "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND source_engram_id = ?3 "
                    "  AND fact_kind = 'explicit_told'",
                    -1, &etr, nullptr) == SQLITE_OK) {
                StmtHandle eth(etr);
                bind_sv(eth.get(), 1, tenant_id);
                bind_sv(eth.get(), 2, perspective);
                bind_sv(eth.get(), 3, engram_ref);
                while (sqlite3_step(eth.get()) == SQLITE_ROW) {
                    const std::string stmt_id = persistence::detail::column_text_exact(eth.get(), 0);
                    const std::string ast = persistence::detail::column_text_exact(eth.get(), 1);
                    if (const auto witness = cognizer::evaluate_explicit_told_grant(
                            raw_db, tenant_id, perspective, stmt_id, engram_ref);
                        witness.authorized && witness.earliest_witness_ts.has_value() &&
                        !witness.earliest_witness_ts->empty()) {
                        std::string eff = *witness.earliest_witness_ts;
                        if (!ast.empty() && ts_gt(ast, eff)) {
                            eff = ast;
                        }
                        if (ts_gt(eff, effective_as_of)) {
                            add_clamped_candidate(eff);
                        }
                    }
                }
            }
        }
        if (const auto witness = cognizer::evaluate_engram_witness(raw_db, tenant_id, perspective, engram_ref);
            witness.authorized && witness.earliest_witness_ts.has_value() && !witness.earliest_witness_ts->empty()) {
            add_clamped_candidate(*witness.earliest_witness_ts);
        }

        for (const auto& cand_ts : candidate_ts) {
            if ((observed_at.empty() || ts_le(observed_at, cand_ts)) &&
                ts_le(created_at, cand_ts) &&
                frontier.visible_engrams_at(tenant_id, perspective, cand_ts).contains(engram_ref)) {
                return true;
            }
        }
    }
    return false;
}

bool has_incompatible_source_vectors(
    sqlite3* raw_db,
    std::string_view tenant_id,
    const std::unordered_set<std::string>& visible_engrams,
    std::string_view as_of,
    std::string_view expected_model,
    int expected_dim) {
    if (visible_engrams.empty()) {
        return false;
    }
    std::string sql =
        "SELECT 1 FROM source_unit_vectors v "
        "JOIN source_unit_meta m ON m.tenant_id = v.tenant_id "
        "  AND m.engram_ref = v.engram_ref AND m.clause_id = v.clause_id "
        "JOIN engrams e ON e.id = v.engram_ref AND e.tenant_id = v.tenant_id "
        "WHERE v.tenant_id = ?1 AND v.status = 'embedded' "
        "  AND e.erased_at IS NULL AND e.retention_mode = 'audit_retain' "
        "  AND e.payload_inline IS NOT NULL "
        "  AND m.observed_at IS NOT NULL "
        "  AND (?2 = '' OR (starling_ts_key(?2) IS NOT NULL "
        "                   AND starling_ts_key(m.observed_at) IS NOT NULL "
        "                   AND starling_ts_key(m.observed_at) <= starling_ts_key(?2) "
        "                   AND starling_ts_key(e.created_at) IS NOT NULL "
        "                   AND starling_ts_key(e.created_at) <= starling_ts_key(?2))) "
        "  AND (COALESCE(v.dim, 0) <> ?3 OR COALESCE(v.model, '') <> ?4) "
        "  AND v.engram_ref IN (";
    for (std::size_t idx = 0; idx < visible_engrams.size(); ++idx) {
        sql += (idx > 0 ? ",?" : "?");
    }
    sql += ") LIMIT 1";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(raw_db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle handle(raw);
    bind_sv(handle.get(), 1, tenant_id);
    bind_sv(handle.get(), 2, as_of);
    sqlite3_bind_int(handle.get(), 3, expected_dim);
    bind_sv(handle.get(), 4, expected_model);
    int param_idx = 5;
    for (const auto& eng : visible_engrams) {
        bind_sv(handle.get(), param_idx++, eng);
    }
    return sqlite3_step(handle.get()) == SQLITE_ROW;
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

std::vector<std::string> parse_audience_json(std::string_view audience_json) {
    std::vector<std::string> audience;
    if (audience_json.empty()) {
        return audience;
    }
    const auto parsed = nlohmann::json::parse(audience_json, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) {
        return audience;
    }
    for (const auto& item : parsed) {
        if (item.is_string()) {
            audience.push_back(item.get<std::string>());
        }
    }
    std::ranges::sort(audience);
    return audience;
}

void push_filter(RetrievalScopeStep& step, std::string name, std::string value) {
    step.filters.emplace_back(std::move(name), std::move(value));
}



// ── 左脑来源 lane（形态 S §4.2-§4.5）────────────────────────────────────────
//
// 与语句腿完全独立的取回-融合-渲染路径：原文没有 holder/predicate 语义，
// 也不经过 claim evidence 复核或 affect rerank。两路各自排名后用 RRF 融合。

constexpr int kRrfK = 60;   // RRF 常数；用名次，不要求两路分数同分布

// 从 payload 里取出该 clause 的原文；取不到返回 false（索引与 payload 错配）。
bool unit_text_from_units(const nlohmann::json& units, std::string_view clause,
                            std::string* text_out) {
    try {
        for (const auto& unit : units) {
            if (unit.value("clause_id", std::string()) != clause) {
                continue;
            }
            // v3 把说话内容放在 utterance；v1/v2 的 text 是整行。
            std::string text = unit.value("utterance", std::string());
            if (text.empty()) {
                text = unit.value("text", std::string());
            }
            *text_out = std::move(text);
            return true;
        }
    } catch (const std::exception&) {
        return false;
    }
    return false;
}

// 原文渲染：单行、JSON 转义，避免多行原文伪造出新的标签行。
std::string render_source_line(const SourceEntryOut& entry) {
    std::ostringstream out_stream;
    out_stream << "[SOURCE] ";
    if (entry.provenance != "ingest_clock" && !entry.observed_at.empty()) {
        out_stream << "[" << entry.observed_at << "] ";
    }
    if (!entry.speaker.empty()) {
        out_stream << entry.speaker << ": ";
    }
    // JSON 转义把换行/引号等序列化为单行，续行不会产生标签前缀。
    out_stream << nlohmann::json(entry.text).dump();
    return out_stream.str();
}



}  // namespace

void validate_source_lane(const SourceLaneDeps& deps) {
    if (deps.index == nullptr) {
        throw std::invalid_argument("source lane: index is required");
    }
    if (deps.embedder == nullptr) {
        throw std::invalid_argument("source lane: embedder is required");
    }
    if (deps.dim <= 0 || deps.model.empty()) {
        throw std::invalid_argument("source lane: dim/model must be set");
    }
    // §4.4 硬约束：tau_source 未经标定不得开启 lane。
    if (!(deps.tau_source > 0.0)) {
        throw std::invalid_argument(
            "source lane: tau_source must be calibrated (> 0) before enabling");
    }
    if (deps.k_max <= 0 || deps.chunk_byte_budget <= 0) {
        throw std::invalid_argument("source lane: invalid budget");
    }
}

PlannerResult RetrievalPlanner::run(const PlannerQuery& q) {
    if (q.tenant_id.empty() || q.querier.empty() || q.as_of_iso8601.empty()
        || q.query_id.empty()) {
        throw std::invalid_argument(
            "RetrievalPlanner: tenant_id/querier/as_of/query_id are required");
    }
    const auto norm_as_of = persistence::normalize_utc_timestamp(
        q.as_of_iso8601, /*require_tz=*/true);
    if (!norm_as_of.has_value()) {
        throw std::invalid_argument("RetrievalPlanner: invalid as_of_iso8601 timestamp");
    }
    if (!q.bound_statements_by_as_of) {
        throw std::invalid_argument(
            "RetrievalPlanner: bound_statements_by_as_of cannot be disabled");
    }
    if(q.temporal_evidence && q.temporal_evidence->tenant_id!=q.tenant_id) {
        throw std::invalid_argument("RetrievalPlanner: temporal evidence tenant must match query tenant");
}
    if(q.temporal_evidence && (q.k<=0 || q.k>std::numeric_limits<int>::max()/10)) {
        throw std::invalid_argument("RetrievalPlanner: invalid temporal candidate budget");
}
    auto& conn = adapter_.connection();
    sqlite3* db = conn.raw();

    PlannerResult out;
    std::optional<TemporalEvidenceView> temporal_view;
    auto& rc = out.receipt;
    rc.trace_id = q.trace_id; rc.query_id = q.query_id;
    rc.querier = q.querier;
    rc.perspective = q.perspective.empty() ? q.querier : q.perspective;
    rc.intent_name = to_string(q.intent);
    rc.runtime_health = q.runtime_health;
    rc.scope_plan.plan_id = q.query_id;
    rc.scope_plan.mode =
        (q.intent == QueryIntent::ABSTAIN_CHECK) ? "exhaustive" : "progressive";
    const std::string perspective = rc.perspective;
    const std::string effective_as_of = persistence::apply_holder_read_cutoff(
        db, q.tenant_id, perspective, *norm_as_of, q.use_holder_cutoff);

    // ── 1. parse:意图显式传入;归一结构化提示。──────────────────────────
    rc.plan_steps.push_back({"parse",
        std::string("intent=") + rc.intent_name +
        (q.subject_id.empty() ? "" : " subject=" + q.subject_id) +
        (q.predicate.empty() ? "" : " predicate=" + q.predicate)});

    // ── ground 集预查(COMMON_GROUND intent 的 fetch 也要用,提前到这里;
    //    plan_steps 的 "ground" 行仍按管线位序在 fuse 之后写入)。──────────
    PackContext pctx;
    pctx.querier = q.querier;
    const std::string cg_other = q.target.empty() ? perspective : q.target;
    rc.common_ground_degenerate = cg_other == q.querier;
    if (!rc.common_ground_degenerate) {
        for (const auto& entry : tom::common_ground::query(adapter_, q.querier, cg_other,
                                                           q.tenant_id, effective_as_of,
                                                           q.include_volatile)) {
            if (entry.status == "grounded") {
                pctx.common_ids.insert(entry.statement_id);
            }
            if (entry.status == "recanted") {
                pctx.recanted_ids.insert(entry.statement_id);
            }
        }
    }

    // ── 3. plan(提前生成 scope_plan.steps 供 mask 判定跨主体步骤;
    //    plan_steps 的 "plan" 行仍按 parse→mask→plan 位序写入)。──────────
    auto add_step = [&](std::string scope, std::string holder,
                        int max_candidates) {
        RetrievalScopeStep step;
        step.scope = std::move(scope);
        step.holder_scope = std::move(holder);
        step.max_candidates = max_candidates;
        push_filter(step, "tenant_id", q.tenant_id);
        push_filter(step, "holder_scope", step.holder_scope);
        push_filter(step, "perspective", perspective);
        rc.scope_plan.steps.push_back(std::move(step));
    };
    // 每个 case 决定 statement_main 的附加 WHERE 与 holder。
    std::string extra_where;
    const bool has_hints = !q.subject_id.empty() || !q.predicate.empty();
    switch (q.intent) {
        case QueryIntent::FACT_LOOKUP:
            // 无结构化提示时 statement_main 没有选择性(等于按 holder 全量),
            // 主路改语义;有提示才结构化先行(progressive 低成本优先)。
            if (has_hints) { add_step("statement_main", q.querier, q.k * 5);
}
            add_step("semantic_index", q.querier, q.k * 5);
            break;
        case QueryIntent::BELIEF_OF_OTHER:
            add_step("statement_main", q.target, q.k * 5);
            break;
        case QueryIntent::HISTORY:
            add_step("statement_main", q.querier, q.k * 10);
            add_step("graph_index", q.querier, q.k * 5);   // supersedes 链
            break;
        case QueryIntent::META_BELIEF:
            extra_where = " AND nesting_depth >= 1 ";
            add_step("statement_main", q.querier, q.k * 5);
            break;
        case QueryIntent::COMMITMENT_DUE:
            extra_where =
                " AND id IN (SELECT c.stmt_id FROM commitments c WHERE c.tenant_id = ?1"
                "            AND " + prospective::active_commitment_at_sql(db, "c", "?9") + ") ";
            add_step("statement_main", q.querier, q.k * 5);
            break;
        case QueryIntent::PREFERENCE:
            extra_where = " AND predicate = 'prefers' ";
            add_step("statement_main",
                     q.target.empty() ? q.querier : q.target, q.k * 5);
            break;
        case QueryIntent::NORM_LOOKUP:
            extra_where = " AND predicate IN ('forbids','requires') ";
            add_step("statement_main", q.querier, q.k * 5);
            break;
        case QueryIntent::COMMON_GROUND:
            add_step("container_view", q.querier,
                     static_cast<int>(pctx.common_ids.size()));
            break;
        case QueryIntent::ABSTAIN_CHECK:
            // exhaustive:有提示带结构化路,语义必跑(不早停)。
            if (has_hints) { add_step("statement_main", q.querier, q.k * 5);
}
            add_step("semantic_index", q.querier, q.k * 5);
            break;
    }

    // ── 2. mask:perspective ≠ querier 或任一步跨主体时取 KnowledgeFrontier 可见集。
    const bool has_cross_holder_step = std::ranges::any_of(
        rc.scope_plan.steps,
        [&](const RetrievalScopeStep& step) { return step.holder_scope != q.querier; });
    const bool need_mask = (perspective != q.querier) || has_cross_holder_step;
    std::unordered_set<std::string> visible;
    std::optional<std::unordered_set<std::string>> perspective_visible_cache;
    auto get_perspective_visible = [&]() -> const std::unordered_set<std::string>& {
        if (need_mask) {
            return visible;
        }
        if (!perspective_visible_cache.has_value()) {
            cognizer::KnowledgeFrontier frontier(adapter_);
            perspective_visible_cache = frontier.visible_engrams_at(
                q.tenant_id, perspective, effective_as_of);
        }
        return *perspective_visible_cache;
    };
    if (need_mask) {
        cognizer::KnowledgeFrontier frontier(adapter_);
        visible = frontier.visible_engrams_at(q.tenant_id, perspective,
                                              effective_as_of);
    }
    // 左脑 lane 的感知过滤**无条件**生效（§3.2）：原话不按 holder 归属，
    // 自查时若不过滤，agent 就能召回它从未听到的话。这是与右脑 planner 遮罩
    // （只在 perspective≠querier 或跨主体时套）的关键差异。
    std::unordered_set<std::string> source_visible;
    if (q.source_lane.has_value()) {
        validate_source_lane(*q.source_lane);
        source_visible = get_perspective_visible();
        rc.frontier_visible_engrams = static_cast<std::int64_t>(source_visible.size());
        if (!effective_as_of.empty()) {
            rc.has_future_visible_sources = has_future_visible_sources_after(
                adapter_, db, q.tenant_id, perspective, effective_as_of,
                source_visible, /*include_unknown_time=*/false);
        }
    }
    rc.plan_steps.push_back({"mask",
        need_mask ? "frontier visible_engrams=" + std::to_string(visible.size())
                  : "perspective==querier, no mask"});

    // 混合过滤拒绝(spec §filter 混合形式拒绝规则)。
    if (!q.global_holder_filter.empty()) {
        for (const auto& step : rc.scope_plan.steps) {
            if (step.holder_scope != q.global_holder_filter) {
                rc.abstention_reason = "invalid_scope_filter_mix";
                rc.sufficiency_status = Sufficiency::ABSTAINED;
                rc.plan_steps.push_back({"plan", "rejected: scope filter mix"});
                out.abstained = true;
                out.context_pack = render_pack({}, rc.abstention_reason);
                return out;
            }
        }
    }
    rc.plan_steps.push_back({"plan",
        "steps=" + std::to_string(rc.scope_plan.steps.size()) +
        " mode=" + rc.scope_plan.mode});

    // ── 4. fetch:按 plan 逐 scope;progressive 早停。─────────────────────
    std::vector<FetchedRow> fetched;
    auto fetch_statement_main = [&](const RetrievalScopeStep& step) {
        std::string sql = std::string(kSelectCols) +
            "WHERE tenant_id = ?1 AND holder_id = ?2 ";
        if (!q.subject_id.empty()) { sql += " AND subject_id = ?3 ";
}
        if (!q.predicate.empty()) {  sql += " AND predicate  = ?4 ";
}
        sql += extra_where;
        sql += visibility_tail(q.include_volatile);
        sql += (q.intent == QueryIntent::HISTORY)
                   ? " ORDER BY starling_ts_key(observed_at) ASC, observed_at ASC"
                   : " ORDER BY starling_ts_key(observed_at) DESC, observed_at DESC";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(db, "planner: statement_main prepare");
}
        StmtHandle h(raw);
        bind_sv(h.get(), 1, q.tenant_id);
        bind_sv(h.get(), 2, step.holder_scope);
        if (!q.subject_id.empty()) { bind_sv(h.get(), 3, q.subject_id);
}
        if (!q.predicate.empty()) {  bind_sv(h.get(), 4, q.predicate);
}
        bind_sv(h.get(), 9, effective_as_of);
        bind_sv(h.get(), 10, perspective);
        int kept = 0;
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            auto row = read_row(h.get());
            if (need_mask && !evidence_is_visible(row.row.evidence_json, visible)) {
                continue;
            }
            // Validate evidence certificates before admitting rows or counting toward
            // progressive sufficiency so invalid rows never suppress semantic recall.
            const auto claim_reason = claim_evidence_error(conn, row.row);
            if (!claim_reason.empty()) {
                record_claim_exclusion(rc, row.row.tenant_id, row.row.id, claim_reason);
                continue;
            }
            fetched.push_back(std::move(row));
            ++kept;
            if (step.max_candidates >= 0 && kept >= step.max_candidates) {
                break;
            }
        }
    };
    auto fetch_by_id = [&](const std::string& stmt_id,
                           std::string_view viewer_scope,
                           const SemanticScored* semantic_row=nullptr,
                           bool require_witness=false) {
        sqlite3_stmt* raw = nullptr;
        const std::string sql = std::string(kSelectCols) +
            "WHERE id = ?1 AND tenant_id = ?2" +
            (q.intent == QueryIntent::HISTORY
                ? std::string(" AND holder_id = ?3") +
                  state_clause(q.include_volatile) +
                  " AND review_status NOT IN ('rejected','pending_review')"
                  " AND starling_ts_key(?9) IS NOT NULL"
                  " AND (observed_at IS NULL OR observed_at = ''"
                  "      OR (starling_ts_key(observed_at) IS NOT NULL AND starling_ts_key(observed_at) <= starling_ts_key(?9)))"
                  " AND (valid_from IS NULL OR valid_from = ''"
                  "      OR (starling_ts_key(valid_from) IS NOT NULL AND starling_ts_key(valid_from) <= starling_ts_key(?9)))" +
                  kPerceivedByViewerClause
                : visibility_tail(q.include_volatile));
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK) {
            return;
        }
        StmtHandle h(raw);
        bind_sv(h.get(), 1, stmt_id);
        bind_sv(h.get(), 2, q.tenant_id);
        if (q.intent == QueryIntent::HISTORY) {
            // Both HISTORY scope steps use the querier's holder, like statement_main.
            bind_sv(h.get(), 3, q.querier);
        }
        bind_sv(h.get(), 9, effective_as_of);
        bind_sv(h.get(), 10, viewer_scope);
        if (sqlite3_step(h.get()) == SQLITE_ROW) {
            auto row_fetched = read_row(h.get());
            if (semantic_row != nullptr) {
                // Keep the semantic DTO and cosine score, but materialize only
                // after the same visibility/time query used by structured paths.
                row_fetched.row = semantic_row->row;
                row_fetched.base = semantic_row->score;
            }
            if (need_mask && !evidence_is_visible(row_fetched.row.evidence_json, visible)) {
                return;
            }
            if (require_witness) {
                std::unordered_map<std::string, std::unordered_set<std::string>> cg_vis_cache;
                if (!tom::common_ground::statement_is_eligible_for_parties(
                        adapter_, row_fetched.row.tenant_id, stmt_id, {q.querier, cg_other},
                        effective_as_of, q.include_volatile, &cg_vis_cache)) {
                    return;
                }
            }
            if (semantic_row == nullptr) {
                const auto claim_reason = claim_evidence_error(conn, row_fetched.row);
                if (!claim_reason.empty()) {
                    record_claim_exclusion(rc, row_fetched.row.tenant_id, row_fetched.row.id, claim_reason);
                    return;
                }
            }
            fetched.push_back(std::move(row_fetched));
        }
    };
    auto fetch_semantic = [&](const RetrievalScopeStep& step) {
        if (q.text.empty()) {
            rc.skipped_scopes.push_back({"semantic_index", "empty_query_text",
                                         rc.scope_plan.stop_policy});
            return;
        }
        int max_want = step.max_candidates;
        {
            const bool has_zv = persistence::detail::table_exists(db, "zvec_vectors");
            const bool has_zv_deleted = has_zv &&
                persistence::detail::column_exists(db, "zvec_vectors", "deleted");
            const std::string cnt_sql = has_zv
                ? (std::string("SELECT COUNT(*) FROM ("
                               "SELECT v.stmt_id FROM statement_vectors v "
                               "JOIN statements s ON s.id=v.stmt_id AND s.tenant_id=v.tenant_id "
                               "WHERE v.tenant_id=?1 AND v.status='embedded' AND s.holder_id=?2 "
                               "UNION "
                               "SELECT zv.stmt_id FROM zvec_vectors zv "
                               "JOIN statements s ON s.id=zv.stmt_id AND s.tenant_id=zv.tenant_id "
                               "WHERE zv.tenant_id=?1 AND s.holder_id=?2") +
                   (has_zv_deleted ? " AND COALESCE(zv.deleted, 0)=0" : "") + ")")
                : std::string(
                    "SELECT COUNT(*) FROM statement_vectors v "
                    "JOIN statements s ON s.id=v.stmt_id AND s.tenant_id=v.tenant_id "
                    "WHERE v.tenant_id=?1 AND v.status='embedded' AND s.holder_id=?2");
            sqlite3_stmt* cnt_raw = nullptr;
            if (sqlite3_prepare_v2(
                    db, cnt_sql.c_str(), -1, &cnt_raw, nullptr) == SQLITE_OK) {
                StmtHandle count_handle(cnt_raw);
                bind_sv(count_handle.get(), 1, q.tenant_id);
                bind_sv(count_handle.get(), 2, step.holder_scope);
                if (sqlite3_step(count_handle.get()) == SQLITE_ROW) {
                    max_want = std::max(max_want, sqlite3_column_int(count_handle.get(), 0));
                }
            }
        }
        const int effective_max_want = std::max(max_want, 4096);
        int want = step.max_candidates;
        int prev_raw_hits = -1;
        SemanticResult sem_result;
        std::vector<SemanticScored> visible_rows;
        while (true) {
            SemanticRetrieverParams sem_params;
            sem_params.tenant_id = q.tenant_id; sem_params.holder_id = step.holder_scope;
            sem_params.query_text = q.text; sem_params.k = want;
            sem_params.trace_id = q.trace_id; sem_params.query_id = q.query_id;
            sem_params.include_volatile = q.include_volatile;
            sem_params.as_of_iso8601 = effective_as_of;
            sem_params.viewer_id = perspective;
            sem_result = semantic_.vector_recall(conn, sem_params);
            if (sem_result.degraded) {
                if (q.strict_semantic) {
                    throw RecallDegradedError("semantic_index: embedder_unavailable");
                }
                rc.degraded_paths.push_back({"semantic_index", "embedder_unavailable",
                                             "statement_main_only"});
                break;
            }
            visible_rows.clear();
            for (const auto& scored : sem_result.rows) {
                if (!need_mask || evidence_is_visible(scored.row.evidence_json, visible)) {
                    visible_rows.push_back(scored);
                }
            }
            if ((step.max_candidates >= 0 && std::cmp_greater_equal(visible_rows.size(), step.max_candidates)) ||
                want >= effective_max_want || sem_result.raw_hits < want || sem_result.raw_hits <= prev_raw_hits) {
                break;
            }
            prev_raw_hits = sem_result.raw_hits;
            const int next_want =
                (want > effective_max_want / 2) ? effective_max_want : want * 2;
            if (next_want <= want) {
                break;
            }
            want = next_want;
        }
        if (step.max_candidates >= 0 &&
            std::cmp_greater(visible_rows.size(), step.max_candidates)) {
            visible_rows.resize(static_cast<std::size_t>(step.max_candidates));
        }
        if (!need_mask) {
            for (const auto& [identity, reason] : sem_result.receipt.claim_exclusions) {
                record_claim_exclusion(rc, identity.first, identity.second, reason);
            }
        }
        for (const auto& scored : visible_rows) {
            fetch_by_id(scored.row.id, perspective, &scored);
        }
    };
    auto fetch_graph_supersedes = [&]() {
        // HISTORY 辅路:从已取行沿 supersedes 边补链上行。
        std::unordered_set<std::string> have;
        for (const auto& f : fetched) have.insert(f.row.id);
        std::vector<std::string> seeds(have.begin(), have.end());
        // Worklist traversal: newly materialized rows may have older ancestors.
        // have also prevents cycles and duplicate fetches.
        for (std::size_t next = 0; next < seeds.size(); ++next) {
            const std::string seed_id = seeds.at(next);
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(db,
                "SELECT dst_id FROM statement_edges WHERE src_id=?1 AND "
                "tenant_id=?2 AND edge_kind='supersedes' "
                "AND (created_at IS NULL OR created_at = '' "
                "     OR (starling_ts_key(?3) IS NOT NULL AND starling_ts_key(created_at) IS NOT NULL "
                "         AND starling_ts_key(created_at) <= starling_ts_key(?3))) "
                "UNION SELECT src_id FROM statement_edges WHERE dst_id=?1 AND "
                "tenant_id=?2 AND edge_kind='supersedes' "
                "AND (created_at IS NULL OR created_at = '' "
                "     OR (starling_ts_key(?3) IS NOT NULL AND starling_ts_key(created_at) IS NOT NULL "
                "         AND starling_ts_key(created_at) <= starling_ts_key(?3)))",
                -1, &raw, nullptr) != SQLITE_OK) continue;
            StmtHandle h(raw);
            bind_sv(h.get(), 1, seed_id); bind_sv(h.get(), 2, q.tenant_id);
            bind_sv(h.get(), 3, effective_as_of);
            std::vector<std::string> others;
            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                std::string sid = persistence::detail::column_text_exact(h.get(), 0);
                if (!sid.empty()) { others.push_back(std::move(sid)); }
            }
            for (const auto& other : others) {
                if (have.contains(other)) { continue; }
                have.insert(other);
                const auto before = fetched.size();
                fetch_by_id(other, perspective);
                if (fetched.size() > before) { seeds.push_back(other); }
            }
        }
    };
    auto fetch_container_view = [&]() {
        for (const auto& common_id : pctx.common_ids) {
            fetch_by_id(common_id, perspective, nullptr, /*require_witness=*/true);
        }
    };

    for (const auto& step : rc.scope_plan.steps) {
        const bool progressive = rc.scope_plan.mode == "progressive";
        if (progressive && static_cast<int>(fetched.size()) >= q.k
            && step.scope == "semantic_index") {
            rc.skipped_scopes.push_back({step.scope, "sufficient_from_prior_scope",
                                         rc.scope_plan.stop_policy});
            rc.stop_reason = "after_first_sufficient";
            continue;
        }
        if (step.scope == "statement_main")       fetch_statement_main(step);
        else if (step.scope == "semantic_index")  fetch_semantic(step);
        else if (step.scope == "graph_index")     fetch_graph_supersedes();
        else if (step.scope == "container_view")  fetch_container_view();
        rc.scopes_searched.push_back(step.scope);
    }
    rc.candidate_counts.fetched = static_cast<std::int64_t>(fetched.size()) + rc.candidate_counts.dropped_by_claim_evidence;
    rc.plan_steps.push_back({"fetch",
        "fetched=" + std::to_string(fetched.size())});

    // ── 4b. 左脑取回：查询嵌入 + 感知过滤 + 迭代回填 ──────────────────────
    // 全部过滤在 SQL 内下推、排序之前（§4.2）；这里只做 payload 交叉校验
    // 与数量控制。
    std::vector<SourceEntryOut> source_hits;
    if (q.source_lane.has_value()) {
        const auto& deps = *q.source_lane;
        vector::SourceSearchScope sscope;
        sscope.tenant_id = q.tenant_id;
        sscope.visible_engrams.insert(source_visible.begin(), source_visible.end());
        sscope.as_of = effective_as_of;
        sscope.include_unknown_time = false;   // §4.2：无时间的 unit 不进召回
        sscope.model = deps.model;

        if (!q.text.empty() && !sscope.visible_engrams.empty()) {
            try {
                const embedding::EmbeddingResult query_vec =
                    deps.embedder->embed(std::string_view(q.text));
                if (query_vec.dim != deps.dim || query_vec.model != deps.model) {
                    // 查询向量与索引不是同一模型：静默比较会得到无意义的分数。
                    rc.source_degraded_reason = "embedder_mismatch";
                } else {
                    // 迭代回填：批量倍增，直到凑够 k 或遍历完符合条件集合。
                    // 左脑用自己的 k_source（0 表示沿用 q.k，保持旧行为）。
                    const int target = deps.k_source > 0 ? deps.k_source : q.k;
                    int want = target;
                    int fetched_count = 0;
                    while (want <= deps.k_max) {
                        const auto batch = deps.index->search(
                            conn, query_vec.vector, want, sscope);
                        fetched_count = static_cast<int>(batch.size());
                        source_hits.clear();
                        for (const auto& hit : batch) {
                            SourceEntryOut entry;
                            entry.engram_ref = hit.engram_ref;
                            entry.clause_id = hit.clause_id;
                            entry.speaker = hit.speaker;
                            entry.session_id = hit.session_id;
                            entry.score = hit.score;
                            source_hits.push_back(std::move(entry));
                        }
                        if (fetched_count >= target) { break; }
                        if (fetched_count < want) { break; }  // 已遍历完
                        want *= 2;
                    }
                    if (fetched_count >= deps.k_max && fetched_count >= target) {
                        rc.source_truncated = 1;
                    }
                    if (has_incompatible_source_vectors(
                            db, q.tenant_id, source_visible, effective_as_of,
                            deps.model, deps.dim)) {
                        rc.source_degraded_reason = "source_vector_model_mismatch";
                    }
                }
            } catch (const std::exception& e) {
                rc.source_degraded_reason = std::string("source_lane_failed: ") + e.what();
                source_hits.clear();
            }
            if (q.strict_semantic && !rc.source_degraded_reason.empty()) {
                throw RecallDegradedError(rc.source_degraded_reason);
            }
        } else if (!q.text.empty() && sscope.visible_engrams.empty()) {
            rc.source_degraded_reason = "no_visible_engrams";
        }

        rc.source_candidates = static_cast<std::int64_t>(source_hits.size());

        // payload 交叉校验（数据完整性，不是授权）：clause 必须仍在该 engram
        // 的 payload 里、正文非空、且时间与 provenance 取权威元数据。
        std::vector<SourceEntryOut> verified;
        verified.reserve(source_hits.size());
        const bool sum_has_content_id =
            persistence::detail::column_exists(db, "source_unit_meta", "content_id");
        struct CachedSource {
            std::string payload;
            nlohmann::json units;
        };
        // Query-scoped only: erasure/retention changes are observed on the next
        // run. Missing or malformed payloads are cached as misses as well.
        std::unordered_map<std::string, CachedSource> source_cache;
        for (auto& entry : source_hits) {
            auto [cached, inserted] = source_cache.try_emplace(entry.engram_ref);
            auto& loaded_payload = cached->second.payload;
            if (inserted) {
                sqlite3_stmt* raw = nullptr;
                if (sqlite3_prepare_v2(db,
                        "SELECT payload_inline, created_at FROM engrams"
                        " WHERE id = ?1 AND tenant_id = ?2 AND erased_at IS NULL",
                        -1, &raw, nullptr) == SQLITE_OK) {
                    StmtHandle handle(raw);
                    bind_sv(handle.get(), 1, entry.engram_ref);
                    bind_sv(handle.get(), 2, q.tenant_id);
                    if (sqlite3_step(handle.get()) == SQLITE_ROW) {
                        const void* bytes = sqlite3_column_blob(handle.get(), 0);
                        const int length = sqlite3_column_bytes(handle.get(), 0);
                        if (bytes != nullptr && length > 0) {
                            loaded_payload.assign(static_cast<const char*>(bytes),
                                                  static_cast<std::size_t>(length));
                        }
                    }
                }
                if (!loaded_payload.empty()) {
                    try {
                        cached->second.units = nlohmann::json::parse(
                            extractor::claim_source_units(loaded_payload));
                    } catch (const std::exception&) {
                        cached->second.units = nullptr;
                    }
                }
            }
            if (loaded_payload.empty()) {
                ++rc.source_rejected;
                continue;
            }
            std::string text;
            if (!unit_text_from_units(cached->second.units, entry.clause_id, &text) || text.empty()) {
                ++rc.source_rejected;
                continue;
            }
            entry.text = std::move(text);

            // 时间与 provenance 以权威元数据为准（索引里没有这两列）；兼容缺 content_id 的 schema-40 只读库。
            sqlite3_stmt* raw = nullptr;
            const char* meta_sql = sum_has_content_id
                ? "SELECT observed_at, provenance, session_id, speaker,"
                  " audience_json, COALESCE(turn_index, -1), content_id"
                  " FROM source_unit_meta WHERE tenant_id = ?1 AND engram_ref = ?2"
                  "   AND clause_id = ?3"
                : "SELECT observed_at, provenance, session_id, speaker,"
                  " audience_json, COALESCE(turn_index, -1), ''"
                  " FROM source_unit_meta WHERE tenant_id = ?1 AND engram_ref = ?2"
                  "   AND clause_id = ?3";
            if (sqlite3_prepare_v2(db, meta_sql, -1, &raw, nullptr) != SQLITE_OK) {
                ++rc.source_rejected;
                continue;
            }
            StmtHandle handle(raw);
            bind_sv(handle.get(), 1, q.tenant_id);
            bind_sv(handle.get(), 2, entry.engram_ref);
            bind_sv(handle.get(), 3, entry.clause_id);
            if (sqlite3_step(handle.get()) != SQLITE_ROW) {
                ++rc.source_rejected;
                continue;
            }
            const auto text_col = [&](int column) {
                return persistence::detail::column_text_exact(handle.get(), column);
            };
            entry.observed_at = text_col(0);
            entry.provenance = text_col(1);
            const std::string meta_session = text_col(2);
            const std::string meta_speaker = text_col(3);
            if (entry.session_id.empty()) { entry.session_id = meta_session; }
            if (entry.speaker.empty())    { entry.speaker = meta_speaker; }
            std::string cid = text_col(6);
            if (cid.empty()) {
                const std::string audience_json = text_col(4);
                const std::int64_t turn_index = sqlite3_column_int64(handle.get(), 5);
                cid = legacy_raw_source_unit_content_id(
                    meta_session.empty() ? entry.session_id : meta_session,
                    turn_index,
                    meta_speaker.empty() ? entry.speaker : meta_speaker,
                    entry.text,
                    parse_audience_json(audience_json),
                    entry.observed_at,
                    entry.provenance);
            }
            entry.content_id = std::move(cid);
            if (entry.observed_at.empty()) {
                ++rc.source_no_time;   // 无时间不参与召回，也不渲染日期
            }
            verified.push_back(std::move(entry));
        }
        source_hits = std::move(verified);
        if (q.filter_source_by_tau && q.source_lane.has_value()) {
            const double tau = q.source_lane->tau_source;
            std::erase_if(source_hits, [tau](const SourceEntryOut& entry) {
                return entry.score < tau;
            });
        }
    }

    // mask 应用:在 fetch 阶段已前置过滤，不再积累/泄露不可见行的 masked count。
    rc.frontier_masked_count = 0;

    // ── 5. fuse:按 id 去重(保最高 base)→ Affect-aware rerank → 截断 k。──
    std::unordered_map<std::string, FetchedRow> dedup;
    for (auto& f : fetched) {
        auto it = dedup.find(f.row.id);
        if (it == dedup.end() || f.base > it->second.base)
            dedup[f.row.id] = std::move(f);
    }
    std::vector<RerankCandidate> cands;
    std::unordered_map<std::string, std::string> provenance_by_id;
    cands.reserve(dedup.size());
    for (auto& [id, f] : dedup) {
        provenance_by_id[id] = f.provenance;
        cands.push_back({std::move(f.row), f.base, f.salience, f.activation});
    }
    QuerierAffectState qa{};
    auto breakdown = rerank(cands, qa, effective_as_of);
    if(q.temporal_evidence) {
        auto request=*q.temporal_evidence;
        request.limit=std::min(request.limit,q.k);
        std::vector<TemporalEvidenceCandidate> visible_candidates;
        visible_candidates.reserve(cands.size());
        for(std::size_t i=0;i<cands.size();++i) { visible_candidates.push_back({cands[i].row,breakdown[i].final_score});
}
        temporal_view=select_temporal_evidence(visible_candidates,request);
        rc.temporal_evidence_json=temporal_evidence_json(*temporal_view);
        std::set<std::pair<std::string,std::string>> selected;
        for(const auto& ref:temporal_view->selected) selected.emplace(ref.tenant_id,ref.statement_id);
        std::vector<RerankCandidate> kept;
        std::vector<ScoreRow> kept_scores;
        for(std::size_t i=0;i<cands.size();++i) {
            if(selected.contains({cands[i].row.tenant_id,cands[i].row.id})) {
                kept.push_back(std::move(cands[i]));kept_scores.push_back(breakdown[i]);
            }
        }
        cands=std::move(kept);breakdown=std::move(kept_scores);
    }
    if (static_cast<int>(cands.size()) > q.k) {
        cands.resize(static_cast<std::size_t>(q.k));
        breakdown.resize(static_cast<std::size_t>(q.k));
    }
    // ── 5b. 两路 RRF 融合（§4.3）──────────────────────────────────────
    // 语句名次与原文名次各自 1..n；score = Σ 1/(60+rank)。用名次而不是分数，
    // 因为余弦与 final_score 不可直接比较。
    if (!source_hits.empty()) {
        std::ranges::sort(source_hits, [](const SourceEntryOut& lhs, const SourceEntryOut& rhs) {
            if (lhs.score != rhs.score) { return lhs.score > rhs.score; }
            // 同分按 identity 稳定排序，保证同名次结果可复现。
            if (lhs.engram_ref != rhs.engram_ref) { return lhs.engram_ref < rhs.engram_ref; }
            return lhs.clause_id < rhs.clause_id;
        });
        std::int64_t rank = 1;
        for (auto& hit : source_hits) {
            hit.rrf_rank = rank;
            hit.rrf_score = 1.0 / (static_cast<double>(kRrfK) + static_cast<double>(rank));
            ++rank;
        }
        std::int64_t stmt_rank = 1;
        for (auto& scored : breakdown) {
            scored.final_score +=
                1.0 / (static_cast<double>(kRrfK) + static_cast<double>(stmt_rank));
            ++stmt_rank;
        }
    }

    rc.score_breakdown = breakdown;
    rc.plan_steps.push_back({"fuse",
        "deduped=" + std::to_string(dedup.size()) +
        " returned<=" + std::to_string(q.k)});

    // ── 6. ground:承诺/冲突两集补查 + 共识集(已预查)记录。──────────────
    // 只收集对当前 perspective 可见且在 as_of 有效的声明/边，防止私有承诺或
    // 私密冲突边污染 todo= 计数、行标签或 unresolved_conflict 拒答判定。
    std::unordered_map<std::string, bool> ground_elig_cache;
    auto is_ground_statement_eligible = [&](const std::string& stmt_id) -> bool {
        if (stmt_id.empty()) {
            return false;
        }
        if (const auto cache_it = ground_elig_cache.find(stmt_id); cache_it != ground_elig_cache.end()) {
            return cache_it->second;
        }
        bool eligible = false;
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT id, tenant_id, holder_id, holder_perspective, subject_kind, "
                "subject_id, predicate, object_kind, object_value, canonical_object_hash, "
                "modality, polarity, confidence, observed_at, valid_from, valid_to, "
                "consolidation_state, review_status, evidence_json, affect_json, "
                "salience, activation, provenance, semantic_claim_json, source_spans_json, "
                "nesting_depth, COALESCE(perceived_by_json, '[]') "
                "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1",
                -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle handle(raw);
            bind_sv(handle.get(), 1, stmt_id);
            bind_sv(handle.get(), 2, q.tenant_id);
            if (sqlite3_step(handle.get()) == SQLITE_ROW) {
                const auto fetched_row = read_row(handle.get());
                const std::string pb_json = persistence::detail::column_text_exact(handle.get(), 26);
                const bool state_ok =
                    fetched_row.row.consolidation_state == "consolidated" ||
                    fetched_row.row.consolidation_state == "archived" ||
                    (q.include_volatile && fetched_row.row.consolidation_state == "volatile");
                const bool review_ok =
                    fetched_row.row.review_status != "rejected" &&
                    fetched_row.row.review_status != "pending_review";
                if (state_ok && review_ok &&
                    statement_active_at(fetched_row.row, effective_as_of) &&
                    !planner_evidence_erased(db, fetched_row.row.tenant_id, fetched_row.row.evidence_json) &&
                    claim_evidence_error(conn, fetched_row.row).empty()) {
                    bool non_empty_pb = false;
                    const bool in_pb = json_array_has_member_exact(pb_json, perspective, &non_empty_pb);
                    const bool owner_in_pb = json_array_has_member_exact(pb_json, fetched_row.row.holder_id);
                    if (!non_empty_pb || (in_pb && owner_in_pb)) {
                        if (fetched_row.row.holder_id == perspective && fetched_row.row.holder_id != q.tenant_id) {
                            eligible = true;
                        } else {
                            eligible = evidence_is_visible(fetched_row.row.evidence_json, get_perspective_visible());
                        }
                    }
                }
            }
        }
        ground_elig_cache.emplace(stmt_id, eligible);
        return eligible;
    };
    {
        sqlite3_stmt* raw = nullptr;
        const std::string cmt_sql =
            "SELECT c.stmt_id FROM commitments c WHERE c.tenant_id=?1 "
            "AND " + prospective::active_commitment_at_sql(db, "c", "?2");
        if (sqlite3_prepare_v2(db, cmt_sql.c_str(), -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle h(raw);
            bind_sv(h.get(), 1, q.tenant_id);
            bind_sv(h.get(), 2, effective_as_of);
            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                const std::string sid = persistence::detail::column_text_exact(h.get(), 0);
                if (is_ground_statement_eligible(sid)) {
                    pctx.todo_ids.insert(sid);
                }
            }
        }
    }
    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db,
            "SELECT src_id, dst_id FROM statement_edges WHERE tenant_id=?1 AND "
            "edge_kind='conflicts_with' "
            "AND (created_at IS NULL OR created_at = '' "
            "     OR (starling_ts_key(?2) IS NOT NULL AND starling_ts_key(created_at) IS NOT NULL "
            "         AND starling_ts_key(created_at) <= starling_ts_key(?2)))",
            -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle h(raw);
            bind_sv(h.get(), 1, q.tenant_id);
            bind_sv(h.get(), 2, effective_as_of);
            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                const std::string src_id = persistence::detail::column_text_exact(h.get(), 0);
                const std::string dst_id = persistence::detail::column_text_exact(h.get(), 1);
                if (is_ground_statement_eligible(src_id) && is_ground_statement_eligible(dst_id)) {
                    pctx.conflict_ids.insert(src_id);
                    pctx.conflict_ids.insert(dst_id);
                }
            }
        }
    }
    rc.plan_steps.push_back({"ground",
        "common=" + std::to_string(pctx.common_ids.size()) +
        " todo=" + std::to_string(pctx.todo_ids.size()) +
        " conflict=" + std::to_string(pctx.conflict_ids.size()),});

    // ── 7. abstain:四条件。──────────────────────────────────────────────
    // 原文侧的"有证据"判据是分数（§4.4）：取消低分保护会把 rank 1 当成
    // 必然相关。且必须**预算之后**判定——被字节预算截掉的不算证据。
    const double best_source_score = source_hits.empty()
        ? std::numeric_limits<double>::lowest()
        : source_hits.front().score;
    bool renderable_source_evidence = false;
    if (q.source_lane.has_value()) {
        std::size_t used_bytes = 0;
        for (const auto& cand : cands) {
            const auto label = classify_with_provenance(
                cand.row, pctx, provenance_by_id.at(cand.row.id));
            used_bytes += render_line(cand.row, label).size() + 1;
        }
        for (const auto& source : source_hits) {
            const std::size_t cost = render_source_line(source).size() + 1;
            if (source.score >= q.source_lane->tau_source
                && used_bytes + cost <= static_cast<std::size_t>(
                    q.source_lane->chunk_byte_budget)) {
                renderable_source_evidence = true;
                break;
            }
        }
    }
    const bool source_is_evidence = q.source_lane.has_value()
        && !source_hits.empty()
        && best_source_score >= q.source_lane->tau_source
        && renderable_source_evidence;

    AbstentionInput abstain_input;
    abstain_input.any_candidates = !cands.empty() || source_is_evidence;
    // 两路门槛分开：语句分数照旧交给 tau_recall；原文证据单独以 source_evidence
    // 传入。旧实现把两者合成一个 max_score，tau_source < tau_recall 时原文证据
    // 会被语句门槛误杀（阶段 A 冒烟发现）。
    abstain_input.max_score = breakdown.empty() ? 0.0 : breakdown.front().final_score;
    abstain_input.source_evidence = source_is_evidence;
    abstain_input.frontier_denied = false;
    if (!cands.empty()) {
        bool all_recanted = true;
        for (const auto& c : cands)
            if (!pctx.recanted_ids.contains(c.row.id)) { all_recanted = false; break; }
        abstain_input.only_recanted_evidence = all_recanted;
        abstain_input.unresolved_conflict = pctx.conflict_ids.contains(cands.front().row.id);
    }
    rc.abstention_reason = evaluate_abstention(abstain_input, q.abstention);
    rc.plan_steps.push_back({"abstain",
        rc.abstention_reason.empty() ? "pass" : rc.abstention_reason});

    // ── 输出组装 + sufficiency + projection lag + 中心化 emit。────────────
    if (!rc.abstention_reason.empty()) {
        out.abstained = true;
        out.context_pack = render_pack({}, rc.abstention_reason);
        if(temporal_view) { out.context_pack+="\n"+render_temporal_evidence(*temporal_view);
}
        rc.sufficiency_status = Sufficiency::ABSTAINED;
        rc.candidate_counts.returned = 0;
        return out;
    }
    std::vector<PackEntry> entries;
    for (std::size_t i = 0; i < cands.size(); ++i) {
        auto& cand = cands.at(i);
        const auto label = classify_with_provenance(
            cand.row, pctx, provenance_by_id.at(cand.row.id));
        entries.push_back(PackEntry{.label = label,
                                    .statement_id = cand.row.id,
                                    .line = render_line(cand.row, label),});
        if (cand.row.review_status == "review_requested") {
            rc.review_requested_ids.push_back(cand.row.id);
        }
        record_claim_link(conn, rc, cand.row);
        out.entries.push_back(PlannerEntryOut{.row = std::move(cand.row),
                                              .score = breakdown.at(i).final_score,
                                              .label = label,});
    }

    // 原文行：与语句行按融合分交错，共用同一个字节预算（§4.3）。预算按整行
    // 截断——半行原文比没有原文更糟。
    if (!source_hits.empty()) {
        struct RenderedSource { SourceEntryOut entry; std::string line; };
        std::vector<RenderedSource> rendered;
        rendered.reserve(source_hits.size());
        for (auto& hit : source_hits) {
            // 先渲染再移动：聚合初始化的求值顺序未定义，写成
            // {std::move(hit), render_source_line(hit)} 会在移动之后才读 hit，
            // 渲染出空行（并让预算判断把整行误当成 0 字节）。
            std::string line = render_source_line(hit);
            rendered.push_back(RenderedSource{.entry = std::move(hit), .line = std::move(line)});
        }
        std::ranges::sort(rendered, [](const RenderedSource& lhs, const RenderedSource& rhs) {
            if (lhs.entry.rrf_score != rhs.entry.rrf_score) {
                return lhs.entry.rrf_score > rhs.entry.rrf_score;
            }
            if (lhs.entry.engram_ref != rhs.entry.engram_ref) {
                return lhs.entry.engram_ref < rhs.entry.engram_ref;
            }
            return lhs.entry.clause_id < rhs.entry.clause_id;
        });
        std::size_t used_bytes = 0;
        for (const auto& entry : entries) { used_bytes += entry.line.size() + 1; }
        for (auto& item : rendered) {
            const std::size_t cost = item.line.size() + 1;
            if (q.source_lane.has_value()
                && used_bytes + cost > static_cast<std::size_t>(q.source_lane->chunk_byte_budget)) {
                ++rc.source_truncated;
                continue;
            }
            used_bytes += cost;
            entries.push_back(PackEntry{.label = ContextPackLabel::SOURCE,
                                        .statement_id = item.entry.engram_ref,
                                        .line = item.line,});
            out.source_entries.push_back(std::move(item.entry));
        }
        rc.source_selected = static_cast<std::int64_t>(out.source_entries.size());
    }
    out.context_pack = render_pack(entries, "");
    if(temporal_view) { out.context_pack+="\n"+render_temporal_evidence(*temporal_view);
}
    rc.candidate_counts.returned = static_cast<std::int64_t>(out.entries.size());
    rc.sufficiency_status = (out.entries.empty() && out.source_entries.empty()) ? Sufficiency::MISSING_INFO
                                                : Sufficiency::SUFFICIENT;
    if(temporal_view && !temporal_view->sufficient) { rc.sufficiency_status=Sufficiency::MISSING_INFO;
}
    {   // projection lag:outbox 头 − 最慢 checkpoint(无消费者按 0)。
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db,
            "SELECT COALESCE((SELECT MAX(outbox_sequence) FROM bus_events),0) - "
            "COALESCE((SELECT MIN(last_dispatched_sequence) FROM consumer_checkpoints),"
            "(SELECT COALESCE(MAX(outbox_sequence),0) FROM bus_events))",
            -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle stmt(raw);
            if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                rc.projection_lag_events = sqlite3_column_int64(stmt.get(), 0);
}
        }
    }
    // fire-and-forget recalled emit(键公式与 basic_retriever 一致;失败仅
    // stderr,不上抛——读副作用契约)。
    try {
        persistence::TransactionGuard tx(conn);
        bus::OutboxWriter w(conn);
        const auto now = std::chrono::system_clock::now();
        const std::string bucket =
            bus::compute_window_bucket("statement.recalled", now);
        for (const auto& e : out.entries) {
            bus::BusEvent ev;
            ev.tenant_id    = q.tenant_id;
            ev.event_type   = "statement.recalled";
            ev.primary_id   = e.row.id;
            ev.aggregate_id = e.row.id;
            ev.payload_json = nlohmann::json{
                {"statement_id", e.row.id},
                {"querier", q.querier},
                {"perspective", perspective},
                {"intent", rc.intent_name},
                {"query_id", q.query_id},
            }.dump();
            ev.version = "v1";
            ev.idempotency_key = bus::compute_idempotency_key(
                "statement.recalled", e.row.id, e.row.id, q.query_id, bucket);
            try {
                w.append(ev);
                rc.emitted_events.push_back(ev.event_id);
            } catch (const persistence::SqliteError& err) {
                if (err.code() != SQLITE_CONSTRAINT_UNIQUE) throw;  // 2s 窗口去重
            }
        }
        tx.commit();
    } catch (const std::exception& e) {
        std::fprintf(stderr,
            "retrieval_planner: recalled emit failed for query_id=%s: %s\n",
            q.query_id.c_str(), e.what());
    }
    return out;
}

}  // namespace starling::retrieval
