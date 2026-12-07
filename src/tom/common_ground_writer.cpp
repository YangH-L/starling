#include "starling/tom/common_ground_writer.hpp"

#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/schema/common_ground_scope.hpp"

#include <cstdio>
#include <ctime>
#include <format>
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

// Parse ISO-8601 UTC string to epoch seconds.
std::time_t parse_iso_epoch(std::string_view iso) {
    std::tm tm{};
    int y, mo, d, h, mi, s;
    if (std::sscanf(std::string(iso).c_str(), "%d-%d-%dT%d:%d:%dZ",
                    &y, &mo, &d, &h, &mi, &s) != 6) return 0;
    tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d;
    tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = s;
    return timegm(&tm);
}

// Reformat epoch as ISO-8601 UTC string.
std::string epoch_to_iso(std::time_t t) {
    std::tm tm{};
    gmtime_r(&t, &tm);
    return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z",
                       tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                       tm.tm_hour, tm.tm_min, tm.tm_sec);
}

// Insert a grounding_acts audit row.
void log_act(sqlite3* db,
             std::string_view tenant_id,
             std::string_view cg_id,
             std::string_view act,
             std::string_view actor,
             std::string_view statement_id,
             std::string_view now_iso) {
    const std::string act_id = random_hex_32();
    const char* sql =
        "INSERT INTO grounding_acts"
        "(id,tenant_id,common_ground_id,act,actor_cognizer_id,statement_id,occurred_at,metadata_json)"
        " VALUES(?,?,?,?,?,?,?,'{}')" ;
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
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "log_act step");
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
    const char* sql =
        "UPDATE common_ground"
        " SET status='grounded', grounded_at=?, last_confirmed_at=?, updated_at=?"
        " WHERE id=? AND status IN ('asserted_unack','suspected_diverge','grounded')";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "acknowledge prepare");
    StmtHandle h(raw);
    bind_sv(h.get(), 1, now_iso);
    bind_sv(h.get(), 2, now_iso);
    bind_sv(h.get(), 3, now_iso);
    bind_sv(h.get(), 4, cg_id);
    if (sqlite3_step(h.get()) != SQLITE_DONE)
        throw make_sqlite_error(db, "acknowledge step");
    if (sqlite3_changes(db) == 0) {
        savepoint.release();
        return;
    }

    // Fetch tenant_id for the audit log.
    std::string tenant_id;
    {
        const char* q = "SELECT tenant_id FROM common_ground WHERE id=?";
        sqlite3_stmt* qraw = nullptr;
        if (sqlite3_prepare_v2(db, q, -1, &qraw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "common_ground_writer: prepare tenant_id lookup");
        StmtHandle qh(qraw);
        bind_sv(qh.get(), 1, cg_id);
        if (sqlite3_step(qh.get()) == SQLITE_ROW) {
            const auto* t = sqlite3_column_text(qh.get(), 0);
            tenant_id = t ? reinterpret_cast<const char*>(t) : "";
        }
    }
    log_act(db, tenant_id, cg_id, "acknowledge", actor, "", now_iso);
    savepoint.release();
}

