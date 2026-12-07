#include "starling/tom/common_ground.hpp"

#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/sqlite_handles.hpp"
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

}  // namespace

std::vector<CommonGroundEntry> query(
    persistence::SqliteAdapter& adapter,
    std::string_view self_id,
    std::string_view target_id,
    std::string_view tenant_id,
    std::string_view as_of_iso8601)
{
    std::vector<CommonGroundEntry> out;
    sqlite3* db = adapter.connection().raw();

    // Verify underlying statement lifecycle, temporal bounds/observation cutoff,
    // non-erasure, and party witnesses before returning historical common-ground IDs.
    const char* sql =
        "SELECT cg.id, cg.tenant_id, cg.statement_id, cg.status, cg.parties_json, "
        "       cg.created_at, cg.updated_at, "
        "       COALESCE(s.perceived_by_json, '[]'), COALESCE(s.evidence_json, '[]') "
        "FROM common_ground cg "
        "JOIN statements s ON s.id = cg.statement_id AND s.tenant_id = cg.tenant_id "
        "WHERE cg.tenant_id = ?1 "
        "  AND cg.status IN ('grounded','asserted_unack','suspected_diverge') "
        "  AND (cg.grounded_at IS NULL OR cg.grounded_at = '' "
        "       OR ?2 = '' OR starling_ts_key(cg.grounded_at) <= starling_ts_key(?2)) "
        "  AND (cg.expired_at IS NULL OR cg.expired_at = '' "
        "       OR ?2 = '' OR starling_ts_key(cg.expired_at) > starling_ts_key(?2)) "
        "  AND s.consolidation_state <> 'forgotten' "
        "  AND s.review_status NOT IN ('rejected','pending_review') "
        "  AND (s.observed_at IS NULL OR s.observed_at = '' "
        "       OR ?2 = '' OR starling_ts_key(s.observed_at) <= starling_ts_key(?2)) "
        "  AND (s.valid_from IS NULL OR s.valid_from = '' "
        "       OR ?2 = '' OR starling_ts_key(s.valid_from) <= starling_ts_key(?2)) "
        "  AND (s.valid_to IS NULL OR s.valid_to = '' "
        "       OR ?2 = '' OR starling_ts_key(s.valid_to) > starling_ts_key(?2))";

    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        return out;
    }

    StmtHandle h(raw);
    const std::string as_of(as_of_iso8601);
    bind_sv(h.get(), 1, tenant_id);
    bind_sv(h.get(), 2, as_of);

    cognizer::KnowledgeFrontier frontier(adapter);
    std::unordered_map<std::string, std::unordered_set<std::string>> visible_by_party;
    auto party_sees_any = [&](const std::string& party,
                              const std::vector<std::string>& eng_refs) -> bool {
        if (eng_refs.empty()) {
            return false;
        }
        auto it = visible_by_party.find(party);
        if (it == visible_by_party.end()) {
            it = visible_by_party.emplace(
                party, frontier.visible_engrams_at(tenant_id, party, as_of)).first;
        }
        for (const auto& eng : eng_refs) {
            if (it->second.contains(eng)) {
                return true;
            }
        }
        return false;
    };

    std::unordered_set<std::string> pb_members;
    while (sqlite3_step(h.get()) == SQLITE_ROW) {
        const std::string parties_json = column_text_exact(h.get(), 4);
        const auto parties = schema::parse_common_ground_parties_json(parties_json);
        if (!parties ||
            std::find(parties->begin(), parties->end(), self_id) == parties->end() ||
            std::find(parties->begin(), parties->end(), target_id) == parties->end()) {
            continue;
        }

        const std::string pb_json = column_text_exact(h.get(), 7);
        const std::string ev_json = column_text_exact(h.get(), 8);
        const auto eng_refs = extract_engram_refs(ev_json);
        if (any_evidence_erased(db, tenant_id, eng_refs)) {
            continue;
        }

        const bool non_empty_pb = json_array_members(pb_json, pb_members);
        bool all_witnessed = true;
        if (non_empty_pb) {
            for (const auto& party : *parties) {
                if (!pb_members.contains(party)) {
                    all_witnessed = false;
                    break;
                }
            }
        } else {
            // No fail-open on empty perceived_by_json: require affirmative tracked frontier visibility.
            for (const auto& party : *parties) {
                if (!party_sees_any(party, eng_refs)) {
                    all_witnessed = false;
                    break;
                }
            }
        }
        if (!all_witnessed) {
            continue;
        }

        CommonGroundEntry e;
        e.id            = column_text_exact(h.get(), 0);
        e.tenant_id     = column_text_exact(h.get(), 1);
        e.statement_id  = column_text_exact(h.get(), 2);
        e.status        = column_text_exact(h.get(), 3);
        e.parties_json  = parties_json;
        e.created_at    = column_text_exact(h.get(), 5);
        e.updated_at    = column_text_exact(h.get(), 6);
        out.push_back(std::move(e));
    }
    return out;
}

}  // namespace starling::tom::common_ground
