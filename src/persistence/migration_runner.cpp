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
#include <openssl/evp.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <unordered_map>
#include <vector>

namespace starling::persistence {

namespace {

using starling::persistence::detail::column_text_exact;

constexpr std::string_view kBackfillContentIdMark = "backfill_source_content_ids_v1";

std::string now_iso8601_utc() {
    const auto now = std::chrono::system_clock::now();
    auto secs = std::chrono::time_point_cast<std::chrono::seconds>(now);
    if (secs > now) {
        secs -= std::chrono::seconds{1};
    }
    const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(now - secs).count();
    const std::time_t t = std::chrono::system_clock::to_time_t(secs);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%09lldZ",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec,
                  static_cast<long long>(nanos));
    return std::string(buf);
}

void exec_or_throw(sqlite3* db, const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : "unknown sqlite_exec error";
        sqlite3_free(err);
        throw std::runtime_error("migration_exec failed: " + msg);
    }
}

bool step_row_or_throw(sqlite3_stmt* stmt, const char* context) {
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        return true;
    }
    if (rc == SQLITE_DONE) {
        return false;
    }
    throw std::runtime_error(std::string(context) + ": " +
                             sqlite3_errmsg(sqlite3_db_handle(stmt)));
}

void step_done_or_throw(sqlite3_stmt* stmt, const char* context) {
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        throw std::runtime_error(std::string(context) + ": " +
                                 sqlite3_errmsg(sqlite3_db_handle(stmt)));
    }
}

std::optional<std::string> data_migration_value(sqlite3* db, std::string_view name) {
    if (!detail::table_exists(db, "migration_data_state")) {
        return std::nullopt;
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            db, "SELECT completed_at FROM migration_data_state WHERE name = ?1 LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    StmtHandle h(raw);
    detail::bind_sv(h.get(), 1, name);
    if (sqlite3_step(h.get()) == SQLITE_ROW) {
        return column_text_exact(h.get(), 0);
    }
    return std::nullopt;
}

bool data_migration_completed(sqlite3* db, std::string_view name) {
    return data_migration_value(db, name).has_value();
}

void record_data_migration_value(sqlite3* db, std::string_view name, std::string_view val) {
    exec_or_throw(db,
        "CREATE TABLE IF NOT EXISTS migration_data_state ("
        "name TEXT PRIMARY KEY, completed_at TEXT NOT NULL)");
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            db,
            "INSERT OR REPLACE INTO migration_data_state(name, completed_at) VALUES(?1, ?2)",
            -1, &raw, nullptr) != SQLITE_OK) {
        throw std::runtime_error("record_data_migration_value prepare failed");
    }
    StmtHandle h(raw);
    detail::bind_sv(h.get(), 1, name);
    detail::bind_sv(h.get(), 2, val);
    step_done_or_throw(h.get(), "record_data_migration_value step");
}

void record_data_migration_completed(sqlite3* db, std::string_view name) {
    record_data_migration_value(db, name, now_iso8601_utc());
}

