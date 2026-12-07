#include "starling/persistence/migration_runner.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/crypto/sha256.hpp"
#include "starling/extractor/claim_contract.hpp"
#include "starling/extractor/extractor.hpp"
#include "starling/migrations.inc"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/timestamp_util.hpp"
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

using starling::persistence::detail::column_text_exact;

constexpr std::string_view kBackfillContentIdMark = "backfill_source_content_ids_v1";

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

bool data_migration_completed(sqlite3* db, std::string_view name) {
    if (!detail::table_exists(db, "migration_data_state")) {
        return false;
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            db, "SELECT 1 FROM migration_data_state WHERE name = ?1 LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle h(raw);
    detail::bind_sv(h.get(), 1, name);
    return sqlite3_step(h.get()) == SQLITE_ROW;
}

void record_data_migration_completed(sqlite3* db, std::string_view name) {
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            db,
            "INSERT OR REPLACE INTO migration_data_state(name, completed_at) VALUES(?1, ?2)",
            -1, &raw, nullptr) != SQLITE_OK) {
        throw std::runtime_error("record_data_migration_completed prepare failed");
    }
    StmtHandle h(raw);
    detail::bind_sv(h.get(), 1, name);
    detail::bind_sv(h.get(), 2, now_iso8601_utc());
    if (sqlite3_step(h.get()) != SQLITE_DONE) {
        throw std::runtime_error("record_data_migration_completed step failed");
    }
}

void clear_data_migration_mark(sqlite3* db, std::string_view name) {
    if (!detail::table_exists(db, "migration_data_state")) {
        return;
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            db, "DELETE FROM migration_data_state WHERE name = ?1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return;
    }
    StmtHandle h(raw);
    detail::bind_sv(h.get(), 1, name);
    (void)sqlite3_step(h.get());
}

std::unordered_map<std::string, std::string> decode_clause_texts(std::string_view payload) {
    std::unordered_map<std::string, std::string> out;
    const auto parsed = nlohmann::json::parse(extractor::claim_source_units(payload));
    if (!parsed.is_array()) {
        return out;
    }
    for (const auto& u : parsed) {
        if (!u.is_object()) continue;
        const std::string cid = u.value("clause_id", std::string());
        if (cid.empty()) continue;
        std::string text = u.value("utterance", std::string());
        if (text.empty()) {
            text = u.value("text", std::string());
        }
        out.emplace(cid, std::move(text));
    }
    return out;
}

