#include "starling/cognizer/knowledge_frontier.hpp"

#include "starling/crypto/sha256.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/timestamp_util.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <initializer_list>
#include <optional>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace starling::cognizer {

namespace {

void bind_sv(sqlite3_stmt* statement, int index, std::string_view value) {
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw starling::persistence::SqliteError("knowledge frontier: text too large", SQLITE_TOOBIG);
    }
    const int bind_result = sqlite3_bind_text(
        statement, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
    if (bind_result != SQLITE_OK) {
        throw starling::persistence::SqliteError(
            std::string("knowledge frontier: text bind: ") + sqlite3_errstr(bind_result),
            bind_result);
    }
}

void bind_null(sqlite3_stmt* statement, int index) {
    if (sqlite3_bind_null(statement, index) != SQLITE_OK) {
        throw starling::persistence::detail::make_sqlite_error(
            sqlite3_db_handle(statement), "frontier null bind");
    }
}

using starling::persistence::detail::column_exists;
using starling::persistence::detail::column_text_exact;
using starling::persistence::detail::has_embedded_nul;
using starling::persistence::detail::make_sqlite_error;
using starling::persistence::detail::table_exists;
using starling::persistence::StmtHandle;

std::string normalize_ts(std::string_view timestamp) {
    if (const auto norm = persistence::normalize_utc_timestamp(timestamp, /*require_tz=*/false)) {
        return *norm;
    }
    return std::string(timestamp);
}

std::string now_utc_nanos_iso8601() {
    const auto now = std::chrono::system_clock::now();
    auto secs = std::chrono::time_point_cast<std::chrono::seconds>(now);
    if (secs > now) {
        secs -= std::chrono::seconds{1};
    }
    const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(now - secs).count();
    const std::time_t epoch_sec = std::chrono::system_clock::to_time_t(secs);
    std::tm utc_tm{};
    gmtime_r(&epoch_sec, &utc_tm);
    std::array<char, 32> date_buf{};
    const std::size_t date_len =
        std::strftime(date_buf.data(), date_buf.size(), "%Y-%m-%dT%H:%M:%S", &utc_tm);
    constexpr std::size_t kNanoDigits = 9;
    std::string nanos_str = std::to_string(nanos);
    if (nanos_str.size() < kNanoDigits) {
        nanos_str.insert(0, kNanoDigits - nanos_str.size(), '0');
    }
    std::string out;
    out.reserve(date_len + 1 + nanos_str.size() + 1);
    out.append(date_buf.data(), date_len);
    out.push_back('.');
    out.append(nanos_str);
    out.push_back('Z');
    return out;
}

void reject_embedded_nul(std::string_view value, std::string_view field_name) {
    if (has_embedded_nul(value)) {
        throw std::invalid_argument(std::string(field_name) + " must not contain NUL bytes");
    }
}

bool json_array_contains(std::string_view json_text, std::string_view target, bool* non_empty_out = nullptr) {
    if (non_empty_out != nullptr) {
        *non_empty_out = false;
    }
    if (json_text.empty()) {
        return false;
    }
    const auto parsed = nlohmann::json::parse(json_text, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array() || parsed.empty()) {
        return false;
    }
    if (non_empty_out != nullptr) {
        *non_empty_out = true;
    }
    return std::ranges::any_of(parsed, [&](const nlohmann::json& item) {
        return item.is_string() && item.get_ref<const std::string&>() == target;
    });
}

bool evidence_mentions_engram(std::string_view evidence_json, std::string_view engram_id) {
    const auto parsed = nlohmann::json::parse(evidence_json, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) {
        return false;
    }
    return std::ranges::any_of(parsed, [&](const nlohmann::json& item) {
        if (!item.is_object()) {
            return false;
        }
        const auto ref_it = item.find("engram_ref");
        if (ref_it != item.end() && ref_it->is_string() &&
            ref_it->get_ref<const std::string&>() == engram_id) {
            return true;
        }
        const auto id_it = item.find("engram_id");
        return id_it != item.end() && id_it->is_string() &&
               id_it->get_ref<const std::string&>() == engram_id;
    });
}

void update_earliest_ts(std::optional<std::string>& best, std::string_view candidate) {
    if (candidate.empty() || !persistence::canonical_utc_timestamp_key(candidate).has_value()) {
        return;
    }
    const std::string norm = normalize_ts(candidate);
    if (!best.has_value() || best->empty()) {
        best = norm;
        return;
    }
    const auto cmp = persistence::try_compare_timestamps(norm, *best);
    if (cmp.has_value() && *cmp < 0) {
        *best = norm;
    }
}

bool is_disallowed_group_member_id(std::string_view member_id) {
    std::size_t start = 0;
    std::size_t end = member_id.size();
    while (start < end && std::isspace(static_cast<unsigned char>(member_id[start])) != 0) {
        ++start;
    }
    while (end > start && std::isspace(static_cast<unsigned char>(member_id[end - 1])) != 0) {
        --end;
    }
    const std::string_view trimmed = member_id.substr(start, end - start);
    return trimmed.empty() ||
           trimmed.starts_with("group:") ||
           trimmed.starts_with("__system_tenant__:");
}

std::string make_hashed_pk(std::string_view prefix,
                           std::initializer_list<std::string_view> parts) {
    std::ostringstream oss;
    for (std::string_view part : parts) {
        oss << part.size() << ':' << part << '|';
    }
    return std::string(prefix) + crypto::sha256_hex(oss.str());
}

std::string lookup_engram_created_at(sqlite3* raw_db,
                                      std::string_view tenant_id,
                                      std::string_view engram_id,
                                      bool* exists_out = nullptr) {
    if (exists_out != nullptr) {
        *exists_out = false;
    }
    if (!table_exists(raw_db, "engrams")) {
        return {};
    }
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(
            raw_db, "SELECT COALESCE(created_at, '') FROM engrams WHERE tenant_id = ?1 AND id = ?2 LIMIT 1",
            -1, &raw, nullptr) != SQLITE_OK) {
        return {};
    }
    StmtHandle stmt(raw);
    bind_sv(stmt.get(), 1, tenant_id);
    bind_sv(stmt.get(), 2, engram_id);
    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        if (exists_out != nullptr) {
            *exists_out = true;
        }
        return column_text_exact(stmt.get(), 0);
    }
    return {};
}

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

