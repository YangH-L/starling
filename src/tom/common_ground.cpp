#include "starling/tom/common_ground.hpp"

#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include "starling/schema/common_ground_scope.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace starling::tom::common_ground {

namespace {
using starling::persistence::StmtHandle;
using starling::persistence::detail::bind_sv;
using starling::persistence::detail::column_exists;
using starling::persistence::detail::column_text_exact;
using starling::persistence::detail::table_exists;

bool json_array_members(std::string_view json_text, std::unordered_set<std::string>& out) {
    out.clear();
    if (json_text.empty()) {
        return false;
    }
    const auto parsed = nlohmann::json::parse(json_text, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array() || parsed.empty()) {
        return false;
    }
    for (const auto& item : parsed) {
        if (item.is_string()) {
            const std::string& who = item.get_ref<const std::string&>();
            if (!who.empty()) {
                out.insert(who);
            }
        }
    }
    return !out.empty();
}

std::vector<std::string> extract_engram_refs(std::string_view evidence_json) {
    std::vector<std::string> out;
    if (evidence_json.empty()) {
        return out;
    }
    const auto parsed = nlohmann::json::parse(evidence_json, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) {
        return out;
    }
    for (const auto& item : parsed) {
        if (!item.is_object()) continue;
        if (const auto it = item.find("engram_ref");
            it != item.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) {
            out.push_back(it->get_ref<const std::string&>());
        } else if (const auto it2 = item.find("engram_id");
                   it2 != item.end() && it2->is_string() &&
                   !it2->get_ref<const std::string&>().empty()) {
            out.push_back(it2->get_ref<const std::string&>());
        }
    }
    return out;
}

bool any_evidence_erased(sqlite3* db,
                         std::string_view tenant_id,
                         const std::vector<std::string>& engram_refs) {
    if (engram_refs.empty() || !table_exists(db, "engrams")) {
        return false;
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            db,
            "SELECT 1 FROM engrams WHERE tenant_id = ?1 AND id = ?2 "
            "AND erased_at IS NOT NULL LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle h(raw);
    for (const auto& eng : engram_refs) {
        sqlite3_reset(h.get());
        sqlite3_clear_bindings(h.get());
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, eng);
        if (sqlite3_step(h.get()) == SQLITE_ROW) {
            return true;
        }
    }
    return false;
}

bool ts_le_as_of(std::string_view ts, std::string_view as_of) {
    if (ts.empty() || as_of.empty()) return true;
    const auto cmp = persistence::try_compare_timestamps(ts, as_of);
    return cmp.has_value() && *cmp <= 0;
}

bool ts_gt_as_of(std::string_view ts, std::string_view as_of) {
    if (ts.empty() || as_of.empty()) return true;
    const auto cmp = persistence::try_compare_timestamps(ts, as_of);
    return cmp.has_value() && *cmp > 0;
}

}  // namespace

