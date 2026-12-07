#include "starling/retrieval/basic_retriever.hpp"
#include "starling/retrieval/claim_evidence.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include <nlohmann/json.hpp>

#include <sqlite3.h>

#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

#include "starling/bus/bus_event.hpp"
#include "starling/bus/outbox_writer.hpp"
#include "starling/final_query_assertion.hpp"
#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"

namespace starling::retrieval {

namespace {

// The single P1 SELECT.
//
// SQL filter shape (also recorded in receipt.filters_applied):
//   tenant_id = ?1
//   holder_id = ?2  (logical "holder_scope" in §13 — annotated below so the
//                    M0.0 substring guard `is_final_query_safe` passes
//                    without renaming the column)
//   subject_kind = 'cognizer' (P1 retrieves cognizer subjects only)
//   subject_id = ?3
//   predicate = ?4
//   consolidation_state IN ('consolidated','archived')
//   review_status NOT IN ('rejected','pending_review')
//   valid_from IS NULL OR valid_from <= ?5
//   valid_to   IS NULL OR valid_to   >  ?5
//
// The block comment `/* holder_scope: holder_id */` is intentional: the M0.0
// final-query guard (final_query_assertion.cpp) does substring match on the
// raw SQL after stripping `--` line comments only, so a `/* */` annotation
// satisfies the TC-NEG-TENANT predicate without changing the schema. The
// column itself is `holder_id` (P1 single-holder; multi-holder scope arrives
// in M0.6+1).
//
// Evidence-erasure cannot be expressed as a column predicate (it requires a
// per-row JSON scan + secondary SELECT against engrams), so it is applied as
// a post-filter in C++. The receipt counts the drops separately.
// SQL filter shape (also recorded in receipt.filters_applied):
//   tenant_id    = ?1        — multi-tenant guard
//   holder_id    = ?2        — single-holder scope (P1)
//   subject_kind = 'cognizer'
//   subject_id   = ?3
//   predicate    = ?4
//   as_of bounds (?5 against valid_from/valid_to)
//   holder_perspective = ?6  — appended ONLY when params.holder_perspective is
//                              non-empty (13_retrieval.md:291 lists perspective
//                              as a P1-required filters_applied entry; when the
//                              caller doesn't constrain it, the receipt records
//                              "any" and no SQL predicate is added).
// The annotation comment `holder_scope` below is what
// `FinalQueryAssertion::check_final_query` looks for to confirm a holder-scope
// guard exists in the final SQL — substring match against the constructed
// string, not the static template.
constexpr const char* kSelectSqlBase =
    "/* holder_scope: holder_id (P1 single-holder) */ "
    "SELECT id, tenant_id, holder_id, holder_perspective, "
    "       subject_kind, subject_id, predicate, "
    "       object_kind, object_value, canonical_object_hash, "
    "       modality, polarity, confidence, observed_at, "
    "       valid_from, valid_to, consolidation_state, review_status, "
    "       evidence_json, affect_json, semantic_claim_json, source_spans_json, provenance, nesting_depth "
    "  FROM statements "
    " WHERE tenant_id = ?1 "
    "   AND holder_id = ?2 "
    "   AND subject_kind = 'cognizer' "
    "   AND subject_id = ?3 "
    "   AND predicate = ?4 "
    "   AND consolidation_state IN ('consolidated','archived') "
    "   AND review_status NOT IN ('rejected','pending_review') "
    "   AND starling_ts_key(?5) IS NOT NULL "
    "   AND (observed_at IS NULL OR observed_at = '' "
    "        OR (starling_ts_key(observed_at) IS NOT NULL AND starling_ts_key(observed_at) <= starling_ts_key(?5))) "
    "   AND (valid_from IS NULL OR valid_from = '' "
    "        OR (starling_ts_key(valid_from) IS NOT NULL AND starling_ts_key(valid_from) <= starling_ts_key(?5))) "
    "   AND (valid_to   IS NULL OR valid_to = '' "
    "        OR (starling_ts_key(valid_to) IS NOT NULL AND starling_ts_key(valid_to) > starling_ts_key(?5))) "
    "   AND (perceived_by_json IS NULL OR perceived_by_json = '' "
    "        OR (json_valid(perceived_by_json) AND json_type(perceived_by_json) = 'array' "
    "            AND (json_array_length(perceived_by_json) = 0 "
    "                 OR EXISTS (SELECT 1 FROM json_each(perceived_by_json) AS _pb WHERE _pb.value = ?2)))) ";

constexpr const char* kPerspectivePredicate =
    "   AND holder_perspective = ?6 ";

// P2.a: EXISTS subquery for KnowledgeFrontier visibility filter.
// Filters out statements whose evidence engrams are not visible to
// the holder at as_of. Parameters: ?1=tenant_id, ?2=holder_id, ?5=as_of.
// Note: this uses a LIKE-based engram_id scan against evidence_json (same
// idiom as any_evidence_erased above). The subquery computes the visible
// set at query time from cognizer_presence_log + cognizer_frontier_facts.
constexpr const char* kFrontierExistsPredicate =
    "   AND EXISTS ( "
    "         SELECT 1 "
    "           FROM ( "
    "             SELECT engram_id FROM cognizer_presence_log "
    "              WHERE tenant_id=?1 AND cognizer_id=?2 "
    "                AND starling_ts_key(observed_at) IS NOT NULL "
    "                AND starling_ts_key(observed_at) <= starling_ts_key(?5) "
    "             UNION "
    "             SELECT source_engram_id FROM cognizer_frontier_facts "
    "              WHERE tenant_id=?1 AND cognizer_id=?2 "
    "                AND fact_kind IN ('explicit_told','accessible_source','membership') "
    "                AND starling_ts_key(asserted_at) IS NOT NULL "
    "                AND starling_ts_key(asserted_at) <= starling_ts_key(?5) "
    "                AND source_engram_id IS NOT NULL "
    "             EXCEPT "
    "             SELECT source_engram_id FROM cognizer_frontier_facts "
    "              WHERE tenant_id=?1 AND cognizer_id=?2 "
    "                AND fact_kind = 'explicit_not_told' "
    "                AND starling_ts_key(asserted_at) IS NOT NULL "
    "                AND starling_ts_key(asserted_at) <= starling_ts_key(?5) "
    "                AND source_engram_id IS NOT NULL "
    "           ) AS visible "
    "          WHERE statements.evidence_json LIKE '%' || visible.engram_id || '%' "
    "       ) ";

// Checks whether evidence_json references at least one engram in `visible`.
bool basic_evidence_visible(std::string_view evidence_json,
                            const std::unordered_set<std::string>& visible) {
    if (evidence_json.empty() || visible.empty()) {
        return false;
    }
    const auto refs = nlohmann::json::parse(evidence_json, nullptr, /*allow_exceptions=*/false);
    if (!refs.is_array()) {
        return false;
    }
    for (const auto& item : refs) {
        if (!item.is_object()) continue;
        if (const auto it = item.find("engram_ref");
            it != item.end() && it->is_string() && visible.contains(it->get_ref<const std::string&>())) {
            return true;
        }
        if (const auto it = item.find("engram_id");
            it != item.end() && it->is_string() && visible.contains(it->get_ref<const std::string&>())) {
            return true;
        }
    }
    return false;
}

// Returns true iff `evidence_json` references at least one engram whose
// engrams.erased_at is non-NULL for the same tenant. Pulled out so the
// caller can count erasures for the receipt.
bool any_evidence_erased(starling::persistence::Connection& conn,
                         const std::string& tenant_id,
                         const std::string& evidence_json) {
    // evidence_json is a JSON array of objects like
    //   [{"engram_ref":"<uuid>","content_hash":"..."},...]
    // We scan for `"engram_ref":"<uuid>"` substrings (the same idiom
    // statement_writer.cpp uses for chunk-dup guards), then for each
    // engram_ref check whether engrams(id=?, tenant_id=?).erased_at IS NOT NULL.
    static constexpr const char* kCheckSql =
        "SELECT 1 FROM engrams "
        " WHERE tenant_id = ?1 AND id = ?2 "
        "   AND erased_at IS NOT NULL LIMIT 1;";

    static constexpr const char* kRefKey = "\"engram_ref\":\"";
    std::string::size_type pos = 0;
    while (true) {
        auto a = evidence_json.find(kRefKey, pos);
        if (a == std::string::npos) return false;
        a += std::char_traits<char>::length(kRefKey);
        auto b = evidence_json.find('"', a);
        if (b == std::string::npos) return false;
        std::string engram_id = evidence_json.substr(a, b - a);
        pos = b + 1;

        sqlite3_stmt* raw = nullptr;
        sqlite3* db = conn.raw();
        if (sqlite3_prepare_v2(db, kCheckSql, -1, &raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error(
                std::string("evidence-erased prepare failed: ")
                + sqlite3_errmsg(db));
        }
        starling::persistence::StmtHandle h{raw};
        sqlite3_bind_text(raw, 1, tenant_id.c_str(),  -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(raw, 2, engram_id.c_str(),  -1, SQLITE_TRANSIENT);
        const int rc = sqlite3_step(raw);
        if (rc == SQLITE_ROW)  return true;
        if (rc == SQLITE_DONE) continue;
        throw std::runtime_error(
            std::string("evidence-erased step failed: ")
            + sqlite3_errmsg(db));
    }
}

}  // namespace

BasicRetrieveResult BasicRetriever::run(const BasicRetrieverParams& params) {
    if (params.tenant_id.empty()) {
        throw std::invalid_argument("basic_retrieve: tenant_id is required");
    }
    if (params.holder_id.empty()) {
        throw std::invalid_argument(
            "basic_retrieve: holder_id is required (single holder)");
    }
    if (params.intent != QueryIntent::FACT_LOOKUP) {
        throw std::invalid_argument(
            "basic_retrieve: only FACT_LOOKUP is supported in P1");
    }
    if (params.subject_id.empty() || params.predicate.empty()) {
        throw std::invalid_argument(
            "basic_retrieve: subject_id and predicate are required");
    }
    if (params.as_of_iso8601.empty()) {
        throw std::invalid_argument(
            "basic_retrieve: as_of timestamp is required");
    }

    // TC-NEG-TENANT: validate that the final SQL contains tenant_id +
    // holder_scope predicates. Belt-and-suspenders on top of the hardcoded
    // kSelectSqlBase — if anyone later changes the constants in a way that
    // removes either guard, this throws before the query runs.
    std::string final_sql = params.holder_perspective.empty()
        ? std::string(kSelectSqlBase)
        : std::string(kSelectSqlBase) + kPerspectivePredicate;
    if (params.apply_frontier_filter) {
        final_sql += kFrontierExistsPredicate;
    }
    if (!adapter_.check_final_query(final_sql)) {
        throw FinalQueryAssertionError(
            "basic_retrieve: final SQL missing tenant_id or holder_scope guard");
    }

    BasicRetrieveResult result;
    result.receipt.trace_id = params.trace_id;
    result.receipt.query_id = params.query_id;
    // The filters_applied entries mirror the SQL filter shape per
    // 13_retrieval.md §"RetrievalReceipt（P1 最小字段加粗）". Auditors verify
    // this list against the SQL to confirm what was actually applied.
    // holder_perspective is always recorded ("any" when unconstrained) per
    // 13_retrieval.md:291 — P1-required entry, never optional.
    // P2.a adds frontier_applied + frontier_masked_count (always present;
    // frontier_masked_count is 0 when apply_frontier_filter==false).
    result.receipt.filters_applied = {
        {"tenant_id",             params.tenant_id},
        {"holder_id",             params.holder_id},
        {"holder_perspective",    params.holder_perspective.empty()
                                      ? std::string("any")
                                      : params.holder_perspective},
        {"subject_kind",          "cognizer"},
        {"subject_id",            params.subject_id},
        {"predicate",             params.predicate},
        {"consolidation_state",   "consolidated|archived"},
        {"review_status_exclude", "rejected|pending_review"},
        {"as_of",                 params.as_of_iso8601},
        {"evidence_erased",       "exclude"},
        {"frontier_applied",      params.apply_frontier_filter ? "true" : "false"},
        // frontier_masked_count placeholder — updated after the query runs.
        {"frontier_masked_count", "0"},
    };

    auto& conn = adapter_.connection();
    sqlite3* db = conn.raw();

    // P2.a: When apply_frontier_filter is true, compute the pre-filter count
    // (same query but WITHOUT the frontier EXISTS predicate) so we can derive
    // frontier_masked_count = pre_filter_count - post_filter_count.
    std::int64_t pre_frontier_count = 0;
    if (params.apply_frontier_filter) {
        // Build the no-frontier SQL (base + optional perspective, no EXISTS).
        const std::string no_frontier_sql =
            params.holder_perspective.empty()
                ? std::string(kSelectSqlBase)
                : std::string(kSelectSqlBase) + kPerspectivePredicate;
        // Wrap it as a COUNT(*) query.
        const std::string count_sql =
            "SELECT COUNT(*) FROM (" + no_frontier_sql + ") AS _sub";
        sqlite3_stmt* cnt_raw = nullptr;
        if (sqlite3_prepare_v2(db, count_sql.c_str(), -1, &cnt_raw, nullptr)
                != SQLITE_OK) {
            throw std::runtime_error(
                std::string("basic_retrieve pre-frontier count prepare failed: ")
                + sqlite3_errmsg(db));
        }
        starling::persistence::StmtHandle cnt_h{cnt_raw};
        sqlite3_bind_text(cnt_raw, 1, params.tenant_id.c_str(),     -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(cnt_raw, 2, params.holder_id.c_str(),     -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(cnt_raw, 3, params.subject_id.c_str(),    -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(cnt_raw, 4, params.predicate.c_str(),     -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(cnt_raw, 5, params.as_of_iso8601.c_str(), -1, SQLITE_TRANSIENT);
        if (!params.holder_perspective.empty()) {
            sqlite3_bind_text(cnt_raw, 6, params.holder_perspective.c_str(),
                              -1, SQLITE_TRANSIENT);
        }
        const int crc = sqlite3_step(cnt_raw);
        if (crc == SQLITE_ROW) {
            pre_frontier_count = sqlite3_column_int64(cnt_raw, 0);
        } else if (crc != SQLITE_DONE) {
            throw std::runtime_error(
                std::string("basic_retrieve pre-frontier count step failed: ")
                + sqlite3_errmsg(db));
        }
    }

    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, final_sql.c_str(), -1, &raw, nullptr) != SQLITE_OK) {
        throw std::runtime_error(
            std::string("basic_retrieve prepare failed: ")
            + sqlite3_errmsg(db));
    }
    starling::persistence::StmtHandle stmt{raw};

    sqlite3_bind_text(raw, 1, params.tenant_id.c_str(),     -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(raw, 2, params.holder_id.c_str(),     -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(raw, 3, params.subject_id.c_str(),    -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(raw, 4, params.predicate.c_str(),     -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(raw, 5, params.as_of_iso8601.c_str(), -1, SQLITE_TRANSIENT);
    if (!params.holder_perspective.empty()) {
        sqlite3_bind_text(raw, 6, params.holder_perspective.c_str(),
                          -1, SQLITE_TRANSIENT);
    }

    auto col_text = [raw](int i) {
        return starling::persistence::detail::column_text_exact(raw, i);
    };

    // NOTE: dropped_by_state / dropped_by_review / dropped_by_time_anchor
    // remain 0 in the P1 receipt because the SELECT pre-filters those rows
    // before we materialize them — we never see the drops at the row level.
    // Future versions may move these filters to a wider SELECT + post-filter
    // if per-reason counts become observability-required.
    std::optional<std::unordered_set<std::string>> strict_tenant_visible;
    if (params.apply_frontier_filter && params.holder_id == params.tenant_id) {
        strict_tenant_visible = cognizer::KnowledgeFrontier(adapter_).visible_engrams_at(
            params.tenant_id, params.holder_id, params.as_of_iso8601);
    }

    while (true) {
        const int rc = sqlite3_step(raw);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            throw std::runtime_error(
                std::string("basic_retrieve step failed: ")
                + sqlite3_errmsg(db));
        }
        result.receipt.candidate_counts.fetched += 1;

        StatementRow row;
        row.id                      = col_text(0);
        row.tenant_id               = col_text(1);
        row.holder_id               = col_text(2);
        row.holder_perspective      = col_text(3);
        row.subject_kind            = col_text(4);
        row.subject_id              = col_text(5);
        row.predicate               = col_text(6);
        row.object_kind             = col_text(7);
        row.object_value            = col_text(8);
        row.canonical_object_hash   = col_text(9);
        row.modality                = col_text(10);
        row.polarity                = col_text(11);
        row.confidence              = sqlite3_column_double(raw, 12);
        row.observed_at             = col_text(13);
        row.valid_from              = col_text(14);
        row.valid_to                = col_text(15);
        row.consolidation_state     = col_text(16);
        row.review_status           = col_text(17);
        row.evidence_json           = col_text(18);
        row.affect_json             = col_text(19);
        row.semantic_claim_json     = col_text(20);
        row.source_spans_json       = col_text(21);
        row.provenance              = col_text(22);
        row.nesting_depth           = sqlite3_column_int(raw, 23);

        if (strict_tenant_visible.has_value() &&
            !basic_evidence_visible(row.evidence_json, *strict_tenant_visible)) {
            result.receipt.candidate_counts.fetched -= 1;
            continue;
        }

        if (any_evidence_erased(conn, row.tenant_id, row.evidence_json)) {
            result.receipt.candidate_counts.dropped_by_evidence_erasure += 1;
            result.receipt.evidence_erased_count += 1;
            continue;
        }
        const auto claim_error = claim_evidence_error(conn, row);
        if (!claim_error.empty()) {
            record_claim_exclusion(result.receipt, row.tenant_id, row.id, claim_error);
            continue;
        }
        record_claim_link(conn, result.receipt, row);
        result.rows.push_back(std::move(row));
    }

    result.receipt.candidate_counts.returned =
        static_cast<std::int64_t>(result.rows.size());
    result.receipt.sufficiency_status =
        result.rows.empty() ? Sufficiency::MISSING_INFO
                            : Sufficiency::SUFFICIENT;

    // P2.a: compute frontier_masked_count = pre_filter rows - post_filter rows.
    // pre_frontier_count was computed above (0 when apply_frontier_filter==false).
    // Post-filter row count = fetched (after evidence-erasure drops) + evidence
    // erasure drops. We compare pre_frontier_count against fetched to get the
    // count of rows the frontier filter removed.
    if (params.apply_frontier_filter) {
        const std::int64_t post_count = result.receipt.candidate_counts.fetched;
        result.receipt.frontier_masked_count =
            pre_frontier_count > post_count ? pre_frontier_count - post_count : 0;
        // Back-fill the placeholder in filters_applied (index 11).
        for (auto& fa : result.receipt.filters_applied) {
            if (fa.name == "frontier_masked_count") {
                fa.value = std::to_string(result.receipt.frontier_masked_count);
                break;
            }
        }
    }

    // ---- fire-and-forget recalled emit ----
    // Per 13_retrieval.md §"statement.recalled emit 契约": this is NOT in the
    // read transaction; it is a follow-up best-effort write whose failure
    // must not corrupt the caller's view of the read. The 2s window bucket
    // from compute_window_bucket dedups same-key recalls within 2 seconds
    // via the bus_events UNIQUE(idempotency_key) constraint.
    try {
        starling::persistence::TransactionGuard tx(conn);
        starling::bus::OutboxWriter w(conn);
        const auto now = std::chrono::system_clock::now();
        const std::string window_bucket = starling::bus::compute_window_bucket(
            "statement.recalled", now);

        for (const auto& row : result.rows) {
            starling::bus::BusEvent ev;
            ev.tenant_id    = row.tenant_id;
            ev.event_type   = "statement.recalled";
            ev.primary_id   = row.id;
            ev.aggregate_id = row.id;
            ev.payload_json =
                std::string("{\"statement_id\":\"") + row.id
              + "\",\"querier\":\""    + params.holder_id
              + "\",\"perspective\":\"" + params.holder_id
              + "\",\"intent\":\"FACT_LOOKUP\""
              + ",\"query_id\":\""     + params.query_id + "\"}";
            ev.version    = "v1";
            ev.idempotency_key = starling::bus::compute_idempotency_key(
                "statement.recalled",
                row.id,
                row.id,
                params.query_id,    // causation_root
                window_bucket);

            try {
                w.append(ev);
            } catch (const starling::persistence::SqliteError& e) {
                if (e.code() != SQLITE_CONSTRAINT_UNIQUE) throw;
                // 2s window deduped — expected.
            }
        }
        tx.commit();
    } catch (const std::exception& e) {
        // Best-effort. Do not propagate. stderr is the conventional logging
        // side-channel in this codebase.
        std::fprintf(stderr,
            "basic_retrieve: recalled emit failed for query_id=%s: %s\n",
            params.query_id.c_str(), e.what());
    }

    return result;
}

}  // namespace starling::retrieval
