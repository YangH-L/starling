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
    const bool has_unresolved_table =
        detail::table_exists(db, "source_unit_backfill_unresolved");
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

        if (unresolved_count == 0) {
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

bool is_episodic_physical_witness(sqlite3* db,
                                  std::string_view tenant_id,
                                  std::string_view cognizer_id,
                                  std::string_view engram_id) {
    if (!detail::table_exists(db, "statements") || !detail::table_exists(db, "episodic_events")) {
        return false;
    }
    std::string escaped;
    escaped.reserve(engram_id.size());
    for (const char ch : engram_id) {
        if (ch == '\\' || ch == '%' || ch == '_') escaped.push_back('\\');
        escaped.push_back(ch);
    }
    const std::string like_pattern = "%" + escaped + "%";
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            db,
            "SELECT s.subject_id, COALESCE(e.participants_json, '[]'), COALESCE(s.evidence_json, '[]') "
            "FROM statements s "
            "JOIN episodic_events e ON e.statement_id = s.id AND e.tenant_id = s.tenant_id "
            "WHERE s.tenant_id = ?1 AND s.modality = 'occurred' "
            "  AND s.evidence_json LIKE ?2 ESCAPE '\\'",
            -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle h(raw);
    detail::bind_sv(h.get(), 1, tenant_id);
    detail::bind_sv(h.get(), 2, like_pattern);
    while (sqlite3_step(h.get()) == SQLITE_ROW) {
        const std::string ev_json = column_text_exact(h.get(), 2);
        const auto ev_parsed = nlohmann::json::parse(ev_json, nullptr, false);
        bool matches_engram = false;
        if (ev_parsed.is_array()) {
            for (const auto& item : ev_parsed) {
                if (!item.is_object()) continue;
                const auto r1 = item.find("engram_ref");
                const auto r2 = item.find("engram_id");
                if ((r1 != item.end() && r1->is_string() && r1->get_ref<const std::string&>() == engram_id) ||
                    (r2 != item.end() && r2->is_string() && r2->get_ref<const std::string&>() == engram_id)) {
                    matches_engram = true;
                    break;
                }
            }
        }
        if (!matches_engram) {
            continue;
        }
        if (column_text_exact(h.get(), 0) == cognizer_id) {
            return true;
        }
        const auto ps = nlohmann::json::parse(column_text_exact(h.get(), 1), nullptr, false);
        if (ps.is_array()) {
            for (const auto& p : ps) {
                if (p.is_string() && p.get_ref<const std::string&>() == cognizer_id) {
                    return true;
                }
            }
        }
    }
    return false;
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
            if (w.earliest_witness_ts.has_value() && !w.earliest_witness_ts->empty()) {
                const auto cmp = try_compare_timestamps(*w.earliest_witness_ts, c.asserted_at);
                if (cmp.has_value() && *cmp > 0) {
                    const auto norm = normalize_utc_timestamp(*w.earliest_witness_ts, /*require_tz=*/false);
                    advance_facts.emplace_back(c, norm.value_or(*w.earliest_witness_ts));
                }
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
        if (w.earliest_witness_ts.has_value() && !w.earliest_witness_ts->empty()) {
            const auto cmp = try_compare_timestamps(*w.earliest_witness_ts, c.asserted_at);
            if (cmp.has_value() && *cmp > 0) {
                const auto norm = normalize_utc_timestamp(*w.earliest_witness_ts, /*require_tz=*/false);
                advance_facts.emplace_back(c, norm.value_or(*w.earliest_witness_ts));
            }
        }
    }

    std::vector<PresenceRow> bogus_presence;
    std::vector<std::pair<PresenceRow, std::string>> advance_presence;
    for (const auto& p : presence_candidates) {
        const auto w = cognizer::evaluate_engram_witness(db, p.tenant_id, p.cognizer_id, p.engram_id);
        if (!w.authorized) {
            if ((w.saw_engram_metadata || w.engram_exists) &&
                !is_episodic_physical_witness(db, p.tenant_id, p.cognizer_id, p.engram_id)) {
                bogus_presence.push_back(p);
            }
            continue;
        }
        if (w.earliest_witness_ts.has_value() && !w.earliest_witness_ts->empty()) {
            const auto cmp = try_compare_timestamps(*w.earliest_witness_ts, p.observed_at);
            if (cmp.has_value() && *cmp > 0) {
                const auto norm = normalize_utc_timestamp(*w.earliest_witness_ts, /*require_tz=*/false);
                advance_presence.emplace_back(p, norm.value_or(*w.earliest_witness_ts));
            }
        }
    }

    if (bogus_facts.empty() && advance_facts.empty() &&
        bogus_presence.empty() && advance_presence.empty()) {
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
        if (!advance_presence.empty()) {
            sqlite3_stmt* ts_raw = nullptr;
            if (sqlite3_prepare_v2(
                    db,
                    "UPDATE cognizer_presence_log SET observed_at = ?1 "
                    "WHERE id = ?2 AND tenant_id = ?3",
                    -1, &ts_raw, nullptr) != SQLITE_OK) {
                throw std::runtime_error("reconcile_legacy_frontier_grants: advance presence prepare failed");
            }
            StmtHandle ts_h(ts_raw);
            for (const auto& [row, new_ts] : advance_presence) {
                sqlite3_reset(ts_h.get());
                sqlite3_clear_bindings(ts_h.get());
                detail::bind_sv(ts_h.get(), 1, new_ts);
                detail::bind_sv(ts_h.get(), 2, row.id);
                detail::bind_sv(ts_h.get(), 3, row.tenant_id);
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
    sqlite3_stmt* chk_raw = nullptr;
    if (sqlite3_prepare_v2(
            db,
            "SELECT DISTINCT a.tenant_id FROM perception_state a "
            "JOIN perception_state b ON a.tenant_id = b.tenant_id "
            "WHERE starling_ts_key(a.observed_at) IS NOT NULL "
            "  AND starling_ts_key(b.observed_at) IS NOT NULL "
            "  AND starling_ts_key(a.observed_at) < starling_ts_key(b.observed_at) "
            "  AND a.position > b.position",
            -1, &chk_raw, nullptr) != SQLITE_OK) {
        return;
    }
    StmtHandle chk(chk_raw);
    std::vector<std::string> tenants;
    while (step_row_or_throw(chk.get(), "reconcile_legacy_perception_positions: check step")) {
        tenants.push_back(column_text_exact(chk.get(), 0));
    }
    if (tenants.empty()) {
        return;
    }
    const bool has_episodic = detail::table_exists(db, "episodic_events");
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
