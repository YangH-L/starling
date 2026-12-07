#include "starling/persistence/migration_runner.hpp"
#include "starling/crypto/sha256.hpp"
#include "starling/extractor/claim_contract.hpp"
#include "starling/extractor/extractor.hpp"
#include "starling/migrations.inc"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/retrieval/source_retriever.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace starling::persistence {

namespace {

std::string now_iso8601_utc() {
    using namespace std::chrono;
    const auto t = system_clock::to_time_t(system_clock::now());
    std::tm tm{};
    gmtime_r(&t, &tm);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
    return oss.str();
}

void exec_or_throw(sqlite3* db, const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : "unknown sqlite_exec error";
        sqlite3_free(err);
        throw std::runtime_error("migration_exec failed: " + msg);
    }
}

void backfill_empty_source_content_ids(sqlite3* db) {
    if (!detail::table_exists(db, "source_unit_meta") ||
        !detail::column_exists(db, "source_unit_meta", "content_id") ||
        !detail::table_exists(db, "engrams")) {
        return;
    }
    struct EmptyRow {
        std::string tenant_id;
        std::string engram_ref;
        std::string clause_id;
        std::string speaker;
        std::string session_id;
        std::string audience_json;
        std::int64_t turn_index = -1;
        std::string observed_at;
        std::string provenance;
        std::string payload_inline;
    };
    std::vector<EmptyRow> rows;
    {
        sqlite3_stmt* raw = nullptr;
        const char* sql =
            "SELECT m.tenant_id, m.engram_ref, m.clause_id, COALESCE(m.speaker,''), "
            "       COALESCE(m.session_id,''), COALESCE(m.audience_json,'[]'), "
            "       COALESCE(m.turn_index, -1), COALESCE(m.observed_at,''), "
            "       COALESCE(m.provenance,'source_time'), e.payload_inline "
            "FROM source_unit_meta AS m "
            "JOIN engrams AS e ON e.id = m.engram_ref AND e.tenant_id = m.tenant_id "
            "WHERE (m.content_id IS NULL OR m.content_id = '') "
            "  AND e.payload_inline IS NOT NULL";
        if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
            return;
        }
        StmtHandle h(raw);
        auto col = [&](int c) -> std::string {
            const auto* p = sqlite3_column_text(h.get(), c);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            return p ? std::string(reinterpret_cast<const char*>(p)) : std::string{};
        };
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            EmptyRow r;
            r.tenant_id = col(0);
            r.engram_ref = col(1);
            r.clause_id = col(2);
            r.speaker = col(3);
            r.session_id = col(4);
            r.audience_json = col(5);
            r.turn_index = sqlite3_column_int64(h.get(), 6);
            r.observed_at = col(7);
            r.provenance = col(8);
            const void* bytes = sqlite3_column_blob(h.get(), 9);
            const int nbytes = sqlite3_column_bytes(h.get(), 9);
            if (bytes != nullptr && nbytes > 0) {
                r.payload_inline.assign(static_cast<const char*>(bytes),
                                        static_cast<std::size_t>(nbytes));
                rows.push_back(std::move(r));
            }
        }
    }
    if (rows.empty()) {
        return;
    }

    std::unordered_map<std::string, nlohmann::json> units_cache;
    exec_or_throw(db, "BEGIN IMMEDIATE");
    try {
        sqlite3_stmt* upd_raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "UPDATE source_unit_meta SET content_id = ?1 "
                "WHERE tenant_id = ?2 AND engram_ref = ?3 AND clause_id = ?4",
                -1, &upd_raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error("backfill source_unit_meta prepare failed");
        }
        StmtHandle upd(upd_raw);
        for (const auto& r : rows) {
            auto it = units_cache.find(r.engram_ref);
            if (it == units_cache.end()) {
                try {
                    it = units_cache.emplace(
                        r.engram_ref,
                        nlohmann::json::parse(extractor::claim_source_units(r.payload_inline))).first;
                } catch (...) {
                    continue;
                }
            }
            std::string text;
            bool found_clause = false;
            for (const auto& u : it->second) {
                if (u.value("clause_id", std::string()) == r.clause_id) {
                    text = u.value("utterance", std::string());
                    if (text.empty()) {
                        text = u.value("text", std::string());
                    }
                    found_clause = true;
                    break;
                }
            }
            if (!found_clause) {
                continue;
            }
            std::vector<std::string> raw_aud;
            const auto parsed_aud = nlohmann::json::parse(r.audience_json, nullptr, false);
            if (parsed_aud.is_array()) {
                for (const auto& item : parsed_aud) {
                    if (item.is_string()) raw_aud.push_back(item.get<std::string>());
                }
            }
            const auto sorted_aud = extractor::canonicalize_audience(raw_aud);
            const std::string cid = retrieval::source_unit_content_id(
                r.session_id, r.turn_index, r.speaker, text,
                sorted_aud, r.observed_at, r.provenance);
            sqlite3_reset(upd.get());
            sqlite3_clear_bindings(upd.get());
            detail::bind_sv(upd.get(), 1, cid);
            detail::bind_sv(upd.get(), 2, r.tenant_id);
            detail::bind_sv(upd.get(), 3, r.engram_ref);
            detail::bind_sv(upd.get(), 4, r.clause_id);
            if (sqlite3_step(upd.get()) != SQLITE_DONE) {
                throw std::runtime_error("backfill source_unit_meta update failed");
            }
        }
        exec_or_throw(db, "COMMIT");
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

