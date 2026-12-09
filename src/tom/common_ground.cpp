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
            const auto& who = item.get_ref<const std::string&>();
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
        if (!item.is_object()) {
            continue;
        }
        if (const auto ref_it = item.find("engram_ref");
            ref_it != item.end() && ref_it->is_string() &&
            !ref_it->get_ref<const std::string&>().empty()) {
            out.push_back(ref_it->get_ref<const std::string&>());
        } else if (const auto id_it = item.find("engram_id");
                   id_it != item.end() && id_it->is_string() &&
                   !id_it->get_ref<const std::string&>().empty()) {
            out.push_back(id_it->get_ref<const std::string&>());
        }
    }
    return out;
}

bool any_evidence_erased(sqlite3* raw_db,
                         std::string_view tenant_id,
                         const std::vector<std::string>& engram_refs) {
    if (engram_refs.empty() || !table_exists(raw_db, "engrams")) {
        return false;
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            raw_db,
            "SELECT 1 FROM engrams WHERE tenant_id = ?1 AND id = ?2 "
            "AND erased_at IS NOT NULL LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle stmt(raw);
    return std::ranges::any_of(engram_refs, [&](const std::string& eng) {
        sqlite3_reset(stmt.get());
        sqlite3_clear_bindings(stmt.get());
        bind_sv(stmt.get(), 1, tenant_id);
        bind_sv(stmt.get(), 2, eng);
        return sqlite3_step(stmt.get()) == SQLITE_ROW;
    });
}

bool ts_le_as_of(std::string_view timestamp, std::string_view as_of) {
    if (timestamp.empty() || as_of.empty()) {
        return true;
    }
    const auto cmp = persistence::try_compare_timestamps(timestamp, as_of);
    return cmp.has_value() && *cmp <= 0;
}

bool ts_gt_as_of(std::string_view timestamp, std::string_view as_of) {
    if (timestamp.empty() || as_of.empty()) {
        return true;
    }
    const auto cmp = persistence::try_compare_timestamps(timestamp, as_of);
    return cmp.has_value() && *cmp > 0;
}

bool has_explicit_not_told_for_stmt(sqlite3* raw_db,
                                     std::string_view tenant_id,
                                     std::string_view party,
                                     std::string_view statement_id,
                                     std::string_view as_of) {
    if (!table_exists(raw_db, "cognizer_frontier_facts") || statement_id.empty()) {
        return false;
    }
    const char* sql = as_of.empty()
        ? "SELECT 1 FROM cognizer_frontier_facts "
          "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND fact_kind = 'explicit_not_told' "
          "  AND statement_id = ?3 LIMIT 1"
        : "SELECT 1 FROM cognizer_frontier_facts "
          "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND fact_kind = 'explicit_not_told' "
          "  AND statement_id = ?3 "
          "  AND starling_ts_key(?4) IS NOT NULL "
          "  AND starling_ts_key(asserted_at) IS NOT NULL "
          "  AND starling_ts_key(asserted_at) <= starling_ts_key(?4) LIMIT 1";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(raw_db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle stmt(raw);
    bind_sv(stmt.get(), 1, tenant_id);
    bind_sv(stmt.get(), 2, party);
    bind_sv(stmt.get(), 3, statement_id);
    if (!as_of.empty()) {
        bind_sv(stmt.get(), 4, as_of);
    }
    return sqlite3_step(stmt.get()) == SQLITE_ROW;
}

bool has_explicit_not_told_for_engram(sqlite3* raw_db,
                                       std::string_view tenant_id,
                                       std::string_view party,
                                       std::string_view engram_id,
                                       std::string_view as_of) {
    if (!table_exists(raw_db, "cognizer_frontier_facts") || engram_id.empty()) {
        return false;
    }
    const char* sql = as_of.empty()
        ? "SELECT 1 FROM cognizer_frontier_facts "
          "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND fact_kind = 'explicit_not_told' "
          "  AND source_engram_id = ?3 LIMIT 1"
        : "SELECT 1 FROM cognizer_frontier_facts "
          "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND fact_kind = 'explicit_not_told' "
          "  AND source_engram_id = ?3 "
          "  AND starling_ts_key(?4) IS NOT NULL "
          "  AND starling_ts_key(asserted_at) IS NOT NULL "
          "  AND starling_ts_key(asserted_at) <= starling_ts_key(?4) LIMIT 1";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(raw_db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle stmt(raw);
    bind_sv(stmt.get(), 1, tenant_id);
    bind_sv(stmt.get(), 2, party);
    bind_sv(stmt.get(), 3, engram_id);
    if (!as_of.empty()) {
        bind_sv(stmt.get(), 4, as_of);
    }
    return sqlite3_step(stmt.get()) == SQLITE_ROW;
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
    sqlite3* raw_db = adapter.connection().raw();
    const bool has_auth_col = column_exists(raw_db, "statements", "audience_authoritative");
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
    if (sqlite3_prepare_v2(raw_db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle stmt(raw);
    bind_sv(stmt.get(), 1, statement_id);
    bind_sv(stmt.get(), 2, tenant_id);
    if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return false;
    }

    const std::string state = column_text_exact(stmt.get(), 1);
    const std::string review = column_text_exact(stmt.get(), 2);
    const std::string observed_at = column_text_exact(stmt.get(), 3);
    const std::string valid_from = column_text_exact(stmt.get(), 4);
    const std::string valid_to = column_text_exact(stmt.get(), 5);
    const std::string pb_json = column_text_exact(stmt.get(), 6);
    const std::string ev_json = column_text_exact(stmt.get(), 7);
    const bool aud_auth = sqlite3_column_int(stmt.get(), 8) != 0;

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
    if (any_evidence_erased(raw_db, tenant_id, eng_refs)) {
        return false;
    }
    for (const auto& party : parties) {
        if (has_explicit_not_told_for_stmt(raw_db, tenant_id, party, statement_id, as_of_iso8601)) {
            return false;
        }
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
            if (!eng_refs.empty()) {
                bool any_unblocked = false;
                for (const auto& eng : eng_refs) {
                    if (!has_explicit_not_told_for_engram(
                            raw_db, tenant_id, party, eng, as_of_iso8601)) {
                        any_unblocked = true;
                        break;
                    }
                }
                if (!any_unblocked) {
                    return false;
                }
            }
        }
        return true;
    }

    // Legacy / non-authoritative statement: never accept perceived_by_json alone as
    // proof that non-holder parties witnessed the claim. Exclude immediately if
    // non-empty perceived_by_json omits any party, and require timely independent
    // witness evidence (<= as_of) on an attached non-excluded engram for every party.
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
            if (has_explicit_not_told_for_engram(raw_db, tenant_id, party, eng, as_of_iso8601)) {
                continue;
            }
            const auto witness = cognizer::check_non_statement_witness(raw_db, tenant_id, party, eng);
            if (!witness.authorized) {
                continue;
            }
            if (!as_of_iso8601.empty()) {
                if (!witness.earliest_witness_ts.has_value() || witness.earliest_witness_ts->empty() ||
                    !ts_le_as_of(*witness.earliest_witness_ts, as_of_iso8601)) {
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
    std::string_view as_of_iso8601)
{
    if (as_of_iso8601.empty()) {
        return CommonGroundHistoricalState{std::string(cur_status), !superseded_by.empty()};
    }
    if (!persistence::canonical_utc_timestamp_key(as_of_iso8601).has_value()) {
        return CommonGroundHistoricalState{"", true};
    }

    if (table_exists(raw_db, "grounding_acts")) {
        sqlite3_stmt* acts_raw = nullptr;
        if (sqlite3_prepare_v2(
                raw_db,
                "SELECT act FROM grounding_acts "
                "WHERE tenant_id = ?1 AND common_ground_id = ?2 "
                "  AND starling_ts_key(?3) IS NOT NULL "
                "  AND starling_ts_key(occurred_at) IS NOT NULL "
                "  AND starling_ts_key(occurred_at) <= starling_ts_key(?3) "
                "ORDER BY starling_ts_key(occurred_at) ASC, "
                "  CASE "
                "    WHEN act = 'assert' THEN 0 "
                "    WHEN COALESCE(metadata_json, '{}') LIKE '%\"legacy_backfill\":true%' "
                "      OR (act = 'acknowledge' AND COALESCE(actor_cognizer_id, '') = '' AND COALESCE(statement_id, '') <> '') "
                "      THEN 1 "
                "    ELSE 2 "
                "  END ASC, "
                "  rowid ASC",
                -1, &acts_raw, nullptr) == SQLITE_OK) {
            StmtHandle acts_h(acts_raw);
            bind_sv(acts_h.get(), 1, tenant_id);
            bind_sv(acts_h.get(), 2, cg_id);
            bind_sv(acts_h.get(), 3, as_of_iso8601);
            bool saw_act = false;
            std::string hist_status;
            bool hist_superseded = false;
            while (sqlite3_step(acts_h.get()) == SQLITE_ROW) {
                saw_act = true;
                const std::string act = column_text_exact(acts_h.get(), 0);
                if (act == "assert") {
                    hist_status = "asserted_unack";
                } else if (act == "acknowledge") {
                    hist_status = "grounded";
                } else if (act == "repair" || act == "unground" || act == "timeout") {
                    hist_status = "suspected_diverge";
                } else if (act == "withdraw") {
                    hist_status = "recanted";
                } else if (act == "expire") {
                    hist_status = "expired";
                } else if (act == "supersede") {
                    hist_superseded = true;
                }
            }
            if (saw_act) {
                if ((hist_status == "asserted_unack" || hist_status == "suspected_diverge") &&
                    !grounded_at.empty() &&
                    ts_le_as_of(grounded_at, as_of_iso8601)) {
                    bool has_ack_by_grounded = false;
                    bool has_downgrade_between = false;
                    {
                        sqlite3_stmt* chk_raw = nullptr;
                        if (sqlite3_prepare_v2(
                                raw_db,
                                "SELECT 1 FROM grounding_acts "
                                "WHERE tenant_id = ?1 AND common_ground_id = ?2 AND act = 'acknowledge' "
                                "  AND starling_ts_key(?3) IS NOT NULL "
                                "  AND starling_ts_key(occurred_at) IS NOT NULL "
                                "  AND starling_ts_key(occurred_at) <= starling_ts_key(?3) LIMIT 1",
                                -1, &chk_raw, nullptr) == SQLITE_OK) {
                            StmtHandle chk_h(chk_raw);
                            bind_sv(chk_h.get(), 1, tenant_id);
                            bind_sv(chk_h.get(), 2, cg_id);
                            bind_sv(chk_h.get(), 3, grounded_at);
                            has_ack_by_grounded = (sqlite3_step(chk_h.get()) == SQLITE_ROW);
                        }
                    }
                    if (!has_ack_by_grounded) {
                        sqlite3_stmt* dg_raw = nullptr;
                        if (sqlite3_prepare_v2(
                                raw_db,
                                "SELECT 1 FROM grounding_acts "
                                "WHERE tenant_id = ?1 AND common_ground_id = ?2 "
                                "  AND act IN ('repair','unground','timeout','withdraw','expire') "
                                "  AND starling_ts_key(?3) IS NOT NULL "
                                "  AND starling_ts_key(?4) IS NOT NULL "
                                "  AND starling_ts_key(occurred_at) IS NOT NULL "
                                "  AND starling_ts_key(occurred_at) >= starling_ts_key(?3) "
                                "  AND starling_ts_key(occurred_at) <= starling_ts_key(?4) LIMIT 1",
                                -1, &dg_raw, nullptr) == SQLITE_OK) {
                            StmtHandle dg_h(dg_raw);
                            bind_sv(dg_h.get(), 1, tenant_id);
                            bind_sv(dg_h.get(), 2, cg_id);
                            bind_sv(dg_h.get(), 3, grounded_at);
                            bind_sv(dg_h.get(), 4, as_of_iso8601);
                            has_downgrade_between = (sqlite3_step(dg_h.get()) == SQLITE_ROW);
                        }
                    }
                    if (!has_ack_by_grounded && !has_downgrade_between) {
                        hist_status = "grounded";
                    }
                }
                if (hist_status == "asserted_unack" &&
                    cur_status == "suspected_diverge" &&
                    grounded_at.empty() &&
                    !updated_at.empty() &&
                    ts_le_as_of(updated_at, as_of_iso8601)) {
                    sqlite3_stmt* latest_raw = nullptr;
                    if (sqlite3_prepare_v2(
                            raw_db,
                            "SELECT act FROM grounding_acts "
                            "WHERE tenant_id = ?1 AND common_ground_id = ?2 "
                            "ORDER BY starling_ts_key(occurred_at) DESC, "
                            "  CASE "
                            "    WHEN act = 'assert' THEN 0 "
                            "    WHEN COALESCE(metadata_json, '{}') LIKE '%\"legacy_backfill\":true%' "
                            "      OR (act = 'acknowledge' AND COALESCE(actor_cognizer_id, '') = '' AND COALESCE(statement_id, '') <> '') "
                            "      THEN 1 "
                            "    ELSE 2 "
                            "  END DESC, "
                            "  rowid DESC LIMIT 1",
                            -1, &latest_raw, nullptr) == SQLITE_OK) {
                        StmtHandle latest_h(latest_raw);
                        bind_sv(latest_h.get(), 1, tenant_id);
                        bind_sv(latest_h.get(), 2, cg_id);
                        if (sqlite3_step(latest_h.get()) == SQLITE_ROW &&
                            column_text_exact(latest_h.get(), 0) == "assert") {
                            hist_status = "suspected_diverge";
                        }
                    }
                }
                return CommonGroundHistoricalState{std::move(hist_status), hist_superseded};
            }

            // No acts occurred <= as_of. Inspect the earliest future act (> as_of)
            // so a future repair/expiry/withdraw/supersede on a legacy row never
            // erases valid earlier history at as_of.
            sqlite3_stmt* fut_raw = nullptr;
            if (sqlite3_prepare_v2(
                    raw_db,
                    "SELECT act FROM grounding_acts "
                    "WHERE tenant_id = ?1 AND common_ground_id = ?2 "
                    "  AND starling_ts_key(?3) IS NOT NULL "
                    "  AND starling_ts_key(occurred_at) IS NOT NULL "
                    "  AND starling_ts_key(occurred_at) > starling_ts_key(?3) "
                    "ORDER BY starling_ts_key(occurred_at) ASC, "
                    "  CASE "
                    "    WHEN act = 'assert' THEN 0 "
                    "    WHEN COALESCE(metadata_json, '{}') LIKE '%\"legacy_backfill\":true%' "
                    "      OR (act = 'acknowledge' AND COALESCE(actor_cognizer_id, '') = '' AND COALESCE(statement_id, '') <> '') "
                    "      THEN 1 "
                    "    ELSE 2 "
                    "  END ASC, "
                    "  rowid ASC LIMIT 1",
                    -1, &fut_raw, nullptr) == SQLITE_OK) {
                StmtHandle fut_h(fut_raw);
                bind_sv(fut_h.get(), 1, tenant_id);
                bind_sv(fut_h.get(), 2, cg_id);
                bind_sv(fut_h.get(), 3, as_of_iso8601);
                if (sqlite3_step(fut_h.get()) == SQLITE_ROW) {
                    const std::string first_future_act = column_text_exact(fut_h.get(), 0);
                    if (!ts_le_as_of(created_at, as_of_iso8601)) {
                        return CommonGroundHistoricalState{"", false};
                    }
                    if (!expired_at.empty() && !ts_gt_as_of(expired_at, as_of_iso8601)) {
                        return CommonGroundHistoricalState{"expired", false};
                    }
                    if (first_future_act == "assert") {
                        return CommonGroundHistoricalState{"", false};
                    }
                    if (first_future_act == "acknowledge") {
                        if (!grounded_at.empty() && ts_le_as_of(grounded_at, as_of_iso8601)) {
                            return CommonGroundHistoricalState{"grounded", false};
                        }
                        return CommonGroundHistoricalState{"asserted_unack", false};
                    }
                    if (first_future_act == "expire" || first_future_act == "supersede" ||
                        first_future_act == "unground" || first_future_act == "repair" ||
                        first_future_act == "withdraw" || first_future_act == "timeout") {
                        if (!grounded_at.empty() && ts_le_as_of(grounded_at, as_of_iso8601)) {
                            return CommonGroundHistoricalState{"grounded", false};
                        }
                        if (!grounded_at.empty() && ts_gt_as_of(grounded_at, as_of_iso8601)) {
                            return CommonGroundHistoricalState{"asserted_unack", false};
                        }
                        if (first_future_act == "expire" || first_future_act == "unground" ||
                            first_future_act == "supersede") {
                            return CommonGroundHistoricalState{"grounded", false};
                        }
                        if (first_future_act == "repair" || first_future_act == "withdraw" ||
                            first_future_act == "timeout") {
                            return CommonGroundHistoricalState{"asserted_unack", false};
                        }
                        return CommonGroundHistoricalState{"", false};
                    }
                }
            }
        }
    }

    if (!ts_le_as_of(created_at, as_of_iso8601)) {
        return CommonGroundHistoricalState{"", false};
    }
    if (!expired_at.empty() && !ts_gt_as_of(expired_at, as_of_iso8601)) {
        return CommonGroundHistoricalState{"expired", false};
    }
    if (cur_status == "grounded" && !grounded_at.empty() && !ts_le_as_of(grounded_at, as_of_iso8601)) {
        return CommonGroundHistoricalState{"asserted_unack", false};
    }
    if (cur_status == "suspected_diverge" &&
        grounded_at.empty() &&
        !updated_at.empty() &&
        ts_gt_as_of(updated_at, as_of_iso8601)) {
        return CommonGroundHistoricalState{"asserted_unack", false};
    }
    const bool hist_superseded = !superseded_by.empty() && !ts_gt_as_of(updated_at, as_of_iso8601);
    return CommonGroundHistoricalState{std::string(cur_status), hist_superseded};
}

std::vector<CommonGroundEntry> query(
    persistence::SqliteAdapter& adapter,
    std::string_view self_id,
    std::string_view target_id,
    std::string_view tenant_id,
    std::string_view as_of_iso8601,
    bool include_volatile)
{
    std::vector<CommonGroundEntry> out;
    if (!as_of_iso8601.empty() &&
        !persistence::canonical_utc_timestamp_key(as_of_iso8601).has_value()) {
        return out;
    }
    sqlite3* db = adapter.connection().raw();

    const char* sql =
        "SELECT cg.id, cg.tenant_id, cg.statement_id, cg.status, cg.parties_json, "
        "       COALESCE(cg.created_at, ''), COALESCE(cg.grounded_at, ''), "
        "       COALESCE(cg.expired_at, ''), COALESCE(cg.superseded_by, ''), "
        "       COALESCE(cg.updated_at, '') "
        "FROM common_ground cg "
        "WHERE cg.tenant_id = ?1";

    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        return out;
    }

    StmtHandle h(raw);
    const std::string as_of(as_of_iso8601);
    bind_sv(h.get(), 1, tenant_id);

    std::unordered_map<std::string, std::unordered_set<std::string>> visible_by_party;
    while (sqlite3_step(h.get()) == SQLITE_ROW) {
        const std::string cg_id = column_text_exact(h.get(), 0);
        const std::string statement_id = column_text_exact(h.get(), 2);
        const std::string cur_status = column_text_exact(h.get(), 3);
        const std::string parties_json = column_text_exact(h.get(), 4);
        const std::string created_at = column_text_exact(h.get(), 5);
        const std::string grounded_at = column_text_exact(h.get(), 6);
        const std::string expired_at = column_text_exact(h.get(), 7);
        const std::string superseded_by = column_text_exact(h.get(), 8);
        const std::string updated_at = column_text_exact(h.get(), 9);
        const auto parties = schema::parse_common_ground_parties_json(parties_json);
        if (!parties ||
            std::find(parties->begin(), parties->end(), self_id) == parties->end() ||
            std::find(parties->begin(), parties->end(), target_id) == parties->end()) {
            continue;
        }
        const CommonGroundHistoricalState hist = resolve_state_as_of(
            db, tenant_id, cg_id, cur_status, created_at, grounded_at,
            expired_at, superseded_by, updated_at, as_of);
        if (hist.superseded ||
            (hist.status != "grounded" && hist.status != "asserted_unack" &&
             hist.status != "suspected_diverge")) {
            continue;
        }
        if (!statement_is_eligible_for_parties(
                adapter, tenant_id, statement_id, *parties, as_of,
                include_volatile, &visible_by_party)) {
            continue;
        }

        CommonGroundEntry e;
        e.id            = cg_id;
        e.tenant_id     = column_text_exact(h.get(), 1);
        e.statement_id  = statement_id;
        e.status        = hist.status;
        e.parties_json  = parties_json;
        e.created_at    = created_at;
        e.updated_at    = updated_at;
        out.push_back(std::move(e));
    }
    return out;
}

}  // namespace starling::tom::common_ground