void insert_presence(
    persistence::Connection& conn,
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view engram_id,
    std::string_view observed_at,
    std::string_view witness_provenance = "authoritative") {
    reject_embedded_nul(tenant_id, "tenant_id");
    reject_embedded_nul(cognizer_id, "cognizer_id");
    reject_embedded_nul(engram_id, "engram_id");
    reject_embedded_nul(witness_provenance, "witness_provenance");
    const std::string norm_ts = normalize_ts(observed_at);
    const bool has_prov_col =
        column_exists(conn.raw(), "cognizer_presence_log", "witness_provenance");

    // Look up existing rows by the exact (tenant_id, cognizer_id, engram_id)
    // tuple so legacy rows keep idempotency while distinct colon-containing or
    // cross-tenant identities can never collide, and multiple presence rows
    // (e.g. a later D9 witness alongside a retimed D7 row) never clobber later
    // witnesses when an equal-or-earlier authoritative witness already exists.
    struct ExistingPresenceRow {
        std::string id;
        std::string obs;
        std::string prov;
    };
    std::vector<ExistingPresenceRow> existing_rows;
    {
        sqlite3_stmt* sel_raw = nullptr;
        const char* sel_sql = has_prov_col
            ? "SELECT id, COALESCE(observed_at, ''), COALESCE(witness_provenance, '') "
              "FROM cognizer_presence_log "
              "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND engram_id = ?3 "
              "ORDER BY rowid ASC"
            : "SELECT id, COALESCE(observed_at, ''), '' "
              "FROM cognizer_presence_log "
              "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND engram_id = ?3 "
              "ORDER BY rowid ASC";
        if (sqlite3_prepare_v2(conn.raw(), sel_sql, -1, &sel_raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(conn.raw(), "insert_presence: select prepare");
        }
        StmtHandle sel_h(sel_raw);
        bind_sv(sel_h.get(), 1, tenant_id);
        bind_sv(sel_h.get(), 2, cognizer_id);
        bind_sv(sel_h.get(), 3, engram_id);
        int step_rc = SQLITE_OK;
        while ((step_rc = sqlite3_step(sel_h.get())) == SQLITE_ROW) {
            existing_rows.push_back({
                column_text_exact(sel_h.get(), 0),
                column_text_exact(sel_h.get(), 1),
                column_text_exact(sel_h.get(), 2),
            });
        }
        if (step_rc != SQLITE_DONE) {
            throw make_sqlite_error(conn.raw(), "insert_presence: select step");
        }
    }

    if (!existing_rows.empty()) {
        if (witness_provenance == "authoritative") {
            bool has_auth_at_or_before = false;
            const ExistingPresenceRow* target_row = nullptr;
            const ExistingPresenceRow* upgrade_row = nullptr;
            for (const auto& row : existing_rows) {
                const bool is_legacy =
                    has_prov_col && (row.prov == "legacy" || row.prov == "statement_inferred");
                const bool is_auth =
                    !has_prov_col || row.prov.empty() || row.prov == "authoritative";
                if (is_legacy && upgrade_row == nullptr) {
                    upgrade_row = &row;
                }
                if (is_auth && !row.obs.empty()) {
                    const auto cmp = persistence::try_compare_timestamps(row.obs, norm_ts);
                    if (cmp.has_value() && *cmp <= 0) {
                        has_auth_at_or_before = true;
                        break;
                    }
                    if (cmp.has_value() && *cmp > 0) {
                        if (target_row == nullptr || target_row->obs.empty()) {
                            target_row = &row;
                        } else {
                            const auto cmp_target =
                                persistence::try_compare_timestamps(row.obs, target_row->obs);
                            if (cmp_target.has_value() && *cmp_target < 0) {
                                target_row = &row;
                            }
                        }
                    }
                } else if (is_auth && row.obs.empty() && target_row == nullptr) {
                    target_row = &row;
                }
            }
            const ExistingPresenceRow* chosen = nullptr;
            if (!has_auth_at_or_before) {
                chosen = (upgrade_row != nullptr) ? upgrade_row : target_row;
            }
            if (chosen != nullptr) {
                sqlite3_stmt* upd_raw = nullptr;
                const char* upd_sql = has_prov_col
                    ? "UPDATE cognizer_presence_log "
                      "   SET witness_provenance = 'authoritative', observed_at = ?1 "
                      " WHERE id = ?2 AND tenant_id = ?3 AND cognizer_id = ?4 AND engram_id = ?5"
                    : "UPDATE cognizer_presence_log "
                      "   SET observed_at = ?1 "
                      " WHERE id = ?2 AND tenant_id = ?3 AND cognizer_id = ?4 AND engram_id = ?5";
                if (sqlite3_prepare_v2(conn.raw(), upd_sql, -1, &upd_raw, nullptr) != SQLITE_OK) {
                    throw make_sqlite_error(conn.raw(), "insert_presence: update prepare");
                }
                StmtHandle upd_h(upd_raw);
                bind_sv(upd_h.get(), 1, norm_ts);
                bind_sv(upd_h.get(), 2, chosen->id);
                bind_sv(upd_h.get(), 3, tenant_id);
                bind_sv(upd_h.get(), 4, cognizer_id);
                bind_sv(upd_h.get(), 5, engram_id);
                if (sqlite3_step(upd_h.get()) != SQLITE_DONE) {
                    throw make_sqlite_error(conn.raw(), "insert_presence: update step");
                }
            }
        }
        return;
    }

    const std::string syn_id = make_hashed_pk("pres:", {tenant_id, cognizer_id, engram_id});
    sqlite3_stmt* raw = nullptr;
    const char* sql = has_prov_col
        ? "INSERT OR IGNORE INTO cognizer_presence_log "
          "(id, tenant_id, cognizer_id, engram_id, observed_at, channel, witness_provenance) "
          "VALUES (?, ?, ?, ?, ?, 'default', ?)"
        : "INSERT OR IGNORE INTO cognizer_presence_log "
          "(id, tenant_id, cognizer_id, engram_id, observed_at, channel) "
          "VALUES (?, ?, ?, ?, ?, 'default')";
    if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(conn.raw(), "insert_presence: prepare");
    }
    StmtHandle h(raw);
    bind_sv(h.get(), 1, syn_id);
    bind_sv(h.get(), 2, tenant_id);
    bind_sv(h.get(), 3, cognizer_id);
    bind_sv(h.get(), 4, engram_id);
    bind_sv(h.get(), 5, norm_ts);
    if (has_prov_col) {
        bind_sv(h.get(), 6, witness_provenance);
    }
    if (sqlite3_step(h.get()) != SQLITE_DONE) {
        throw make_sqlite_error(conn.raw(), "insert_presence: step");
    }
}

void insert_frontier_fact(
    persistence::Connection& conn,
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::optional<std::string_view> statement_id,
    std::optional<std::string_view> source_engram_id,
    std::string_view fact_kind,
    std::string_view asserted_at,
    std::string_view metadata_json) {
    reject_embedded_nul(tenant_id, "tenant_id");
    reject_embedded_nul(cognizer_id, "cognizer_id");
    if (statement_id) {
        reject_embedded_nul(*statement_id, "statement_id");
    }
    if (source_engram_id) {
        reject_embedded_nul(*source_engram_id, "source_engram_id");
    }
    std::string rand_fallback;
    std::string_view ref_tag = "r";
    std::string_view ref_val;
    if (statement_id) {
        ref_tag = "s";
        ref_val = *statement_id;
    } else if (source_engram_id) {
        ref_tag = "e";
        ref_val = *source_engram_id;
    } else {
        rand_fallback = random_hex_32();
        ref_val = rand_fallback;
    }
    const std::string syn_id = make_hashed_pk(
        "ff:", {tenant_id, cognizer_id, fact_kind, ref_tag, ref_val});
    const std::string norm_ts = normalize_ts(asserted_at);

    if (statement_id.has_value() || source_engram_id.has_value()) {
        sqlite3_stmt* sel_raw = nullptr;
        const char* sel_sql =
            "SELECT id, COALESCE(asserted_at, '') FROM cognizer_frontier_facts "
            "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND fact_kind = ?3 "
            "  AND statement_id IS ?4 AND source_engram_id IS ?5 "
            "ORDER BY rowid ASC LIMIT 1";
        if (sqlite3_prepare_v2(conn.raw(), sel_sql, -1, &sel_raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(conn.raw(), "insert_frontier_fact: select prepare");
        }
        StmtHandle sel_h(sel_raw);
        bind_sv(sel_h.get(), 1, tenant_id);
        bind_sv(sel_h.get(), 2, cognizer_id);
        bind_sv(sel_h.get(), 3, fact_kind);
        if (statement_id) {
            bind_sv(sel_h.get(), 4, *statement_id);
        } else {
            bind_null(sel_h.get(), 4);
        }
        if (source_engram_id) {
            bind_sv(sel_h.get(), 5, *source_engram_id);
        } else {
            bind_null(sel_h.get(), 5);
        }
        const int sel_rc = sqlite3_step(sel_h.get());
        if (sel_rc == SQLITE_ROW) {
            const std::string existing_id = column_text_exact(sel_h.get(), 0);
            const std::string existing_ts = column_text_exact(sel_h.get(), 1);
            std::string effective_ts = norm_ts;
            const bool existing_valid =
                !existing_ts.empty() &&
                persistence::canonical_utc_timestamp_key(existing_ts).has_value();
            const bool new_valid =
                !norm_ts.empty() &&
                persistence::canonical_utc_timestamp_key(norm_ts).has_value();
            if (existing_valid && new_valid) {
                const auto cmp = persistence::try_compare_timestamps(existing_ts, norm_ts);
                if (cmp.has_value() && *cmp <= 0) {
                    effective_ts = normalize_ts(existing_ts);
                }
            } else if (existing_valid && !new_valid) {
                effective_ts = normalize_ts(existing_ts);
            }
            sqlite3_stmt* upd_raw = nullptr;
            const char* upd_sql =
                "UPDATE cognizer_frontier_facts "
                "SET asserted_at = ?1, metadata_json = ?2 "
                "WHERE id = ?3 AND tenant_id = ?4";
            if (sqlite3_prepare_v2(conn.raw(), upd_sql, -1, &upd_raw, nullptr) != SQLITE_OK) {
                throw make_sqlite_error(conn.raw(), "insert_frontier_fact: update prepare");
            }
            StmtHandle upd_h(upd_raw);
            bind_sv(upd_h.get(), 1, effective_ts);
            bind_sv(upd_h.get(), 2, metadata_json);
            bind_sv(upd_h.get(), 3, existing_id);
            bind_sv(upd_h.get(), 4, tenant_id);
            if (sqlite3_step(upd_h.get()) != SQLITE_DONE) {
                throw make_sqlite_error(conn.raw(), "insert_frontier_fact: update step");
            }
            return;
        }
        if (sel_rc != SQLITE_DONE) {
            throw make_sqlite_error(conn.raw(), "insert_frontier_fact: select step");
        }
    }

    sqlite3_stmt* raw = nullptr;
    const char* sql =
        "INSERT OR IGNORE INTO cognizer_frontier_facts "
        "(id, tenant_id, cognizer_id, statement_id, source_engram_id, "
        " fact_kind, asserted_at, metadata_json) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?)";
    if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(conn.raw(), "insert_frontier_fact: prepare");
    }
    StmtHandle h(raw);
    bind_sv(h.get(), 1, syn_id);
    bind_sv(h.get(), 2, tenant_id);
    bind_sv(h.get(), 3, cognizer_id);
    if (statement_id) {
        bind_sv(h.get(), 4, *statement_id);
    } else {
        bind_null(h.get(), 4);
    }
    if (source_engram_id) {
        bind_sv(h.get(), 5, *source_engram_id);
    } else {
        bind_null(h.get(), 5);
    }
    bind_sv(h.get(), 6, fact_kind);
    bind_sv(h.get(), 7, norm_ts);
    bind_sv(h.get(), 8, metadata_json);
    if (sqlite3_step(h.get()) != SQLITE_DONE) {
        throw make_sqlite_error(conn.raw(), "insert_frontier_fact: step");
    }
}