void quarantine_legacy_tenant_accessible_source(sqlite3* db) {
    if (!detail::table_exists(db, "cognizer_frontier_facts")) {
        return;
    }
    struct Row { std::string id, tenant_id, engram_id; };
    std::vector<Row> candidates;
    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT id, tenant_id, COALESCE(source_engram_id, '') "
                "FROM cognizer_frontier_facts "
                "WHERE fact_kind = 'accessible_source' AND cognizer_id = tenant_id "
                "  AND source_engram_id IS NOT NULL",
                -1, &raw, nullptr) != SQLITE_OK) {
            return;
        }
        StmtHandle h(raw);
        auto col = [&](int c) -> std::string {
            const auto* p = sqlite3_column_text(h.get(), c);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            return p ? std::string(reinterpret_cast<const char*>(p)) : std::string{};
        };
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            candidates.push_back({col(0), col(1), col(2)});
        }
    }
    if (candidates.empty()) {
        return;
    }

    auto has_match = [&](const char* sql, std::string_view t, std::string_view e) -> bool {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) return false;
        StmtHandle h(raw);
        detail::bind_sv(h.get(), 1, t);
        detail::bind_sv(h.get(), 2, e);
        return sqlite3_step(h.get()) == SQLITE_ROW;
    };
    const bool has_events = detail::table_exists(db, "events");
    const bool has_events_aud = has_events && detail::column_exists(db, "events", "audience_json");
    const bool has_sum = detail::table_exists(db, "source_unit_meta");
    const bool has_sd = detail::table_exists(db, "source_documents");
    const bool has_engrams = detail::table_exists(db, "engrams");

    std::vector<Row> bogus;
    for (const auto& c : candidates) {
        bool explicitly_authorized = false;
        bool has_any_metadata = false;
        if (has_sum) {
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(
                    db, "SELECT COALESCE(audience_json,'[]') FROM source_unit_meta WHERE tenant_id=?1 AND engram_ref=?2",
                    -1, &raw, nullptr) == SQLITE_OK) {
                StmtHandle h(raw);
                detail::bind_sv(h.get(), 1, c.tenant_id);
                detail::bind_sv(h.get(), 2, c.engram_id);
                while (sqlite3_step(h.get()) == SQLITE_ROW) {
                    has_any_metadata = true;
                    const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(h.get(), 0));
                    const auto arr = nlohmann::json::parse(p ? p : "[]", nullptr, false);
                    if (arr.is_array()) {
                        for (const auto& item : arr) {
                            if (item.is_string() && item.get_ref<const std::string&>() == c.tenant_id) {
                                explicitly_authorized = true;
                            }
                        }
                    }
                }
            }
        }
        if (!explicitly_authorized && has_events) {
            const char* sql = has_events_aud
                ? "SELECT COALESCE(holder_id,''), COALESCE(audience_json,'') FROM events WHERE tenant_id=?1 AND engram_ref=?2"
                : "SELECT COALESCE(holder_id,''), '' FROM events WHERE tenant_id=?1 AND engram_ref=?2";
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) == SQLITE_OK) {
                StmtHandle h(raw);
                detail::bind_sv(h.get(), 1, c.tenant_id);
                detail::bind_sv(h.get(), 2, c.engram_id);
                while (sqlite3_step(h.get()) == SQLITE_ROW) {
                    has_any_metadata = true;
                    const auto* h_p = reinterpret_cast<const char*>(sqlite3_column_text(h.get(), 0));
                    const auto* a_p = reinterpret_cast<const char*>(sqlite3_column_text(h.get(), 1));
                    const auto arr = nlohmann::json::parse(a_p ? a_p : "", nullptr, false);
                    if (arr.is_array() && !arr.empty()) {
                        for (const auto& item : arr) {
                            if (item.is_string() && item.get_ref<const std::string&>() == c.tenant_id) {
                                explicitly_authorized = true;
                            }
                        }
                    } else if (h_p && std::string_view(h_p) == c.tenant_id) {
                        explicitly_authorized = true;
                    }
                }
            }
        }
        if (!explicitly_authorized && has_sd &&
            has_match("SELECT 1 FROM source_documents WHERE tenant_id=?1 AND engram_ref=?2 AND holder_id=?1 LIMIT 1",
                      c.tenant_id, c.engram_id)) {
            explicitly_authorized = true;
        }
        if (!explicitly_authorized && has_sd &&
            has_match("SELECT 1 FROM source_documents WHERE tenant_id=?1 AND engram_ref=?2 LIMIT 1",
                      c.tenant_id, c.engram_id)) {
            has_any_metadata = true;
        }
        if (!explicitly_authorized &&
            has_match("SELECT 1 FROM cognizer_presence_log WHERE tenant_id=?1 AND engram_id=?2 AND cognizer_id=?1 LIMIT 1",
                      c.tenant_id, c.engram_id)) {
            explicitly_authorized = true;
        }
        if (!explicitly_authorized &&
            has_match("SELECT 1 FROM cognizer_presence_log WHERE tenant_id=?1 AND engram_id=?2 LIMIT 1",
                      c.tenant_id, c.engram_id)) {
            has_any_metadata = true;
        }
        if (!explicitly_authorized &&
            (has_any_metadata || (has_engrams &&
             has_match("SELECT 1 FROM engrams WHERE tenant_id=?1 AND id=?2 LIMIT 1",
                       c.tenant_id, c.engram_id)))) {
            bogus.push_back(c);
        }
    }
    if (bogus.empty()) {
        return;
    }

    exec_or_throw(db, "BEGIN IMMEDIATE");
    try {
        sqlite3_stmt* upd_raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "INSERT OR IGNORE INTO cognizer_frontier_facts "
                "(id, tenant_id, cognizer_id, statement_id, source_engram_id, fact_kind, asserted_at, metadata_json) "
                "SELECT '__system_tenant__:' || id, tenant_id, '__system_tenant__:' || tenant_id, "
                "       statement_id, source_engram_id, fact_kind, asserted_at, metadata_json "
                "FROM cognizer_frontier_facts WHERE id = ?1 AND tenant_id = ?2",
                -1, &upd_raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error("quarantine legacy accessible_source insert prepare failed");
        }
        StmtHandle ins_h(upd_raw);
        sqlite3_stmt* del_raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "DELETE FROM cognizer_frontier_facts WHERE id = ?1 AND tenant_id = ?2",
                -1, &del_raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error("quarantine legacy accessible_source delete prepare failed");
        }
        StmtHandle del_h(del_raw);
        for (const auto& b : bogus) {
            sqlite3_reset(ins_h.get());
            sqlite3_clear_bindings(ins_h.get());
            detail::bind_sv(ins_h.get(), 1, b.id);
            detail::bind_sv(ins_h.get(), 2, b.tenant_id);
            if (sqlite3_step(ins_h.get()) != SQLITE_DONE) {
                throw std::runtime_error("quarantine legacy accessible_source insert failed");
            }
            sqlite3_reset(del_h.get());
            sqlite3_clear_bindings(del_h.get());
            detail::bind_sv(del_h.get(), 1, b.id);
            detail::bind_sv(del_h.get(), 2, b.tenant_id);
            if (sqlite3_step(del_h.get()) != SQLITE_DONE) {
                throw std::runtime_error("quarantine legacy accessible_source delete failed");
            }
        }
        exec_or_throw(db, "COMMIT");
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

}  // namespace

