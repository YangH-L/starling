#pragma once
#include <string>
#include <string_view>
#include <vector>
#include "starling/governance/write_gate.hpp"
#include "starling/persistence/sqlite_adapter.hpp"

namespace starling::prospective {

inline constexpr int kMaxBrokenCount = 3;
inline constexpr int kMaxRenegotiationChain = 3;

struct CommitmentView {
    std::string stmt_id, state, deadline;
    std::string subject_id, predicate, object_value;
    std::string polarity = "pos";
    bool fired = false;
};

// Shared SQL predicate fragment evaluating whether commitment table alias `c_alias`
// is active ('ACTIVE' / 'created') at exact timestamp parameter `as_of_param` (non-empty).
// Reconstructs from commitment_transitions when present and falls back to the legacy
// created_at / updated_at heuristic when no transition rows exist for a statement.
std::string active_commitment_at_sql(sqlite3* raw_db,
                                     std::string_view c_alias,
                                     std::string_view as_of_param);

// Shared SQL expression resolving the active deadline of `c_alias` as of `as_of_param`
// from commitment_transitions when available, falling back to `c_alias.deadline`.
std::string commitment_deadline_at_sql(sqlite3* raw_db,
                                         std::string_view c_alias,
                                         std::string_view as_of_param);

class CommitmentEngine {
public:
    explicit CommitmentEngine(persistence::SqliteAdapter& a) : adapter_(a) {}
    void create_from_statement(persistence::Connection&, std::string_view stmt_id,
                               std::string_view tenant_id, std::string_view deadline,
                               std::string_view now_iso);
    // Manual transitions: ACTIVE-only (atomically guarded). Return true iff the
    // commitment was ACTIVE and transitioned; false (no-op, no event emitted) for a
    // settled (FULFILLED/WITHDRAWN/FIRED/BROKEN/RENEGOTIATED) or missing commitment.
    bool fulfill(persistence::Connection& conn, std::string_view stmt_id,
                 std::string_view tenant_id, std::string_view now_iso);
    bool withdraw(persistence::Connection& conn, std::string_view stmt_id,
                  std::string_view tenant_id, std::string_view now_iso);
    void on_deadline_expired(persistence::Connection&, std::string_view stmt_id,
                             std::string_view tenant_id, std::string_view now_iso);
    bool renegotiate(persistence::Connection&, std::string_view old_stmt_id,
                     std::string_view new_stmt_id, std::string_view tenant_id,
                     std::string_view now_iso);
    std::vector<CommitmentView> pending(persistence::Connection& conn,
            std::string_view tenant_id, std::string_view holder_id,
            std::string_view interlocutor_id,
            std::string_view as_of_iso8601 = "",
            bool include_volatile = true,
            bool live_trigger_mode = false);
    persistence::Connection& connection() { return adapter_.connection(); }
private:
    persistence::SqliteAdapter& adapter_;
};

}  // namespace starling::prospective