bool is_episodic_leave_action(std::string_view action) {
    return action == "leave" || action == "exit" || action == "depart";
}

bool is_episodic_enter_action(std::string_view action) {
    return action == "enter" || action == "return" || action == "arrive";
}

bool is_episodic_close_action(std::string_view action) {
    return action == "close";
}

bool is_episodic_tell_action(std::string_view action) {
    return action == "tell" || action == "inform";
}

bool cognizer_present_at_episodic_event(sqlite3* raw_db,
                                        std::string_view tenant_id,
                                        std::string_view cognizer_id,
                                        std::string_view target_stmt_id,
                                        bool require_proven_initial = false) {
    if (target_stmt_id.empty()) {
        return false;
    }
    std::unordered_set<std::string> ps_events;
    std::unordered_set<std::string> any_ps_events;
    if (table_exists(raw_db, "perception_state")) {
        sqlite3_stmt* ps_raw = nullptr;
        if (sqlite3_prepare_v2(
                raw_db,
                "SELECT source_event_id FROM perception_state "
                "WHERE tenant_id = ?1 AND cognizer_id = ?2",
                -1, &ps_raw, nullptr) == SQLITE_OK) {
            StmtHandle ps_h(ps_raw);
            bind_sv(ps_h.get(), 1, tenant_id);
            bind_sv(ps_h.get(), 2, cognizer_id);
            while (sqlite3_step(ps_h.get()) == SQLITE_ROW) {
                const std::string ev_id = column_text_exact(ps_h.get(), 0);
                if (!ev_id.empty()) {
                    ps_events.insert(ev_id);
                }
            }
        }
        sqlite3_stmt* any_raw = nullptr;
        if (sqlite3_prepare_v2(
                raw_db,
                "SELECT DISTINCT source_event_id FROM perception_state "
                "WHERE tenant_id = ?1 AND source_event_id IS NOT NULL AND source_event_id <> ''",
                -1, &any_raw, nullptr) == SQLITE_OK) {
            StmtHandle any_h(any_raw);
            bind_sv(any_h.get(), 1, tenant_id);
            while (sqlite3_step(any_h.get()) == SQLITE_ROW) {
                const std::string ev_id = column_text_exact(any_h.get(), 0);
                if (!ev_id.empty()) {
                    any_ps_events.insert(ev_id);
                }
            }
        }
    }
    std::unordered_set<std::string> plog_engrams;
    if (!require_proven_initial && table_exists(raw_db, "cognizer_presence_log")) {
        sqlite3_stmt* pl_raw = nullptr;
        if (sqlite3_prepare_v2(
                raw_db,
                "SELECT DISTINCT engram_id FROM cognizer_presence_log "
                "WHERE tenant_id = ?1 AND cognizer_id = ?2 "
                "  AND engram_id IS NOT NULL AND engram_id <> ''",
                -1, &pl_raw, nullptr) == SQLITE_OK) {
            StmtHandle pl_h(pl_raw);
            bind_sv(pl_h.get(), 1, tenant_id);
            bind_sv(pl_h.get(), 2, cognizer_id);
            while (sqlite3_step(pl_h.get()) == SQLITE_ROW) {
                const std::string eid = column_text_exact(pl_h.get(), 0);
                if (!eid.empty()) {
                    plog_engrams.insert(eid);
                }
            }
        }
    }
    sqlite3_stmt* raw = nullptr;
    const char* sql =
        "SELECT s.id, COALESCE(s.subject_id, ''), LOWER(COALESCE(s.predicate, '')), "
        "       LOWER(COALESCE(e.action_raw, '')), COALESCE(s.object_value, ''), "
        "       COALESCE(e.location, ''), COALESCE(e.participants_json, '[]'), "
        "       COALESCE(s.evidence_json, '[]') "
        "FROM statements s "
        "JOIN episodic_events e ON e.statement_id = s.id AND e.tenant_id = s.tenant_id "
        "WHERE s.tenant_id = ?1 "
        "  AND LOWER(COALESCE(s.modality, '')) = 'occurred' "
        "  AND s.consolidation_state <> 'forgotten' "
        "  AND s.review_status NOT IN ('rejected', 'pending_review') "
        "ORDER BY COALESCE(starling_ts_key(COALESCE(NULLIF(s.observed_at, ''), s.created_at)), "
        "                  COALESCE(NULLIF(s.observed_at, ''), s.created_at)) ASC, "
        "         e.seq ASC, s.rowid ASC";
    if (sqlite3_prepare_v2(raw_db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle stmt(raw);
    bind_sv(stmt.get(), 1, tenant_id);

    struct EpisodicRow {
        std::string sid;
        std::string subj;
        std::string pred_l;
        std::string act_l;
        std::string obj;
        std::string loc;
        std::vector<std::string> participants;
        std::string primary_engram_id;
        bool is_enter = false;
        bool is_leave = false;
        bool is_close = false;
        bool is_tell = false;
    };
    std::vector<EpisodicRow> rows;
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        EpisodicRow row;
        row.sid = column_text_exact(stmt.get(), 0);
        row.subj = column_text_exact(stmt.get(), 1);
        row.pred_l = column_text_exact(stmt.get(), 2);
        row.act_l = column_text_exact(stmt.get(), 3);
        row.obj = column_text_exact(stmt.get(), 4);
        row.loc = column_text_exact(stmt.get(), 5);
        const std::string participants = column_text_exact(stmt.get(), 6);
        const auto parsed =
            nlohmann::json::parse(participants, nullptr, /*allow_exceptions=*/false);
        if (parsed.is_array()) {
            for (const auto& item : parsed) {
                if (item.is_string() && !item.get_ref<const std::string&>().empty()) {
                    row.participants.push_back(item.get<std::string>());
                }
            }
        }
        const std::string ev_json = column_text_exact(stmt.get(), 7);
        const auto ev_parsed =
            nlohmann::json::parse(ev_json, nullptr, /*allow_exceptions=*/false);
        if (ev_parsed.is_array()) {
            for (const auto& item : ev_parsed) {
                if (!item.is_object()) {
                    continue;
                }
                if (const auto id_it = item.find("engram_id");
                    id_it != item.end() && id_it->is_string() && !id_it->get_ref<const std::string&>().empty()) {
                    row.primary_engram_id = id_it->get<std::string>();
                    break;
                }
                if (const auto ref_it = item.find("engram_ref");
                    ref_it != item.end() && ref_it->is_string() && !ref_it->get_ref<const std::string&>().empty()) {
                    row.primary_engram_id = ref_it->get<std::string>();
                    break;
                }
            }
        }
        const std::string_view verb = !row.pred_l.empty() ? std::string_view(row.pred_l)
                                                          : std::string_view(row.act_l);
        row.is_enter = is_episodic_enter_action(verb) || is_episodic_enter_action(row.act_l);
        row.is_leave = is_episodic_leave_action(verb) || is_episodic_leave_action(row.act_l);
        row.is_close = is_episodic_close_action(verb) || is_episodic_close_action(row.act_l);
        row.is_tell = is_episodic_tell_action(verb) || is_episodic_tell_action(row.act_l);
        rows.push_back(std::move(row));
    }

    const std::string cog_key(cognizer_id);
    std::optional<std::size_t> target_idx;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].sid == target_stmt_id) {
            target_idx = i;
            break;
        }
    }
    if (!target_idx.has_value()) {
        return false;
    }

    auto row_involves = [](const EpisodicRow& row, const std::string& who) -> bool {
        if (row.subj == who) {
            return true;
        }
        return std::ranges::find(row.participants, who) != row.participants.end();
    };

    std::size_t first_move_idx = rows.size();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if ((rows[i].is_enter || rows[i].is_leave) && row_involves(rows[i], cog_key)) {
            first_move_idx = i;
            break;
        }
    }

    // An agent in initial_present starts with agent_room == "" (same_scene with
    // any room), so it must receive a perception_state row for every non-tell
    // event that emitted perception_state before its first enter/leave. Missing
    // any such event disproves initial presence (e.g. a one-event participant).
    bool disproved_initial = false;
    for (std::size_t k = 0; k < first_move_idx; ++k) {
        if (rows[k].is_tell) {
            continue;
        }
        if (any_ps_events.contains(rows[k].sid) && !ps_events.contains(rows[k].sid)) {
            disproved_initial = true;
            break;
        }
    }

    bool initially_present = false;
    if (!disproved_initial) {
        for (std::size_t j = 0; j < first_move_idx; ++j) {
            if (rows[j].is_tell) {
                continue;
            }
            const bool involves = row_involves(rows[j], cog_key);
            const bool has_ps = ps_events.contains(rows[j].sid);
            if (has_ps && !involves) {
                // Observed a physical event before first enter/leave without being
                // named as actor/participant: proves cognizer was initially present.
                initially_present = true;
                break;
            }
        }
        if (!initially_present && !require_proven_initial && !plog_engrams.empty()) {
            // An initially-present cognizer starts with agent_room == "" (matches every
            // room), so PerceptionReconstructor writes a presence_log entry for EVERY
            // non-tell episodic event with an engram before its first enter/leave.
            // Requiring complete pre-move coverage preserves entrance-only and leave
            // initial casts while rejecting isolated stale presence rows.
            bool has_pre_move_event = false;
            bool all_pre_move_present = true;
            for (std::size_t j = 0; j < first_move_idx; ++j) {
                if (rows[j].is_tell || rows[j].primary_engram_id.empty()) {
                    continue;
                }
                has_pre_move_event = true;
                if (!plog_engrams.contains(rows[j].primary_engram_id)) {
                    all_pre_move_present = false;
                    break;
                }
            }
            if (has_pre_move_event && all_pre_move_present) {
                initially_present = true;
            }
        }
    }

    std::unordered_set<std::string> present;
    if (initially_present) {
        present.insert(cog_key);
    }
    std::unordered_map<std::string, std::string> agent_room;
    auto room_of = [&](const std::string& who) -> std::string {
        const auto found = agent_room.find(who);
        return found != agent_room.end() ? found->second : std::string();
    };
    auto same_scene = [&](const std::string& w_room, const std::string& ev_room) -> bool {
        return w_room.empty() || ev_room.empty() || w_room == ev_room;
    };

    for (std::size_t i = 0; i <= *target_idx; ++i) {
        const auto& row = rows[i];
        if (i == *target_idx) {
            if (!present.contains(cog_key)) {
                return false;
            }
            const std::string cog_room = room_of(cog_key);
            if (row.is_enter) {
                const std::string& ev_room = !row.loc.empty() ? row.loc : row.obj;
                return same_scene(cog_room, ev_room);
            }
            if (row.is_leave) {
                std::string ev_room;
                if (!row.loc.empty()) {
                    ev_room = row.loc;
                } else if (!row.obj.empty()) {
                    ev_room = row.obj;
                } else {
                    ev_room = room_of(row.subj);
                }
                return same_scene(cog_room, ev_room);
            }
            if (row.is_close) {
                const std::string ev_room = room_of(row.subj);
                return same_scene(cog_room, ev_room);
            }
            return false;
        }

        if (row.is_leave) {
            if (!row.subj.empty()) {
                present.erase(row.subj);
            }
            for (const auto& who : row.participants) {
                present.erase(who);
            }
        } else if (row.is_enter) {
            const std::string& room = !row.loc.empty() ? row.loc : row.obj;
            if (!row.subj.empty()) {
                present.insert(row.subj);
                if (!room.empty()) {
                    agent_room[row.subj] = room;
                }
            }
            for (const auto& who : row.participants) {
                present.insert(who);
                if (!room.empty()) {
                    agent_room[who] = room;
                }
            }
        }
    }
    return false;
}

