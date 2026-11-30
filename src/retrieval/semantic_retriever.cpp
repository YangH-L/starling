#include "starling/retrieval/semantic_retriever.hpp"
#include "starling/retrieval/claim_evidence.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/security/reader_policy.hpp"
#include "starling/store/sqlite_meta_store.hpp"

namespace starling::retrieval {

SemanticResult SemanticRetriever::vector_recall(persistence::Connection& conn,
                                                 const SemanticRetrieverParams& params) {
    // Step 1: embed the query text. An embedder failure (network error,
    // permanent 4xx, missing backend) must DEGRADE, not fail the recall:
    // vector-layer spec "DEGRADED 行为" — vector_recall returns an empty
    // degraded=true result while basic_retrieve and all writes stay normal.
    // Catches std::exception because the embedding adapter raises both
    // EmbeddingError (retryable) and std::runtime_error (permanent).
    embedding::EmbeddingResult er;
    try {
        er = embedder_.embed(params.query_text);
    } catch (const std::exception&) {
        SemanticResult degraded;
        degraded.degraded = true;
        return degraded;
    }
    const auto& q = er.vector;

    // Step 2: build SearchScope — privacy predicates are enforced inside search_topk.
    vector::SearchScope scope;
    scope.tenant_id = params.tenant_id;
    scope.holder_id = params.holder_id.empty()
                          ? std::nullopt
                          : std::optional<std::string>(params.holder_id);
    scope.holder_perspective = params.holder_perspective.empty()
                                   ? std::nullopt
                                   : std::optional<std::string>(params.holder_perspective);
    scope.visible_only = true;  // privacy-first: NEVER widen
    // include_volatile 只放宽巩固状态(volatile 是巩固状态,不是隐私状态);
    // 上面的 holder/perspective 与 review 守卫照旧,不受它影响。
    scope.include_volatile = params.include_volatile;

    const bool enforce_policy = params.enforce_reader_policy || !params.audience_parties.empty();
    std::optional<security::ReaderPolicy> policy;
    if (enforce_policy) {
        security::Readers effective_audience = params.audience_parties;
        if (!params.holder_id.empty()) {
            effective_audience.push_back(params.holder_id);
        }
        if (effective_audience.empty()) {
            SemanticResult empty;
            empty.degraded = false;
            empty.receipt.trace_id = params.trace_id;
            empty.receipt.query_id = params.query_id;
            empty.receipt.sufficiency_status = Sufficiency::MISSING_INFO;
            return empty;
        }
        const std::string as_of = params.as_of_iso8601.empty()
            ? security::utc_now()
            : params.as_of_iso8601;
        policy.emplace(conn, params.tenant_id, std::move(effective_audience), as_of);
    }

    // Step 3 & 4: top-k search with iterative over-fetch when ReaderPolicy is active
    // so unauthorized high-scoring statements never starve authorized hits and never
    // leak into claim_exclusions or fetched counts.
    store::SqliteMetaStore meta(conn);
    const std::vector<std::string> states =
        params.include_volatile
            ? std::vector<std::string>{"volatile", "consolidated", "archived"}
            : std::vector<std::string>{};   // 空 = MetaStore 默认 {consolidated,archived}
    SemanticResult result;
    result.degraded = false;
    result.receipt.trace_id = params.trace_id;
    result.receipt.query_id = params.query_id;

    if (params.k <= 0) {
        result.receipt.sufficiency_status = Sufficiency::MISSING_INFO;
        return result;
    }

    std::unordered_set<std::string> seen_ids;
    int want = params.k;
    constexpr int kMaxOverfetch = 100000;
    while (static_cast<int>(result.rows.size()) < params.k) {
        auto scored = index_.search_topk(conn, q, want, scope);
        for (const auto& scored_row : scored) {
            if (static_cast<int>(result.rows.size()) >= params.k) {
                break;
            }
            if (!seen_ids.insert(scored_row.stmt_id).second) {
                continue;
            }
            if (policy && !policy->statement(scored_row.stmt_id, params.historical,
                                             params.bound_statements_by_as_of)) {
                continue;
            }
            store::StatementFilter statement_filter;
            statement_filter.tenant_id = params.tenant_id;
            statement_filter.id_in = {scored_row.stmt_id};
            statement_filter.consolidation_states = states;
            const auto rows = meta.query_statements(statement_filter);
            if (rows.empty()) {
                continue;
            }
            ++result.receipt.candidate_counts.fetched;
            const auto reason = claim_evidence_error(conn, rows.front());
            if (!reason.empty()) {
                record_claim_exclusion(result.receipt, rows.front().tenant_id, rows.front().id, reason);
                continue;
            }
            record_claim_link(conn, result.receipt, rows.front());
            result.rows.push_back(SemanticScored{rows.front(), scored_row.score});
        }
        if (!policy || static_cast<int>(scored.size()) < want || want >= kMaxOverfetch) {
            break;
        }
        want = std::min(kMaxOverfetch, want > kMaxOverfetch / 2 ? kMaxOverfetch : want * 2);
    }
    result.receipt.candidate_counts.returned = static_cast<std::int64_t>(result.rows.size());
    result.receipt.sufficiency_status = result.rows.empty() ? Sufficiency::MISSING_INFO : Sufficiency::SUFFICIENT;
    // search_topk already returns results in descending-score order.
    return result;
}

}  // namespace starling::retrieval