void backfill_empty_source_content_ids(sqlite3* db, bool force_rescan) {
    if (!detail::table_exists(db, "source_unit_meta") ||
        !detail::column_exists(db, "source_unit_meta", "content_id") ||
        !detail::table_exists(db, "engrams")) {
        return;
    }
    if (!force_rescan && data_migration_completed(db, kBackfillContentIdMark)) {
        // Fast guard in case pre-backfill rows exist after schema 41 migration already landed.
        sqlite3_stmt* chk = nullptr;
        bool any_empty = false;
        if (sqlite3_prepare_v2(
                db,
                "SELECT 1 FROM source_unit_meta m "
                "JOIN engrams e ON e.id = m.engram_ref AND e.tenant_id = m.tenant_id "
                "WHERE (m.content_id IS NULL OR m.content_id = '') "
                "  AND e.payload_inline IS NOT NULL LIMIT 1",
                -1, &chk, nullptr) == SQLITE_OK) {
            StmtHandle h(chk);
            any_empty = (sqlite3_step(h.get()) == SQLITE_ROW);
        }
        if (!any_empty) {
            return;
        }
    }

    exec_or_throw(db,
        "CREATE TABLE IF NOT EXISTS migration_data_state ("
        "name TEXT PRIMARY KEY, completed_at TEXT NOT NULL)");

    exec_or_throw(db, "BEGIN IMMEDIATE");
    try {
        sqlite3_stmt* next_group_raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT m.tenant_id, m.engram_ref, e.payload_inline "
                "FROM source_unit_meta AS m "
                "JOIN engrams AS e ON e.id = m.engram_ref AND e.tenant_id = m.tenant_id "
                "WHERE (m.tenant_id > ?1 OR (m.tenant_id = ?1 AND m.engram_ref > ?2)) "
                "  AND (m.content_id IS NULL OR m.content_id = '') "
                "  AND e.payload_inline IS NOT NULL "
                "ORDER BY m.tenant_id ASC, m.engram_ref ASC "
                "LIMIT 1",
                -1, &next_group_raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error("backfill next_group prepare failed");
        }
        StmtHandle next_group(next_group_raw);

        sqlite3_stmt* group_clauses_raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT m.clause_id, COALESCE(m.speaker,''), COALESCE(m.session_id,''), "
                "       COALESCE(m.audience_json,'[]'), COALESCE(m.turn_index, -1), "
                "       COALESCE(m.observed_at,''), COALESCE(m.provenance,'source_time') "
                "FROM source_unit_meta AS m "
                "WHERE m.tenant_id = ?1 AND m.engram_ref = ?2 "
                "  AND (m.content_id IS NULL OR m.content_id = '') "
                "ORDER BY m.clause_id ASC",
                -1, &group_clauses_raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error("backfill group_clauses prepare failed");
        }
        StmtHandle group_clauses(group_clauses_raw);

        sqlite3_stmt* upd_raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "UPDATE source_unit_meta SET content_id = ?1 "
                "WHERE tenant_id = ?2 AND engram_ref = ?3 AND clause_id = ?4",
                -1, &upd_raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error("backfill source_unit_meta prepare failed");
        }
        StmtHandle upd(upd_raw);

        std::string cursor_tenant;
        std::string cursor_engram;
        bool has_cursor = false;

        while (true) {
            sqlite3_reset(next_group.get());
            sqlite3_clear_bindings(next_group.get());
            if (!has_cursor) {
                sqlite3_bind_text(next_group.get(), 1, "", 0, SQLITE_STATIC);
                sqlite3_bind_text(next_group.get(), 2, "", 0, SQLITE_STATIC);
            } else {
                detail::bind_sv(next_group.get(), 1, cursor_tenant);
                detail::bind_sv(next_group.get(), 2, cursor_engram);
            }
            if (sqlite3_step(next_group.get()) != SQLITE_ROW) {
                break;
            }
            const std::string cur_tenant = column_text_exact(next_group.get(), 0);
            const std::string cur_engram = column_text_exact(next_group.get(), 1);
            cursor_tenant = cur_tenant;
            cursor_engram = cur_engram;
            has_cursor = true;

            std::unordered_map<std::string, std::string> clause_texts;
            {
                const void* bytes = sqlite3_column_blob(next_group.get(), 2);
                const int nbytes = sqlite3_column_bytes(next_group.get(), 2);
                if (bytes == nullptr || nbytes <= 0) {
                    continue;
                }
                std::string payload_inline(
                    static_cast<const char*>(bytes), static_cast<std::size_t>(nbytes));
                try {
                    clause_texts = decode_clause_texts(payload_inline);
                } catch (...) {
                    continue;
                }
            }

            struct ClauseMeta {
                std::string clause_id;
                std::string speaker;
                std::string session_id;
                std::string audience_json;
                std::int64_t turn_index = -1;
                std::string observed_at;
                std::string provenance;
            };
            std::vector<ClauseMeta> pending_clauses;
            sqlite3_reset(group_clauses.get());
            sqlite3_clear_bindings(group_clauses.get());
            detail::bind_sv(group_clauses.get(), 1, cur_tenant);
            detail::bind_sv(group_clauses.get(), 2, cur_engram);
            while (sqlite3_step(group_clauses.get()) == SQLITE_ROW) {
                ClauseMeta cm;
                cm.clause_id = column_text_exact(group_clauses.get(), 0);
                cm.speaker = column_text_exact(group_clauses.get(), 1);
                cm.session_id = column_text_exact(group_clauses.get(), 2);
                cm.audience_json = column_text_exact(group_clauses.get(), 3);
                cm.turn_index = sqlite3_column_int64(group_clauses.get(), 4);
                cm.observed_at = column_text_exact(group_clauses.get(), 5);
                cm.provenance = column_text_exact(group_clauses.get(), 6);
                pending_clauses.push_back(std::move(cm));
            }

            for (const auto& r : pending_clauses) {
                const auto found = clause_texts.find(r.clause_id);
                if (found == clause_texts.end()) {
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
                const std::string cid = retrieval::legacy_raw_source_unit_content_id(
                    r.session_id, r.turn_index, r.speaker, found->second,
                    sorted_aud, r.observed_at, r.provenance);
                sqlite3_reset(upd.get());
                sqlite3_clear_bindings(upd.get());
                detail::bind_sv(upd.get(), 1, cid);
                detail::bind_sv(upd.get(), 2, cur_tenant);
                detail::bind_sv(upd.get(), 3, cur_engram);
                detail::bind_sv(upd.get(), 4, r.clause_id);
                if (sqlite3_step(upd.get()) != SQLITE_DONE) {
                    throw std::runtime_error("backfill source_unit_meta update failed");
                }
            }
        }

        record_data_migration_completed(db, kBackfillContentIdMark);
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
    struct Row { std::string id, tenant_id, engram_id, asserted_at; };
    std::vector<Row> candidates;
    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT id, tenant_id, COALESCE(source_engram_id, ''), COALESCE(asserted_at, '') "
                "FROM cognizer_frontier_facts "
                "WHERE fact_kind = 'accessible_source' AND cognizer_id = tenant_id "
                "  AND source_engram_id IS NOT NULL",
                -1, &raw, nullptr) != SQLITE_OK) {
            return;
        }
        StmtHandle h(raw);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            candidates.push_back({
                column_text_exact(h.get(), 0),
                column_text_exact(h.get(), 1),
                column_text_exact(h.get(), 2),
                column_text_exact(h.get(), 3),
            });
        }
    }
    if (candidates.empty()) {
        return;
    }

    std::vector<Row> bogus;
    std::vector<std::pair<Row, std::string>> advance_ts;
    for (const auto& c : candidates) {
        const auto w = cognizer::evaluate_engram_witness(db, c.tenant_id, c.tenant_id, c.engram_id);
        if (!w.authorized) {
            if (w.saw_engram_metadata || w.engram_exists) {
                bogus.push_back(c);
            }
            continue;
        }
        if (w.earliest_witness_ts.has_value() && !w.earliest_witness_ts->empty()) {
            const auto cmp = try_compare_timestamps(*w.earliest_witness_ts, c.asserted_at);
            if (cmp.has_value() && *cmp > 0) {
                const auto norm = normalize_utc_timestamp(*w.earliest_witness_ts, /*require_tz=*/false);
                advance_ts.emplace_back(c, norm.value_or(*w.earliest_witness_ts));
            }
        }
    }
    if (bogus.empty() && advance_ts.empty()) {
        return;
    }

    exec_or_throw(db, "BEGIN IMMEDIATE");
    try {
        if (!bogus.empty()) {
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
        }
        if (!advance_ts.empty()) {
            sqlite3_stmt* ts_raw = nullptr;
            if (sqlite3_prepare_v2(
                    db,
                    "UPDATE cognizer_frontier_facts SET asserted_at = ?1 "
                    "WHERE id = ?2 AND tenant_id = ?3",
                    -1, &ts_raw, nullptr) != SQLITE_OK) {
                throw std::runtime_error("advance legacy accessible_source prepare failed");
            }
            StmtHandle ts_h(ts_raw);
            for (const auto& [row, new_ts] : advance_ts) {
                sqlite3_reset(ts_h.get());
                sqlite3_clear_bindings(ts_h.get());
                detail::bind_sv(ts_h.get(), 1, new_ts);
                detail::bind_sv(ts_h.get(), 2, row.id);
                detail::bind_sv(ts_h.get(), 3, row.tenant_id);
                if (sqlite3_step(ts_h.get()) != SQLITE_DONE) {
                    throw std::runtime_error("advance legacy accessible_source update failed");
                }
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

MigrationRunner::MigrationRunner(sqlite3* db) : db_(db) {
    register_sqlite_functions(db_);
}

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

    bool applied_41 = false;
    for (const auto& mig : detail::kEmbeddedMigrations) {
        const std::string expected = checksum_of(mig.sql);

        sqlite3_stmt* stmt = nullptr;
        sqlite3_prepare_v2(db_,
            "SELECT checksum FROM schema_migrations WHERE version = ?",
            -1, &stmt, nullptr);
        sqlite3_bind_int(stmt, 1, mig.version);
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            const std::string recorded = column_text_exact(stmt, 0);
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
            if (mig.version == 41) {
                applied_41 = true;
            }
        } catch (...) {
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
    }
    if (applied_41) {
        clear_data_migration_mark(db_, kBackfillContentIdMark);
    }
    backfill_empty_source_content_ids(db_, applied_41);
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
            column_text_exact(stmt, 1),
            column_text_exact(stmt, 2),
            column_text_exact(stmt, 3),
        });
    }
    sqlite3_finalize(stmt);
    return out;
}

}  // namespace starling::persistence