bool cognizer_same_scene_as_actor_at_episodic_event(sqlite3* raw_db,
                                                    std::string_view tenant_id,
                                                    std::string_view cognizer_id,
                                                    std::string_view target_stmt_id) {
    if (cognizer_id.empty() || target_stmt_id.empty()) {
        return false;
    }
    sqlite3_stmt* raw = nullptr;
    const char* sql =
        "SELECT s.id, COALESCE(s.subject_id, ''), LOWER(COALESCE(s.predicate, '')), "
        "       LOWER(COALESCE(e.action_raw, '')), COALESCE(s.object_value, ''), "
        "       COALESCE(e.location, ''), COALESCE(e.participants_json, '[]') "
        "FROM statements s "
        "JOIN episodic_events e ON e.statement_id = s.id AND e.tenant_id = s.tenant_id "
        "WHERE s.tenant_id = ?1 "
        "  AND LOWER(COALESCE(s.modality, '')) = 'occurred' "
        "  AND s.consolidation_state <> 'forgotten' "
        "  AND s.review_status NOT IN ('rejected', 'pending_review') "
        "ORDER BY COALESCE(starling_ts_key(COALESCE(NULLIF(s.observed_at, ''), s.created_at)), "
        "                  COALESCE(NULLIF(s.observed_at, ''), s.created_at)) ASC, "
        "         e.seq ASC, s.rowid ASC";
    if (sqlite3_prepare_v2(raw_db, sql, -1, &raw, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtHandle stmt(raw);
    bind_sv(stmt.get(), 1, tenant_id);

    std::unordered_map<std::string, std::string> agent_room;
    auto room_of = [&](const std::string& who) -> std::string {
        const auto found = agent_room.find(who);
        return found != agent_room.end() ? found->second : std::string();
    };
    auto same_scene = [&](const std::string& w_room, const std::string& ev_room) -> bool {
        return w_room.empty() || ev_room.empty() || w_room == ev_room;
    };

    const std::string cog_key(cognizer_id);
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        const std::string sid = column_text_exact(stmt.get(), 0);
        const std::string subj = column_text_exact(stmt.get(), 1);
        const std::string pred_l = column_text_exact(stmt.get(), 2);
        const std::string act_l = column_text_exact(stmt.get(), 3);
        const std::string obj = column_text_exact(stmt.get(), 4);
        const std::string loc = column_text_exact(stmt.get(), 5);
        const std::string participants_json = column_text_exact(stmt.get(), 6);

        std::vector<std::string> participants;
        const auto parsed =
            nlohmann::json::parse(participants_json, nullptr, /*allow_exceptions=*/false);
        if (parsed.is_array()) {
            for (const auto& item : parsed) {
                if (item.is_string() && !item.get_ref<const std::string&>().empty()) {
                    participants.push_back(item.get<std::string>());
                }
            }
        }

        if (sid == target_stmt_id) {
            std::string actor;
            if (!subj.empty()) {
                actor = subj;
            } else if (!participants.empty()) {
                actor = participants.front();
            }
            return same_scene(room_of(cog_key), room_of(actor));
        }

        const std::string_view verb = !pred_l.empty() ? std::string_view(pred_l)
                                                      : std::string_view(act_l);
        if (is_episodic_enter_action(verb) || is_episodic_enter_action(act_l)) {
            const std::string& room = !loc.empty() ? loc : obj;
            if (!room.empty()) {
                if (!subj.empty()) {
                    agent_room[subj] = room;
                }
                for (const auto& who : participants) {
                    agent_room[who] = room;
                }
            }
        }
    }
    return false;
}

void collect_witnesses(sqlite3* raw_db,
                       std::string_view tenant_id,
                       std::string_view cognizer_id,
                       std::string_view engram_id,
                       bool include_statements,
                       bool trust_presence_log,
                       EngramWitnessResult& res,
                       bool require_proven_initial = false) {
    if (cognizer_id.empty() || engram_id.empty()) {
        return;
    }
    const std::string engram_created_at =
        lookup_engram_created_at(raw_db, tenant_id, engram_id, &res.engram_exists);

    bool has_independent_meta = false;
    bool has_auth_stmt_meta = false;
    bool authorized_independent = false;
    bool authorized_auth_stmt = false;
    bool authorized_nonauth_stmt = false;
    std::optional<std::string> earliest_independent_ts;
    std::optional<std::string> earliest_auth_stmt_ts;
    std::optional<std::string> earliest_nonauth_stmt_ts;

    if (table_exists(raw_db, "source_unit_meta")) {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(
                raw_db,
                "SELECT COALESCE(audience_json, '[]'), COALESCE(observed_at, '') "
                "FROM source_unit_meta WHERE tenant_id = ?1 AND engram_ref = ?2",
                -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle stmt(raw);
            bind_sv(stmt.get(), 1, tenant_id);
            bind_sv(stmt.get(), 2, engram_id);
            while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                res.saw_engram_metadata = true;
                has_independent_meta = true;
                const std::string aud = column_text_exact(stmt.get(), 0);
                if (json_array_contains(aud, cognizer_id)) {
                    authorized_independent = true;
                    const std::string obs = column_text_exact(stmt.get(), 1);
                    update_earliest_ts(
                        earliest_independent_ts,
                        !obs.empty() ? std::string_view(obs) : std::string_view(engram_created_at));
                }
            }
        }
    }

    if (table_exists(raw_db, "events")) {
        const bool has_holder = column_exists(raw_db, "events", "holder_id");
        const bool has_aud = column_exists(raw_db, "events", "audience_json");
        if (has_holder || has_aud) {
            const std::string sql = std::string("SELECT ") +
                (has_holder ? "COALESCE(holder_id, '')" : "''") + ", " +
                (has_aud ? "COALESCE(audience_json, '')" : "''") +
                " FROM events WHERE tenant_id = ?1 AND engram_ref = ?2";
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(raw_db, sql.c_str(), -1, &raw, nullptr) == SQLITE_OK) {
                StmtHandle stmt(raw);
                bind_sv(stmt.get(), 1, tenant_id);
                bind_sv(stmt.get(), 2, engram_id);
                while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                    res.saw_engram_metadata = true;
                    has_independent_meta = true;
                    const std::string holder = column_text_exact(stmt.get(), 0);
                    const std::string aud = column_text_exact(stmt.get(), 1);
                    bool non_empty_aud = false;
                    const bool in_aud = json_array_contains(aud, cognizer_id, &non_empty_aud);
                    if (in_aud || (!non_empty_aud && holder == cognizer_id)) {
                        authorized_independent = true;
                        update_earliest_ts(earliest_independent_ts, engram_created_at);
                    }
                }
            }
        }
    }

    if (table_exists(raw_db, "source_documents")) {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(
                raw_db,
                "SELECT COALESCE(holder_id, ''), COALESCE(registered_at, '') "
                "FROM source_documents WHERE tenant_id = ?1 AND engram_ref = ?2",
                -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle stmt(raw);
            bind_sv(stmt.get(), 1, tenant_id);
            bind_sv(stmt.get(), 2, engram_id);
            while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                res.saw_engram_metadata = true;
                has_independent_meta = true;
                if (column_text_exact(stmt.get(), 0) == cognizer_id) {
                    authorized_independent = true;
                    const std::string reg = column_text_exact(stmt.get(), 1);
                    update_earliest_ts(
                        earliest_independent_ts,
                        !reg.empty() ? std::string_view(reg) : std::string_view(engram_created_at));
                }
            }
        }
    }

    // Only treat cognizer_presence_log as authoritative independent witness metadata
    // when witness_provenance exists and explicitly certifies non-legacy/non-inferred
    // provenance; frozen pre-0042 databases have no witness_provenance column and must
    // treat every historical row as 'legacy'.
    if (trust_presence_log &&
        table_exists(raw_db, "cognizer_presence_log") &&
        column_exists(raw_db, "cognizer_presence_log", "witness_provenance")) {
        const char* presence_sql =
            "SELECT cognizer_id, COALESCE(observed_at, '') FROM cognizer_presence_log "
            "WHERE tenant_id = ?1 AND engram_id = ?2 "
            "  AND COALESCE(witness_provenance, 'authoritative') NOT IN ('legacy', 'statement_inferred')";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(raw_db, presence_sql, -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle stmt(raw);
            bind_sv(stmt.get(), 1, tenant_id);
            bind_sv(stmt.get(), 2, engram_id);
            while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                res.saw_engram_metadata = true;
                has_independent_meta = true;
                if (column_text_exact(stmt.get(), 0) == cognizer_id) {
                    authorized_independent = true;
                    update_earliest_ts(earliest_independent_ts, column_text_exact(stmt.get(), 1));
                }
            }
        }
    }

    std::string like_pattern;
    if (table_exists(raw_db, "statements")) {
        std::string escaped;
        escaped.reserve(engram_id.size());
        for (const char chr : engram_id) {
            if (chr == '\\' || chr == '%' || chr == '_') {
                escaped.push_back('\\');
            }
            escaped.push_back(chr);
        }
        like_pattern = "%" + escaped + "%";
    }

    // Physical episodic event participation is corroborated equally on both
    // frozen pre-0042 and migrated schemas.
    if (table_exists(raw_db, "statements") && table_exists(raw_db, "episodic_events")) {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(
                raw_db,
                "SELECT COALESCE(s.subject_id, ''), COALESCE(e.participants_json, '[]'), "
                "       COALESCE(s.evidence_json, '[]'), COALESCE(NULLIF(s.observed_at, ''), s.created_at), "
                "       s.id, LOWER(COALESCE(s.predicate, '')), LOWER(COALESCE(e.action_raw, '')) "
                "FROM statements s "
                "JOIN episodic_events e ON e.statement_id = s.id AND e.tenant_id = s.tenant_id "
                "WHERE s.tenant_id = ?1 "
                "  AND LOWER(COALESCE(s.modality, '')) = 'occurred' "
                "  AND s.consolidation_state <> 'forgotten' "
                "  AND s.review_status NOT IN ('rejected', 'pending_review') "
                "  AND s.evidence_json LIKE ?2 ESCAPE '\\'",
                -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle stmt(raw);
            bind_sv(stmt.get(), 1, tenant_id);
            bind_sv(stmt.get(), 2, like_pattern);
            const bool has_ps = table_exists(raw_db, "perception_state");
            while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                const std::string subj = column_text_exact(stmt.get(), 0);
                const std::string participants = column_text_exact(stmt.get(), 1);
                const std::string evidence = column_text_exact(stmt.get(), 2);
                const std::string obs_ts = column_text_exact(stmt.get(), 3);
                const std::string stmt_row_id = column_text_exact(stmt.get(), 4);
                const std::string pred_l = column_text_exact(stmt.get(), 5);
                const std::string act_l = column_text_exact(stmt.get(), 6);
                if (!evidence_mentions_engram(evidence, engram_id)) {
                    continue;
                }
                res.saw_engram_metadata = true;
                has_independent_meta = true;
                const std::string_view verb = !pred_l.empty() ? std::string_view(pred_l)
                                                              : std::string_view(act_l);
                const bool is_presence_or_tell_or_close =
                    is_episodic_enter_action(verb) || is_episodic_enter_action(act_l) ||
                    is_episodic_leave_action(verb) || is_episodic_leave_action(act_l) ||
                    is_episodic_close_action(verb) || is_episodic_close_action(act_l) ||
                    is_episodic_tell_action(verb) || is_episodic_tell_action(act_l);
                bool participant_authorized = (subj == cognizer_id);
                if (!participant_authorized && json_array_contains(participants, cognizer_id)) {
                    if (is_presence_or_tell_or_close) {
                        participant_authorized = true;
                    } else if (!stmt_row_id.empty()) {
                        participant_authorized = cognizer_same_scene_as_actor_at_episodic_event(
                            raw_db, tenant_id, cognizer_id, stmt_row_id);
                    }
                }
                if (participant_authorized) {
                    authorized_independent = true;
                    update_earliest_ts(
                        earliest_independent_ts,
                        !obs_ts.empty() ? std::string_view(obs_ts) : std::string_view(engram_created_at));
                    continue;
                }
                bool matched_ps = false;
                if (has_ps && !stmt_row_id.empty()) {
                    sqlite3_stmt* ps_raw = nullptr;
                    if (sqlite3_prepare_v2(
                            raw_db,
                            "SELECT COALESCE(observed_at, '') FROM perception_state "
                            "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND source_event_id = ?3 LIMIT 1",
                            -1, &ps_raw, nullptr) == SQLITE_OK) {
                        StmtHandle ps_h(ps_raw);
                        bind_sv(ps_h.get(), 1, tenant_id);
                        bind_sv(ps_h.get(), 2, cognizer_id);
                        bind_sv(ps_h.get(), 3, stmt_row_id);
                        if (sqlite3_step(ps_h.get()) == SQLITE_ROW) {
                            matched_ps = true;
                            const std::string ps_obs = column_text_exact(ps_h.get(), 0);
                            authorized_independent = true;
                            std::string_view chosen_ts;
                            if (!ps_obs.empty() &&
                                persistence::canonical_utc_timestamp_key(ps_obs).has_value()) {
                                chosen_ts = ps_obs;
                            } else if (!obs_ts.empty()) {
                                chosen_ts = obs_ts;
                            } else {
                                chosen_ts = engram_created_at;
                            }
                            update_earliest_ts(earliest_independent_ts, chosen_ts);
                        }
                    }
                }
                if (!matched_ps && !stmt_row_id.empty() &&
                    cognizer_present_at_episodic_event(
                        raw_db, tenant_id, cognizer_id, stmt_row_id, require_proven_initial)) {
                    authorized_independent = true;
                    update_earliest_ts(
                        earliest_independent_ts,
                        !obs_ts.empty() ? std::string_view(obs_ts) : std::string_view(engram_created_at));
                }
            }
        }
    }

    if (include_statements && table_exists(raw_db, "statements")) {
        const bool has_stmt_auth = column_exists(raw_db, "statements", "audience_authoritative");
        const std::string stmt_sql = has_stmt_auth
            ? "SELECT COALESCE(holder_id, ''), COALESCE(evidence_json, '[]'), "
              "       COALESCE(perceived_by_json, '[]'), "
              "       COALESCE(NULLIF(observed_at, ''), created_at), "
              "       COALESCE(audience_authoritative, 0) "
              "FROM statements "
              "WHERE tenant_id = ?1 AND evidence_json LIKE ?2 ESCAPE '\\' "
              "  AND consolidation_state <> 'forgotten' "
              "  AND review_status NOT IN ('rejected', 'pending_review')"
            : "SELECT COALESCE(holder_id, ''), COALESCE(evidence_json, '[]'), "
              "       COALESCE(perceived_by_json, '[]'), "
              "       COALESCE(NULLIF(observed_at, ''), created_at), "
              "       0 "
              "FROM statements "
              "WHERE tenant_id = ?1 AND evidence_json LIKE ?2 ESCAPE '\\' "
              "  AND consolidation_state <> 'forgotten' "
              "  AND review_status NOT IN ('rejected', 'pending_review')";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(raw_db, stmt_sql.c_str(), -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle stmt(raw);
            bind_sv(stmt.get(), 1, tenant_id);
            bind_sv(stmt.get(), 2, like_pattern);
            while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                const std::string holder = column_text_exact(stmt.get(), 0);
                const std::string evidence = column_text_exact(stmt.get(), 1);
                const std::string perceived_by = column_text_exact(stmt.get(), 2);
                const std::string obs_ts = column_text_exact(stmt.get(), 3);
                const bool aud_auth = sqlite3_column_int(stmt.get(), 4) != 0;
                if (!evidence_mentions_engram(evidence, engram_id)) {
                    continue;
                }
                res.saw_engram_metadata = true;
                bool non_empty_pb = false;
                const bool in_pb = json_array_contains(perceived_by, cognizer_id, &non_empty_pb);
                if (aud_auth) {
                    has_auth_stmt_meta = true;
                    if (in_pb || (!non_empty_pb && holder == cognizer_id)) {
                        authorized_auth_stmt = true;
                        update_earliest_ts(earliest_auth_stmt_ts, obs_ts);
                    }
                } else {
                    if (holder == cognizer_id && (!non_empty_pb || in_pb)) {
                        authorized_nonauth_stmt = true;
                        update_earliest_ts(earliest_nonauth_stmt_ts, obs_ts);
                    }
                }
            }
        }
    }

    if (authorized_independent || authorized_auth_stmt) {
        res.authorized = true;
        res.independent_or_authoritative = true;
        if (earliest_independent_ts.has_value()) {
            update_earliest_ts(res.earliest_witness_ts, *earliest_independent_ts);
        }
        if (earliest_auth_stmt_ts.has_value()) {
            update_earliest_ts(res.earliest_witness_ts, *earliest_auth_stmt_ts);
        }
    } else if (include_statements && authorized_nonauth_stmt &&
               !has_independent_meta && !has_auth_stmt_meta) {
        res.authorized = true;
        res.independent_or_authoritative = false;
        if (earliest_nonauth_stmt_ts.has_value()) {
            update_earliest_ts(res.earliest_witness_ts, *earliest_nonauth_stmt_ts);
        }
    }
}

}  // namespace

