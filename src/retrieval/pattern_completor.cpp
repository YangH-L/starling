#include "starling/retrieval/pattern_completor.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/retrieval/claim_evidence.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/store/sqlite_meta_store.hpp"

namespace starling::retrieval {

namespace {
using starling::persistence::detail::make_sqlite_error;
using starling::persistence::StmtHandle;

// per-kind 乘子;P2.d 全部传播边默认 1.0(MAY_OVERLAP_WITH 用存储余弦权)。
double kind_multiplier(const std::string& /*kind*/) { return 1.0; }

// edge_weight = kind_multiplier × clamp(stored_weight, 0, 1)。
double edge_weight(const std::string& kind, double stored_weight) {
    double w = stored_weight;
    if (w < 0.0) { w = 0.0;
}
    if (w > 1.0) { w = 1.0;
}
    return kind_multiplier(kind) * w;
}

// frontier id 集合 → JSON 数组字面量。statement id 为 UUID(无引号/反斜杠),手工拼安全。
std::string build_frontier_json(const std::unordered_map<std::string, double>& activation) {
    std::string s = "[";
    bool first = true;
    for (const auto& kv : activation) {
        if (!first) s += ",";
        s += "\"" + kv.first + "\"";
        first = false;
    }
    s += "]";
    return s;
}

struct EdgeHit { std::string src_id, target_id, edge_kind; double weight; };

// 每跳边扩展:前向(前沿作 src,target=dst,所有传播边) + 对称反向(前沿作 dst,
// target=src,仅 MAY_OVERLAP_WITH)。scope 谓词逐字对齐 search_topk,隐私永不放宽。
std::vector<EdgeHit> expand(persistence::Connection& conn,
                            const std::string& frontier_json,
                            const PatternCompletionParams& p) {
    const char* sql =
        "SELECT f.value AS src_id, e.dst_id AS target_id, e.edge_kind, e.weight"
        "  FROM json_each(?1) f"
        "  JOIN statement_edges e ON e.tenant_id = ?2 AND e.src_id = f.value"
        "  JOIN statements s ON s.id = e.dst_id AND s.tenant_id = e.tenant_id"
        " WHERE e.edge_kind IN ('MAY_OVERLAP_WITH','derived_from','evidence',"
        "                       'OBSERVED_BY','SHARED_GROUND')"
        "   AND (?3 = '' OR s.holder_id = ?3)"
        "   AND (?4 = '' OR s.holder_perspective = ?4)"
        "   AND (?3 = '' OR s.perceived_by_json IS NULL OR s.perceived_by_json = ''"
        "        OR (json_valid(s.perceived_by_json) AND json_type(s.perceived_by_json) = 'array'"
        "            AND (json_array_length(s.perceived_by_json) = 0"
        "                 OR EXISTS (SELECT 1 FROM json_each(s.perceived_by_json) AS _pb WHERE _pb.value = ?3))))"
        "   AND s.consolidation_state IN ('consolidated','archived')"
        "   AND s.review_status NOT IN ('rejected','pending_review')"
        " UNION ALL "
        "SELECT f.value AS src_id, e.src_id AS target_id, e.edge_kind, e.weight"
        "  FROM json_each(?1) f"
        "  JOIN statement_edges e ON e.tenant_id = ?2 AND e.dst_id = f.value"
        "  JOIN statements s ON s.id = e.src_id AND s.tenant_id = e.tenant_id"
        " WHERE e.edge_kind IN ('MAY_OVERLAP_WITH')"
        "   AND (?3 = '' OR s.holder_id = ?3)"
        "   AND (?4 = '' OR s.holder_perspective = ?4)"
        "   AND (?3 = '' OR s.perceived_by_json IS NULL OR s.perceived_by_json = ''"
        "        OR (json_valid(s.perceived_by_json) AND json_type(s.perceived_by_json) = 'array'"
        "            AND (json_array_length(s.perceived_by_json) = 0"
        "                 OR EXISTS (SELECT 1 FROM json_each(s.perceived_by_json) AS _pb WHERE _pb.value = ?3))))"
        "   AND s.consolidation_state IN ('consolidated','archived')"
        "   AND s.review_status NOT IN ('rejected','pending_review')";
    sqlite3* db = conn.raw();
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(db, "PatternCompletor::expand prepare");
    }
    StmtHandle h{raw};
    persistence::detail::bind_sv(raw, 1, frontier_json);
    persistence::detail::bind_sv(raw, 2, p.tenant_id);
    persistence::detail::bind_sv(raw, 3, p.holder_id);
    persistence::detail::bind_sv(raw, 4, p.holder_perspective);

