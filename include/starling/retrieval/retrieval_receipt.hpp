#pragma once

#include <cstdint>
#include <map>
#include <utility>
#include <string>
#include <vector>

#include "starling/retrieval/affect_reranker.hpp"   // ScoreRow
#include "starling/retrieval/retrieval_scope.hpp"   // RetrievalScopePlan

namespace starling::retrieval {

// Four-state sufficiency per docs/design/subsystems_design/13_retrieval.md
// §"RetrievalReceipt 合法性约束".
enum class Sufficiency {
    SUFFICIENT,
    MISSING_INFO,
    NEEDS_RAW,
    ABSTAINED,
};

struct FilterApplied {
    std::string name;
    std::string value;
};

// P1-minimum RetrievalReceipt. Spec lists ~25 fields, but P1 mandates only
// the six below (13_retrieval.md §"RetrievalReceipt（P1 最小字段加粗）").
// Future milestones add scope_plan / plan_steps / score_breakdown / etc.
struct RetrievalReceipt {
    std::string trace_id;
    std::string query_id;
    bool common_ground_degenerate{};
    std::vector<std::string> review_requested_ids;
    std::vector<FilterApplied> filters_applied;

    struct CandidateCounts {
        std::int64_t fetched{};
        std::int64_t returned{};
        std::int64_t dropped_by_review{};
        std::int64_t dropped_by_state{};
        std::int64_t dropped_by_time_anchor{};
        std::int64_t dropped_by_evidence_erasure{};
        std::int64_t dropped_by_claim_evidence{};
    } candidate_counts;

    std::string evidence_links_json{"[]"};
    std::string temporal_evidence_json{"null"};
    std::string claim_exclusion_counts_json{"{}"};
    // Native merge ledger: one exclusion per (tenant_id, statement_id), even
    // when a row is encountered in multiple recall scopes or graph hops.
    std::map<std::pair<std::string, std::string>, std::string> claim_exclusions;
    std::int64_t source_time_fallback_count{};
    std::int64_t evidence_erased_count{};
    // P2.a: count of rows filtered out by apply_frontier_filter. Zero when
    // apply_frontier_filter == false.
    std::int64_t frontier_masked_count{};
    // ── 左脑来源 lane（形态 S §4.6）。lane 关闭时全为 0/空。──
    std::int64_t source_candidates{};
    std::int64_t source_selected{};
    std::int64_t source_rejected{};
    std::int64_t source_no_time{};
    std::int64_t source_truncated{};      // 迭代回填到 k_max 仍未凑够
    std::int64_t frontier_visible_engrams{};
    bool         has_future_visible_sources{false};
    bool         source_partial{};
    std::string  source_degraded_reason;
    std::int64_t source_audience_mismatch{};
    Sufficiency  sufficiency_status{Sufficiency::ABSTAINED};

    // ── P3.a1 planner 字段(默认空;P1 basic_retrieve 路径不填,旧钉测不变)──
    struct PlanStepTrace { std::string step; std::string detail; };
    struct SkippedScope  { std::string scope; std::string reason; std::string stop_policy; };
    struct DegradedPath  { std::string path;  std::string reason; std::string fallback; };

    std::string querier;
    std::string perspective;
    std::string intent_name;                       // to_string(intent)
    std::string runtime_health{"READY"};           // 调用方注入(Python runtime 知情方)
    std::string trace_retention{"metadata_only"};
    RetrievalScopePlan scope_plan;                 // plan_id 空 = 未走 planner
    std::vector<PlanStepTrace> plan_steps;         // 7 步各一行
    std::vector<SkippedScope> skipped_scopes;      // progressive 跳过的 scope
    std::string stop_reason;
    std::vector<std::string> scopes_searched;
    std::vector<ScoreRow> score_breakdown;
    std::vector<DegradedPath> degraded_paths;
    std::string abstention_reason;                 // ""=未拒答
    std::vector<std::string> emitted_events;       // statement.recalled 事件 id
    std::int64_t projection_lag_events{};          // outbox 头 − 最慢消费者 checkpoint
};

}  // namespace starling::retrieval
