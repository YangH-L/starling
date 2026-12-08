#include "starling/tom/common_ground_writer.hpp"

#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include "starling/schema/common_ground_scope.hpp"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <random>
#include <stdexcept>
#include <string>

namespace starling::tom {

namespace {

using starling::persistence::detail::bind_sv;
using starling::persistence::detail::make_sqlite_error;
using starling::persistence::StmtHandle;

class SavepointGuard {
public:
    SavepointGuard(persistence::Connection& conn, std::string name)
        : conn_(conn), name_(std::move(name)) {
        conn_.exec("SAVEPOINT " + name_);
    }
    ~SavepointGuard() {
        if (released_) return;
        try {
            conn_.exec("ROLLBACK TO SAVEPOINT " + name_);
            conn_.exec("RELEASE SAVEPOINT " + name_);
        } catch (...) {}
    }
    void release() {
        conn_.exec("RELEASE SAVEPOINT " + name_);
        released_ = true;
    }

private:
    persistence::Connection& conn_;
    std::string name_;
    bool released_ = false;
};

std::string random_hex_32() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    const std::uint64_t a = rng();
    const std::uint64_t b = rng();
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(a),
                  static_cast<unsigned long long>(b));
    return std::string(buf, 32);
}

constexpr std::string_view kLegacyBackfillMetadata = R"({"legacy_backfill":true})";

// Insert a grounding_acts audit row.
void log_act(sqlite3* db,
             std::string_view tenant_id,
             std::string_view cg_id,
             std::string_view act,
             std::string_view actor,
             std::string_view statement_id,
             std::string_view now_iso,
             std::string_view metadata_json = "{}") {
    const std::string act_id = random_hex_32();
    const char* sql =
        "INSERT INTO grounding_acts"
        "(id,tenant_id,common_ground_id,act,actor_cognizer_id,statement_id,occurred_at,metadata_json)"
        " VALUES(?,?,?,?,?,?,?,?)";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "log_act prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, act_id);
    bind_sv(h.get(), 2, tenant_id);
    bind_sv(h.get(), 3, cg_id);
    bind_sv(h.get(), 4, act);
    bind_sv(h.get(), 5, actor);
    bind_sv(h.get(), 6, statement_id);
    bind_sv(h.get(), 7, now_iso);
    bind_sv(h.get(), 8, metadata_json);
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "log_act step");
}

struct CommonGroundPreState {
    bool found = false;
    std::string tenant_id;
    std::string status;
    std::string grounded_at;
    std::string statement_id;
    std::string created_at;
    std::string updated_at;
    std::string superseded_by;
};

bool ts_le(std::string_view lhs, std::string_view rhs) {
    const auto cmp = persistence::try_compare_timestamps(lhs, rhs);
    return cmp.has_value() && *cmp <= 0;
}

