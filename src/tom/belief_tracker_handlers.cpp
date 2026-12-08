// belief_tracker_handlers.cpp — handler functions for BeliefTracker event dispatch.
// Each handler is called by belief_tracker.cpp for a specific event_type.
// Database and payload failures propagate so the batch checkpoint is not advanced.

#include "belief_tracker_internal.hpp"

#include "starling/extractor/claim_contract.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include "starling/tom/second_order.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace starling::tom::belief_tracker::detail {

using starling::persistence::detail::bind_sv;
using starling::persistence::detail::column_text_exact;
using starling::persistence::detail::has_embedded_nul;
using starling::persistence::detail::iso8601_utc;
using starling::persistence::StmtHandle;

namespace {

void record_min_ts(std::map<std::string, std::string>& recipient_ts,
                   std::string_view raw_recipient,
                   std::string_view raw_ts,
                   std::string_view fallback_ts) {
    if (raw_recipient.empty() ||
        has_embedded_nul(raw_recipient) ||
        raw_recipient.starts_with("__system_tenant__:")) {
        return;
    }
    const std::string chosen =
        (!raw_ts.empty() && persistence::canonical_utc_timestamp_key(raw_ts).has_value())
            ? std::string(raw_ts)
            : std::string(fallback_ts);
    if (chosen.empty() || !persistence::canonical_utc_timestamp_key(chosen).has_value()) {
        return;
    }
    const std::string key(raw_recipient);
    const auto iter = recipient_ts.find(key);
    if (iter == recipient_ts.end() || iter->second.empty()) {
        recipient_ts[key] = chosen;
        return;
    }
    const auto cmp = persistence::try_compare_timestamps(chosen, iter->second);
    if (cmp.has_value() && *cmp < 0) {
        iter->second = chosen;
    }
}

std::string max_ts(std::string_view lhs, std::string_view rhs) {
    if (lhs.empty()) {
        return std::string(rhs);
    }
    if (rhs.empty()) {
        return std::string(lhs);
    }
    const auto cmp = persistence::try_compare_timestamps(lhs, rhs);
    if (cmp.has_value()) {
        return (*cmp < 0) ? std::string(rhs) : std::string(lhs);
    }
    return (lhs < rhs) ? std::string(rhs) : std::string(lhs);
}

bool json_array_has_member(std::string_view json_text, std::string_view target, bool* non_empty_out = nullptr) {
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
    return std::ranges::any_of(parsed, [target](const nlohmann::json& item) {
        return item.is_string() && item.get_ref<const std::string&>() == target;
    });
}

}  // namespace