NonStatementWitness check_non_statement_witness(sqlite3* raw_db,
                                                std::string_view tenant_id,
                                                std::string_view cognizer_id,
                                                std::string_view engram_id) {
    EngramWitnessResult full;
    collect_witnesses(raw_db, tenant_id, cognizer_id, engram_id,
                      /*include_statements=*/false,
                      /*trust_presence_log=*/true, full);
    return NonStatementWitness{
        .saw_metadata = full.saw_engram_metadata || full.engram_exists,
        .has_witness_metadata = full.saw_engram_metadata,
        .authorized = full.authorized,
        .earliest_witness_ts = std::move(full.earliest_witness_ts),
    };
}

EngramWitnessResult evaluate_engram_witness(sqlite3* raw_db,
                                            std::string_view tenant_id,
                                            std::string_view cognizer_id,
                                            std::string_view engram_id,
                                            bool trust_presence_log,
                                            bool require_proven_initial) {
    EngramWitnessResult res;
    collect_witnesses(raw_db, tenant_id, cognizer_id, engram_id,
                      /*include_statements=*/true,
                      trust_presence_log, res, require_proven_initial);
    return res;
}

ExplicitToldWitnessResult evaluate_explicit_told_grant(sqlite3* raw_db,
                                                       std::string_view tenant_id,
                                                       std::string_view cognizer_id,
                                                       std::string_view statement_id,
                                                       std::string_view engram_id) {
    ExplicitToldWitnessResult out;
    if (cognizer_id.empty() || engram_id.empty()) {
        return out;
    }
    const NonStatementWitness non_stmt_witness =
        check_non_statement_witness(raw_db, tenant_id, cognizer_id, engram_id);
    bool authorized = non_stmt_witness.authorized;
    std::optional<std::string> earliest_ts;
    if (non_stmt_witness.authorized && non_stmt_witness.earliest_witness_ts.has_value()) {
        update_earliest_ts(earliest_ts, *non_stmt_witness.earliest_witness_ts);
    }

    bool saw_statement_row = false;
    if (!statement_id.empty() && table_exists(raw_db, "statements")) {
        const bool has_stmt_auth = column_exists(raw_db, "statements", "audience_authoritative");
        const char* sql = has_stmt_auth
            ? "SELECT COALESCE(holder_id, ''), COALESCE(perceived_by_json, '[]'), "
              "       COALESCE(NULLIF(observed_at, ''), created_at), "
              "       consolidation_state, review_status, COALESCE(audience_authoritative, 0) "
              "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1"
            : "SELECT COALESCE(holder_id, ''), COALESCE(perceived_by_json, '[]'), "
              "       COALESCE(NULLIF(observed_at, ''), created_at), "
              "       consolidation_state, review_status, 0 "
              "FROM statements WHERE id = ?1 AND tenant_id = ?2 LIMIT 1";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(raw_db, sql, -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle stmt(raw);
            bind_sv(stmt.get(), 1, statement_id);
            bind_sv(stmt.get(), 2, tenant_id);
            if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                saw_statement_row = true;
                const std::string holder = column_text_exact(stmt.get(), 0);
                const std::string perceived_by = column_text_exact(stmt.get(), 1);
                const std::string obs_ts = column_text_exact(stmt.get(), 2);
                const std::string state = column_text_exact(stmt.get(), 3);
                const std::string review = column_text_exact(stmt.get(), 4);
                const bool aud_auth = sqlite3_column_int(stmt.get(), 5) != 0;
                const bool active =
                    state != "forgotten" && review != "rejected" && review != "pending_review";
                if (active) {
                    bool non_empty_pb = false;
                    const bool in_pb = json_array_contains(perceived_by, cognizer_id, &non_empty_pb);
                    if (aud_auth) {
                        if (in_pb || (!non_empty_pb && holder == cognizer_id)) {
                            authorized = true;
                            update_earliest_ts(earliest_ts, obs_ts);
                        }
                    } else if (!non_stmt_witness.has_witness_metadata &&
                               holder == cognizer_id && (!non_empty_pb || in_pb)) {
                        authorized = true;
                        update_earliest_ts(earliest_ts, obs_ts);
                    }
                }
            }
        }
    }

    out.saw_metadata = non_stmt_witness.has_witness_metadata || saw_statement_row;
    if (!authorized && !out.saw_metadata) {
        out.authorized = true;
        return out;
    }
    out.authorized = authorized;
    out.earliest_witness_ts = std::move(earliest_ts);
    return out;
}