CommonGroundPreState read_cg_pre_state(sqlite3* db,
                                       std::string_view cg_id,
                                       const char* err_ctx) {
    const char* q =
        "SELECT tenant_id, status, COALESCE(grounded_at, ''), "
        "       COALESCE(statement_id, ''), COALESCE(created_at, ''), "
        "       COALESCE(updated_at, ''), COALESCE(superseded_by, '') "
        "FROM common_ground WHERE id=? LIMIT 1";
    sqlite3_stmt* qraw = nullptr;
    if (sqlite3_prepare_v2(db, q, -1, &qraw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(db, err_ctx);
    }
    StmtHandle qh(qraw);
    bind_sv(qh.get(), 1, cg_id);
    CommonGroundPreState pre;
    if (sqlite3_step(qh.get()) == SQLITE_ROW) {
        pre.found = true;
        pre.tenant_id = persistence::detail::column_text_exact(qh.get(), 0);
        pre.status = persistence::detail::column_text_exact(qh.get(), 1);
        pre.grounded_at = persistence::detail::column_text_exact(qh.get(), 2);
        pre.statement_id = persistence::detail::column_text_exact(qh.get(), 3);
        pre.created_at = persistence::detail::column_text_exact(qh.get(), 4);
        pre.updated_at = persistence::detail::column_text_exact(qh.get(), 5);
        pre.superseded_by = persistence::detail::column_text_exact(qh.get(), 6);
    }
    return pre;
}

void backfill_legacy_timeout_if_missing(sqlite3* db,
                                        std::string_view tenant_id,
                                        std::string_view cg_id,
                                        std::string_view old_status,
                                        std::string_view old_grounded_at,
                                        std::string_view old_created_at,
                                        std::string_view old_updated_at,
                                        std::string_view old_stmt_id) {
    if (old_status != "suspected_diverge" || !old_grounded_at.empty() ||
        old_updated_at.empty()) {
        return;
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            db,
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
            -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(db, "backfill_legacy_timeout_if_missing prepare");
    }
    StmtHandle h(raw);
    bind_sv(h.get(), 1, tenant_id);
    bind_sv(h.get(), 2, cg_id);
    const int step_rc = sqlite3_step(h.get());
    if (step_rc != SQLITE_ROW) {
        if (!old_created_at.empty() && ts_le(old_created_at, old_updated_at)) {
            log_act(db, tenant_id, cg_id, "assert", "", old_stmt_id, old_created_at,
                    kLegacyBackfillMetadata);
        }
        log_act(db, tenant_id, cg_id, "timeout", "", old_stmt_id, old_updated_at,
                kLegacyBackfillMetadata);
    } else if (persistence::detail::column_text_exact(h.get(), 0) == "assert") {
        log_act(db, tenant_id, cg_id, "timeout", "", old_stmt_id, old_updated_at,
                kLegacyBackfillMetadata);
    }
}

std::string legacy_grounded_fallback_ts(const CommonGroundPreState& pre) {
    if (pre.status != "grounded" || !pre.grounded_at.empty()) {
        return {};
    }
    const std::string eff = !pre.created_at.empty() ? pre.created_at : pre.updated_at;
    if (eff.empty() || !persistence::canonical_utc_timestamp_key(eff).has_value()) {
        return {};
    }
    return eff;
}

std::string backfill_legacy_grounded_if_missing(sqlite3* db,
                                                const CommonGroundPreState& pre,
                                                std::string_view cg_id) {
    const std::string eff_grounded_at = legacy_grounded_fallback_ts(pre);
    if (eff_grounded_at.empty()) {
        return {};
    }
    sqlite3_stmt* ack_chk = nullptr;
    if (sqlite3_prepare_v2(
            db,
            "SELECT 1 FROM grounding_acts "
            "WHERE tenant_id=?1 AND common_ground_id=?2 AND act='acknowledge' "
            "LIMIT 1",
            -1, &ack_chk, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(db, "backfill_legacy_grounded_if_missing prepare");
    }
    StmtHandle ah(ack_chk);
    bind_sv(ah.get(), 1, pre.tenant_id);
    bind_sv(ah.get(), 2, cg_id);
    if (sqlite3_step(ah.get()) != SQLITE_ROW) {
        log_act(db, pre.tenant_id, cg_id, "acknowledge", "",
                pre.statement_id, eff_grounded_at, kLegacyBackfillMetadata);
    }
    return eff_grounded_at;
}

}  // namespace

CommonGroundWriter::CommonGroundWriter(persistence::SqliteAdapter& adapter)
    : adapter_(adapter) {
    (void)adapter_;
}

std::string CommonGroundWriter::assert_(persistence::Connection& conn,
                                         std::string_view tenant_id,
                                         std::string_view stmt_id,
                                         const std::vector<std::string>& parties,
                                         std::string_view now_iso) {
    const std::string cg_id      = random_hex_32();
    const std::string parties_js = schema::common_ground_parties_json(parties);
    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_assert");

    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(
                db, "SELECT 1 FROM statements WHERE tenant_id=? AND id=?", -1,
                &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "assert_ statement lookup prepare");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, stmt_id);
        if (sqlite3_step(h.get()) != SQLITE_ROW)
            throw std::invalid_argument(
                "CommonGroundWriter::assert_: statement not found in tenant");
    }

    // Before writing the FIRST ledger row for (tenant_id, stmt_id, parties), check
    // whether an older materialized common_ground container (e.g., created at D2 and
    // later maintenance-rebuilt without a legacy_materialized block) already carried
    // this statement. Snapshot it into `legacy_materialized` right here so subsequent
    // same-timestamp acknowledgments or rebuilds never erase its pre-ledger history.
    const auto canonical_parties = schema::canonical_common_ground_parties(parties);
    if (canonical_parties.size() >= 2 && persistence::detail::table_exists(db, "containers")) {
        const std::string cg_ref = schema::common_ground_ref(canonical_parties);
        const auto target_parties = schema::common_ground_parties_from_ref(cg_ref);
        bool has_existing_ledger_row = false;
        {
            sqlite3_stmt* chk = nullptr;
            if (sqlite3_prepare_v2(
                    db,
                    "SELECT COALESCE(parties_json, '[]') FROM common_ground "
                    "WHERE tenant_id = ?1 AND statement_id = ?2",
                    -1, &chk, nullptr) != SQLITE_OK) {
                throw make_sqlite_error(db, "assert_ existing ledger lookup prepare");
            }
            StmtHandle ch(chk);
            bind_sv(ch.get(), 1, tenant_id);
            bind_sv(ch.get(), 2, stmt_id);
            while (sqlite3_step(ch.get()) == SQLITE_ROW) {
                const auto row_parties = schema::parse_common_ground_parties_json(
                    persistence::detail::column_text_exact(ch.get(), 0));
                if (!target_parties || (row_parties && *row_parties == *target_parties)) {
                    has_existing_ledger_row = true;
                    break;
                }
            }
        }
        if (!has_existing_ledger_row && !cg_ref.empty()) {
            sqlite3_stmt* csel = nullptr;
            if (sqlite3_prepare_v2(
                    db,
                    "SELECT id, holder_id, COALESCE(content_json, '{}'), COALESCE(created_at, '') "
                    "FROM containers "
                    "WHERE tenant_id = ?1 AND kind = 'common_ground'",
                    -1, &csel, nullptr) != SQLITE_OK) {
                throw make_sqlite_error(db, "assert_ container lookup prepare");
            }
            StmtHandle csh(csel);
            bind_sv(csh.get(), 1, tenant_id);
            while (sqlite3_step(csh.get()) == SQLITE_ROW) {
                const std::string cid = persistence::detail::column_text_exact(csh.get(), 0);
                const std::string holder_id = persistence::detail::column_text_exact(csh.get(), 1);
                if (holder_id != cg_ref) {
                    std::optional<std::vector<std::string>> holder_parties;
                    try {
                        holder_parties = schema::common_ground_parties_from_ref(holder_id);
                    } catch (const std::invalid_argument&) {
                        continue;
                    }
                    if (!target_parties || !holder_parties || *holder_parties != *target_parties) {
                        continue;
                    }
                }
                const std::string cjson = persistence::detail::column_text_exact(csh.get(), 2);
                const std::string ccreated = persistence::detail::column_text_exact(csh.get(), 3);
                const auto cmp_created = ccreated.empty()
                    ? std::nullopt
                    : persistence::try_compare_timestamps(ccreated, now_iso);
                if (cmp_created.has_value() && *cmp_created < 0) {
                    auto j = nlohmann::json::parse(cjson, nullptr, /*allow_exceptions=*/false);
                    if (j.is_object()) {
                        std::string found_bucket;
                        for (const char* bkey :
                             {"grounded", "asserted_unack", "suspected_diverge"}) {
                            if (!j.contains(bkey) || !j[bkey].is_array()) continue;
                            for (const auto& item : j[bkey]) {
                                if (item.is_string() && item.get_ref<const std::string&>() == stmt_id) {
                                    found_bucket = bkey;
                                    break;
                                }
                            }
                            if (!found_bucket.empty()) break;
                        }
                        if (!found_bucket.empty()) {
                            bool already_in_lm = false;
                            if (j.contains("legacy_materialized") &&
                                j["legacy_materialized"].is_object()) {
                                const auto& lm = j["legacy_materialized"];
                                for (const char* bkey :
                                     {"grounded", "asserted_unack", "suspected_diverge"}) {
                                    if (!lm.contains(bkey) || !lm[bkey].is_array()) continue;
                                    for (const auto& item : lm[bkey]) {
                                        if (item.is_string() &&
                                            item.get_ref<const std::string&>() == stmt_id) {
                                            already_in_lm = true;
                                            break;
                                        }
                                    }
                                    if (already_in_lm) break;
                                }
                            }
                            if (!already_in_lm) {
                                if (!j.contains("legacy_materialized") ||
                                    !j["legacy_materialized"].is_object()) {
                                    j["legacy_materialized"] = nlohmann::json{
                                        {"grounded", nlohmann::json::array()},
                                        {"asserted_unack", nlohmann::json::array()},
                                        {"suspected_diverge", nlohmann::json::array()},
                                    };
                                }
                                auto& lm_bucket = j["legacy_materialized"][found_bucket];
                                if (!lm_bucket.is_array()) {
                                    lm_bucket = nlohmann::json::array();
                                }
                                lm_bucket.push_back(std::string(stmt_id));
                                const std::string updated_json = j.dump();
                                sqlite3_stmt* cupd = nullptr;
                                if (sqlite3_prepare_v2(
                                        db,
                                        "UPDATE containers SET content_json = ?1 "
                                        "WHERE id = ?2 AND tenant_id = ?3",
                                        -1, &cupd, nullptr) != SQLITE_OK) {
                                    throw make_sqlite_error(
                                        db, "assert_ container legacy_materialized update prepare");
                                }
                                StmtHandle cuh(cupd);
                                bind_sv(cuh.get(), 1, updated_json);
                                bind_sv(cuh.get(), 2, cid);
                                bind_sv(cuh.get(), 3, tenant_id);
                                if (sqlite3_step(cuh.get()) != SQLITE_DONE) {
                                    throw make_sqlite_error(
                                        db, "assert_ container legacy_materialized update step");
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    const char* sql =
        "INSERT INTO common_ground"
        "(id,tenant_id,statement_id,status,parties_json,created_at,updated_at)"
        " VALUES(?,?,?,'asserted_unack',?,?,?)";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "assert_ prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, cg_id);
    bind_sv(h.get(), 2, tenant_id);
    bind_sv(h.get(), 3, stmt_id);
    bind_sv(h.get(), 4, parties_js);
    bind_sv(h.get(), 5, now_iso);
    bind_sv(h.get(), 6, now_iso);
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "assert_ step");

    log_act(db, tenant_id, cg_id, "assert", "", stmt_id, now_iso);
    savepoint.release();
    return cg_id;
}

void CommonGroundWriter::acknowledge(persistence::Connection& conn,
                                      std::string_view cg_id,
                                      std::string_view actor,
                                      std::string_view now_iso) {
    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_acknowledge");
    const auto pre = read_cg_pre_state(db, cg_id, "common_ground_writer: prepare acknowledge lookup");
    if (!pre.found ||
        (pre.status != "asserted_unack" &&
         pre.status != "suspected_diverge" &&
         pre.status != "grounded")) {
        savepoint.release();
        return;
    }

    backfill_legacy_timeout_if_missing(
        db, pre.tenant_id, cg_id, pre.status, pre.grounded_at,
        pre.created_at, pre.updated_at, pre.statement_id);
    const std::string eff_grounded_at = legacy_grounded_fallback_ts(pre);
    const std::string_view grounded_at_fill =
        !eff_grounded_at.empty() ? std::string_view(eff_grounded_at) : now_iso;

    const char* sql =
        "UPDATE common_ground"
        " SET status='grounded',"
        "     grounded_at=COALESCE(NULLIF(grounded_at, ''), ?),"
        "     last_confirmed_at=?,"
        "     updated_at=?"
        " WHERE id=? AND status IN ('asserted_unack','suspected_diverge','grounded')";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "acknowledge prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, grounded_at_fill);
    bind_sv(h.get(), 2, now_iso);
    bind_sv(h.get(), 3, now_iso);
    bind_sv(h.get(), 4, cg_id);
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "acknowledge step");
    if (sqlite3_changes(db) == 0) {
        savepoint.release();
        return;
    }

    if (pre.status == "grounded" && pre.grounded_at.empty()) {
        (void)backfill_legacy_grounded_if_missing(db, pre, cg_id);
    } else if (!pre.grounded_at.empty() &&
        persistence::canonical_utc_timestamp_key(pre.grounded_at).has_value()) {
        sqlite3_stmt* ack_chk = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT 1 FROM grounding_acts "
                "WHERE tenant_id=?1 AND common_ground_id=?2 AND act='acknowledge' "
                "  AND starling_ts_key(occurred_at) IS NOT NULL "
                "  AND starling_ts_key(?3) IS NOT NULL "
                "  AND starling_ts_key(occurred_at) <= starling_ts_key(?3) "
                "LIMIT 1",
                -1, &ack_chk, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(db, "common_ground_writer: prepare ack check");
        }
        StmtHandle ah(ack_chk);
        bind_sv(ah.get(), 1, pre.tenant_id);
        bind_sv(ah.get(), 2, cg_id);
        bind_sv(ah.get(), 3, pre.grounded_at);
        if (sqlite3_step(ah.get()) != SQLITE_ROW) {
            log_act(db, pre.tenant_id, cg_id, "acknowledge", "",
                    pre.statement_id, pre.grounded_at, kLegacyBackfillMetadata);
        }
    }
    log_act(db, pre.tenant_id, cg_id, "acknowledge", actor, "", now_iso);
    savepoint.release();
}

void CommonGroundWriter::repair(persistence::Connection& conn,
                                 std::string_view cg_id,
                                 std::string_view actor,
                                 std::string_view now_iso) {
    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_repair");
    const auto pre = read_cg_pre_state(db, cg_id, "common_ground_writer: prepare repair lookup");
    if (!pre.found ||
        (pre.status != "asserted_unack" && pre.status != "grounded")) {
        savepoint.release();
        return;
    }
    backfill_legacy_timeout_if_missing(
        db, pre.tenant_id, cg_id, pre.status, pre.grounded_at,
        pre.created_at, pre.updated_at, pre.statement_id);

    const char* sql =
        "UPDATE common_ground"
        " SET status='suspected_diverge', updated_at=?"
        " WHERE id=? AND status IN ('asserted_unack','grounded')";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "repair prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, now_iso);
    bind_sv(h.get(), 2, cg_id);
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "repair step");
    if (sqlite3_changes(db) == 0) {
        savepoint.release();
        return;
    }

    (void)backfill_legacy_grounded_if_missing(db, pre, cg_id);
    log_act(db, pre.tenant_id, cg_id, "repair", actor, "", now_iso);
    savepoint.release();
}

void CommonGroundWriter::withdraw(persistence::Connection& conn,
                                   std::string_view cg_id,
                                   std::string_view actor,
                                   std::string_view now_iso) {
    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_withdraw");
    const auto pre = read_cg_pre_state(db, cg_id, "common_ground_writer: prepare withdraw lookup");
    if (!pre.found ||
        (pre.status != "asserted_unack" &&
         pre.status != "grounded" &&
         pre.status != "suspected_diverge")) {
        savepoint.release();
        return;
    }
    backfill_legacy_timeout_if_missing(
        db, pre.tenant_id, cg_id, pre.status, pre.grounded_at,
        pre.created_at, pre.updated_at, pre.statement_id);

    const char* sql =
        "UPDATE common_ground"
        " SET status='recanted', updated_at=?"
        " WHERE id=? AND status IN ('asserted_unack','grounded','suspected_diverge')";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "withdraw prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, now_iso);
    bind_sv(h.get(), 2, cg_id);
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "withdraw step");
    if (sqlite3_changes(db) == 0) {
        savepoint.release();
        return;
    }

    (void)backfill_legacy_grounded_if_missing(db, pre, cg_id);
    log_act(db, pre.tenant_id, cg_id, "withdraw", actor, "", now_iso);
    savepoint.release();
}

void CommonGroundWriter::supersede_ground(persistence::Connection& conn,
                                           std::string_view old_cg_id,
                                           std::string_view new_stmt_id,
                                           std::string_view now_iso) {
    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_supersede");
    const auto pre = read_cg_pre_state(db, old_cg_id, "common_ground_writer: prepare supersede lookup");
    if (!pre.found || pre.status != "grounded" || !pre.superseded_by.empty()) {
        savepoint.release();
        return;
    }
    backfill_legacy_timeout_if_missing(
        db, pre.tenant_id, old_cg_id, pre.status, pre.grounded_at,
        pre.created_at, pre.updated_at, pre.statement_id);

    const char* sql =
        "UPDATE common_ground"
        " SET superseded_by=?, updated_at=?"
        " WHERE id=? AND status='grounded' AND superseded_by IS NULL"
        " AND EXISTS (SELECT 1 FROM statements s"
        "             WHERE s.id=? AND s.tenant_id=common_ground.tenant_id)";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "supersede_ground prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, new_stmt_id);
    bind_sv(h.get(), 2, now_iso);
    bind_sv(h.get(), 3, old_cg_id);
    bind_sv(h.get(), 4, new_stmt_id);
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "supersede_ground step");
    if (sqlite3_changes(db) == 0) {
        savepoint.release();
        return;
    }

    (void)backfill_legacy_grounded_if_missing(db, pre, old_cg_id);
    log_act(db, pre.tenant_id, old_cg_id, "supersede", "", new_stmt_id, now_iso);
    savepoint.release();
}

void CommonGroundWriter::expire_ground(persistence::Connection& conn,
                                        std::string_view cg_id,
                                        std::string_view actor,
                                        std::string_view now_iso) {
    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_expire");
    const auto pre = read_cg_pre_state(db, cg_id, "common_ground_writer: prepare expire lookup");
    if (!pre.found || pre.status != "grounded") {
        savepoint.release();
        return;
    }
    const char* sql =
        "UPDATE common_ground"
        " SET status='expired', expired_at=?, updated_at=?"
        " WHERE id=? AND status='grounded'";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "expire_ground prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, now_iso);
    bind_sv(h.get(), 2, now_iso);
    bind_sv(h.get(), 3, cg_id);
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "expire_ground step");
    if (sqlite3_changes(db) > 0) {
        (void)backfill_legacy_grounded_if_missing(db, pre, cg_id);
        log_act(db, pre.tenant_id, cg_id, "expire", actor, "", now_iso);
    }
    savepoint.release();
}

