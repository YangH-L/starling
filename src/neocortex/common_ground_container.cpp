#include "starling/neocortex/common_ground_container.hpp"
#include "starling/neocortex/persona_container.hpp"

#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include "starling/schema/common_ground_scope.hpp"
#include "starling/tom/common_ground.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace starling::neocortex {

using starling::persistence::detail::bind_sv;
using starling::persistence::detail::make_sqlite_error;
using starling::persistence::StmtHandle;

namespace {

std::string cg_random_hex_32() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    const std::uint64_t a = rng();
    const std::uint64_t b = rng();
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(a),
                  static_cast<unsigned long long>(b));
    return std::string(buf, 32);
}

// Minimal JSON string escaping.
std::string cg_json_str(std::string_view sv) {
    std::string out;
    out.reserve(sv.size() + 2);
    out.push_back('"');
    for (char c : sv) {
        if (c == '"')       { out += "\\\""; }
        else if (c == '\\') { out += "\\\\"; }
        else                { out.push_back(c); }
    }
    out.push_back('"');
    return out;
}

}  // namespace

CommonGroundContainer::CommonGroundContainer(persistence::SqliteAdapter& adapter)
    : adapter_(adapter) {}

void CommonGroundContainer::rebuild(
    persistence::Connection& conn,
    std::string_view tenant_id,
    std::string_view cg_ref,
    std::string_view now_iso)
{
    sqlite3* db = conn.raw();

    // ── Step 1: Collect statement_ids grouped by status ───────────────────────
    // Only collect grounded, asserted_unack, suspected_diverge (ignore expired/recanted).
    std::vector<std::string> grounded;
    std::vector<std::string> asserted_unack;
    std::vector<std::string> suspected_diverge;

    {
        // A scoped ref must match the complete canonical party set. Legacy refs
        // without a separator retain the historical all-tenant materialization.
        const auto scoped_parties = schema::common_ground_parties_from_ref(cg_ref);
        std::unordered_map<std::string, std::unordered_set<std::string>> vis_cache;
        const char* sel_sql =
            "SELECT statement_id, status, parties_json FROM common_ground "
            "WHERE tenant_id=? AND status IN ('grounded','asserted_unack','suspected_diverge') "
            "  AND (superseded_by IS NULL OR superseded_by = '')";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sel_sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "CommonGroundContainer::rebuild: prepare SELECT");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            if (scoped_parties) {
                const auto* parties_text = sqlite3_column_text(h.get(), 2);
                if (parties_text == nullptr) continue;
                const auto row_parties = schema::parse_common_ground_parties_json(
                    reinterpret_cast<const char*>(parties_text));
                if (!row_parties || *row_parties != *scoped_parties) continue;
            }
            const auto* sid_txt = sqlite3_column_text(h.get(), 0);
            const auto* sta_txt = sqlite3_column_text(h.get(), 1);
            std::string sid = sid_txt ? reinterpret_cast<const char*>(sid_txt) : "";
            std::string sta = sta_txt ? reinterpret_cast<const char*>(sta_txt) : "";
            if (scoped_parties &&
                !tom::common_ground::statement_is_eligible_for_parties(
                    adapter_, tenant_id, sid, *scoped_parties, now_iso,
                    /*include_volatile=*/true, &vis_cache)) {
                continue;
            }
            if (sta == "grounded")          grounded.push_back(sid);
            else if (sta == "asserted_unack") asserted_unack.push_back(sid);
            else if (sta == "suspected_diverge") suspected_diverge.push_back(sid);
        }
    }

    // ── Step 2: Build content_json ────────────────────────────────────────────
    auto build_array = [](const std::vector<std::string>& ids) -> std::string {
        std::ostringstream out;
        out << "[";
        for (std::size_t i = 0; i < ids.size(); ++i) {
            if (i > 0) out << ",";
            out << cg_json_str(ids[i]);
        }
        out << "]";
        return out.str();
    };

    std::ostringstream cj;
    cj << "{\"grounded\":" << build_array(grounded)
       << ",\"asserted_unack\":" << build_array(asserted_unack)
       << ",\"suspected_diverge\":" << build_array(suspected_diverge)
       << "}";
    const std::string content_json = cj.str();

    // ── Step 3: CAS write into containers (kind='common_ground') ─────────────

    // Check if a row exists already.
    std::string existing_id;
    int64_t existing_version = 0;
    {
        const char* sel_sql =
            "SELECT id, version FROM containers "
            "WHERE tenant_id=? AND holder_id=? AND kind='common_ground' LIMIT 1";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sel_sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "CommonGroundContainer::rebuild: prepare SELECT containers");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, cg_ref);
        if (sqlite3_step(h.get()) == SQLITE_ROW) {
            const auto* txt = sqlite3_column_text(h.get(), 0);
            existing_id = txt ? reinterpret_cast<const char*>(txt) : "";
            existing_version = sqlite3_column_int64(h.get(), 1);
        }
    }

    if (existing_id.empty()) {
        // INSERT new row with version=1
        const std::string new_id = cg_random_hex_32();
        const char* ins_sql =
            "INSERT INTO containers("
            "id, tenant_id, kind, holder_id, scope_descriptor, "
            "content_json, version, created_at, updated_at) "
            "VALUES(?,?,'common_ground',?,'{}',?,1,?,?)";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, ins_sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "CommonGroundContainer::rebuild: prepare INSERT");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, new_id);
        bind_sv(h.get(), 2, tenant_id);
        bind_sv(h.get(), 3, cg_ref);
        bind_sv(h.get(), 4, content_json);
        bind_sv(h.get(), 5, now_iso);
        bind_sv(h.get(), 6, now_iso);
        if (sqlite3_step(h.get()) != SQLITE_DONE)
            throw make_sqlite_error(db, "CommonGroundContainer::rebuild: INSERT step");
    } else {
        // CAS: UPDATE WHERE version == existing_version
        const char* upd_sql =
            "UPDATE containers SET content_json=?, version=version+1, updated_at=? "
            "WHERE tenant_id=? AND holder_id=? AND kind='common_ground' AND version=?";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, upd_sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "CommonGroundContainer::rebuild: prepare UPDATE");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, content_json);
        bind_sv(h.get(), 2, now_iso);
        bind_sv(h.get(), 3, tenant_id);
        bind_sv(h.get(), 4, cg_ref);
        sqlite3_bind_int64(h.get(), 5, existing_version);
        if (sqlite3_step(h.get()) != SQLITE_DONE)
            throw make_sqlite_error(db, "CommonGroundContainer::rebuild: UPDATE step");
        if (sqlite3_changes(db) == 0)
            throw ConcurrentRebuildError{};
    }
}

