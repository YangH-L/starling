#pragma once

#include "starling/persistence/sqlite_adapter.hpp"

#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct sqlite3;

namespace starling::tom {

// CommonGroundEntry mirrors one row from the common_ground table (migration
// 0010). P2.j: populated by CommonGroundSubscriber (assert/acknowledge/repair),
// read back by common_ground::query.
struct CommonGroundEntry {
    std::string id;
    std::string tenant_id;
    std::string statement_id;
    std::string status;
    std::string parties_json;  // raw JSON array of cognizer_id strings
    std::string created_at;
    std::string updated_at;
};

namespace common_ground {

// Returns true iff `statement_id` exists in `tenant_id`, is non-forgotten, passes
// review and [valid_from, valid_to) / observed_at <= as_of bounds, has no erased
// evidence, and has affirmative witness coverage for every cognizer in `parties`
// (either audience_authoritative == 1 covering parties, or independent timely
// non-statement witness <= as_of for each party).
bool statement_is_eligible_for_parties(
    persistence::SqliteAdapter& adapter,
    std::string_view tenant_id,
    std::string_view statement_id,
    const std::vector<std::string>& parties,
    std::string_view as_of_iso8601,
    bool include_volatile = true,
    std::unordered_map<std::string, std::unordered_set<std::string>>* visible_cache = nullptr);

struct CommonGroundHistoricalState {
    std::string status;
    bool superseded = false;
};

// Reconstructs a `common_ground` row's status and supersession state as of
// `as_of_iso8601` by replaying `grounding_acts <= as_of`, while preserving legacy
// grounded rows when no acts occurred at or before `as_of` (even if later acts
// mutated the live `common_ground` columns after `as_of`).
CommonGroundHistoricalState resolve_state_as_of(
    sqlite3* raw_db,
    std::string_view tenant_id,
    std::string_view cg_id,
    std::string_view cur_status,
    std::string_view created_at,
    std::string_view grounded_at,
    std::string_view expired_at,
    std::string_view superseded_by,
    std::string_view updated_at,
    std::string_view as_of_iso8601);

// Returns all active common-ground entries (grounded/asserted_unack/
// suspected_diverge) shared between self_id and target_id for the given tenant,
// as of as_of_iso8601. P2.j: real read (populated by CommonGroundSubscriber).
std::vector<CommonGroundEntry> query(
    persistence::SqliteAdapter& adapter,
    std::string_view self_id,
    std::string_view target_id,
    std::string_view tenant_id,
    std::string_view as_of_iso8601,
    bool include_volatile = true);

}  // namespace common_ground

}  // namespace starling::tom