void CommonGroundWriter::unground(persistence::Connection& conn,
                                   std::string_view cg_id,
                                   std::string_view actor,
                                   std::string_view now_iso) {
    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_unground");
    const auto pre = read_cg_pre_state(db, cg_id, "common_ground_writer: prepare unground lookup");
    if (!pre.found || pre.status != "grounded") {
        savepoint.release();
        return;
    }
    const char* sql =
        "UPDATE common_ground"
        " SET status='suspected_diverge', updated_at=?"
        " WHERE id=? AND status='grounded'";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "unground prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, now_iso);
    bind_sv(h.get(), 2, cg_id);
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "unground step");
    if (sqlite3_changes(db) > 0) {
        (void)backfill_legacy_grounded_if_missing(db, pre, cg_id);
        log_act(db, pre.tenant_id, cg_id, "unground", actor, "", now_iso);
    }
    savepoint.release();
}

void CommonGroundWriter::acknowledge_manual(persistence::Connection& conn,
                                             std::string_view cg_id,
                                             std::string_view audit_actor,
                                             std::string_view now_iso) {
    SavepointGuard savepoint(conn, "cg_acknowledge_manual");
    // 人工确认必须保留审计 actor(spec grounded 判定规则 #4)。
    acknowledge(conn, cg_id, audit_actor, now_iso);
    sqlite3* db = conn.raw();
    const char* sql =
        "UPDATE common_ground SET audit_actor=? WHERE id=? AND status='grounded'";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "acknowledge_manual prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, audit_actor);
    bind_sv(h.get(), 2, cg_id);
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "acknowledge_manual step");
    savepoint.release();
}

