#pragma once

#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_adapter.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

struct sqlite3;

namespace starling::cognizer {

struct NonStatementWitness {
    bool saw_metadata = false;
    bool has_witness_metadata = false;
    bool authorized = false;
    std::optional<std::string> earliest_witness_ts;
};

struct EngramWitnessResult {
    bool saw_engram_metadata = false;
    bool engram_exists = false;
    bool authorized = false;
    bool independent_or_authoritative = false;
    std::optional<std::string> earliest_witness_ts;
};

struct ExplicitToldWitnessResult {
    bool authorized = false;
    bool saw_metadata = false;
    std::optional<std::string> earliest_witness_ts;
};

// Checks independent non-statement witness provenance for (tenant_id, cognizer_id, engram_id):
// source_unit_meta, events, source_documents, and cognizer_presence_log.
// Sets saw_metadata=true if any provenance row or an `engrams` row exists.
[[nodiscard]] NonStatementWitness check_non_statement_witness(
    sqlite3* raw_db,
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view engram_id);

// Shared independent witness evaluation used by MigrationRunner, KnowledgeFrontier,
// and replay handlers. Computes authorization and the earliest independently supported
// witness timestamp across source_unit_meta, events, source_documents, cognizer_presence_log,
// and non-forgotten/non-rejected statements.
[[nodiscard]] EngramWitnessResult evaluate_engram_witness(
    sqlite3* raw_db,
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view engram_id,
    bool trust_presence_log = true,
    bool require_proven_initial = false);

// Evaluates an `explicit_told` frontier grant against non-statement witness metadata
// and the granting statement's own authority so unrelated statements referencing the
// same engram do not mask legitimate explicit_told grants while uncorroborated
// legacy/inferred grants remain blocked.
[[nodiscard]] ExplicitToldWitnessResult evaluate_explicit_told_grant(
    sqlite3* raw_db,
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view statement_id,
    std::string_view engram_id);

class KnowledgeFrontier {
public:
    explicit KnowledgeFrontier(persistence::SqliteAdapter& adapter);

    // 5 record APIs — each inserts into cognizer_presence_log (1) or
    // cognizer_frontier_facts (2-5). Idempotent on (tenant, cognizer,
    // statement/engram, fact_kind) — duplicate records are silently
    // skipped via INSERT OR IGNORE on a synthesized stable id.

    // 1/5: presence_log entry per perceived_by cognizer.
    void record_presence_from_statement(
        std::string_view tenant_id,
        const std::vector<std::string>& perceived_by,
        std::string_view engram_id,
        std::string_view observed_at,
        persistence::Connection& conn,
        std::string_view witness_provenance = "authoritative");

    // 2/5: explicit_told for each perceived_by, anchored to a statement.
    void record_explicit_told(
        std::string_view tenant_id,
        const std::vector<std::string>& perceived_by,
        std::string_view statement_id,
        std::string_view source_engram_id,
        std::string_view observed_at,
        persistence::Connection& conn);

    // 3/5: accessible_source (cognizer can read this adapter's data).
    void record_accessible_source(
        std::string_view tenant_id,
        std::string_view cognizer_id,
        std::string_view adapter_name,
        std::string_view source_engram_id,
        std::string_view observed_at,
        persistence::Connection& conn);

    // 4/5: group_membership (cognizer belongs to group_id; 迁移 0037 起写入
    // cognizer_group_membership 表，带幂等与 effective_from 时间维度)。
    void record_group_membership(
        std::string_view tenant_id,
        std::string_view cognizer_id,
        std::string_view group_id,
        std::string_view at_iso8601,
        persistence::Connection& conn);

    // 查询某 cognizer 在 as_of 时刻的组成员资格（as-of 切面），
    // 返回 group_id 集合（0037+ cognizer_group_membership 表）。
    [[nodiscard]] std::unordered_set<std::string> get_group_members_at(
        std::string_view tenant_id,
        std::string_view cognizer_id,
        std::string_view as_of_iso8601) const;

    // 反向查询：某组在 as_of 时刻的成员集合（写入时展开 group:* 用）。
    [[nodiscard]] std::unordered_set<std::string> group_members_at(
        std::string_view tenant_id,
        std::string_view group_id,
        std::string_view as_of_iso8601) const;

    // 5/5: explicit_not_told (cognizer was specifically NOT told a fact).
    void record_explicit_negation(
        std::string_view tenant_id,
        std::string_view cognizer_id,
        std::string_view referenced_statement_id,
        std::string_view source_engram_id,
        std::string_view observed_at,
        persistence::Connection& conn);

    // Query (Task 9).
    std::unordered_set<std::string> visible_engrams_at(
        std::string_view tenant_id,
        std::string_view cognizer_id,
        std::string_view as_of_iso8601) const;

private:
    [[maybe_unused]] persistence::SqliteAdapter& adapter_;  // used by Task 9 visible_engrams_at
};

}  // namespace starling::cognizer
