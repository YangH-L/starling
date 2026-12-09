#pragma once

#include "starling/extractor/existing_ref_map.hpp"
#include "starling/extractor/extraction_outcome.hpp"
#include "starling/extractor/claim_contract.hpp"
#include "starling/extractor/json_parser.hpp"
#include "starling/extractor/llm_adapter.hpp"
#include "starling/extractor/statement_validator.hpp"
#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_adapter.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace starling::extractor {

/// Trim ASCII whitespace, deduplicate, and sort an explicit audience list.
/// Throws std::invalid_argument on empty members when reject_empty is true.
std::vector<std::string> canonicalize_audience(
    const std::vector<std::string>& raw,
    bool reject_empty = false);

/// Lookup authoritative audience recorded for `engram_ref` in `source_unit_meta`.
/// Returns an empty vector for non-source engrams so callers can apply fallbacks.
std::vector<std::string> lookup_source_audience(
    persistence::Connection& conn,
    std::string_view engram_ref,
    std::string_view tenant_id);

struct ExtractionRunResult {
    enum class Status { SUCCESS, PARTIAL_SUCCESS, FAILED };
    Status                                  status;
    std::vector<std::string>                accepted_statement_ids;
    std::vector<std::string>                rejected_fragments;   // serialized JSON
    std::string                             run_id;               // pipeline_run.id
    ExtractionChannelOutcome                channel_outcome;
};

// extract_llm 产出的逐 attempt 记录(LLM + parse 段);persist() 重放它们写
// ledger/attempt/statement 行。此处无任何 DB 状态——重试决策(!resp.ok 或
// parse 有错才重试、parse 成功即止)纯由 LLM 响应决定,故 attempt 序列可无 DB
// 完整确定,persist 忠实重放。
struct ExtractionLlmAttempt {
    int         attempt = 0;       // 1-based, globally increasing within holder
    int         batch_index = -1;  // 0-based only when batching is enabled
    std::vector<std::string> target_clause_ids;
    std::string prompt_body;
    std::string prompt_input_hash;
    LLMResponse resp;              // 该 attempt 的原始 LLM 响应
    bool        parsed = false;    // resp.ok 且跑过 parser
    ParseResult parse;             // 仅 parsed==true 有效
    std::string claim_candidates; // unchanged pre-admission native candidates
    bool        admission_called = false;
    std::string admission_prompt;
    std::string admission_prompt_hash;
    LLMResponse admission_resp;
    int         semantic_rejected = 0; // total deterministic + model rejections
    std::vector<ClaimSemanticRejection> semantic_rejections; // deterministic row diagnostics
    std::map<std::string, std::size_t> admission_rejected_by_predicate;
    std::vector<ClaimRowDiagnostic> row_diagnostics; // original indexes, before admission filtering
    bool        terminal = false;  // parse 成功 → 该 attempt 结束重试循环(旧路径空结果在
                                   // empty_result_retry_budget 内不算终态)
};

struct ExtractionLlmResult {
    bool                              semantic_claim_contract = false;
    int                               claim_batch_size = 0;
    ValidationPolicy                  claim_batch_policy; // extraction-time snapshot
    std::string                       claim_batch_plan;   // deterministic native JSON
    std::string                       catalog_version;
    std::string                       failure_category;
    std::string                       failure_detail;
    std::map<std::string, std::size_t> accepted_by_predicate;
    std::map<std::string, std::size_t> rejected_by_predicate;
    bool                              source_preserved = false;
    bool                              structured_claims_persisted = false;
    std::string                       source_payload;
    std::string                       source_payload_hash;
    std::string                       source_holder;
    mutable std::string               persistence_error; // written only by persist; receipt remains inspectable
    std::string                       prompt_body;
    std::string                       prompt_input_hash;
    std::vector<ExtractionLlmAttempt> attempts;
    // 抽取通道："belief"(默认)或 "general_fact"。两路对同一个 engram 各开一个
    // pipeline_run;persist 用它区分 chunk 级 attempt 行的 extraction_span_key,并写进
    // run 的 metadata_json,账本才分得清空结果/失败来自哪一路。
    std::string                       channel = "belief";
};