CommonGroundView CommonGroundContainer::read(persistence::Connection& conn,
        std::string_view tenant_id, std::string_view cg_ref,
        std::string_view as_of_iso8601, bool include_volatile) {
    CommonGroundView v;
    v.tenant_id = std::string(tenant_id);
    v.cg_ref = std::string(cg_ref);
    const std::string effective_as_of = as_of_iso8601.empty()
        ? persistence::detail::iso8601_utc(std::chrono::system_clock::now())
        : std::string(as_of_iso8601);
    const bool valid_as_of =
        persistence::canonical_utc_timestamp_key(effective_as_of).has_value();
    sqlite3* db = conn.raw();
    const char* sql =
        "SELECT content_json, version, COALESCE(created_at, '') FROM containers"
        " WHERE tenant_id=?1 AND holder_id=?2 AND kind='common_ground' LIMIT 1";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "CommonGroundContainer::read prepare");
    StmtHandle h{raw};
    bind_sv(raw, 1, tenant_id);
    bind_sv(raw, 2, cg_ref);
    if (sqlite3_step(raw) != SQLITE_ROW) return v;
    const auto scoped_parties = schema::common_ground_parties_from_ref(cg_ref);
    const unsigned char* cj = sqlite3_column_text(raw, 0);
    std::string content = cj ? reinterpret_cast<const char*>(cj) : "{}";
    v.version = sqlite3_column_int(raw, 1);
    const std::string container_created_at = persistence::detail::column_text_exact(raw, 2);
    v.found = true;
    auto j = nlohmann::json::parse(content, nullptr, false);

    std::unordered_map<std::string, std::unordered_set<std::string>> vis_cache;
    auto cg_row_allows = [&](std::string_view sid, std::string_view expected_status,
                             std::vector<std::vector<std::string>>& fallback_party_sets,
                             bool* saw_matching_cg_row) -> bool {
        *saw_matching_cg_row = false;
        fallback_party_sets.clear();
        if (!persistence::detail::table_exists(db, "common_ground")) {
            return true;
        }
        const char* cg_q =
            "SELECT status, COALESCE(parties_json, '[]'), COALESCE(superseded_by, '') "
            "FROM common_ground WHERE tenant_id = ?1 AND statement_id = ?2";
        sqlite3_stmt* cg_raw = nullptr;
        if (sqlite3_prepare_v2(db, cg_q, -1, &cg_raw, nullptr) != SQLITE_OK) {
            return false;
        }
        StmtHandle cg_h(cg_raw);
        bind_sv(cg_h.get(), 1, tenant_id);
        bind_sv(cg_h.get(), 2, sid);
        bool any_row_for_scope = false;
        bool active_match = false;
        while (sqlite3_step(cg_h.get()) == SQLITE_ROW) {
            const std::string st = persistence::detail::column_text_exact(cg_h.get(), 0);
            const std::string pjson = persistence::detail::column_text_exact(cg_h.get(), 1);
            const std::string sup = persistence::detail::column_text_exact(cg_h.get(), 2);
            const auto row_parties = schema::parse_common_ground_parties_json(pjson);
            if (scoped_parties) {
                if (!row_parties || *row_parties != *scoped_parties) {
                    continue;
                }
            }
            any_row_for_scope = true;
            if (st == expected_status && sup.empty()) {
                active_match = true;
                if (row_parties && row_parties->size() >= 2) {
                    fallback_party_sets.push_back(*row_parties);
                }
            }
        }
        *saw_matching_cg_row = any_row_for_scope;
        return !any_row_for_scope || active_match;
    };

    auto any_evidence_erased = [&](std::string_view evidence_json) -> bool {
        const auto parsed = nlohmann::json::parse(
            evidence_json.empty() ? "[]" : evidence_json, nullptr, /*allow_exceptions=*/false);
        if (!parsed.is_array() || !persistence::detail::table_exists(db, "engrams")) {
            return false;
        }
        sqlite3_stmt* er_raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT 1 FROM engrams WHERE tenant_id = ?1 AND id = ?2 "
                "AND erased_at IS NOT NULL LIMIT 1",
                -1, &er_raw, nullptr) != SQLITE_OK) {
            return false;
        }
        StmtHandle er_h(er_raw);
        for (const auto& item : parsed) {
            if (!item.is_object()) continue;
            std::string eng;
            if (const auto it = item.find("engram_ref"); it != item.end() && it->is_string()) {
                eng = it->get_ref<const std::string&>();
            } else if (const auto it2 = item.find("engram_id"); it2 != item.end() && it2->is_string()) {
                eng = it2->get_ref<const std::string&>();
            }
            if (eng.empty()) continue;
            sqlite3_reset(er_h.get());
            sqlite3_clear_bindings(er_h.get());
            bind_sv(er_h.get(), 1, tenant_id);
            bind_sv(er_h.get(), 2, eng);
            if (sqlite3_step(er_h.get()) == SQLITE_ROW) {
                return true;
            }
        }
        return false;
    };

    auto render_statement_if_eligible =
        [&](const std::string& sid,
            const std::optional<std::vector<std::string>>& parties_opt) -> std::optional<std::string> {
        if (sid.empty() || !valid_as_of) return std::nullopt;
        if (parties_opt && parties_opt->size() >= 2) {
            if (!tom::common_ground::statement_is_eligible_for_parties(
                    adapter_, tenant_id, sid, *parties_opt, effective_as_of,
                    include_volatile, &vis_cache)) {
                return std::nullopt;
            }
        }
        const char* q =
            "SELECT subject_id, predicate, object_value, consolidation_state, review_status, "
            "       COALESCE(evidence_json, '[]'), COALESCE(observed_at, ''), "
            "       COALESCE(valid_from, ''), COALESCE(valid_to, '') "
            "FROM statements WHERE id=?1 AND tenant_id=?2 LIMIT 1";
        sqlite3_stmt* sr = nullptr;
        if (sqlite3_prepare_v2(db, q, -1, &sr, nullptr) != SQLITE_OK) return std::nullopt;
        StmtHandle sh{sr};
        bind_sv(sr, 1, sid);
        bind_sv(sr, 2, tenant_id);
        if (sqlite3_step(sr) != SQLITE_ROW) return std::nullopt;
        auto t = [sr](int i) {
            return persistence::detail::column_text_exact(sr, i);
        };
        const std::string cstate = t(3);
        const std::string rstatus = t(4);
        const std::string ev_json = t(5);
        const std::string observed_at = t(6);
        const std::string valid_from = t(7);
        const std::string valid_to = t(8);
        const bool state_ok =
            (cstate == "consolidated" || cstate == "archived" ||
             (include_volatile && cstate == "volatile"));
        if (!state_ok ||
            rstatus == "rejected" || rstatus == "pending_review" ||
            any_evidence_erased(ev_json)) {
            return std::nullopt;
        }
        if (!observed_at.empty()) {
            const auto cmp = persistence::try_compare_timestamps(observed_at, effective_as_of);
            if (!cmp.has_value() || *cmp > 0) return std::nullopt;
        }
        if (!valid_from.empty()) {
            const auto cmp = persistence::try_compare_timestamps(valid_from, effective_as_of);
            if (!cmp.has_value() || *cmp > 0) return std::nullopt;
        }
        if (!valid_to.empty()) {
            const auto cmp = persistence::try_compare_timestamps(valid_to, effective_as_of);
            if (!cmp.has_value() || *cmp <= 0) return std::nullopt;
        }
        return t(0) + " " + t(1) + " " + t(2);
    };

    if (!as_of_iso8601.empty()) {
        if (!valid_as_of) {
            return v;
        }
        if (persistence::detail::table_exists(db, "common_ground")) {
            const char* cg_hist_sql =
                "SELECT id, statement_id, status, COALESCE(parties_json, '[]'), "
                "       COALESCE(created_at, ''), COALESCE(grounded_at, ''), "
                "       COALESCE(expired_at, ''), COALESCE(superseded_by, ''), "
                "       COALESCE(updated_at, '') "
                "FROM common_ground WHERE tenant_id = ?1 ORDER BY rowid ASC";
            sqlite3_stmt* cg_raw = nullptr;
            if (sqlite3_prepare_v2(db, cg_hist_sql, -1, &cg_raw, nullptr) != SQLITE_OK) {
                throw make_sqlite_error(db, "CommonGroundContainer::read historical prepare");
            }
            StmtHandle cg_h(cg_raw);
            bind_sv(cg_h.get(), 1, tenant_id);
            bool saw_scope_cg_row = false;
            std::unordered_set<std::string> seen_grounded;
            std::unordered_set<std::string> seen_unack;
            std::unordered_set<std::string> seen_div;
            while (sqlite3_step(cg_h.get()) == SQLITE_ROW) {
                auto col = [&](int idx) {
                    return persistence::detail::column_text_exact(cg_h.get(), idx);
                };
                const std::string pjson = col(3);
                const auto row_parties = schema::parse_common_ground_parties_json(pjson);
                if (scoped_parties) {
                    if (!row_parties || *row_parties != *scoped_parties) {
                        continue;
                    }
                }
                saw_scope_cg_row = true;
                const std::string cg_id = col(0);
                const std::string sid = col(1);
                const std::string cur_status = col(2);
                const std::string created_at = col(4);
                const std::string grounded_at = col(5);
                const std::string expired_at = col(6);
                const std::string sup = col(7);
                const std::string updated_at = col(8);
                const auto hist = tom::common_ground::resolve_state_as_of(
                    db, tenant_id, cg_id, cur_status, created_at, grounded_at,
                    expired_at, sup, updated_at, effective_as_of);
                if (hist.superseded ||
                    (hist.status != "grounded" && hist.status != "asserted_unack" &&
                     hist.status != "suspected_diverge")) {
                    continue;
                }
                const auto& check_parties = scoped_parties ? scoped_parties : row_parties;
                auto rendered = render_statement_if_eligible(sid, check_parties);
                if (!rendered) {
                    continue;
                }
                if (hist.status == "grounded") {
                    if (seen_grounded.insert(sid).second) {
                        v.grounded.push_back(std::move(*rendered));
                    }
                } else if (hist.status == "asserted_unack") {
                    if (seen_unack.insert(sid).second) {
                        v.asserted_unack.push_back(std::move(*rendered));
                    }
                } else if (hist.status == "suspected_diverge") {
                    if (seen_div.insert(sid).second) {
                        v.suspected_diverge.push_back(std::move(*rendered));
                    }
                }
            }
            if (saw_scope_cg_row) {
                return v;
            }
        }
        if (!container_created_at.empty()) {
            const auto cmp = persistence::try_compare_timestamps(
                container_created_at, effective_as_of);
            if (!cmp.has_value() || *cmp > 0) {
                return v;
            }
        }
    }

    auto render_if_eligible = [&](const std::string& sid, std::string_view expected_status)
        -> std::optional<std::string> {
        if (sid.empty() || !valid_as_of) return std::nullopt;
        std::vector<std::vector<std::string>> row_party_sets;
        bool saw_cg_row = false;
        if (!cg_row_allows(sid, expected_status, row_party_sets, &saw_cg_row)) {
            return std::nullopt;
        }
        auto rendered = render_statement_if_eligible(sid, scoped_parties);
        if (!rendered) return std::nullopt;
        if (!scoped_parties && !row_party_sets.empty()) {
            bool any_eligible = false;
            for (const auto& rp : row_party_sets) {
                if (tom::common_ground::statement_is_eligible_for_parties(
                        adapter_, tenant_id, sid, rp, effective_as_of,
                        include_volatile, &vis_cache)) {
                    any_eligible = true;
                    break;
                }
            }
            if (!any_eligible) return std::nullopt;
        }
        return rendered;
    };
    auto fill = [&](const char* key, std::vector<std::string>& out) {
        if (j.is_object() && j.contains(key) && j[key].is_array()) {
            for (const auto& e : j[key]) {
                if (!e.is_string()) continue;
                if (auto rendered = render_if_eligible(e.get<std::string>(), key)) {
                    out.push_back(std::move(*rendered));
                }
            }
        }
    };
    fill("grounded", v.grounded);
    fill("asserted_unack", v.asserted_unack);
    fill("suspected_diverge", v.suspected_diverge);
    return v;
}

}  // namespace starling::neocortex