KnowledgeFrontier::KnowledgeFrontier(persistence::SqliteAdapter& adapter)
    : adapter_(adapter) {}

void KnowledgeFrontier::record_presence_from_statement(
    std::string_view tenant_id,
    const std::vector<std::string>& perceived_by,
    std::string_view engram_id,
    std::string_view observed_at,
    persistence::Connection& conn,
    std::string_view witness_provenance) {
    for (const auto& cog : perceived_by) {
        insert_presence(conn, tenant_id, cog, engram_id, observed_at, witness_provenance);
    }
}

void KnowledgeFrontier::record_explicit_told(
    std::string_view tenant_id,
    const std::vector<std::string>& perceived_by,
    std::string_view statement_id,
    std::string_view source_engram_id,
    std::string_view observed_at,
    persistence::Connection& conn) {
    for (const auto& cog : perceived_by) {
        insert_frontier_fact(conn, tenant_id, cog,
            statement_id, source_engram_id, "explicit_told",
            observed_at, "{}");
    }
}

void KnowledgeFrontier::record_accessible_source(
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view adapter_name,
    std::string_view source_engram_id,
    std::string_view observed_at,
    persistence::Connection& conn) {
    std::string metadata = std::string("{\"adapter_name\":\"")
        + std::string(adapter_name) + "\"}";
    insert_frontier_fact(conn, tenant_id, cognizer_id,
        std::nullopt, source_engram_id, "accessible_source",
        observed_at, metadata);
}