    std::vector<EdgeHit> hits;
    while (sqlite3_step(raw) == SQLITE_ROW) {
        hits.push_back(EdgeHit{
            persistence::detail::column_text_exact(raw, 0),
            persistence::detail::column_text_exact(raw, 1),
            persistence::detail::column_text_exact(raw, 2),
            sqlite3_column_double(raw, 3)});
    }
    return hits;
}

bool is_desire_or_preference_row(const StatementRow& row) {
    auto lower = [](std::string_view text) {
        std::string out(text);
        for (char& chr : out) {
            chr = static_cast<char>(std::tolower(static_cast<unsigned char>(chr)));
        }
        return out;
    };
    const std::string mod = lower(row.modality);
    const std::string pred = lower(row.predicate);
    return mod == "desires" || mod == "intends" || mod == "prefers" ||
           pred == "desires" || pred == "intends" || pred == "prefers" || pred == "wants";
}

bool row_visible_to_viewer(persistence::Connection& conn,
                           const StatementRow& row,
                           std::string_view viewer_holder_id) {
    if (row.id.empty() || viewer_holder_id.empty()) {
        return !row.id.empty();
    }
    sqlite3* raw_db = conn.raw();
    const bool has_auth =
        persistence::detail::column_exists(raw_db, "statements", "audience_authoritative");
    const char* sql = has_auth
        ? "SELECT COALESCE(perceived_by_json, '[]'), COALESCE(audience_authoritative, 0) "
          "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1"
        : "SELECT COALESCE(perceived_by_json, '[]'), 0 "
          "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(raw_db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(raw_db, "PatternCompletor::row_visible_to_viewer prepare");
    }
    StmtHandle handle(raw);
    persistence::detail::bind_sv(raw, 1, row.id);
    persistence::detail::bind_sv(raw, 2, row.tenant_id);
    std::string pb_json;
    bool aud_auth = false;
    if (sqlite3_step(raw) == SQLITE_ROW) {
        pb_json = persistence::detail::column_text_exact(raw, 0);
        aud_auth = sqlite3_column_int(raw, 1) != 0;
    }
    bool non_empty_pb = false;
    bool viewer_in_pb = false;
    if (!pb_json.empty()) {
        const auto parsed = nlohmann::json::parse(pb_json, nullptr, /*allow_exceptions=*/false);
        if (parsed.is_array() && !parsed.empty()) {
            non_empty_pb = true;
            for (const auto& item : parsed) {
                if (item.is_string() && item.get_ref<const std::string&>() == viewer_holder_id) {
                    viewer_in_pb = true;
                    break;
                }
            }
        }
    }
    if (non_empty_pb && !viewer_in_pb) {
        return false;
    }
    if (aud_auth) {
        return true;
    }
    // Check engram witness metadata when statement carries evidence so legacy
    // misattributed rows referencing another holder's private engram never surface.
    const auto refs = nlohmann::json::parse(
        row.evidence_json.empty() ? "[]" : row.evidence_json, nullptr, /*allow_exceptions=*/false);
    if (!refs.is_array()) {
        return true;
    }
    bool saw_engram = false;
    bool saw_meta = false;
    for (const auto& item : refs) {
        if (!item.is_object()) {
            continue;
        }
        std::string eng;
        if (const auto ref_it = item.find("engram_ref"); ref_it != item.end() && ref_it->is_string()) {
            eng = ref_it->get_ref<const std::string&>();
        } else if (const auto id_it = item.find("engram_id"); id_it != item.end() && id_it->is_string()) {
            eng = id_it->get_ref<const std::string&>();
        }
        if (eng.empty()) {
            continue;
        }
        saw_engram = true;
        const auto witness = cognizer::check_non_statement_witness(raw_db, row.tenant_id, viewer_holder_id, eng);
        if (witness.authorized) {
            return true;
        }
        if (witness.has_witness_metadata ||
            (witness.saw_metadata && (viewer_holder_id != row.holder_id || is_desire_or_preference_row(row)))) {
            saw_meta = true;
        }
    }
    return !(saw_engram && saw_meta);
}

// Fetch a full StatementRow by (id, tenant) re-checking visibility & audience witness.
StatementRow fetch_row(persistence::Connection& conn, const std::string& id,
                       const std::string& tenant, const std::string& viewer_holder_id) {
    store::SqliteMetaStore meta(conn);
    store::StatementFilter f;
    f.tenant_id = tenant;
    f.id_in = {id};
    const auto rows = meta.query_statements(f);
    if (rows.empty()) {
        return StatementRow{};
    }
    if (!row_visible_to_viewer(conn, rows.front(), viewer_holder_id)) {
        return StatementRow{};
    }
    return rows.front();
}

}  // namespace