std::string MigrationRunner::checksum_of(std::string_view sql) {
    return starling::crypto::sha256_hex(sql);
}

MigrationRunner::MigrationRunner(sqlite3* db) : db_(db) {}

int MigrationRunner::latest_embedded_version() {
    int latest = 0;
    for (const auto& mig : detail::kEmbeddedMigrations) {
        latest = std::max(latest, mig.version);
    }
    return latest;
}

void MigrationRunner::migrate_to_latest() {
    exec_or_throw(db_,
        "CREATE TABLE IF NOT EXISTS schema_migrations ("
        "version INTEGER PRIMARY KEY, name TEXT NOT NULL, "
        "applied_at TEXT NOT NULL, checksum TEXT NOT NULL)");

    for (const auto& mig : detail::kEmbeddedMigrations) {
        const std::string expected = checksum_of(mig.sql);

        sqlite3_stmt* stmt = nullptr;
        sqlite3_prepare_v2(db_,
            "SELECT checksum FROM schema_migrations WHERE version = ?",
            -1, &stmt, nullptr);
        sqlite3_bind_int(stmt, 1, mig.version);
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            const std::string recorded = reinterpret_cast<const char*>(
                sqlite3_column_text(stmt, 0));
            sqlite3_finalize(stmt);
            if (recorded != expected) {
                throw MigrationDriftError(
                    "migration drift: version " + std::to_string(mig.version) +
                    " recorded=" + recorded + " expected=" + expected);
            }
            continue;
        }
        sqlite3_finalize(stmt);

        exec_or_throw(db_, "BEGIN IMMEDIATE");
        try {
            exec_or_throw(db_, mig.sql);
            sqlite3_stmt* ins = nullptr;
            sqlite3_prepare_v2(db_,
                "INSERT INTO schema_migrations(version,name,applied_at,checksum) "
                "VALUES(?,?,?,?)", -1, &ins, nullptr);
            const std::string ts = now_iso8601_utc();
            sqlite3_bind_int(ins, 1, mig.version);
            sqlite3_bind_text(ins, 2, mig.name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 3, ts.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 4, expected.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(ins) != SQLITE_DONE) {
                sqlite3_finalize(ins);
                throw std::runtime_error("schema_migrations insert failed");
            }
            sqlite3_finalize(ins);
            exec_or_throw(db_, "COMMIT");
        } catch (...) {
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
    }
    backfill_empty_source_content_ids(db_);
    quarantine_legacy_tenant_accessible_source(db_);
}

std::vector<AppliedMigration> MigrationRunner::applied() const {
    std::vector<AppliedMigration> out;
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db_,
        "SELECT version,name,applied_at,checksum FROM schema_migrations "
        "ORDER BY version", -1, &stmt, nullptr);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        out.push_back({
            sqlite3_column_int(stmt, 0),
            reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1)),
            reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2)),
            reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3)),
        });
    }
    sqlite3_finalize(stmt);
    return out;
}

}  // namespace starling::persistence
