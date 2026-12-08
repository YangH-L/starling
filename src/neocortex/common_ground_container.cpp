#include "starling/neocortex/common_ground_container.hpp"
#include "starling/neocortex/persona_container.hpp"

#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include "starling/schema/common_ground_scope.hpp"
#include "starling/tom/common_ground.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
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

std::string cg_now_utc_nanos_iso8601() {
    const auto now = std::chrono::system_clock::now();
    auto secs = std::chrono::time_point_cast<std::chrono::seconds>(now);
    if (secs > now) {
        secs -= std::chrono::seconds{1};
    }
    const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(now - secs).count();
    const std::time_t epoch_sec = std::chrono::system_clock::to_time_t(secs);
    std::tm utc_tm{};
    gmtime_r(&epoch_sec, &utc_tm);
    std::array<char, 24> prefix{};
    const std::size_t prefix_len =
        std::strftime(prefix.data(), prefix.size(), "%Y-%m-%dT%H:%M:%S", &utc_tm);
    std::string out(prefix.data(), prefix_len);
    out.push_back('.');
    const std::string frac = std::to_string(static_cast<long long>(nanos));
    if (frac.size() < 9U) {
        out.append(9U - frac.size(), '0');
    }
    out += frac;
    out.push_back('Z');
    return out;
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

    // Check if a row exists already before scanning common_ground so we can
    // disambiguate pre-ledger materialized entries from rows created at existing_ts.
    std::string existing_id;
    int64_t existing_version = 0;
    std::string existing_content_json;
    std::string existing_created_at;
    std::string existing_updated_at;
    {
        const char* sel_sql =
            "SELECT id, version, COALESCE(content_json, '{}'), "
            "       COALESCE(created_at, ''), COALESCE(updated_at, '') FROM containers "
            "WHERE tenant_id=? AND holder_id=? AND kind='common_ground' LIMIT 1";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sel_sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(db, "CommonGroundContainer::rebuild: prepare SELECT containers");
        }
        StmtHandle stmt_handle(raw);
        bind_sv(stmt_handle.get(), 1, tenant_id);
        bind_sv(stmt_handle.get(), 2, cg_ref);
        if (sqlite3_step(stmt_handle.get()) == SQLITE_ROW) {
            existing_id = persistence::detail::column_text_exact(stmt_handle.get(), 0);
            existing_version = sqlite3_column_int64(stmt_handle.get(), 1);
            existing_content_json = persistence::detail::column_text_exact(stmt_handle.get(), 2);
            existing_created_at = persistence::detail::column_text_exact(stmt_handle.get(), 3);
            existing_updated_at = persistence::detail::column_text_exact(stmt_handle.get(), 4);
        }
    }
    const std::string& existing_ts =
        !existing_updated_at.empty() ? existing_updated_at : existing_created_at;

    // ── Step 1: Collect statement_ids grouped by status ───────────────────────
    // Only collect grounded, asserted_unack, suspected_diverge (ignore expired/recanted).
    std::vector<std::string> grounded;
    std::vector<std::string> asserted_unack;
    std::vector<std::string> suspected_diverge;
    std::unordered_set<std::string> all_ledger_sids;
    std::unordered_map<std::string, std::string> min_ledger_created_at;
    std::unordered_set<std::string> undated_ledger_sids;
    std::unordered_map<std::string, std::unordered_set<std::string>> ledger_statuses_at_existing_ts;
    std::unordered_set<std::string> seen_grounded;
    std::unordered_set<std::string> seen_unack;
    std::unordered_set<std::string> seen_div;

    {
        // A scoped ref must match the complete canonical party set. Legacy refs
        // without a separator retain the historical all-tenant materialization.
        const auto scoped_parties = schema::common_ground_parties_from_ref(cg_ref);
        std::unordered_map<std::string, std::unordered_set<std::string>> vis_cache;
        const char* sel_sql =
            "SELECT statement_id, status, parties_json, COALESCE(superseded_by, ''), "
            "       COALESCE(created_at, ''), id, COALESCE(grounded_at, ''), "
            "       COALESCE(expired_at, ''), COALESCE(updated_at, '') "
            "FROM common_ground WHERE tenant_id=?";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sel_sql, -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "CommonGroundContainer::rebuild: prepare SELECT");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            if (scoped_parties) {
                const std::string pjson = persistence::detail::column_text_exact(h.get(), 2);
                if (pjson.empty()) {
                    continue;
                }
                const auto row_parties = schema::parse_common_ground_parties_json(pjson);
                if (!row_parties || *row_parties != *scoped_parties) continue;
            }
            const std::string sid = persistence::detail::column_text_exact(h.get(), 0);
            const std::string sta = persistence::detail::column_text_exact(h.get(), 1);
            const std::string sup = persistence::detail::column_text_exact(h.get(), 3);
            const std::string row_created_at = persistence::detail::column_text_exact(h.get(), 4);
            const std::string cg_id = persistence::detail::column_text_exact(h.get(), 5);
            const std::string row_grounded_at = persistence::detail::column_text_exact(h.get(), 6);
            const std::string row_expired_at = persistence::detail::column_text_exact(h.get(), 7);
            const std::string row_updated_at = persistence::detail::column_text_exact(h.get(), 8);
            if (!sid.empty()) {
                all_ledger_sids.insert(sid);
                if (row_created_at.empty() ||
                    !persistence::canonical_utc_timestamp_key(row_created_at).has_value()) {
                    undated_ledger_sids.insert(sid);
                } else {
                    auto found = min_ledger_created_at.find(sid);
                    if (found == min_ledger_created_at.end()) {
                        min_ledger_created_at.emplace(sid, row_created_at);
                    } else {
                        const auto cmp = persistence::try_compare_timestamps(
                            row_created_at, found->second);
                        if (cmp.has_value() && *cmp < 0) {
                            found->second = row_created_at;
                        }
                    }
                    if (!existing_ts.empty()) {
                        const auto cmp_ex = persistence::try_compare_timestamps(
                            row_created_at, existing_ts);
                        if (cmp_ex.has_value() && *cmp_ex == 0) {
                            auto& statuses = ledger_statuses_at_existing_ts[sid];
                            const auto at_ex = tom::common_ground::resolve_state_as_of(
                                db, tenant_id, cg_id, sta, row_created_at, row_grounded_at,
                                row_expired_at, sup, row_updated_at, existing_ts);
                            if (!at_ex.superseded && !at_ex.status.empty()) {
                                statuses.insert(at_ex.status);
                            }
                            if (!row_grounded_at.empty()) {
                                const auto gcmp = persistence::try_compare_timestamps(
                                    row_grounded_at, existing_ts);
                                if (gcmp.has_value() && *gcmp <= 0) {
                                    statuses.insert("grounded");
                                }
                            }
                            if (persistence::detail::table_exists(db, "grounding_acts")) {
                                sqlite3_stmt* act_raw = nullptr;
                                if (sqlite3_prepare_v2(
                                        db,
                                        "SELECT act, COALESCE(occurred_at, '') FROM grounding_acts "
                                        "WHERE tenant_id = ?1 AND common_ground_id = ?2",
                                        -1, &act_raw, nullptr) == SQLITE_OK) {
                                    StmtHandle act_handle(act_raw);
                                    bind_sv(act_handle.get(), 1, tenant_id);
                                    bind_sv(act_handle.get(), 2, cg_id);
                                    while (sqlite3_step(act_handle.get()) == SQLITE_ROW) {
                                        const std::string act =
                                            persistence::detail::column_text_exact(act_handle.get(), 0);
                                        const std::string occ =
                                            persistence::detail::column_text_exact(act_handle.get(), 1);
                                        const auto ocmp = occ.empty()
                                            ? std::nullopt
                                            : persistence::try_compare_timestamps(occ, existing_ts);
                                        if (!ocmp.has_value() || *ocmp > 0) {
                                            continue;
                                        }
                                        if (act == "acknowledge") {
                                            statuses.insert("grounded");
                                        } else if (act == "repair") {
                                            statuses.insert("suspected_diverge");
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (!sup.empty() ||
                (sta != "grounded" && sta != "asserted_unack" && sta != "suspected_diverge")) {
                continue;
            }
            if (scoped_parties &&
                !tom::common_ground::statement_is_eligible_for_parties(
                    adapter_, tenant_id, sid, *scoped_parties, now_iso,
                    /*include_volatile=*/true, &vis_cache)) {
                continue;
            }
            if (sta == "grounded") {
                if (seen_grounded.insert(sid).second) {
                    grounded.push_back(sid);
                }
            } else if (sta == "asserted_unack") {
                if (seen_unack.insert(sid).second) {
                    asserted_unack.push_back(sid);
                }
            } else if (sta == "suspected_diverge" && seen_div.insert(sid).second) {
                suspected_diverge.push_back(sid);
            }
        }
    }

    std::vector<std::string> legacy_mat_grounded;
    std::vector<std::string> legacy_mat_unack;
    std::vector<std::string> legacy_mat_div;
    std::unordered_set<std::string> legacy_mat_seen;

    if (!existing_id.empty() && !existing_content_json.empty()) {
        const auto old_j =
            nlohmann::json::parse(existing_content_json, nullptr, /*allow_exceptions=*/false);
        if (old_j.is_object()) {
            sqlite3_stmt* leg_raw = nullptr;
            const char* leg_sql =
                "SELECT 1 FROM statements "
                "WHERE tenant_id = ?1 AND id = ?2 "
                "  AND consolidation_state <> 'forgotten' "
                "  AND review_status NOT IN ('rejected', 'pending_review') "
                "LIMIT 1";
            if (sqlite3_prepare_v2(db, leg_sql, -1, &leg_raw, nullptr) != SQLITE_OK) {
                throw make_sqlite_error(db, "CommonGroundContainer::rebuild: prepare legacy check");
            }
            StmtHandle leg_h(leg_raw);
            auto stmt_is_live = [&](const std::string& sid) -> bool {
                sqlite3_reset(leg_h.get());
                sqlite3_clear_bindings(leg_h.get());
                bind_sv(leg_h.get(), 1, tenant_id);
                bind_sv(leg_h.get(), 2, sid);
                return sqlite3_step(leg_h.get()) == SQLITE_ROW;
            };
            if (old_j.contains("legacy_materialized") && old_j["legacy_materialized"].is_object()) {
                const auto& old_lm = old_j["legacy_materialized"];
                auto carry_legacy_mat = [&](const char* key, std::vector<std::string>& out) {
                    if (!old_lm.contains(key) || !old_lm[key].is_array()) {
                        return;
                    }
                    for (const auto& item : old_lm[key]) {
                        if (!item.is_string()) {
                            continue;
                        }
                        const std::string sid = item.get<std::string>();
                        if (sid.empty() || legacy_mat_seen.contains(sid)) {
                            continue;
                        }
                        if (stmt_is_live(sid)) {
                            legacy_mat_seen.insert(sid);
                            out.push_back(sid);
                        }
                    }
                };
                carry_legacy_mat("grounded", legacy_mat_grounded);
                carry_legacy_mat("asserted_unack", legacy_mat_unack);
                carry_legacy_mat("suspected_diverge", legacy_mat_div);
            }
            auto merge_legacy_bucket = [&](const char* key,
                                           std::vector<std::string>& out,
                                           std::unordered_set<std::string>& seen_bucket,
                                           std::vector<std::string>& legacy_mat_out) {
                if (!old_j.contains(key) || !old_j[key].is_array()) {
                    return;
                }
                for (const auto& item : old_j[key]) {
                    if (!item.is_string()) {
                        continue;
                    }
                    const std::string sid = item.get<std::string>();
                    if (sid.empty()) {
                        continue;
                    }
                    if (!all_ledger_sids.contains(sid)) {
                        if (stmt_is_live(sid)) {
                            if (seen_bucket.insert(sid).second) {
                                out.push_back(sid);
                            }
                            if (legacy_mat_seen.insert(sid).second) {
                                legacy_mat_out.push_back(sid);
                            }
                        }
                        continue;
                    }
                    if (legacy_mat_seen.contains(sid) || existing_ts.empty() ||
                        undated_ledger_sids.contains(sid)) {
                        continue;
                    }
                    if (const auto min_it = min_ledger_created_at.find(sid);
                        min_it != min_ledger_created_at.end()) {
                        const auto cmp =
                            persistence::try_compare_timestamps(existing_ts, min_it->second);
                        bool pre_ledger = cmp.has_value() && *cmp < 0;
                        if (!pre_ledger && cmp.has_value() && *cmp == 0 &&
                            std::string_view(key) != "asserted_unack" &&
                            !existing_created_at.empty() && !existing_updated_at.empty()) {
                            const auto cmp_crt = persistence::try_compare_timestamps(
                                existing_created_at, min_it->second);
                            const auto st_it = ledger_statuses_at_existing_ts.find(sid);
                            const bool matched_at_existing =
                                (st_it != ledger_statuses_at_existing_ts.end() &&
                                 st_it->second.contains(std::string(key)));
                            pre_ledger = cmp_crt.has_value() && *cmp_crt < 0 && !matched_at_existing;
                        }
                        if (pre_ledger && stmt_is_live(sid)) {
                            legacy_mat_seen.insert(sid);
                            legacy_mat_out.push_back(sid);
                        }
                    }
                }
            };
            merge_legacy_bucket("grounded", grounded, seen_grounded, legacy_mat_grounded);
            merge_legacy_bucket("asserted_unack", asserted_unack, seen_unack, legacy_mat_unack);
            merge_legacy_bucket("suspected_diverge", suspected_diverge, seen_div, legacy_mat_div);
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
       << ",\"suspected_diverge\":" << build_array(suspected_diverge);
    if (!legacy_mat_grounded.empty() || !legacy_mat_unack.empty() || !legacy_mat_div.empty()) {
        cj << R"(,"legacy_materialized":{"grounded":)" << build_array(legacy_mat_grounded)
           << ",\"asserted_unack\":" << build_array(legacy_mat_unack)
           << ",\"suspected_diverge\":" << build_array(legacy_mat_div)
           << "}";
    }
    cj << "}";
    const std::string content_json = cj.str();

    // ── Step 3: CAS write into containers (kind='common_ground') ─────────────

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
        ? cg_now_utc_nanos_iso8601()
        : std::string(as_of_iso8601);
    const bool valid_as_of =
        persistence::canonical_utc_timestamp_key(effective_as_of).has_value();
    sqlite3* db = conn.raw();
    const char* sql =
        "SELECT content_json, version, COALESCE(created_at, ''), COALESCE(updated_at, '') FROM containers"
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
    const std::string container_updated_at = persistence::detail::column_text_exact(raw, 3);
    v.found = true;
    auto j = nlohmann::json::parse(content, nullptr, false);

    std::unordered_map<std::string, std::unordered_set<std::string>> vis_cache;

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
            if (!item.is_object()) {
                continue;
            }
            std::string eng;
            if (const auto ref_it = item.find("engram_ref");
                ref_it != item.end() && ref_it->is_string()) {
                eng = ref_it->get_ref<const std::string&>();
            } else if (const auto id_it = item.find("engram_id");
                       id_it != item.end() && id_it->is_string()) {
                eng = id_it->get_ref<const std::string&>();
            }
            if (eng.empty()) {
                continue;
            }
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
        if (sid.empty() || !valid_as_of) {
            return std::nullopt;
        }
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
        if (sqlite3_prepare_v2(db, q, -1, &sr, nullptr) != SQLITE_OK) {
            return std::nullopt;
        }
        StmtHandle sh{sr};
        bind_sv(sr, 1, sid);
        bind_sv(sr, 2, tenant_id);
        if (sqlite3_step(sr) != SQLITE_ROW) {
            return std::nullopt;
        }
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
            if (!cmp.has_value() || *cmp > 0) {
                return std::nullopt;
            }
        }
        if (!valid_from.empty()) {
            const auto cmp = persistence::try_compare_timestamps(valid_from, effective_as_of);
            if (!cmp.has_value() || *cmp > 0) {
                return std::nullopt;
            }
        }
        if (!valid_to.empty()) {
            const auto cmp = persistence::try_compare_timestamps(valid_to, effective_as_of);
            if (!cmp.has_value() || *cmp <= 0) {
                return std::nullopt;
            }
        }
        return t(0) + " " + t(1) + " " + t(2);
    };

    if (!valid_as_of) {
        return v;
    }

    auto ts_le = [](std::string_view lhs, std::string_view rhs) -> bool {
        const auto cmp = persistence::try_compare_timestamps(lhs, rhs);
        return cmp.has_value() && *cmp <= 0;
    };

    const std::string& container_ts =
        !container_updated_at.empty() ? container_updated_at : container_created_at;
    std::unordered_set<std::string> ledger_stmt_ids_as_of;
    std::unordered_map<std::string, std::string> min_ledger_created_at;
    std::unordered_set<std::string> undated_ledger_sids;
    std::unordered_map<std::string, std::unordered_set<std::string>> ledger_statuses_at_container_ts;
    std::unordered_set<std::string> seen_grounded;
    std::unordered_set<std::string> seen_unack;
    std::unordered_set<std::string> seen_div;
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
            const std::string cg_id = col(0);
            const std::string sid = col(1);
            if (sid.empty()) {
                continue;
            }
            const std::string cur_status = col(2);
            const std::string created_at = col(4);
            const std::string grounded_at = col(5);
            const std::string expired_at = col(6);
            const std::string sup = col(7);
            const std::string updated_at = col(8);
            if (created_at.empty() ||
                !persistence::canonical_utc_timestamp_key(created_at).has_value()) {
                undated_ledger_sids.insert(sid);
            } else {
                auto found = min_ledger_created_at.find(sid);
                if (found == min_ledger_created_at.end()) {
                    min_ledger_created_at.emplace(sid, created_at);
                } else {
                    const auto cmp = persistence::try_compare_timestamps(created_at, found->second);
                    if (cmp.has_value() && *cmp < 0) {
                        found->second = created_at;
                    }
                }
                if (!container_ts.empty()) {
                    const auto cmp_ct = persistence::try_compare_timestamps(
                        created_at, container_ts);
                    if (cmp_ct.has_value() && *cmp_ct == 0) {
                        auto& statuses = ledger_statuses_at_container_ts[sid];
                        const auto at_ct = tom::common_ground::resolve_state_as_of(
                            db, tenant_id, cg_id, cur_status, created_at, grounded_at,
                            expired_at, sup, updated_at, container_ts);
                        if (!at_ct.superseded && !at_ct.status.empty()) {
                            statuses.insert(at_ct.status);
                        }
                        if (!grounded_at.empty()) {
                            const auto gcmp = persistence::try_compare_timestamps(
                                grounded_at, container_ts);
                            if (gcmp.has_value() && *gcmp <= 0) {
                                statuses.insert("grounded");
                            }
                        }
                        if (persistence::detail::table_exists(db, "grounding_acts")) {
                            sqlite3_stmt* act_raw = nullptr;
                            if (sqlite3_prepare_v2(
                                    db,
                                    "SELECT act, COALESCE(occurred_at, '') FROM grounding_acts "
                                    "WHERE tenant_id = ?1 AND common_ground_id = ?2",
                                    -1, &act_raw, nullptr) == SQLITE_OK) {
                                StmtHandle act_handle(act_raw);
                                bind_sv(act_handle.get(), 1, tenant_id);
                                bind_sv(act_handle.get(), 2, cg_id);
                                while (sqlite3_step(act_handle.get()) == SQLITE_ROW) {
                                    const std::string act =
                                        persistence::detail::column_text_exact(act_handle.get(), 0);
                                    const std::string occ =
                                        persistence::detail::column_text_exact(act_handle.get(), 1);
                                    const auto ocmp = occ.empty()
                                        ? std::nullopt
                                        : persistence::try_compare_timestamps(occ, container_ts);
                                    if (!ocmp.has_value() || *ocmp > 0) {
                                        continue;
                                    }
                                    if (act == "acknowledge") {
                                        statuses.insert("grounded");
                                    } else if (act == "repair") {
                                        statuses.insert("suspected_diverge");
                                    }
                                }
                            }
                        }
                    }
                }
            }
            const auto hist = tom::common_ground::resolve_state_as_of(
                db, tenant_id, cg_id, cur_status, created_at, grounded_at,
                expired_at, sup, updated_at, effective_as_of);
            if (!hist.status.empty() || hist.superseded ||
                (!created_at.empty() && ts_le(created_at, effective_as_of))) {
                ledger_stmt_ids_as_of.insert(sid);
            }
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
            } else if (hist.status == "suspected_diverge" && seen_div.insert(sid).second) {
                v.suspected_diverge.push_back(std::move(*rendered));
            }
        }
    }

    if (!container_created_at.empty()) {
        const auto cmp = persistence::try_compare_timestamps(
            container_created_at, effective_as_of);
        if (!cmp.has_value() || *cmp > 0) {
            return v;
        }
    }

    std::unordered_set<std::string> emitted_sids;
    if (j.is_object() && j.contains("legacy_materialized") &&
        j["legacy_materialized"].is_object()) {
        const auto& legacy_mat = j["legacy_materialized"];
        auto fill_legacy_mat = [&](const char* key,
                                   std::vector<std::string>& out,
                                   std::unordered_set<std::string>& seen_set) {
            if (!legacy_mat.contains(key) || !legacy_mat[key].is_array()) {
                return;
            }
            for (const auto& entry : legacy_mat[key]) {
                if (!entry.is_string()) {
                    continue;
                }
                const std::string sid = entry.get<std::string>();
                if (sid.empty() || ledger_stmt_ids_as_of.contains(sid) ||
                    emitted_sids.contains(sid)) {
                    continue;
                }
                if (auto rendered = render_statement_if_eligible(sid, scoped_parties)) {
                    emitted_sids.insert(sid);
                    if (seen_set.insert(sid).second) {
                        out.push_back(std::move(*rendered));
                    }
                }
            }
        };
        fill_legacy_mat("grounded", v.grounded, seen_grounded);
        fill_legacy_mat("asserted_unack", v.asserted_unack, seen_unack);
        fill_legacy_mat("suspected_diverge", v.suspected_diverge, seen_div);
    }

    auto fill = [&](const char* key,
                    std::vector<std::string>& out,
                    std::unordered_set<std::string>& seen_set) {
        if (j.is_object() && j.contains(key) && j[key].is_array()) {
            for (const auto& entry : j[key]) {
                if (!entry.is_string()) {
                    continue;
                }
                const std::string sid = entry.get<std::string>();
                if (sid.empty() || ledger_stmt_ids_as_of.contains(sid) ||
                    emitted_sids.contains(sid)) {
                    continue;
                }
                if (undated_ledger_sids.contains(sid)) {
                    continue;
                }
                if (const auto min_it = min_ledger_created_at.find(sid);
                    min_it != min_ledger_created_at.end()) {
                    const auto cmp = container_ts.empty()
                        ? std::nullopt
                        : persistence::try_compare_timestamps(container_ts, min_it->second);
                    bool allow_pre_ledger = cmp.has_value() && *cmp < 0;
                    if (!allow_pre_ledger && cmp.has_value() && *cmp == 0 &&
                        std::string_view(key) != "asserted_unack" &&
                        !container_created_at.empty() && !container_updated_at.empty()) {
                        const auto cmp_crt = persistence::try_compare_timestamps(
                            container_created_at, min_it->second);
                        const auto st_it = ledger_statuses_at_container_ts.find(sid);
                        const bool matched_at_container =
                            (st_it != ledger_statuses_at_container_ts.end() &&
                             st_it->second.contains(std::string(key)));
                        allow_pre_ledger =
                            cmp_crt.has_value() && *cmp_crt < 0 && !matched_at_container;
                    }
                    if (!allow_pre_ledger) {
                        continue;
                    }
                }
                if (auto rendered = render_statement_if_eligible(sid, scoped_parties)) {
                    emitted_sids.insert(sid);
                    if (seen_set.insert(sid).second) {
                        out.push_back(std::move(*rendered));
                    }
                }
            }
        }
    };
    fill("grounded", v.grounded, seen_grounded);
    fill("asserted_unack", v.asserted_unack, seen_unack);
    fill("suspected_diverge", v.suspected_diverge, seen_div);
    return v;
}

}  // namespace starling::neocortex