bool statement_is_eligible_for_parties(
    persistence::SqliteAdapter& adapter,
    std::string_view tenant_id,
    std::string_view statement_id,
    const std::vector<std::string>& parties,
    std::string_view as_of_iso8601,
    bool include_volatile,
    std::unordered_map<std::string, std::unordered_set<std::string>>* /*visible_cache*/)
{
    if (tenant_id.empty() || statement_id.empty() || parties.size() < 2) {
        return false;
    }
    if (!as_of_iso8601.empty() &&
        !persistence::canonical_utc_timestamp_key(as_of_iso8601).has_value()) {
        return false;
    }
    sqlite3* db = adapter.connection().raw();
    const bool has_auth_col = column_exists(db, "statements", "audience_authoritative");
    const char* sql = has_auth_col
        ? "SELECT COALESCE(holder_id, ''), consolidation_state, review_status, "
          "       COALESCE(observed_at, ''), COALESCE(valid_from, ''), COALESCE(valid_to, ''), "
          "       COALESCE(perceived_by_json, '[]'), COALESCE(evidence_json, '[]'), "
          "       COALESCE(audience_authoritative, 0) "
          "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1"
        : "SELECT COALESCE(holder_id, ''), consolidation_state, review_status, "
          "       COALESCE(observed_at, ''), COALESCE(valid_from, ''), COALESCE(valid_to, ''), "
          "       COALESCE(perceived_by_json, '[]'), COALESCE(evidence_json, '[]'), "
          "       0 "
          "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle h(raw);
    bind_sv(h.get(), 1, statement_id);
    bind_sv(h.get(), 2, tenant_id);
    if (sqlite3_step(h.get()) != SQLITE_ROW) {
        return false;
    }

    const std::string state = column_text_exact(h.get(), 1);
    const std::string review = column_text_exact(h.get(), 2);
    const std::string observed_at = column_text_exact(h.get(), 3);
    const std::string valid_from = column_text_exact(h.get(), 4);
    const std::string valid_to = column_text_exact(h.get(), 5);
    const std::string pb_json = column_text_exact(h.get(), 6);
    const std::string ev_json = column_text_exact(h.get(), 7);
    const bool aud_auth = sqlite3_column_int(h.get(), 8) != 0;

    if (state == "forgotten") {
        return false;
    }
    if (include_volatile) {
        if (state != "volatile" && state != "consolidated" && state != "archived") {
            return false;
        }
    } else {
        if (state != "consolidated" && state != "archived") {
            return false;
        }
    }
    if (review == "rejected" || review == "pending_review") {
        return false;
    }
    if (!ts_le_as_of(observed_at, as_of_iso8601) ||
        !ts_le_as_of(valid_from, as_of_iso8601) ||
        !ts_gt_as_of(valid_to, as_of_iso8601)) {
        return false;
    }

    const auto eng_refs = extract_engram_refs(ev_json);
    if (any_evidence_erased(db, tenant_id, eng_refs)) {
        return false;
    }

    std::unordered_set<std::string> pb_members;
    const bool non_empty_pb = json_array_members(pb_json, pb_members);
    if (aud_auth) {
        if (!non_empty_pb) {
            return false;
        }
        for (const auto& party : parties) {
            if (!pb_members.contains(party)) {
                return false;
            }
        }
        return true;
    }

    // Legacy / non-authoritative statement: never accept perceived_by_json alone as
    // proof that non-holder parties witnessed the claim. Exclude immediately if
    // non-empty perceived_by_json omits any party, and require timely independent
    // witness evidence (<= as_of) on an attached engram for every party.
    if (non_empty_pb) {
        for (const auto& party : parties) {
            if (!pb_members.contains(party)) {
                return false;
            }
        }
    }
    if (eng_refs.empty()) {
        return false;
    }
    for (const auto& party : parties) {
        bool party_witnessed = false;
        for (const auto& eng : eng_refs) {
            const auto w = cognizer::check_non_statement_witness(db, tenant_id, party, eng);
            if (!w.authorized) {
                continue;
            }
            if (!as_of_iso8601.empty() && w.earliest_witness_ts.has_value() &&
                !w.earliest_witness_ts->empty()) {
                if (!ts_le_as_of(*w.earliest_witness_ts, as_of_iso8601)) {
                    continue;
                }
            }
            party_witnessed = true;
            break;
        }
        if (!party_witnessed) {
            return false;
        }
    }
    return true;
}

std::vector<CommonGroundEntry> query(
    persistence::SqliteAdapter& adapter,
    std::string_view self_id,
    std::string_view target_id,
    std::string_view tenant_id,
    std::string_view as_of_iso8601)
{
    std::vector<CommonGroundEntry> out;
    if (!as_of_iso8601.empty() &&
        !persistence::canonical_utc_timestamp_key(as_of_iso8601).has_value()) {
        return out;
    }
    sqlite3* db = adapter.connection().raw();

    const char* sql =
        "SELECT cg.id, cg.tenant_id, cg.statement_id, cg.status, cg.parties_json, "
        "       cg.created_at, cg.updated_at "
        "FROM common_ground cg "
        "WHERE cg.tenant_id = ?1 "
        "  AND cg.status IN ('grounded','asserted_unack','suspected_diverge') "
        "  AND (cg.grounded_at IS NULL OR cg.grounded_at = '' "
        "       OR ?2 = '' OR starling_ts_key(cg.grounded_at) <= starling_ts_key(?2)) "
        "  AND (cg.expired_at IS NULL OR cg.expired_at = '' "
        "       OR ?2 = '' OR starling_ts_key(cg.expired_at) > starling_ts_key(?2))";

    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        return out;
    }

    StmtHandle h(raw);
    const std::string as_of(as_of_iso8601);
    bind_sv(h.get(), 1, tenant_id);
    bind_sv(h.get(), 2, as_of);

    std::unordered_map<std::string, std::unordered_set<std::string>> visible_by_party;
    while (sqlite3_step(h.get()) == SQLITE_ROW) {
        const std::string statement_id = column_text_exact(h.get(), 2);
        const std::string parties_json = column_text_exact(h.get(), 4);
        const auto parties = schema::parse_common_ground_parties_json(parties_json);
        if (!parties ||
            std::find(parties->begin(), parties->end(), self_id) == parties->end() ||
            std::find(parties->begin(), parties->end(), target_id) == parties->end()) {
            continue;
        }
        if (!statement_is_eligible_for_parties(
                adapter, tenant_id, statement_id, *parties, as_of,
                /*include_volatile=*/true, &visible_by_party)) {
            continue;
        }

        CommonGroundEntry e;
        e.id            = column_text_exact(h.get(), 0);
        e.tenant_id     = column_text_exact(h.get(), 1);
        e.statement_id  = statement_id;
        e.status        = column_text_exact(h.get(), 3);
        e.parties_json  = parties_json;
        e.created_at    = column_text_exact(h.get(), 5);
        e.updated_at    = column_text_exact(h.get(), 6);
        out.push_back(std::move(e));
    }
    return out;
}

}  // namespace starling::tom::common_ground