void KnowledgeFrontier::record_group_membership(
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view group_id,
    std::string_view at_iso8601,
    persistence::Connection& conn) {
    // 迁移 0037 起：写入带时间维度的 cognizer_group_membership 表（幂等）。
    // 旧路径写 cognizer_frontier_facts.fact_kind='membership' 但 source_engram_id=NULL
    // 导致永不进 visible_engrams_at 的五路并集——已废弃。
    reject_embedded_nul(tenant_id, "tenant_id");
    reject_embedded_nul(cognizer_id, "cognizer_id");
    reject_embedded_nul(group_id, "group_id");
    reject_embedded_nul(at_iso8601, "at_iso8601");
    if (is_disallowed_group_member_id(cognizer_id)) {
        throw std::invalid_argument("cognizer_id must be a concrete non-group identity");
    }
    const std::string norm_ts = normalize_ts(at_iso8601);
    const std::string recorded_at = now_utc_nanos_iso8601();
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT INTO cognizer_group_membership "
        "  (tenant_id, group_id, cognizer_id, joined_at, left_at, recorded_at) "
        "VALUES (?1, ?2, ?3, ?4, NULL, ?5) "
        "ON CONFLICT (tenant_id, group_id, cognizer_id, joined_at) DO NOTHING";
    if (sqlite3_prepare_v2(conn.raw(), sql, -1, &stmt, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(conn.raw(), "record_group_membership prepare");
    }
    StmtHandle handle(stmt);
    bind_sv(handle.get(), 1, tenant_id);
    bind_sv(handle.get(), 2, group_id);
    bind_sv(handle.get(), 3, cognizer_id);
    bind_sv(handle.get(), 4, norm_ts);
    bind_sv(handle.get(), 5, recorded_at);
    if (sqlite3_step(handle.get()) != SQLITE_DONE) {
        throw std::runtime_error(
            std::string("record_group_membership INSERT: ") + sqlite3_errmsg(conn.raw()));
    }
}

std::unordered_set<std::string> KnowledgeFrontier::get_group_members_at(
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view as_of_iso8601) const {
    // as-of 时间切面查询：成员关系在 joined_at <= as_of < left_at
    // （left_at=NULL 视为 +∞）时有效。
    if (has_embedded_nul(tenant_id) || has_embedded_nul(cognizer_id) || has_embedded_nul(as_of_iso8601)) {
        return {};
    }
    const std::string norm_as_of = normalize_ts(as_of_iso8601);
    std::unordered_set<std::string> groups;
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT group_id FROM cognizer_group_membership "
        " WHERE tenant_id = ?1 AND cognizer_id = ?2 "
        "   AND starling_ts_key(joined_at) <= starling_ts_key(?3) "
        "   AND (left_at IS NULL OR starling_ts_key(left_at) > starling_ts_key(?3))";
    auto* database = adapter_.connection().raw();
    if (sqlite3_prepare_v2(database, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(database, "group membership query prepare");
    }
    StmtHandle handle(stmt);
    bind_sv(handle.get(), 1, tenant_id);
    bind_sv(handle.get(), 2, cognizer_id);
    bind_sv(handle.get(), 3, norm_as_of);
    int step_result = SQLITE_OK;
    while ((step_result = sqlite3_step(handle.get())) == SQLITE_ROW) {
        std::string group = column_text_exact(handle.get(), 0);
        if (!group.empty()) {
            groups.emplace(std::move(group));
        }
    }
    if (step_result != SQLITE_DONE) {
        throw make_sqlite_error(database, "group membership step");
    }
    return groups;
}

std::unordered_set<std::string> KnowledgeFrontier::group_members_at(
    std::string_view tenant_id,
    std::string_view group_id,
    std::string_view as_of_iso8601) const {
    // 反向 as-of：某组在给定时刻的成员（写入时展开 group:* 用）。
    if (has_embedded_nul(tenant_id) || has_embedded_nul(group_id) || has_embedded_nul(as_of_iso8601)) {
        return {};
    }
    const std::string norm_as_of = normalize_ts(as_of_iso8601);
    std::unordered_set<std::string> members;
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT cognizer_id FROM cognizer_group_membership "
        " WHERE tenant_id = ?1 AND group_id = ?2 "
        "   AND starling_ts_key(joined_at) <= starling_ts_key(?3) "
        "   AND (left_at IS NULL OR starling_ts_key(left_at) > starling_ts_key(?3))";
    auto* database = adapter_.connection().raw();
    if (sqlite3_prepare_v2(database, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(database, "group membership query prepare");
    }
    StmtHandle handle(stmt);
    bind_sv(handle.get(), 1, tenant_id);
    bind_sv(handle.get(), 2, group_id);
    bind_sv(handle.get(), 3, norm_as_of);
    int step_result = SQLITE_OK;
    while ((step_result = sqlite3_step(handle.get())) == SQLITE_ROW) {
        std::string member = column_text_exact(handle.get(), 0);
        if (!member.empty() && !is_disallowed_group_member_id(member)) {
            members.emplace(std::move(member));
        }
    }
    if (step_result != SQLITE_DONE) {
        throw make_sqlite_error(database, "group membership step");
    }
    return members;
}

void KnowledgeFrontier::record_explicit_negation(
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view referenced_statement_id,
    std::string_view source_engram_id,
    std::string_view observed_at,
    persistence::Connection& conn) {
    insert_frontier_fact(conn, tenant_id, cognizer_id,
        referenced_statement_id, source_engram_id, "explicit_not_told",
        observed_at, "{}");
}

std::unordered_set<std::string> KnowledgeFrontier::visible_engrams_at(
    std::string_view tenant_id,
    std::string_view cognizer_id,
    std::string_view as_of_iso8601) const {
    // Spec §6.5: 五路并集 - explicit_not_told 减集
    //   visible = presence_log ∪ explicit_told ∪ accessible_source ∪ membership
    //             − explicit_not_told
    if (cognizer_id.starts_with("__system_tenant__:") ||
        has_embedded_nul(tenant_id) ||
        has_embedded_nul(cognizer_id) ||
        has_embedded_nul(as_of_iso8601)) {
        return {};
    }
    const std::string norm_as_of = normalize_ts(as_of_iso8601);
    auto& conn = adapter_.connection();
    sqlite3* db = conn.raw();
    std::unordered_set<std::string> out;
    const bool has_presence_prov = column_exists(db, "cognizer_presence_log", "witness_provenance");
    {
        sqlite3_stmt* raw = nullptr;
        const char* sql = has_presence_prov
            ? "SELECT engram_id, COALESCE(witness_provenance, 'authoritative') "
              "FROM cognizer_presence_log "
              "WHERE tenant_id = ?1 AND cognizer_id = ?2 "
              "  AND starling_ts_key(observed_at) <= starling_ts_key(?3) "
              "  AND COALESCE(witness_provenance, 'authoritative') <> 'statement_inferred'"
            : "SELECT engram_id, 'legacy' FROM cognizer_presence_log "
              "WHERE tenant_id = ?1 AND cognizer_id = ?2 "
              "  AND starling_ts_key(observed_at) <= starling_ts_key(?3)";
        if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(db, "visible_engrams_at: prepare presence");
        }
        StmtHandle stmt(raw);
        bind_sv(stmt.get(), 1, tenant_id);
        bind_sv(stmt.get(), 2, cognizer_id);
        bind_sv(stmt.get(), 3, norm_as_of);
        int step_result = SQLITE_OK;
        while ((step_result = sqlite3_step(stmt.get())) == SQLITE_ROW) {
            if (sqlite3_column_type(stmt.get(), 0) == SQLITE_NULL) {
                continue;
            }
            const std::string eng_id = column_text_exact(stmt.get(), 0);
            const std::string prov = column_text_exact(stmt.get(), 1);
            if (prov != "legacy") {
                out.insert(eng_id);
                continue;
            }
            const EngramWitnessResult witness =
                evaluate_engram_witness(db, tenant_id, cognizer_id, eng_id);
            if (witness.authorized) {
                if (witness.earliest_witness_ts.has_value() && !witness.earliest_witness_ts->empty() &&
                    persistence::try_compare_timestamps(*witness.earliest_witness_ts, norm_as_of).value_or(1) <= 0) {
                    out.insert(eng_id);
                }
            } else if (!witness.saw_engram_metadata && !witness.engram_exists) {
                out.insert(eng_id);
            }
        }
        if (step_result != SQLITE_DONE) {
            throw make_sqlite_error(db, "visible_engrams_at: presence step");
        }
    }

    {
        sqlite3_stmt* raw = nullptr;
        const char* sql =
            "SELECT source_engram_id, fact_kind, COALESCE(statement_id, '') FROM cognizer_frontier_facts "
            " WHERE tenant_id = ?1 AND cognizer_id = ?2 "
            "   AND fact_kind IN ('explicit_told','accessible_source','membership') "
            "   AND starling_ts_key(asserted_at) <= starling_ts_key(?3) "
            "   AND source_engram_id IS NOT NULL";
        if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(db, "visible_engrams_at: prepare frontier_facts");
        }
        StmtHandle stmt(raw);
        bind_sv(stmt.get(), 1, tenant_id);
        bind_sv(stmt.get(), 2, cognizer_id);
        bind_sv(stmt.get(), 3, norm_as_of);
        int step_result = SQLITE_OK;
        while ((step_result = sqlite3_step(stmt.get())) == SQLITE_ROW) {
            if (sqlite3_column_type(stmt.get(), 0) == SQLITE_NULL) {
                continue;
            }
            const std::string eng_id = column_text_exact(stmt.get(), 0);
            const std::string kind = column_text_exact(stmt.get(), 1);
            const std::string stmt_id = column_text_exact(stmt.get(), 2);
            if (out.contains(eng_id)) {
                continue;
            }
            if (kind == "membership") {
                out.insert(eng_id);
                continue;
            }
            if (kind == "explicit_told") {
                const ExplicitToldWitnessResult witness = evaluate_explicit_told_grant(
                    db, tenant_id, cognizer_id, stmt_id, eng_id);
                if (witness.authorized) {
                    if (!witness.saw_metadata) {
                        if (!witness.earliest_witness_ts.has_value() || witness.earliest_witness_ts->empty() ||
                            persistence::try_compare_timestamps(*witness.earliest_witness_ts, norm_as_of).value_or(1) <= 0) {
                            out.insert(eng_id);
                        }
                    } else if (witness.earliest_witness_ts.has_value() && !witness.earliest_witness_ts->empty() &&
                               persistence::try_compare_timestamps(*witness.earliest_witness_ts, norm_as_of).value_or(1) <= 0) {
                        out.insert(eng_id);
                    }
                }
                continue;
            }
            const EngramWitnessResult witness =
                evaluate_engram_witness(db, tenant_id, cognizer_id, eng_id);
            if (witness.authorized) {
                if (witness.earliest_witness_ts.has_value() && !witness.earliest_witness_ts->empty() &&
                    persistence::try_compare_timestamps(*witness.earliest_witness_ts, norm_as_of).value_or(1) <= 0) {
                    out.insert(eng_id);
                }
            } else if (!witness.saw_engram_metadata && !witness.engram_exists) {
                out.insert(eng_id);
            }
        }
        if (step_result != SQLITE_DONE) {
            throw make_sqlite_error(db, "visible_engrams_at: frontier_facts step");
        }
    }

    {
        sqlite3_stmt* raw = nullptr;
        const char* sql =
            "SELECT source_engram_id FROM cognizer_frontier_facts "
            " WHERE tenant_id = ?1 AND cognizer_id = ?2 "
            "   AND fact_kind = 'explicit_not_told' "
            "   AND starling_ts_key(asserted_at) <= starling_ts_key(?3) "
            "   AND source_engram_id IS NOT NULL";
        if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw make_sqlite_error(db, "visible_engrams_at: prepare not_told");
        }
        StmtHandle stmt(raw);
        bind_sv(stmt.get(), 1, tenant_id);
        bind_sv(stmt.get(), 2, cognizer_id);
        bind_sv(stmt.get(), 3, norm_as_of);
        int step_result = SQLITE_OK;
        while ((step_result = sqlite3_step(stmt.get())) == SQLITE_ROW) {
            if (sqlite3_column_type(stmt.get(), 0) != SQLITE_NULL) {
                out.erase(column_text_exact(stmt.get(), 0));
            }
        }
        if (step_result != SQLITE_DONE) {
            throw make_sqlite_error(db, "visible_engrams_at: not_told step");
        }
    }
    return out;
}

}  // namespace starling::cognizer
