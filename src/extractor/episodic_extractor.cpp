// sub-project A phase 5 Task 5.1:EpisodicExtractor 实现。
//
// 镜像 src/extractor/extractor.cpp 的写路径骨架(TransactionGuard +
// StatementWriter),但去掉了 belief 管线的 PipelineLedger / 重试 / noop 幂等
// 账本——episodic 是 remember() 的第二条 best-effort 管线:单次 LLM 调用,
// 解析失败/空数组即零写入返回(不重试、不抛)。每个事件按 1-based seq 写一条
// modality=OCCURRED 语句,再尽力补写一条 episodic_events 扩展行;扩展行失败
// 不回滚语句(catch 后继续)。
#include "starling/extractor/episodic_extractor.hpp"
#include "starling/extractor/extractor.hpp"

#include "starling/bus/statement_writer.hpp"
#include "starling/cognizer/cognizer_hub.hpp"
#include "starling/cognizer/name_resolver.hpp"
#include "starling/crypto/sha256.hpp"
#include "starling/extractor/extraction_span_key.hpp"
#include "starling/extractor/extracted_statement.hpp"
#include "starling/extractor/structured_output.hpp"
#include "starling/schema/canonicalize.hpp"
#include "starling/schema/normalize_theme.hpp"
#include "starling/schema/statement_enums.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/store/episodic_event_store.hpp"

#include <optional>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <string>
#include <variant>
#include <vector>

namespace starling::extractor {

using starling::bus::StatementWriteAccepted;
using starling::bus::StatementWriteChunkDuplicate;
using starling::bus::StatementWriter;

namespace {

// 复用 json_parser 的取数组策略:剥 ```json 围栏,取首 '[' .. 末 ']'。空视图 =
// 无数组(调用方按零事件处理)。
std::string_view extract_array(std::string_view raw) {
    const auto lb = raw.find('[');
    const auto rb = raw.rfind(']');
    if (lb == std::string_view::npos || rb == std::string_view::npos || rb < lb) {
        return {};
    }
    return raw.substr(lb, rb - lb + 1);
}

// participants 字符串数组 → 紧凑 JSON 数组(与 StatementWriter 的 perceived_by
// 序列化同风格;ASCII 词表无需 \uXXXX)。
std::string participants_json(const std::vector<std::string>& items) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& s : items) arr.push_back(s);
    return arr.dump();
}

}  // namespace

std::string EpisodicExtractor::build_prompt(std::string_view passage) const {
    if (prompt_template_.empty()) {
        // 单测/FakeLLM 路径:确定性串,供 prompt-hash keyed 适配器命中。
        std::string body = "[episodic extractor prompt v1.0]\npassage_size=";
        body += std::to_string(passage.size());
        return body;
    }
    const std::string placeholder = "{passage}";
    std::string out = prompt_template_;
    const auto pos = out.find(placeholder);
    if (pos != std::string::npos) {
        out.replace(pos, placeholder.size(), std::string(passage));
    } else {
        out += "\n\nPassage:\n" + std::string(passage);
    }
    return out;
}