void CommonGroundWriter::repair(persistence::Connection& conn,
                                 std::string_view cg_id,
                                 std::string_view actor,
                                 std::string_view now_iso) {
    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_repair");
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

    std::string tenant_id;
    {
        const char* q = "SELECT tenant_id FROM common_ground WHERE id=?";
        sqlite3_stmt* qraw = nullptr;
        if (sqlite3_prepare_v2(db, q, -1, &qraw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "common_ground_writer: prepare tenant_id lookup");
        StmtHandle qh(qraw);
        bind_sv(qh.get(), 1, cg_id);
        if (sqlite3_step(qh.get()) == SQLITE_ROW) {
            const auto* t = sqlite3_column_text(qh.get(), 0);
            tenant_id = t ? reinterpret_cast<const char*>(t) : "";
        }
    }
    log_act(db, tenant_id, cg_id, "repair", actor, "", now_iso);
    savepoint.release();
}

void CommonGroundWriter::withdraw(persistence::Connection& conn,
                                   std::string_view cg_id,
                                   std::string_view actor,
                                   std::string_view now_iso) {
    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_withdraw");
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

    std::string tenant_id;
    {
        const char* q = "SELECT tenant_id FROM common_ground WHERE id=?";
        sqlite3_stmt* qraw = nullptr;
        if (sqlite3_prepare_v2(db, q, -1, &qraw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "common_ground_writer: prepare tenant_id lookup");
        StmtHandle qh(qraw);
        bind_sv(qh.get(), 1, cg_id);
        if (sqlite3_step(qh.get()) == SQLITE_ROW) {
            const auto* t = sqlite3_column_text(qh.get(), 0);
            tenant_id = t ? reinterpret_cast<const char*>(t) : "";
        }
    }
    log_act(db, tenant_id, cg_id, "withdraw", actor, "", now_iso);
    savepoint.release();
}

void CommonGroundWriter::supersede_ground(persistence::Connection& conn,
                                           std::string_view old_cg_id,
                                           std::string_view new_stmt_id,
                                           std::string_view now_iso) {
    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_supersede");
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

    std::string tenant_id;
    {
        const char* q = "SELECT tenant_id FROM common_ground WHERE id=?";
        sqlite3_stmt* qraw = nullptr;
        if (sqlite3_prepare_v2(db, q, -1, &qraw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "common_ground_writer: prepare tenant_id lookup");
        StmtHandle qh(qraw);
        bind_sv(qh.get(), 1, old_cg_id);
        if (sqlite3_step(qh.get()) == SQLITE_ROW) {
            const auto* t = sqlite3_column_text(qh.get(), 0);
            tenant_id = t ? reinterpret_cast<const char*>(t) : "";
        }
    }
    log_act(db, tenant_id, old_cg_id, "supersede", "", new_stmt_id, now_iso);
    savepoint.release();
}

namespace {
// cg 行的 tenant_id 反查(审计行需要;诸幕共用)。
std::string lookup_tenant(sqlite3* db, std::string_view cg_id) {
    const char* q = "SELECT tenant_id FROM common_ground WHERE id=?";
    sqlite3_stmt* qraw = nullptr;
    if (sqlite3_prepare_v2(db, q, -1, &qraw, nullptr) != SQLITE_OK)
        throw make_sqlite_error(db, "common_ground_writer: prepare tenant_id lookup");
    StmtHandle qh(qraw);
    bind_sv(qh.get(), 1, cg_id);
    if (sqlite3_step(qh.get()) == SQLITE_ROW) {
        const auto* t = sqlite3_column_text(qh.get(), 0);
        return t ? reinterpret_cast<const char*>(t) : "";
    }
    return "";
}
}  // namespace

void CommonGroundWriter::expire_ground(persistence::Connection& conn,
                                        std::string_view cg_id,
                                        std::string_view actor,
                                        std::string_view now_iso) {
    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_expire");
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
    if (sqlite3_changes(db) > 0)
        log_act(db, lookup_tenant(db, cg_id), cg_id, "expire", actor, "", now_iso);
    savepoint.release();
}

void CommonGroundWriter::unground(persistence::Connection& conn,
                                   std::string_view cg_id,
                                   std::string_view actor,
                                   std::string_view now_iso) {
    sqlite3* db = conn.raw();
    SavepointGuard savepoint(conn, "cg_unground");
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
    if (sqlite3_changes(db) > 0)
        log_act(db, lookup_tenant(db, cg_id), cg_id, "unground", actor, "", now_iso);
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
    // Compute cutoff = now - 24h, format back to ISO.
    const std::time_t now_epoch  = parse_iso_epoch(now_iso);
    const std::time_t cutoff_ep  = now_epoch - 86400;
    const std::string cutoff_iso = epoch_to_iso(cutoff_ep);

    sqlite3* db = conn.raw();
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

    return sqlite3_changes(db);
}

}  // namespace starling::tom