CompletionResult PatternCompletor::complete(persistence::Connection& conn,
                                            const PatternCompletionParams& params) {
    CompletionResult out;

    // Step 1: seeds via vector_recall (privacy-first; reused verbatim).
    SemanticRetrieverParams sp;
    sp.tenant_id = params.tenant_id;
    sp.holder_id = params.holder_id;
    sp.holder_perspective = params.holder_perspective;
    sp.query_text = params.cue_text;
    sp.k = params.seed_k;
    sp.trace_id = params.trace_id;
    sp.query_id = params.query_id;
    auto seeds = seeds_.vector_recall(conn, sp);
    out.degraded = seeds.degraded;
    out.receipt.trace_id = params.trace_id;
    out.receipt.query_id = params.query_id;
    out.receipt.candidate_counts.fetched = seeds.receipt.candidate_counts.fetched;
    out.receipt.sufficiency_status = Sufficiency::MISSING_INFO;
    for (const auto& [identity, reason] : seeds.receipt.claim_exclusions)
        record_claim_exclusion(out.receipt, identity.first, identity.second, reason);
    if (seeds.rows.empty()) { return out;  // no seeds → no walk
}

    // Step 2: activation init (seeds at 1.0).
    std::unordered_map<std::string, double> activation;
    std::unordered_set<std::string> visited;
    std::unordered_map<std::string, bool> eligible;
    for (const auto& exclusion : seeds.receipt.claim_exclusions) {
        if (exclusion.first.first == params.tenant_id) eligible[exclusion.first.second] = false;
    }
    for (const auto& s : seeds.rows) {
        if (!row_visible_to_viewer(conn, s.row, params.holder_id)) {
            eligible[s.row.id] = false;
            continue;
        }
        activation[s.row.id] = 1.0;
        visited.insert(s.row.id);
        eligible[s.row.id] = true;
    }
    if (activation.empty()) { return out; }

    // Step 3: spreading-activation walk（06_hippocampus.md §3）。
    int node_count = static_cast<int>(visited.size());
    bool truncated = false;
    for (int step = 0; step < params.budget; ++step) {
        const std::string frontier_json = build_frontier_json(activation);
        auto hits = expand(conn, frontier_json, params);

        std::unordered_map<std::string, double> next;
        for (const auto& e : hits) {
            const double contrib =
                activation[e.src_id] * edge_weight(e.edge_kind, e.weight) * params.decay;
            if (contrib < params.theta_propagate) continue;
            auto checked = eligible.find(e.target_id);
            if (checked == eligible.end()) {
                const auto row = fetch_row(conn, e.target_id, params.tenant_id, params.holder_id);
                bool allowed = !row.id.empty();
                if (allowed) {
                    ++out.receipt.candidate_counts.fetched;
                    const auto reason = claim_evidence_error(conn, row);
                    allowed = reason.empty();
                    if (!allowed)
                        record_claim_exclusion(out.receipt, row.tenant_id, row.id, reason);
                }
                checked = eligible.emplace(e.target_id, allowed).first;
            }
            // Invalid source evidence must never enter activation: dropping it
            // only from final output would still let it bridge to other rows.
            if (!checked->second) continue;
            auto it = next.find(e.target_id);
            if (it == next.end() || contrib > it->second) next[e.target_id] = contrib;
        }

        bool changed = false;
        for (const auto& kv : next) {
            if (visited.insert(kv.first).second) ++node_count;
            auto it = activation.find(kv.first);
            if (it == activation.end()) {
                activation[kv.first] = kv.second;
                changed = true;
            } else if (kv.second > it->second) {
                it->second = kv.second;
                changed = true;
            }
        }

        if (node_count >= params.node_cap) { truncated = true; break; }
        // 收敛:本步既无新节点也无激活抬升 → 达不动点即停。(设计的 max(activation)<θ
        //  被种子 1.0 支配永不触发;"无新节点且无抬升"才是 value-exact 收敛判据。激活
        //  单调递增且有上界 → 必收敛;budget 为兜底上限。)
        if (!changed) { break;
}
    }
    out.completion_truncated = truncated;

    // Step 4: top result_k by activation desc.
    std::vector<std::pair<std::string, double>> ranked(activation.begin(), activation.end());
    std::sort(ranked.begin(), ranked.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });

    for (const auto& [id, act] : ranked) {
        StatementRow row = fetch_row(conn, id, params.tenant_id, params.holder_id);
        if (row.id.empty()) continue;  // vanished between walk and fetch
        const auto reason = claim_evidence_error(conn, row);
        if (!reason.empty()) {
            record_claim_exclusion(out.receipt, row.tenant_id, row.id, reason);
            continue;
        }
        if (static_cast<int>(out.rows.size()) >= params.result_k) break;
        record_claim_link(conn, out.receipt, row);
        out.rows.push_back(CompletionScored{std::move(row), act});
    }
    out.receipt.candidate_counts.returned = static_cast<std::int64_t>(out.rows.size());
    out.receipt.sufficiency_status = out.rows.empty() ? Sufficiency::MISSING_INFO : Sufficiency::SUFFICIENT;
    return out;
}

}  // namespace starling::retrieval