void clear_data_migration_mark(sqlite3* db, std::string_view name) {
    if (!detail::table_exists(db, "migration_data_state")) {
        return;
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            db, "DELETE FROM migration_data_state WHERE name = ?1",
            -1, &raw, nullptr) != SQLITE_OK) {
        throw std::runtime_error(
            std::string("clear_data_migration_mark prepare failed: ") + sqlite3_errmsg(db));
    }
    StmtHandle h(raw);
    detail::bind_sv(h.get(), 1, name);
    step_done_or_throw(h.get(), "clear_data_migration_mark step");
    sqlite3_stmt* chk_raw = nullptr;
    if (sqlite3_prepare_v2(
            db, "SELECT 1 FROM migration_data_state WHERE name = ?1 LIMIT 1",
            -1, &chk_raw, nullptr) != SQLITE_OK) {
        throw std::runtime_error(
            std::string("clear_data_migration_mark verify prepare failed: ") + sqlite3_errmsg(db));
    }
    StmtHandle chk_h(chk_raw);
    detail::bind_sv(chk_h.get(), 1, name);
    if (step_row_or_throw(chk_h.get(), "clear_data_migration_mark verify step")) {
        throw std::runtime_error("migration_runner: failed to clear backfill completion marker");
    }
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
    const bool has_unresolved_table =
        detail::table_exists(db, "source_unit_backfill_unresolved");
    bool has_unresolved_rows = false;
    if (has_unresolved_table) {
        sqlite3_stmt* ur_raw = nullptr;
        if (sqlite3_prepare_v2(
                db, "SELECT 1 FROM source_unit_backfill_unresolved LIMIT 1",
                -1, &ur_raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error("backfill unresolved check prepare failed");
        }
        StmtHandle ur_h(ur_raw);
        has_unresolved_rows = step_row_or_throw(ur_h.get(), "backfill unresolved check step");
    }
    if (!force_rescan && !has_unresolved_rows &&
        data_migration_completed(db, kBackfillContentIdMark)) {
        // Fast guard in case pre-backfill rows exist after schema 41 migration already landed.
        sqlite3_stmt* chk = nullptr;
        bool any_empty = false;
        if (sqlite3_prepare_v2(
                db,
                "SELECT 1 FROM source_unit_meta m "
                "JOIN engrams e ON e.id = m.engram_ref AND e.tenant_id = m.tenant_id "
                "WHERE (m.content_id IS NULL OR m.content_id = '') "
                "  AND e.payload_inline IS NOT NULL LIMIT 1",
                -1, &chk, nullptr) != SQLITE_OK) {
            throw std::runtime_error("backfill check prepare failed");
        }
        StmtHandle h(chk);
        any_empty = step_row_or_throw(h.get(), "backfill check step");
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

        std::optional<StmtHandle> ins_unresolved;
        std::optional<StmtHandle> del_unresolved;
        if (has_unresolved_table) {
            sqlite3_stmt* ins_raw = nullptr;
            if (sqlite3_prepare_v2(
                    db,
                    "INSERT OR REPLACE INTO source_unit_backfill_unresolved"
                    "(tenant_id, engram_ref, clause_id, reason, recorded_at) "
                    "VALUES(?1, ?2, ?3, ?4, ?5)",
                    -1, &ins_raw, nullptr) != SQLITE_OK) {
                throw std::runtime_error("backfill ins_unresolved prepare failed");
            }
            ins_unresolved.emplace(ins_raw);

            sqlite3_stmt* del_raw = nullptr;
            if (sqlite3_prepare_v2(
                    db,
                    "DELETE FROM source_unit_backfill_unresolved "
                    "WHERE tenant_id = ?1 AND engram_ref = ?2 AND clause_id = ?3",
                    -1, &del_raw, nullptr) != SQLITE_OK) {
                throw std::runtime_error("backfill del_unresolved prepare failed");
            }
            del_unresolved.emplace(del_raw);
        }

        const std::string recorded_at = now_iso8601_utc();
        auto record_unresolved = [&](std::string_view tenant,
                                     std::string_view engram_ref,
                                     std::string_view clause_id,
                                     std::string_view reason) {
            if (!ins_unresolved.has_value()) {
                return;
            }
            sqlite3_reset(ins_unresolved->get());
            sqlite3_clear_bindings(ins_unresolved->get());
            detail::bind_sv(ins_unresolved->get(), 1, tenant);
            detail::bind_sv(ins_unresolved->get(), 2, engram_ref);
            detail::bind_sv(ins_unresolved->get(), 3, clause_id);
            detail::bind_sv(ins_unresolved->get(), 4, reason);
            detail::bind_sv(ins_unresolved->get(), 5, recorded_at);
            step_done_or_throw(ins_unresolved->get(), "backfill ins_unresolved step");
        };
        auto clear_unresolved = [&](std::string_view tenant,
                                    std::string_view engram_ref,
                                    std::string_view clause_id) {
            if (!del_unresolved.has_value()) {
                return;
            }
            sqlite3_reset(del_unresolved->get());
            sqlite3_clear_bindings(del_unresolved->get());
            detail::bind_sv(del_unresolved->get(), 1, tenant);
            detail::bind_sv(del_unresolved->get(), 2, engram_ref);
            detail::bind_sv(del_unresolved->get(), 3, clause_id);
            step_done_or_throw(del_unresolved->get(), "backfill del_unresolved step");
        };

        std::string cursor_tenant;
        std::string cursor_engram;
        bool has_cursor = false;
        std::size_t unresolved_count = 0;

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
            if (!step_row_or_throw(next_group.get(), "backfill next_group step")) {
                break;
            }
            const std::string cur_tenant = column_text_exact(next_group.get(), 0);
            const std::string cur_engram = column_text_exact(next_group.get(), 1);
            cursor_tenant = cur_tenant;
            cursor_engram = cur_engram;
            has_cursor = true;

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
            while (step_row_or_throw(group_clauses.get(), "backfill group_clauses step")) {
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

            std::unordered_map<std::string, std::string> clause_texts;
            std::string decode_failure_reason;
            {
                const void* bytes = sqlite3_column_blob(next_group.get(), 2);
                const int nbytes = sqlite3_column_bytes(next_group.get(), 2);
                if (bytes == nullptr || nbytes <= 0) {
                    decode_failure_reason = "empty_payload_inline";
                } else {
                    std::string payload_inline(
                        static_cast<const char*>(bytes), static_cast<std::size_t>(nbytes));
                    try {
                        clause_texts = decode_clause_texts(payload_inline);
                    } catch (const std::exception& ex) {
                        decode_failure_reason = std::string("decode_failed:") + ex.what();
                    } catch (...) {
                        decode_failure_reason = "decode_failed";
                    }
                }
            }
            if (!decode_failure_reason.empty()) {
                for (const auto& r : pending_clauses) {
                    record_unresolved(cur_tenant, cur_engram, r.clause_id, decode_failure_reason);
                    ++unresolved_count;
                }
                continue;
            }

            for (const auto& r : pending_clauses) {
                const auto found = clause_texts.find(r.clause_id);
                if (found == clause_texts.end()) {
                    record_unresolved(cur_tenant, cur_engram, r.clause_id, "missing_clause_in_payload");
                    ++unresolved_count;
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
                step_done_or_throw(upd.get(), "backfill source_unit_meta update");
                clear_unresolved(cur_tenant, cur_engram, r.clause_id);
            }
        }

        std::size_t total_unresolved = unresolved_count;
        if (has_unresolved_table) {
            exec_or_throw(
                db,
                "DELETE FROM source_unit_backfill_unresolved "
                "WHERE NOT EXISTS ("
                "  SELECT 1 FROM source_unit_meta m "
                "  JOIN engrams e ON e.id = m.engram_ref AND e.tenant_id = m.tenant_id "
                "  WHERE m.tenant_id = source_unit_backfill_unresolved.tenant_id "
                "    AND m.engram_ref = source_unit_backfill_unresolved.engram_ref "
                "    AND m.clause_id = source_unit_backfill_unresolved.clause_id "
                "    AND (m.content_id IS NULL OR m.content_id = '') "
                "    AND e.payload_inline IS NOT NULL"
                ")");
            sqlite3_stmt* cnt_raw = nullptr;
            if (sqlite3_prepare_v2(
                    db, "SELECT COUNT(*) FROM source_unit_backfill_unresolved",
                    -1, &cnt_raw, nullptr) != SQLITE_OK) {
                throw std::runtime_error("backfill unresolved count prepare failed");
            }
            StmtHandle cnt_h(cnt_raw);
            if (step_row_or_throw(cnt_h.get(), "backfill unresolved count step")) {
                total_unresolved = static_cast<std::size_t>(
                    std::max<sqlite3_int64>(0, sqlite3_column_int64(cnt_h.get(), 0)));
            }
        }

        if (total_unresolved == 0) {
            record_data_migration_completed(db, kBackfillContentIdMark);
        } else {
            clear_data_migration_mark(db, kBackfillContentIdMark);
        }
        exec_or_throw(db, "COMMIT");
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

std::optional<std::string> should_advance_witness_ts(
    const std::optional<std::string>& witness_ts,
    std::string_view stored_ts) {
    if (!witness_ts.has_value() || witness_ts->empty() ||
        !canonical_utc_timestamp_key(*witness_ts).has_value()) {
        return std::nullopt;
    }
    const std::string norm =
        normalize_utc_timestamp(*witness_ts, /*require_tz=*/false).value_or(*witness_ts);
    if (stored_ts.empty() || !canonical_utc_timestamp_key(stored_ts).has_value()) {
        return norm;
    }
    const auto cmp = try_compare_timestamps(norm, stored_ts);
    if (cmp.has_value() && *cmp > 0) {
        return norm;
    }
    return std::nullopt;
}

void reconcile_legacy_frontier_grants(sqlite3* db) {
    struct FactRow {
        std::string id, tenant_id, cognizer_id, statement_id, engram_id, fact_kind, asserted_at;
    };
    std::vector<FactRow> fact_candidates;
    if (detail::table_exists(db, "cognizer_frontier_facts")) {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT id, tenant_id, cognizer_id, COALESCE(statement_id, ''), "
                "       COALESCE(source_engram_id, ''), fact_kind, COALESCE(asserted_at, '') "
                "FROM cognizer_frontier_facts "
                "WHERE fact_kind IN ('accessible_source', 'explicit_told') "
                "  AND source_engram_id IS NOT NULL "
                "  AND cognizer_id NOT LIKE '__system_tenant__:%'",
                -1, &raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error("reconcile_legacy_frontier_grants: prepare facts failed");
        }
        StmtHandle h(raw);
        while (step_row_or_throw(h.get(), "reconcile_legacy_frontier_grants: step facts")) {
            fact_candidates.push_back({
                column_text_exact(h.get(), 0),
                column_text_exact(h.get(), 1),
                column_text_exact(h.get(), 2),
                column_text_exact(h.get(), 3),
                column_text_exact(h.get(), 4),
                column_text_exact(h.get(), 5),
                column_text_exact(h.get(), 6),
            });
        }
    }

    struct PresenceRow {
        std::string id, tenant_id, cognizer_id, engram_id, observed_at;
    };
    std::vector<PresenceRow> presence_candidates;
    const bool has_presence_prov =
        detail::table_exists(db, "cognizer_presence_log") &&
        detail::column_exists(db, "cognizer_presence_log", "witness_provenance");
    if (has_presence_prov) {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT id, tenant_id, cognizer_id, engram_id, COALESCE(observed_at, '') "
                "FROM cognizer_presence_log "
                "WHERE witness_provenance IN ('legacy', 'statement_inferred')",
                -1, &raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error("reconcile_legacy_frontier_grants: prepare presence failed");
        }
        StmtHandle h(raw);
        while (step_row_or_throw(h.get(), "reconcile_legacy_frontier_grants: step presence")) {
            presence_candidates.push_back({
                column_text_exact(h.get(), 0),
                column_text_exact(h.get(), 1),
                column_text_exact(h.get(), 2),
                column_text_exact(h.get(), 3),
                column_text_exact(h.get(), 4),
            });
        }
    }

    if (fact_candidates.empty() && presence_candidates.empty()) {
        return;
    }

    std::vector<FactRow> bogus_facts;
    std::vector<std::pair<FactRow, std::string>> advance_facts;
    for (const auto& c : fact_candidates) {
        if (c.fact_kind == "explicit_told") {
            const auto w = cognizer::evaluate_explicit_told_grant(
                db, c.tenant_id, c.cognizer_id, c.statement_id, c.engram_id);
            if (!w.authorized) {
                bogus_facts.push_back(c);
                continue;
            }
            if (const auto adv = should_advance_witness_ts(w.earliest_witness_ts, c.asserted_at)) {
                advance_facts.emplace_back(c, *adv);
            }
            continue;
        }
        const auto w = cognizer::evaluate_engram_witness(db, c.tenant_id, c.cognizer_id, c.engram_id);
        if (!w.authorized) {
            if (w.saw_engram_metadata || w.engram_exists) {
                bogus_facts.push_back(c);
            }
            continue;
        }
        if (const auto adv = should_advance_witness_ts(w.earliest_witness_ts, c.asserted_at)) {
            advance_facts.emplace_back(c, *adv);
        }
    }

    struct PresenceUpdate {
        PresenceRow row;
        std::string observed_at;
        bool promote = false;
    };
    std::vector<PresenceRow> bogus_presence;
    std::vector<PresenceUpdate> update_presence;
    for (const auto& p : presence_candidates) {
        const auto w = cognizer::evaluate_engram_witness(db, p.tenant_id, p.cognizer_id, p.engram_id);
        if (!w.authorized) {
            if (w.saw_engram_metadata || w.engram_exists) {
                bogus_presence.push_back(p);
            }
            continue;
        }
        const auto adv = should_advance_witness_ts(w.earliest_witness_ts, p.observed_at);
        const bool has_valid_ts =
            w.earliest_witness_ts.has_value() && !w.earliest_witness_ts->empty() &&
            canonical_utc_timestamp_key(*w.earliest_witness_ts).has_value();
        const bool promote = w.independent_or_authoritative && has_valid_ts;
        if (adv.has_value() || promote) {
            const std::string fallback_norm = p.observed_at.empty()
                ? std::string{}
                : normalize_utc_timestamp(p.observed_at, /*require_tz=*/false).value_or(p.observed_at);
            update_presence.push_back(PresenceUpdate{
                .row = p,
                .observed_at = adv.value_or(fallback_norm),
                .promote = promote,
            });
        }
    }

    if (bogus_facts.empty() && advance_facts.empty() &&
        bogus_presence.empty() && update_presence.empty()) {
        return;
    }

    exec_or_throw(db, "BEGIN IMMEDIATE");
    try {
        if (!bogus_facts.empty()) {
            sqlite3_stmt* upd_raw = nullptr;
            if (sqlite3_prepare_v2(
                    db,
                    "INSERT OR IGNORE INTO cognizer_frontier_facts "
                    "(id, tenant_id, cognizer_id, statement_id, source_engram_id, fact_kind, asserted_at, metadata_json) "
                    "SELECT '__system_tenant__:' || id, tenant_id, '__system_tenant__:' || cognizer_id, "
                    "       statement_id, source_engram_id, fact_kind, asserted_at, metadata_json "
                    "FROM cognizer_frontier_facts WHERE id = ?1 AND tenant_id = ?2",
                    -1, &upd_raw, nullptr) != SQLITE_OK) {
                throw std::runtime_error("reconcile_legacy_frontier_grants: insert prepare failed");
            }
            StmtHandle ins_h(upd_raw);
            sqlite3_stmt* del_raw = nullptr;
            if (sqlite3_prepare_v2(
                    db,
                    "DELETE FROM cognizer_frontier_facts WHERE id = ?1 AND tenant_id = ?2",
                    -1, &del_raw, nullptr) != SQLITE_OK) {
                throw std::runtime_error("reconcile_legacy_frontier_grants: delete prepare failed");
            }
            StmtHandle del_h(del_raw);
            for (const auto& b : bogus_facts) {
                sqlite3_reset(ins_h.get());
                sqlite3_clear_bindings(ins_h.get());
                detail::bind_sv(ins_h.get(), 1, b.id);
                detail::bind_sv(ins_h.get(), 2, b.tenant_id);
                step_done_or_throw(ins_h.get(), "reconcile_legacy_frontier_grants: quarantine insert");

                sqlite3_reset(del_h.get());
                sqlite3_clear_bindings(del_h.get());
                detail::bind_sv(del_h.get(), 1, b.id);
                detail::bind_sv(del_h.get(), 2, b.tenant_id);
                step_done_or_throw(del_h.get(), "reconcile_legacy_frontier_grants: quarantine delete");
            }
        }
        if (!advance_facts.empty()) {
            sqlite3_stmt* ts_raw = nullptr;
            if (sqlite3_prepare_v2(
                    db,
                    "UPDATE cognizer_frontier_facts SET asserted_at = ?1 "
                    "WHERE id = ?2 AND tenant_id = ?3",
                    -1, &ts_raw, nullptr) != SQLITE_OK) {
                throw std::runtime_error("reconcile_legacy_frontier_grants: advance prepare failed");
            }
            StmtHandle ts_h(ts_raw);
            for (const auto& [row, new_ts] : advance_facts) {
                sqlite3_reset(ts_h.get());
                sqlite3_clear_bindings(ts_h.get());
                detail::bind_sv(ts_h.get(), 1, new_ts);
                detail::bind_sv(ts_h.get(), 2, row.id);
                detail::bind_sv(ts_h.get(), 3, row.tenant_id);
                step_done_or_throw(ts_h.get(), "reconcile_legacy_frontier_grants: advance update");
            }
        }
        if (!bogus_presence.empty()) {
            sqlite3_stmt* del_raw = nullptr;
            if (sqlite3_prepare_v2(
                    db,
                    "DELETE FROM cognizer_presence_log WHERE id = ?1 AND tenant_id = ?2",
                    -1, &del_raw, nullptr) != SQLITE_OK) {
                throw std::runtime_error("reconcile_legacy_frontier_grants: delete presence prepare failed");
            }
            StmtHandle del_h(del_raw);
            for (const auto& b : bogus_presence) {
                sqlite3_reset(del_h.get());
                sqlite3_clear_bindings(del_h.get());
                detail::bind_sv(del_h.get(), 1, b.id);
                detail::bind_sv(del_h.get(), 2, b.tenant_id);
                step_done_or_throw(del_h.get(), "reconcile_legacy_frontier_grants: delete presence step");
            }
        }
        if (!update_presence.empty()) {
            sqlite3_stmt* ts_raw = nullptr;
            if (sqlite3_prepare_v2(
                    db,
                    "UPDATE cognizer_presence_log "
                    "SET observed_at = ?1, "
                    "    witness_provenance = CASE WHEN ?2 <> 0 THEN 'authoritative' ELSE witness_provenance END "
                    "WHERE id = ?3 AND tenant_id = ?4",
                    -1, &ts_raw, nullptr) != SQLITE_OK) {
                throw std::runtime_error("reconcile_legacy_frontier_grants: advance presence prepare failed");
            }
            StmtHandle ts_h(ts_raw);
            for (const auto& upd : update_presence) {
                sqlite3_reset(ts_h.get());
                sqlite3_clear_bindings(ts_h.get());
                detail::bind_sv(ts_h.get(), 1, upd.observed_at);
                sqlite3_bind_int(ts_h.get(), 2, upd.promote ? 1 : 0);
                detail::bind_sv(ts_h.get(), 3, upd.row.id);
                detail::bind_sv(ts_h.get(), 4, upd.row.tenant_id);
                step_done_or_throw(ts_h.get(), "reconcile_legacy_frontier_grants: advance presence step");
            }
        }
        exec_or_throw(db, "COMMIT");
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

void reconcile_legacy_perception_positions(sqlite3* db) {
    if (!detail::table_exists(db, "perception_state")) {
        return;
    }
    auto compute_sig = [&]() -> std::pair<sqlite3_int64, std::string> {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT rowid, tenant_id, cognizer_id, source_event_id, observed_at, position "
                "FROM perception_state ORDER BY rowid ASC",
                -1, &raw, nullptr) != SQLITE_OK) {
            return {0, {}};
        }
        StmtHandle h(raw);

        EVP_MD_CTX* const raw_ctx = EVP_MD_CTX_new();
        if (raw_ctx == nullptr) {
            throw std::runtime_error(
                "reconcile_legacy_perception_positions: EVP_MD_CTX_new failed");
        }
        struct CtxGuard {
            EVP_MD_CTX* ctx;
            ~CtxGuard() { EVP_MD_CTX_free(ctx); }
        } guard{raw_ctx};
        if (EVP_DigestInit_ex(guard.ctx, EVP_sha256(), nullptr) != 1) {
            throw std::runtime_error(
                "reconcile_legacy_perception_positions: EVP_DigestInit_ex failed");
        }

        auto feed_bytes = [&](const void* ptr, std::size_t n) {
            if (n > 0U && EVP_DigestUpdate(guard.ctx, ptr, n) != 1) {
                throw std::runtime_error(
                    "reconcile_legacy_perception_positions: EVP_DigestUpdate failed");
            }
        };
        auto feed_u64 = [&](std::uint64_t val) {
            unsigned char buf[8];
            for (unsigned int i = 0; i < 8U; ++i) {
                buf[i] = static_cast<unsigned char>((val >> (i * 8U)) & 0xFFU);
            }
            feed_bytes(buf, sizeof(buf));
        };
        auto feed_str = [&](std::string_view sv) {
            feed_u64(static_cast<std::uint64_t>(sv.size()));
            feed_bytes(sv.data(), sv.size());
        };

        sqlite3_int64 cnt = 0;
        while (step_row_or_throw(h.get(), "reconcile_legacy_perception_positions: sig step")) {
            const sqlite3_int64 rid = sqlite3_column_int64(h.get(), 0);
            const std::string tid = column_text_exact(h.get(), 1);
            const std::string cid = column_text_exact(h.get(), 2);
            const std::string eid = column_text_exact(h.get(), 3);
            const std::string obs = column_text_exact(h.get(), 4);
            const sqlite3_int64 pos = sqlite3_column_int64(h.get(), 5);
            feed_u64(static_cast<std::uint64_t>(rid));
            feed_str(tid);
            feed_str(cid);
            feed_str(eid);
            feed_str(obs);
            feed_u64(static_cast<std::uint64_t>(pos));
            ++cnt;
        }
        if (cnt == 0) {
            return {0, {}};
        }
        if (detail::table_exists(db, "episodic_events")) {
            feed_str("\x1e" "episodic_events\x1e");
            sqlite3_stmt* ep_raw = nullptr;
            if (sqlite3_prepare_v2(
                    db,
                    "SELECT tenant_id, statement_id, COALESCE(event_time, ''), COALESCE(seq, 0) "
                    "FROM episodic_events ORDER BY tenant_id ASC, statement_id ASC",
                    -1, &ep_raw, nullptr) != SQLITE_OK) {
                throw std::runtime_error(
                    "reconcile_legacy_perception_positions: episodic sig prepare failed");
            }
            StmtHandle ep_h(ep_raw);
            while (step_row_or_throw(
                ep_h.get(), "reconcile_legacy_perception_positions: episodic sig step")) {
                feed_str(column_text_exact(ep_h.get(), 0));
                feed_str(column_text_exact(ep_h.get(), 1));
                feed_str(column_text_exact(ep_h.get(), 2));
                feed_u64(static_cast<std::uint64_t>(sqlite3_column_int64(ep_h.get(), 3)));
            }
        }

        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int digest_len = 0;
        if (EVP_DigestFinal_ex(guard.ctx, digest, &digest_len) != 1) {
            throw std::runtime_error(
                "reconcile_legacy_perception_positions: EVP_DigestFinal_ex failed");
        }
        constexpr char kHexDigits[] = "0123456789abcdef";
        std::string hex;
        hex.resize(static_cast<std::size_t>(digest_len) * 2U);
        for (unsigned int i = 0; i < digest_len; ++i) {
            const unsigned char byte = digest[i];
            hex[static_cast<std::size_t>(i) * 2U] = kHexDigits[byte >> 4U];
            hex[static_cast<std::size_t>(i) * 2U + 1U] = kHexDigits[byte & 0x0FU];
        }
        return {cnt, std::move(hex)};
    };

    constexpr std::string_view kPerceptionOrderMark = "reconcile_perception_positions_v2";
    const auto [row_count, cur_sig] = compute_sig();
    if (row_count == 0) {
        return;
    }
    const auto saved_sig = data_migration_value(db, kPerceptionOrderMark);
    if (saved_sig.has_value() && *saved_sig == cur_sig) {
        return;
    }

    const bool has_episodic = detail::table_exists(db, "episodic_events");
    const char* scan_sql = has_episodic
        ? "SELECT ps.tenant_id, COALESCE(starling_ts_key(ps.observed_at), ps.observed_at), e.seq "
          "FROM perception_state ps "
          "LEFT JOIN episodic_events e ON e.tenant_id = ps.tenant_id AND e.statement_id = ps.source_event_id "
          "ORDER BY ps.tenant_id ASC, ps.position ASC, ps.rowid ASC"
        : "SELECT ps.tenant_id, COALESCE(starling_ts_key(ps.observed_at), ps.observed_at), NULL "
          "FROM perception_state ps "
          "ORDER BY ps.tenant_id ASC, ps.position ASC, ps.rowid ASC";
    std::vector<std::string> tenants;
    {
        sqlite3_stmt* scan_raw = nullptr;
        if (sqlite3_prepare_v2(db, scan_sql, -1, &scan_raw, nullptr) != SQLITE_OK) {
            return;
        }
        StmtHandle scan(scan_raw);
        std::string cur_tenant;
        std::string prev_key;
        bool has_prev = false;
        bool prev_has_seq = false;
        sqlite3_int64 prev_seq = 0;
        bool tenant_dirty = false;
        while (step_row_or_throw(scan.get(), "reconcile_legacy_perception_positions: scan order")) {
            const std::string t = column_text_exact(scan.get(), 0);
            const std::string key = column_text_exact(scan.get(), 1);
            const bool has_seq = sqlite3_column_type(scan.get(), 2) != SQLITE_NULL;
            const sqlite3_int64 seq = has_seq ? sqlite3_column_int64(scan.get(), 2) : 0;
            if (!has_prev || t != cur_tenant) {
                cur_tenant = t;
                prev_key = key;
                prev_has_seq = has_seq;
                prev_seq = seq;
                has_prev = true;
                tenant_dirty = false;
                continue;
            }
            if (!tenant_dirty) {
                const bool inverted =
                    (key < prev_key) ||
                    (key == prev_key && prev_has_seq && has_seq && seq < prev_seq);
                if (inverted) {
                    tenant_dirty = true;
                    tenants.push_back(t);
                }
            }
            prev_key = key;
            prev_has_seq = has_seq;
            prev_seq = seq;
        }
    }
    if (tenants.empty()) {
        exec_or_throw(db, "BEGIN IMMEDIATE");
        try {
            record_data_migration_value(db, kPerceptionOrderMark, cur_sig);
            exec_or_throw(db, "COMMIT");
        } catch (...) {
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
        return;
    }
    exec_or_throw(db, "BEGIN IMMEDIATE");
    try {
        const char* sel_sql = has_episodic
            ? "SELECT ps.cognizer_id, ps.source_event_id, ps.rowid "
              "FROM perception_state ps "
              "LEFT JOIN episodic_events e ON e.tenant_id = ps.tenant_id AND e.statement_id = ps.source_event_id "
              "WHERE ps.tenant_id = ?1 "
              "ORDER BY COALESCE(starling_ts_key(ps.observed_at), ps.observed_at) ASC, "
              "         COALESCE(e.seq, 0) ASC, ps.position ASC, ps.rowid ASC"
            : "SELECT ps.cognizer_id, ps.source_event_id, ps.rowid "
              "FROM perception_state ps "
              "WHERE ps.tenant_id = ?1 "
              "ORDER BY COALESCE(starling_ts_key(ps.observed_at), ps.observed_at) ASC, "
              "         ps.position ASC, ps.rowid ASC";
        sqlite3_stmt* sel_raw = nullptr;
        if (sqlite3_prepare_v2(db, sel_sql, -1, &sel_raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error("reconcile_legacy_perception_positions: prepare select failed");
        }
        StmtHandle sel(sel_raw);
        sqlite3_stmt* upd_raw = nullptr;
        if (sqlite3_prepare_v2(
                db, "UPDATE perception_state SET position = ?1 WHERE rowid = ?2",
                -1, &upd_raw, nullptr) != SQLITE_OK) {
            throw std::runtime_error("reconcile_legacy_perception_positions: prepare update failed");
        }
        StmtHandle upd(upd_raw);

        for (const auto& tenant : tenants) {
            sqlite3_reset(sel.get());
            sqlite3_clear_bindings(sel.get());
            detail::bind_sv(sel.get(), 1, tenant);
            std::string prev_event;
            long long pos = -1;
            while (step_row_or_throw(sel.get(), "reconcile_legacy_perception_positions: scan step")) {
                const std::string ev = column_text_exact(sel.get(), 1);
                const sqlite3_int64 rid = sqlite3_column_int64(sel.get(), 2);
                if (pos < 0 || ev != prev_event) {
                    ++pos;
                    prev_event = ev;
                }
                sqlite3_reset(upd.get());
                sqlite3_bind_int64(upd.get(), 1, pos);
                sqlite3_bind_int64(upd.get(), 2, rid);
                step_done_or_throw(upd.get(), "reconcile_legacy_perception_positions: update step");
            }
        }
        const auto [after_cnt, after_sig] = compute_sig();
        (void)after_cnt;
        record_data_migration_value(db, kPerceptionOrderMark, after_sig);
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
    bool applied_42 = false;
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
            constexpr std::string_view kLegacy0042ChecksumRound3 =
                "753aa066328c309a3179eae4e8dcfe47cb4883e05d15533e2008612e6c34de4b";
            const bool checksum_ok = (recorded == expected) ||
                (mig.version == 42 && recorded == kLegacy0042ChecksumRound3);
            if (!checksum_ok) {
                throw MigrationDriftError(
                    "migration drift: version " + std::to_string(mig.version) +
                    " recorded=" + recorded + " expected=" + expected);
            }
            continue;
        }
        sqlite3_finalize(stmt);

        exec_or_throw(db_, "BEGIN IMMEDIATE");
        try {
            if (mig.version == 43) {
                if (detail::table_exists(db_, "shared_source_events") &&
                    !detail::column_exists(db_, "shared_source_events", "request_sha256")) {
                    exec_or_throw(db_,
                        "ALTER TABLE shared_source_events "
                        "ADD COLUMN request_sha256 TEXT NOT NULL DEFAULT '';");
                }
                if (detail::table_exists(db_, "zvec_vectors") &&
                    !detail::column_exists(db_, "zvec_vectors", "deleted")) {
                    exec_or_throw(db_,
                        "ALTER TABLE zvec_vectors "
                        "ADD COLUMN deleted INTEGER NOT NULL DEFAULT 0;");
                }
            } else {
                exec_or_throw(db_, mig.sql);
            }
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
            } else if (mig.version == 42) {
                applied_42 = true;
            }
        } catch (...) {
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
    }
    const bool force_rescan = applied_41 || applied_42;
    if (force_rescan) {
        clear_data_migration_mark(db_, kBackfillContentIdMark);
    }
    backfill_empty_source_content_ids(db_, force_rescan);
    reconcile_legacy_frontier_grants(db_);
    reconcile_legacy_perception_positions(db_);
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