int CommonGroundWriter::sweep_timeout_downgrade(persistence::Connection& conn,
                                                  std::string_view now_iso) {
    // Compute cutoff = now - 24h while preserving offsets & subsecond fractions.
    // A valid year-1 underflow means the cutoff precedes all representable timestamps.
    const auto norm_now = persistence::normalize_utc_timestamp(now_iso, /*require_tz=*/false);
    std::string cutoff_iso;
    if (!norm_now.has_value()) {
        cutoff_iso = std::string(now_iso);
    } else if (const auto shifted = persistence::shift_utc_timestamp(
                   *norm_now, -86400, /*require_tz=*/false)) {
        cutoff_iso = *shifted;
    } else {
        return 0;
    }

    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_timeout_sweep");
    struct TimedOutRow {
        std::string id;
        std::string tenant_id;
        std::string statement_id;
    };
    std::vector<TimedOutRow> downgraded_rows;
    {
        const char* sel_sql =
            "SELECT id, tenant_id, COALESCE(statement_id, '') FROM common_ground "
            "WHERE status='asserted_unack' "
            "  AND starling_ts_key(created_at) IS NOT NULL "
            "  AND starling_ts_key(created_at) < starling_ts_key(?)";
        sqlite3_stmt* sel_raw = nullptr;
        if (sqlite3_prepare_v2(db, sel_sql, -1, &sel_raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "sweep_timeout_downgrade select prepare");
        StmtHandle sel_h(sel_raw);
        bind_sv(sel_h.get(), 1, cutoff_iso);
        while (sqlite3_step(sel_h.get()) == SQLITE_ROW) {
            downgraded_rows.push_back(TimedOutRow{
                .id = persistence::detail::column_text_exact(sel_h.get(), 0),
                .tenant_id = persistence::detail::column_text_exact(sel_h.get(), 1),
                .statement_id = persistence::detail::column_text_exact(sel_h.get(), 2),
            });
        }
    }
    if (downgraded_rows.empty()) {
        savepoint.release();
        return 0;
    }

    const char* sql =
        "UPDATE common_ground"
        " SET status='suspected_diverge', updated_at=?"
        " WHERE status='asserted_unack'"
        "   AND starling_ts_key(created_at) IS NOT NULL"
        "   AND starling_ts_key(created_at) < starling_ts_key(?)";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "sweep_timeout_downgrade prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, now_iso);
    bind_sv(h.get(), 2, cutoff_iso);
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "sweep_timeout_downgrade step");

    const int downgraded = sqlite3_changes(db);
    for (const auto& row : downgraded_rows) {
        log_act(db, row.tenant_id, row.id, "timeout", "system", row.statement_id, now_iso);
    }
    savepoint.release();
    return downgraded;
}

}  // namespace starling::tom