// ---------------------------------------------------------------------------
// handle_statement_written
// Payload fields (from StatementWriter::statement_written_payload):
//   stmt_id, tenant_id, holder_id, holder_perspective, predicate,
//   canonical_object_hash, consolidation_state, review_status,
//   extraction_span_key, engram_ref_id
//
// perceived_by is stored in statements.perceived_by_json (not in the event
// payload), so we look it up from the DB.
// ---------------------------------------------------------------------------
void handle_statement_written(
    const std::string& tenant_id,
    const std::string& primary_id,   // stmt_id
    const std::string& payload_json,
    cognizer::CognizerHub& hub,
    cognizer::KnowledgeFrontier& frontier,
    persistence::Connection& conn,
    TickStats& stats) {

    const nlohmann::json j = nlohmann::json::parse(payload_json);

    const std::string stmt_id = j.value("stmt_id", primary_id);
    const std::string engram_ref_id = j.value("engram_ref_id", std::string{});
    const bool audience_authoritative =
        j.contains("audience_authoritative") && j["audience_authoritative"].is_boolean()
            ? j["audience_authoritative"].get<bool>()
            : false;

    if (!engram_ref_id.empty()) {
        // Look up observed_at, perceived_by_json, and holder_id from the statements table.
        std::string observed_at;
        std::string perceived_by_json_str;
        std::string stmt_holder_id;
        {
            const char* sql =
                "SELECT observed_at, perceived_by_json, holder_id FROM statements "
                "WHERE id = ? AND tenant_id = ? LIMIT 1";
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
                throw starling::persistence::detail::make_sqlite_error(
                    conn.raw(), "belief_tracker: statement lookup prepare");
            }
            StmtHandle stmt(raw);
            bind_sv(stmt.get(), 1, stmt_id);
            bind_sv(stmt.get(), 2, tenant_id);
            if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                observed_at           = column_text_exact(stmt.get(), 0);
                perceived_by_json_str = column_text_exact(stmt.get(), 1);
                stmt_holder_id        = column_text_exact(stmt.get(), 2);
            }
        }

        // Parse perceived_by array.
        std::vector<std::string> perceived_by;
        const auto parsed_pb = nlohmann::json::parse(
            perceived_by_json_str.empty() ? "[]" : perceived_by_json_str,
            nullptr, /*allow_exceptions=*/false);
        if (parsed_pb.is_array()) {
            for (const auto& item : parsed_pb) {
                if (item.is_string()) {
                    const auto& who = item.get_ref<const std::string&>();
                    if (!has_embedded_nul(who) && !who.empty()) {
                        perceived_by.push_back(who);
                    }
                }
            }
        }

        // On non-authoritative replay (pre-0041 outbox payloads or audience_authoritative=false),
        // require an independent non-statement witness for every recipient (including
        // stmt_holder_id, in case a legacy/misattributed row named a non-witness holder)
        // when engram metadata exists, and stamp derived grants at max(observed_at, witness_ts).
        struct GrantTarget {
            std::string cognizer_id;
            std::string grant_ts;
            std::string provenance;
        };
        std::vector<GrantTarget> grants;
        grants.reserve(perceived_by.size());
        if (audience_authoritative) {
            if (!observed_at.empty() &&
                persistence::canonical_utc_timestamp_key(observed_at).has_value()) {
                for (const auto& cog : perceived_by) {
                    grants.push_back(GrantTarget{cog, observed_at, "authoritative"});
                }
            }
        } else {
            for (const auto& cog : perceived_by) {
                const auto witness = cognizer::check_non_statement_witness(
                    conn.raw(), tenant_id, cog, engram_ref_id);
                if (!witness.authorized) {
                    if (witness.has_witness_metadata) {
                        continue;
                    }
                    // When an engram exists without non-statement witness metadata
                    // (e.g., plain remember / remember_event before events.engram_ref
                    // is written), allow statement_inferred presence/grant ONLY for the
                    // authoring holder; never grant uncorroborated interlocutors.
                    if (witness.saw_metadata && cog != stmt_holder_id) {
                        continue;
                    }
                    if (!observed_at.empty() &&
                        persistence::canonical_utc_timestamp_key(observed_at).has_value()) {
                        grants.push_back(GrantTarget{cog, observed_at, "statement_inferred"});
                    }
                    continue;
                }
                if (!witness.earliest_witness_ts.has_value() ||
                    witness.earliest_witness_ts->empty() ||
                    !persistence::canonical_utc_timestamp_key(*witness.earliest_witness_ts).has_value()) {
                    // Undated independent witness: never manufacture a dated authoritative
                    // presence/grant from statement.observed_at or wall-clock now().
                    continue;
                }
                std::string grant_ts = observed_at.empty()
                    ? *witness.earliest_witness_ts
                    : max_ts(observed_at, *witness.earliest_witness_ts);
                grants.push_back(GrantTarget{cog, std::move(grant_ts), "authoritative"});
            }
        }

        for (const auto& grant : grants) {
            // 1. record_explicit_told for each authorized perceived_by cognizer.
            frontier.record_explicit_told(
                tenant_id, {grant.cognizer_id}, stmt_id, engram_ref_id, grant.grant_ts, conn);
            stats.frontier_facts_written++;

            // 2. record_presence_from_statement.
            frontier.record_presence_from_statement(
                tenant_id, {grant.cognizer_id}, engram_ref_id, grant.grant_ts, conn, grant.provenance);
            stats.presence_log_writes++;

            // 3. update_last_seen_at for each cognizer in grants.
            if (!grant.grant_ts.empty()) {
                hub.update_last_seen_at(grant.cognizer_id, tenant_id, grant.grant_ts);
                stats.last_seen_updates++;
            }
        }
    }

    // P3.a2 + M5 对称二阶信念生产端：在 frontier / presence_log / last_seen
    // 记账之后触发（保证首条语句在场已落库，且无 engram_ref 的遗留单测夹具仍能
    // 抵达二阶入口；内部自带权威受众/独立目击门控、永久幂等与双限流，异常自吞）。
    {
        const auto outcome = second_order::maybe_persist_second_order(
            conn, tenant_id, stmt_id, audience_authoritative);
        if (outcome.persisted) {
            stats.second_order_written +=
                outcome.persisted_count > 0 ? outcome.persisted_count : 1;
        }
    }
}