// Extractor orchestrates the pipeline: open PipelineRun -> for each chunk
// retry-loop(adapter -> parser -> validator -> writer) -> close PipelineRun.
// M0.4 ships single-chunk-per-Engram with max_retries=3. The class holds
// references to the Connection and the adapter; ownership is the caller's.
class Extractor {
public:
    Extractor(starling::persistence::Connection& conn, LLMAdapter& adapter,
              std::string prompt_template = "", ValidationPolicy policy = {})
        : conn_(conn), adapter_(adapter),
          prompt_template_(std::move(prompt_template)), policy_(std::move(policy)) {}

    // Phase 2 (Task 2.2): an OPTIONAL SqliteAdapter enables cognizer-name
    // resolution. When present, each parsed statement's subject_id (a cognizer
    // surface) is resolved to its canonical first-seen name (via CognizerHub,
    // reusing the cognizers table) before validation + write, so name-surface
    // drift grounds to one entity. The resolver registers on a miss inside the
    // run's write transaction; it is best-effort (a failure returns the raw
    // surface). The connection-only ctor preserves the pre-phase-2 behavior.
    // store_adapter and conn MUST back the same database.
    Extractor(starling::persistence::Connection& conn, LLMAdapter& adapter,
              starling::persistence::SqliteAdapter& store_adapter,
              std::string prompt_template = "", ValidationPolicy policy = {})
        : conn_(conn), adapter_(adapter), store_adapter_(&store_adapter),
          prompt_template_(std::move(prompt_template)), policy_(std::move(policy)) {}

    ExtractionRunResult run(
        std::string_view                        engram_ref_id,
        const std::vector<std::uint8_t>&        payload_bytes,
        std::string_view                        holder_id,
        std::string_view                        holder_tenant_id,
        const ExistingRefMap&                   existing_ref_map,
        std::string_view                        interlocutor = "",
        const std::vector<std::string>&         audience = {});

    // 方案2 拆分:run() = extract_llm() → persist()(单一语义源内联)。
    // extract_llm:跑重试循环只做 adapter_.extract + parse_extractor_json,零 DB、
    // 无 TransactionGuard——LLM 只吃 payload + existing_ref_map,不需 engram 在库。
    ExtractionLlmResult extract_llm(
        const std::vector<std::uint8_t>&        payload_bytes,
        std::string_view                        holder_id,
        const ExistingRefMap&                   existing_ref_map);

    // persist:开 TransactionGuard,重放 llm_result.attempts 写 ledger/attempt/
    // events + terminal attempt 的 statements。FAILED 仍 COMMIT attempt 行。
    ExtractionRunResult persist(
        std::string_view                        engram_ref_id,
        std::string_view                        holder_id,
        std::string_view                        holder_tenant_id,
        std::string_view                        interlocutor,
        const ExtractionLlmResult&              llm_result,
        const std::vector<std::string>&         audience = {});

    // Public so tests can use the same hash as the adapter's keying.
    static std::string compute_prompt_input_hash(std::string_view prompt_body);

    // Builds the LLM prompt body. When prompt_template_ is non-empty, the chunk
    // payload is decoded as UTF-8 text and substituted into the "{convo}"
    // placeholder (appended if the placeholder is absent). When empty (the
    // FakeLLM / unit-test path), reproduces the deterministic build_prompt_body
    // string so prompt-hash keyed test adapters keep matching.
    std::string build_prompt(
        std::string_view holder_id,
        const std::vector<std::uint8_t>& payload_bytes,
        const ExistingRefMap& existing_ref_map) const;

    // Public for test seeding only — production callers use run() which
    // builds the same body internally. Tests need the same byte string the
    // orchestrator will hash so set_response can key on the matching hash.
    static std::string build_prompt_body_for_tests(
        std::string_view holder_id,
        const std::vector<std::uint8_t>& payload_bytes,
        const std::map<std::string, std::string>& existing_ref_map);

    // Visible constants.
    static constexpr int kMaxRetries        = 3;
    static constexpr const char* kPromptVersion    = "v1.0";
    static constexpr const char* kExtractorVersion = "m0_4_v1";

private:
    starling::persistence::Connection& conn_;
    LLMAdapter& adapter_;
    starling::persistence::SqliteAdapter* store_adapter_ = nullptr;  // null → raw subject_id (no name resolution)
    std::string prompt_template_;
    ValidationPolicy policy_;
};

}  // namespace starling::extractor
