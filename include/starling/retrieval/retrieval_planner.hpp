#pragma once
// Retrieval Planner — 7 步规划管线(13_retrieval.md §P3 完整 7 步规划):
//   parse → mask → plan → fetch → fuse → ground → abstain
// 每步写 receipt.plan_steps 一行;perspective filter 必须先于语义排序
// (结构化路径 SQL 下推,语义路径 rerank 前按可见集遮蔽)。对外唯一副作用
// 是 fire-and-forget emit statement.recalled(读副作用契约)。
#include <string>
#include <optional>
#include <vector>

#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/retrieval/abstention.hpp"
#include "starling/retrieval/affect_reranker.hpp"
#include "starling/retrieval/context_pack.hpp"
#include "starling/retrieval/query_intent.hpp"
#include "starling/retrieval/retrieval_receipt.hpp"
#include "starling/retrieval/semantic_retriever.hpp"
#include "starling/retrieval/statement_row.hpp"
#include "starling/retrieval/temporal_evidence.hpp"
#include "starling/embedding/embedding_adapter.hpp"
#include "starling/vector/source_vector_index.hpp"

#include <memory>

namespace starling::retrieval {

// 左脑 lane 的依赖注入。默认 nullopt = lane 关闭，planner 行为与改动前逐字节一致。
//
// tau_source 未标定前 lane 不得开启：构造函数里强制校验（§4.4 硬约束）。
struct SourceLaneDeps {
    vector::SourceVectorIndex* index = nullptr;
    embedding::EmbeddingAdapter* embedder = nullptr;
    int         dim = 0;
    std::string model;
    double      tau_source = 0.0;   // <= 0 视为未标定，拒绝构造
    // 左脑自己的候选条数。为 0 时退回用 PlannerQuery::k（旧行为）。
    // 不直接放大 PlannerQuery::k 的原因：同一个 k 还决定语句侧候选数
    // （statement_main 取 k*5、semantic_index 取 k*5），会把右脑一起改掉。
    //
    // 默认 30 来自 500K 六会话的离线扫描（docs/eval/2026-10-22-beam500k-k-budget-sweep.md）：
    // k=10/8000B 渲染率 58.9%，k=30/32000B 77.6%。**k 与预算必须同增**——
    // 只增任一一项都接近无效（长原文在预算处被整行截掉 / 候选集本身不含证据）。
    int         k_source = 30;
    int         k_max = 200;        // 迭代回填的硬上限
    int         chunk_byte_budget = 32000;   // 与 k_source 同源，见上
    bool budget_router_enabled = false;
    double budget_router_alpha = 10000.0; // frozen development calibration; never fit on a test batch
    std::size_t budget_router_b_min = 26000;
    std::size_t budget_router_b_max = 128000;
    std::size_t budget_router_hard_cap = 128000;
};

struct PlannerQuery {
    std::string tenant_id;
    std::vector<std::string> audience_parties; // output audience, includes querier and perspective
    std::string querier;                 // 谁在问(默认 self)
    std::string perspective;             // 从谁的视角;空 = querier
    QueryIntent intent = QueryIntent::FACT_LOOKUP;
    std::string text;                    // 语义线索(semantic_index 源)
    std::string subject_id;              // 结构化提示(可空)
    std::string predicate;               // 结构化提示(可空)
    std::string target;                  // BELIEF_OF_OTHER/META_BELIEF/COMMON_GROUND 对方
    std::string as_of_iso8601;
    bool bound_statements_by_as_of = false;
    int k = 10;
    std::string trace_id;
    std::string query_id;
    std::string runtime_health = "READY";   // 调用方注入(Python runtime 知情方)
    std::string global_holder_filter;    // 非空且与任一 step.holder_scope 不一致
                                         // → invalid_scope_filter_mix 拒绝
    AbstentionConfig abstention;
    std::optional<TemporalEvidenceRequest> temporal_evidence; // 默认关闭，只读来源顺序视图。
    std::optional<SourceLaneDeps>          source_lane;       // 默认 nullopt = 左脑关闭
    bool include_episode_gists = false; // left P3 opt-in
    std::size_t gist_top_k = 10;
    std::size_t gist_byte_cap = 0; // 0 = 25% of total lane bytes; larger values are clamped
    bool annotate_state_chains = false; // non-destructive P2 opt-in
};

struct PlannerEntryOut {
    StatementRow row;
    double score = 0.0;
    ContextPackLabel label = ContextPackLabel::FACT;
};

// 原文条目（左脑 lane，形态 S §4.2-§4.5）。与语句条目分开承载：原文没有
// holder/predicate 语义，硬塞进 StatementRow 会伪造字段。
struct SourceEntryOut {
    std::string engram_ref;
    std::string clause_id;
    std::string speaker;
    std::string session_id;
    std::string observed_at;      // 渲染日期用；provenance=ingest_clock 时不渲染
    std::string text;             // 原话（已转义为单行）
    std::string provenance;       // source_time | ingest_clock
    double      score = 0.0;      // 余弦相似度，不是 RRF 分
    double      rrf_score = 0.0;
    std::int64_t rrf_rank = 0;
};

// 左脑 lane 的配置校验；不合法即 throw std::invalid_argument。
void validate_source_lane(const SourceLaneDeps& deps);

struct RawFollowup { std::vector<SourceEntryOut> turns; std::size_t steps=0; };

struct PlannerResult {
    std::vector<PlannerEntryOut> entries;
    std::vector<SourceEntryOut>  source_entries;   // 左脑 lane（lane 关闭时恒空）
    RetrievalReceipt receipt;
    std::string context_pack;            // 渲染后的标签文本
    bool abstained = false;
};

class RetrievalPlanner {
 public:
    // SemanticRetriever 调用方注入:与写入侧同一 embedder(DashboardEngine
    // rebuild_embedder 纪律)。
    RetrievalPlanner(persistence::SqliteAdapter& adapter, SemanticRetriever& semantic)
        : adapter_(adapter), semantic_(semantic) {}

    RetrievalPlanner(const RetrievalPlanner&)            = delete;
    RetrievalPlanner& operator=(const RetrievalPlanner&) = delete;

    // 空 tenant/querier/as_of/query_id → throw std::invalid_argument。
    PlannerResult run(const PlannerQuery& q);
    // Pure reads: no outbox, LLM, embedding service, migration or writes.
    std::vector<SourceEntryOut> search_authorized_turns(const PlannerQuery& query,
        std::string_view text,std::size_t limit=20);
    std::vector<SourceEntryOut> expand_turn_window(const PlannerQuery& query,
        std::string_view engram,std::string_view clause,int radius=2);
    std::vector<SourceEntryOut> trace_entity_timeline(const PlannerQuery& query,
        std::string_view entity,std::size_t limit=20);
    RawFollowup followup_raw(const PlannerQuery& query,std::string_view text,
        std::string_view engram={},std::string_view clause={},std::size_t limit=20);

 private:
    persistence::SqliteAdapter& adapter_;
    SemanticRetriever& semantic_;
};

}  // namespace starling::retrieval