EpisodicLlmResult EpisodicExtractor::extract_llm(std::string_view passage) {
    EpisodicLlmResult out;

    const std::string prompt_body = build_prompt(passage);
    const std::string prompt_input_hash = crypto::sha256_hex(prompt_body);
    const LLMResponse resp = adapter_.extract(prompt_body, prompt_input_hash);
    out.prompt_body = prompt_body;
    out.prompt_input_hash = prompt_input_hash;
    out.response = resp;
    auto& diagnostic = out.diagnostic;
    diagnostic.attempt = 1;
    diagnostic.status = "failed";
    if (!resp.ok) {
        diagnostic.error_kind = "transport_failure";
        diagnostic.error_detail = resp.error;
        return out;  // best-effort：适配器失败即 ok=false、零事件。
    }

    const std::string_view arr_text = extract_array(resp.raw_xml);
    if (arr_text.empty()) {
        diagnostic.error_kind = "not_json_array";
        diagnostic.error_detail = "no top-level JSON array found";
        return out;
    }
    nlohmann::json arr;
    try {
        arr = nlohmann::json::parse(arr_text);
    } catch (const std::exception& e) {
        diagnostic.error_kind = "json_parse_error";
        diagnostic.error_detail = e.what();
        return out;
    }
    if (!arr.is_array()) {
        diagnostic.error_kind = "not_json_array";
        diagnostic.error_detail = "top level is not an array";
        return out;
    }
    diagnostic.terminal = true;
    diagnostic.candidate_count = arr.size();
    diagnostic.status = "empty";
    if (arr.empty()) {
        return out;  // Keep the legacy ok=false / no-transaction path for [].
    }

    out.ok = true;  // 非空合法数组:persist 将开事务(即使下面全 incomplete)。

    long long seq = 0;
    for (const auto& el : arr) {
        if (!el.is_object()) continue;  // lenient: skip non-objects.
        std::string actor;
        if (el.contains("actor") && el["actor"].is_string()) actor = el["actor"].get<std::string>();
        std::string action;
        if (el.contains("action") && el["action"].is_string()) action = el["action"].get<std::string>();
        std::string theme;
        if (el.contains("theme") && el["theme"].is_string()) theme = el["theme"].get<std::string>();
        if (actor.empty() || action.empty() || theme.empty()) {
            continue;  // lenient: skip incomplete event(保持 seq 密集于写入)。
        }
        ++seq;

        ParsedEpisodicEvent event;
        event.seq    = seq;
        event.actor  = actor;   // raw surface —— resolve_name 在 persist(要写库)。
        // actor_kind:cognizer|entity;非法/缺失 → 空(persist 里视作 cognizer 缺省)。
        // 安全侧与 belief 一致:此处不因值域外而拒事件,只把非 "entity" 归为缺省认知体。
        if (el.contains("actor_kind") && el["actor_kind"].is_string()) {
            std::string actor_kind_raw = el["actor_kind"].get<std::string>();
            std::transform(actor_kind_raw.begin(), actor_kind_raw.end(), actor_kind_raw.begin(),
                           [](unsigned char chr) { return static_cast<char>(std::tolower(chr)); });
            if (actor_kind_raw == "entity" || actor_kind_raw == "cognizer") {
                event.actor_kind = actor_kind_raw;
            }
        }
        event.action = action;
        event.object_value = schema::normalize_theme(theme);  // M8: entity-kind theme
        const schema::CanonicalResult canon =
            schema::canonicalize_object(schema::CanonicalInput{event.object_value});
        event.canonical_object_hash = canon.sha256_hex;
        if (el.contains("location") && el["location"].is_string()) {
            event.location = el["location"].get<std::string>();
        }
        if (el.contains("time") && el["time"].is_string()) {
            event.event_time = el["time"].get<std::string>();
        }
        if (el.contains("participants") && el["participants"].is_array()) {
            for (const auto& part : el["participants"]) {
                if (part.is_string()) {
                    event.participants.push_back(part.get<std::string>());  // raw
                }
            }
        }
        out.events.push_back(std::move(event));
    }
    diagnostic.retained_count = out.events.size();
    diagnostic.status = out.events.empty() ? "filtered" : "candidates";
    return out;
}

std::string episodic_extraction_receipt(const EpisodicLlmResult& result) {
    auto response = nlohmann::json::parse(llm_response_evidence_json(result.response));
    // Keep the legacy raw_xml spelling alongside the shared raw_response field
    // so offline archives can be read without a provider-specific adapter.
    response["raw_xml"] = result.response.raw_xml;
    return nlohmann::json{
        {"schema_version", 1},
        {"prompt", result.prompt_body},
        {"prompt_input_hash", result.prompt_input_hash},
        {"response", std::move(response)},
        {"ok", result.ok},
        {"event_count", result.events.size()}
    }.dump();
}