// ---------------------------------------------------------------------------
// handle_evidence_appended
// Payload fields (from Bus::accepted_payload):
//   engram_id, content_hash, retention_mode, source_kind, tenant_id
//
// adapter_name is looked up from the engrams table using engram_id.
// ---------------------------------------------------------------------------
void handle_evidence_appended(
    const std::string& tenant_id,
    const std::string& primary_id,   // engram_id
    const std::string& payload_json,
    cognizer::KnowledgeFrontier& frontier,
    persistence::Connection& conn,
    TickStats& stats) {

    const nlohmann::json j = nlohmann::json::parse(payload_json);

    const std::string engram_id = j.value("engram_id", primary_id);
    if (engram_id.empty()) return;

    // Fetch adapter_name and created_at from engrams table.
    std::string adapter_name;
    std::string engram_created_at;
    {
        const char* sql =
            "SELECT adapter_name, COALESCE(created_at, '') FROM engrams "
            "WHERE id = ? AND tenant_id = ? LIMIT 1";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
            throw starling::persistence::detail::make_sqlite_error(
                conn.raw(), "belief_tracker: engram lookup prepare");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, engram_id);
        bind_sv(h.get(), 2, tenant_id);
        if (sqlite3_step(h.get()) == SQLITE_ROW) {
            adapter_name = column_text_exact(h.get(), 0);
            engram_created_at = column_text_exact(h.get(), 1);
        }
    }
    if (adapter_name.empty()) return;

    std::string fallback_observed_at;
    if (!engram_created_at.empty()) {
        if (const auto norm = persistence::normalize_utc_timestamp(engram_created_at, /*require_tz=*/false)) {
            fallback_observed_at = *norm;
        } else {
            fallback_observed_at = engram_created_at;
        }
    }

    // Track each recipient's earliest independently supported witness timestamp so a
    // later presence/statement record never backdates a grant to engrams.created_at.
    std::map<std::string, std::string> recipient_earliest_ts;
    bool has_non_statement_metadata = false;
    auto add_json_array_recipients = [&](std::string_view json_text, std::string_view witness_ts) {
        if (json_text.empty()) {
            return false;
        }
        const auto parsed = nlohmann::json::parse(
            json_text, nullptr, /*allow_exceptions=*/false);
        if (!parsed.is_array() || parsed.empty()) {
            return false;
        }
        bool added = false;
        for (const auto& item : parsed) {
            if (item.is_string()) {
                record_min_ts(recipient_earliest_ts, item.get_ref<const std::string&>(),
                              witness_ts, fallback_observed_at);
                added = true;
            }
        }
        return added;
    };

    if (starling::persistence::detail::table_exists(conn.raw(), "source_unit_meta")) {
        const char* sql =
            "SELECT COALESCE(audience_json, '[]'), COALESCE(observed_at, '') "
            "FROM source_unit_meta "
            "WHERE tenant_id = ?1 AND engram_ref = ?2";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw starling::persistence::detail::make_sqlite_error(
                conn.raw(), "belief_tracker: source_unit_meta audience prepare");
        }
        StmtHandle stmt(raw);
        bind_sv(stmt.get(), 1, tenant_id);
        bind_sv(stmt.get(), 2, engram_id);
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            has_non_statement_metadata = true;
            const std::string aud = column_text_exact(stmt.get(), 0);
            const std::string obs = column_text_exact(stmt.get(), 1);
            (void)add_json_array_recipients(aud, !obs.empty() ? std::string_view(obs)
                                                              : std::string_view(fallback_observed_at));
        }
    }

    if (starling::persistence::detail::table_exists(conn.raw(), "events")) {
        const bool has_holder_col =
            starling::persistence::detail::column_exists(conn.raw(), "events", "holder_id");
        const bool has_aud_col =
            starling::persistence::detail::column_exists(conn.raw(), "events", "audience_json");
        if (has_holder_col || has_aud_col) {
            const std::string sql = std::string("SELECT ") +
                (has_holder_col ? "COALESCE(holder_id, '')" : "''") + ", " +
                (has_aud_col ? "COALESCE(audience_json, '')" : "''") +
                " FROM events WHERE tenant_id = ?1 AND engram_ref = ?2";
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(conn.raw(), sql.c_str(), -1, &raw, nullptr) != SQLITE_OK) {
                throw starling::persistence::detail::make_sqlite_error(
                    conn.raw(), "belief_tracker: events recipient prepare");
            }
            StmtHandle stmt(raw);
            bind_sv(stmt.get(), 1, tenant_id);
            bind_sv(stmt.get(), 2, engram_id);
            while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                has_non_statement_metadata = true;
                const std::string holder = column_text_exact(stmt.get(), 0);
                const std::string aud = column_text_exact(stmt.get(), 1);
                if (!add_json_array_recipients(aud, fallback_observed_at)) {
                    record_min_ts(recipient_earliest_ts, holder, fallback_observed_at, fallback_observed_at);
                }
            }
        }
    }

    if (starling::persistence::detail::table_exists(conn.raw(), "source_documents")) {
        const char* sql =
            "SELECT COALESCE(holder_id, ''), COALESCE(registered_at, '') FROM source_documents "
            "WHERE tenant_id = ?1 AND engram_ref = ?2";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw starling::persistence::detail::make_sqlite_error(
                conn.raw(), "belief_tracker: source_documents recipient prepare");
        }
        StmtHandle stmt(raw);
        bind_sv(stmt.get(), 1, tenant_id);
        bind_sv(stmt.get(), 2, engram_id);
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            has_non_statement_metadata = true;
            const std::string holder = column_text_exact(stmt.get(), 0);
            const std::string reg = column_text_exact(stmt.get(), 1);
            record_min_ts(recipient_earliest_ts, holder,
                          !reg.empty() ? std::string_view(reg) : std::string_view(fallback_observed_at),
                          fallback_observed_at);
        }
    }

    if (starling::persistence::detail::table_exists(conn.raw(), "cognizer_presence_log") &&
        starling::persistence::detail::column_exists(
            conn.raw(), "cognizer_presence_log", "witness_provenance")) {
        const char* sql =
            "SELECT COALESCE(cognizer_id, ''), COALESCE(observed_at, '') FROM cognizer_presence_log "
            "WHERE tenant_id = ?1 AND engram_id = ?2 "
            "  AND COALESCE(witness_provenance, 'authoritative') NOT IN ('legacy', 'statement_inferred')";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw starling::persistence::detail::make_sqlite_error(
                conn.raw(), "belief_tracker: presence recipient prepare");
        }
        StmtHandle stmt(raw);
        bind_sv(stmt.get(), 1, tenant_id);
        bind_sv(stmt.get(), 2, engram_id);
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            has_non_statement_metadata = true;
            const std::string cog = column_text_exact(stmt.get(), 0);
            const std::string obs = column_text_exact(stmt.get(), 1);
            record_min_ts(recipient_earliest_ts, cog, obs, fallback_observed_at);
        }
    }

    if (starling::persistence::detail::table_exists(conn.raw(), "statements") &&
        starling::persistence::detail::table_exists(conn.raw(), "episodic_events")) {
        std::string escaped_ep;
        escaped_ep.reserve(engram_id.size());
        for (const char chr : engram_id) {
            if (chr == '\\' || chr == '%' || chr == '_') {
                escaped_ep.push_back('\\');
            }
            escaped_ep.push_back(chr);
        }
        const std::string ep_like = "%" + escaped_ep + "%";
        const char* ep_sql =
            "SELECT COALESCE(s.subject_id, ''), COALESCE(e.participants_json, '[]'), "
            "       COALESCE(s.evidence_json, '[]'), COALESCE(NULLIF(s.observed_at, ''), s.created_at), "
            "       s.id "
            "FROM statements s "
            "JOIN episodic_events e ON e.statement_id = s.id AND e.tenant_id = s.tenant_id "
            "WHERE s.tenant_id = ?1 "
            "  AND LOWER(COALESCE(s.modality, '')) = 'occurred' "
            "  AND s.consolidation_state <> 'forgotten' "
            "  AND s.review_status NOT IN ('rejected', 'pending_review') "
            "  AND s.evidence_json LIKE ?2 ESCAPE '\\'";
        sqlite3_stmt* ep_raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), ep_sql, -1, &ep_raw, nullptr) != SQLITE_OK) {
            throw starling::persistence::detail::make_sqlite_error(
                conn.raw(), "belief_tracker: episodic recipient prepare");
        }
        StmtHandle ep_h(ep_raw);
        bind_sv(ep_h.get(), 1, tenant_id);
        bind_sv(ep_h.get(), 2, ep_like);
        const bool has_ps = starling::persistence::detail::table_exists(conn.raw(), "perception_state");
        while (sqlite3_step(ep_h.get()) == SQLITE_ROW) {
            const std::string subj = column_text_exact(ep_h.get(), 0);
            const std::string parts = column_text_exact(ep_h.get(), 1);
            const std::string evidence_json = column_text_exact(ep_h.get(), 2);
            const std::string event_ts = column_text_exact(ep_h.get(), 3);
            const std::string stmt_row_id = column_text_exact(ep_h.get(), 4);
            const auto refs = nlohmann::json::parse(
                evidence_json.empty() ? "[]" : evidence_json, nullptr, /*allow_exceptions=*/false);
            bool matches_engram = false;
            if (refs.is_array()) {
                for (const auto& item : refs) {
                    if (!item.is_object()) {
                        continue;
                    }
                    const auto ref_it = item.find("engram_ref");
                    const auto id_it = item.find("engram_id");
                    if ((ref_it != item.end() && ref_it->is_string() && ref_it->get_ref<const std::string&>() == engram_id) ||
                        (id_it != item.end() && id_it->is_string() && id_it->get_ref<const std::string&>() == engram_id)) {
                        matches_engram = true;
                        break;
                    }
                }
            }
            if (!matches_engram) {
                continue;
            }
            has_non_statement_metadata = true;
            const std::string_view eff_ts = !event_ts.empty()
                ? std::string_view(event_ts)
                : std::string_view(fallback_observed_at);
            record_min_ts(recipient_earliest_ts, subj, eff_ts, fallback_observed_at);
            (void)add_json_array_recipients(parts, eff_ts);
            if (has_ps && !stmt_row_id.empty()) {
                sqlite3_stmt* ps_raw = nullptr;
                if (sqlite3_prepare_v2(
                        conn.raw(),
                        "SELECT cognizer_id, COALESCE(observed_at, '') FROM perception_state "
                        "WHERE tenant_id = ?1 AND source_event_id = ?2",
                        -1, &ps_raw, nullptr) == SQLITE_OK) {
                    StmtHandle ps_h(ps_raw);
                    bind_sv(ps_h.get(), 1, tenant_id);
                    bind_sv(ps_h.get(), 2, stmt_row_id);
                    while (sqlite3_step(ps_h.get()) == SQLITE_ROW) {
                        const std::string witness = column_text_exact(ps_h.get(), 0);
                        const std::string ps_obs = column_text_exact(ps_h.get(), 1);
                        const std::string_view ps_ts =
                            (!ps_obs.empty() && persistence::canonical_utc_timestamp_key(ps_obs).has_value())
                                ? std::string_view(ps_obs)
                                : eff_ts;
                        record_min_ts(recipient_earliest_ts, witness, ps_ts, fallback_observed_at);
                    }
                }
            }
        }
    }

    if (starling::persistence::detail::table_exists(conn.raw(), "statements")) {
        std::string escaped;
        escaped.reserve(engram_id.size());
        for (const char chr : engram_id) {
            if (chr == '\\' || chr == '%' || chr == '_') {
                escaped.push_back('\\');
            }
            escaped.push_back(chr);
        }
        const std::string like_pattern = "%" + escaped + "%";
        const bool has_stmt_auth =
            starling::persistence::detail::column_exists(
                conn.raw(), "statements", "audience_authoritative");
        const char* sql = has_stmt_auth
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
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw starling::persistence::detail::make_sqlite_error(
                conn.raw(), "belief_tracker: statement recipient prepare");
        }
        StmtHandle stmt(raw);
        bind_sv(stmt.get(), 1, tenant_id);
        bind_sv(stmt.get(), 2, like_pattern);
        bool has_auth_stmt = false;
        std::map<std::string, std::string> nonauth_recipient_ts;
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            const std::string holder = column_text_exact(stmt.get(), 0);
            const std::string evidence_json = column_text_exact(stmt.get(), 1);
            const std::string perceived_by_json = column_text_exact(stmt.get(), 2);
            const std::string stmt_ts = column_text_exact(stmt.get(), 3);
            const bool stmt_aud_auth = sqlite3_column_int(stmt.get(), 4) != 0;
            const auto refs = nlohmann::json::parse(
                evidence_json.empty() ? "[]" : evidence_json, nullptr, /*allow_exceptions=*/false);
            bool matches_engram = false;
            if (refs.is_array()) {
                for (const auto& item : refs) {
                    if (!item.is_object()) {
                        continue;
                    }
                    const auto ref_it = item.find("engram_ref");
                    if (ref_it != item.end() && ref_it->is_string() &&
                        ref_it->get_ref<const std::string&>() == engram_id) {
                        matches_engram = true;
                        break;
                    }
                    const auto id_it = item.find("engram_id");
                    if (id_it != item.end() && id_it->is_string() &&
                        id_it->get_ref<const std::string&>() == engram_id) {
                        matches_engram = true;
                        break;
                    }
                }
            }
            if (!matches_engram) {
                continue;
            }
            const std::string_view eff_ts = !stmt_ts.empty()
                ? std::string_view(stmt_ts)
                : std::string_view(fallback_observed_at);
            if (stmt_aud_auth) {
                has_auth_stmt = true;
                if (!add_json_array_recipients(perceived_by_json, eff_ts)) {
                    record_min_ts(recipient_earliest_ts, holder, eff_ts, fallback_observed_at);
                }
            } else if (!has_non_statement_metadata) {
                bool non_empty_pb = false;
                const bool holder_in_pb = json_array_has_member(perceived_by_json, holder, &non_empty_pb);
                if (!non_empty_pb || holder_in_pb) {
                    record_min_ts(nonauth_recipient_ts, holder, eff_ts, fallback_observed_at);
                }
            }
        }
        if (!has_non_statement_metadata && !has_auth_stmt) {
            for (const auto& [recipient, nonauth_ts] : nonauth_recipient_ts) {
                record_min_ts(recipient_earliest_ts, recipient, nonauth_ts, fallback_observed_at);
            }
        }
    }

    if (recipient_earliest_ts.empty()) {
        if (fallback_observed_at.empty()) {
            return;
        }
        // Standalone engram with no recorded holder/audience: isolate under a reserved
        // synthetic namespace so no real holder matching tenant_id inherits access.
        const std::string synthetic_holder = "__system_tenant__:" + tenant_id;
        frontier.record_accessible_source(
            tenant_id, synthetic_holder, adapter_name, engram_id, fallback_observed_at, conn);
        stats.frontier_facts_written++;
        return;
    }

    for (const auto& [recipient, witness_ts] : recipient_earliest_ts) {
        frontier.record_accessible_source(
            tenant_id, recipient, adapter_name, engram_id, witness_ts, conn);
        stats.frontier_facts_written++;
    }
}

// ---------------------------------------------------------------------------
// handle_statement_archived — no-op for P2.a (just count event)
// ---------------------------------------------------------------------------
void handle_statement_archived(TickStats& stats) {
    (void)stats;
    // P2.a: no frontier update needed when a statement is archived.
}

// ---------------------------------------------------------------------------
// handle_statement_superseded — no-op for P2.a (just count event)
// ---------------------------------------------------------------------------
void handle_statement_superseded(TickStats& stats) {
    (void)stats;
    // P2.a: supersede events are informational at this stage.
}

// ---------------------------------------------------------------------------
// handle_commitment_fulfilled — stub for P2.c
// ---------------------------------------------------------------------------
void handle_commitment_fulfilled(TickStats& stats) {
    (void)stats;
    // Commitment events don't exist yet at P2.a.
}

// ---------------------------------------------------------------------------
// handle_commitment_broken — stub for P2.c
// ---------------------------------------------------------------------------
void handle_commitment_broken(TickStats& stats) {
    (void)stats;
    // Commitment events don't exist yet at P2.a.
}

}  // namespace starling::tom::belief_tracker::detail