EpisodicExtractionResult EpisodicExtractor::persist(
        std::string_view engram_ref,
        std::string_view tenant,
        std::string_view agent_self,
        std::string_view now,
        const EpisodicLlmResult& llm_result,
        const std::vector<std::string>& audience) {

    EpisodicExtractionResult result;
    auto& channel = result.channel_outcome;
    const auto& diagnostic = llm_result.diagnostic;
    if (diagnostic.attempt > 0) {
        channel.attempts.push_back(diagnostic);
    }
    if (!llm_result.ok) {
        if (diagnostic.status == "empty") {
            channel.complete();
        } else {
            channel.status = "failed";
            channel.failure_kind = diagnostic.attempt > 0 ? diagnostic.error_kind : "no_terminal_attempt";
            channel.failure_detail = diagnostic.error_detail;
        }
        return result;  // 镜像单体 early-return:无合法数组 → 不开事务、零写。
    }
    auto validate_identity = [](std::string_view value, const char* label) {
        if (persistence::detail::has_disallowed_control_bytes(value)) {
            throw std::invalid_argument(std::string(label) + " contains disallowed control bytes");
        }
    };
    validate_identity(engram_ref, "engram_ref");
    validate_identity(tenant, "tenant");
    validate_identity(agent_self, "agent_self");
    for (const auto& member : audience) {
        validate_identity(member, "audience member");
    }
    const std::vector<std::string> explicit_audience = canonicalize_audience(audience);

    const auto candidates = diagnostic.candidate_count.value_or(llm_result.events.size());
    if (candidates > llm_result.events.size()) {
        channel.filtered_by_reason["parse_row_rejected"] = candidates - llm_result.events.size();
    }
    persistence::TransactionGuard guard(conn_);
    StatementWriter writer(conn_);
    store::EpisodicEventStore ep_store(conn_);

    std::optional<cognizer::CognizerHub> hub;
    if (store_adapter_ != nullptr) {
        hub.emplace(*store_adapter_);
    }
    // actor 解析:仅当 actor 是认知体(actor_kind != "entity")时 register-on-miss;
    // entity actor(如 "the script ran")保留表面串、不注册。
    const auto resolve_actor = [&](const std::string& surface,
                                   const std::string& actor_kind) -> std::string {
        if (!hub || actor_kind == "entity") {
            return surface;  // entity actor:不注册,subject_id = 表面串
        }
        return cognizer::resolve_or_register_cognizer(*hub, tenant, surface);
    };

    const std::vector<std::string> source_audience =
        explicit_audience.empty()
            ? lookup_source_audience(conn_, engram_ref, tenant)
            : std::vector<std::string>{};
    const bool audience_authoritative =
        !explicit_audience.empty() || !source_audience.empty();

    for (const auto& event : llm_result.events) {
        const bool actor_is_entity = (event.actor_kind == "entity");
        const std::string actor = resolve_actor(event.actor, event.actor_kind);
        // D3:participants 本轮停止自动注册(prompt 字面不能当安全边界;participants
        // 是社会图边的信号源,连同注册归缺陷 B 统一做)。此处只把表面串带入
        // perceived_by(既有 JSON),不 resolve_or_register 任何 cognizer。
        std::vector<std::string> participants(event.participants);

        ExtractedStatement stmt;
        stmt.holder_id          = std::string(agent_self);
        stmt.holder_tenant_id   = std::string(tenant);
        stmt.holder_perspective = schema::Perspective::FIRST_PERSON;
        // D5:subject_kind 必须跟 actor_kind 走 —— 不再硬编码 "cognizer"。否则
        // entity actor 的 OCCURRED 语句声称 cognizer 却无注册,ToM 读路径误当认知体。
        stmt.subject_kind       = actor_is_entity ? "entity" : "cognizer";
        stmt.subject_id         = actor;
        stmt.predicate          = event.action;
        stmt.object_kind        = "entity";
        stmt.object_value       = event.object_value;            // 相①已 normalize
        stmt.canonical_object_hash = event.canonical_object_hash; // 相①已算
        stmt.modality    = schema::Modality::OCCURRED;
        stmt.polarity    = schema::Polarity::POS;
        stmt.confidence  = 0.9;  // 用户输入的直接事件叙述,过 validator 的 [0.3,1.0]。
        stmt.observed_at = std::string(now);
        if (!event.event_time.empty()) {
            stmt.event_time_start = event.event_time;
        }
        stmt.provenance    = schema::StatementProvenance::USER_INPUT;
        stmt.review_status = schema::ReviewStatus::APPROVED;
        // chunk_index = seq:让每个事件的 extraction_span_key 互不相同。
        stmt.chunk_index = static_cast<std::int32_t>(event.seq);
        stmt.source_hash = "episodic-" + std::to_string(event.seq);
        if (!explicit_audience.empty()) {
            stmt.perceived_by = explicit_audience;
        } else if (!source_audience.empty()) {
            stmt.perceived_by = source_audience;
        } else {
            stmt.perceived_by = {std::string(agent_self)};
        }

        const std::string span_key = compute_extraction_span_key(
            engram_ref, stmt.chunk_index, stmt.predicate, stmt.canonical_object_hash);
        const auto outcome = writer.write(stmt, engram_ref, span_key,
                                          /*causation_parent_event_id=*/std::nullopt,
                                          audience_authoritative);
        std::string stmt_id;
        if (std::holds_alternative<StatementWriteAccepted>(outcome)) {
            ++channel.stored_count;
            stmt_id = std::get<StatementWriteAccepted>(outcome).stmt_id;
        } else {
            // The writer retains the duplicate for review as a new row.
            ++channel.stored_count;
            ++channel.stored_review_duplicates;
            stmt_id = std::get<StatementWriteChunkDuplicate>(outcome).stmt_id;
        }
        result.event_statement_ids.push_back(stmt_id);

        // Best-effort episodic_events 扩展行:写在同一事务内,失败不回滚语句。
        try {
            store::EpisodicEventRow row;
            row.statement_id      = stmt_id;
            row.tenant_id         = std::string(tenant);
            row.seq               = event.seq;
            row.event_time        = event.event_time;   // "" → NULL
            row.location          = event.location;      // "" → NULL
            row.participants_json = participants_json(participants);
            row.action_raw        = event.action;
            ep_store.upsert(row);
        } catch (const std::exception&) {
            // 扩展行失败容忍:语句已写入本事务,不应因扩展失败而整体回滚。
        }
    }

    channel.complete();
    guard.commit();
    return result;
}

EpisodicExtractionResult EpisodicExtractor::extract(
        std::string_view passage,
        std::string_view engram_ref,
        std::string_view tenant,
        std::string_view agent_self,
        std::string_view now,
        const std::vector<std::string>& audience) {
    // 单体 = 两相内联(单一语义源;host 分相调用与此逐字段等价,见 test_episodic_phases）。
    return persist(engram_ref, tenant, agent_self, now, extract_llm(passage), audience);
}

}  // namespace starling::extractor
