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
    const std::string chosen = !raw_ts.empty()
        ? std::string(raw_ts)
        : std::string(fallback_ts);
    const std::string key(raw_recipient);
    const auto it = recipient_ts.find(key);
    if (it == recipient_ts.end() || it->second.empty()) {
        recipient_ts[key] = chosen;
        return;
    }
    if (chosen.empty()) {
        return;
    }
    const auto cmp = persistence::try_compare_timestamps(chosen, it->second);
    if (cmp.has_value()) {
        if (*cmp < 0) {
            it->second = chosen;
        }
    } else if (chosen < it->second) {
        it->second = chosen;
    }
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
            if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
                throw starling::persistence::detail::make_sqlite_error(
                    conn.raw(), "belief_tracker: statement lookup prepare");
            StmtHandle h(raw);
            bind_sv(h.get(), 1, stmt_id);
            bind_sv(h.get(), 2, tenant_id);
            if (sqlite3_step(h.get()) == SQLITE_ROW) {
                observed_at           = column_text_exact(h.get(), 0);
                perceived_by_json_str = column_text_exact(h.get(), 1);
                stmt_holder_id        = column_text_exact(h.get(), 2);
            }
        }
        if (observed_at.empty()) {
            observed_at = iso8601_utc(std::chrono::system_clock::now());
        }

        // Parse perceived_by array.
        std::vector<std::string> perceived_by;
        auto pj = nlohmann::json::parse(
            perceived_by_json_str.empty() ? "[]" : perceived_by_json_str,
            nullptr, /*allow_exceptions=*/false);
        if (pj.is_array()) {
            for (const auto& item : pj) {
                if (item.is_string()) {
                    const std::string& who = item.get_ref<const std::string&>();
                    if (!has_embedded_nul(who) && !who.empty()) {
                        perceived_by.push_back(who);
                    }
                }
            }
        }

        // On non-authoritative replay (pre-0041 outbox payloads), never treat an
        // inferred interlocutor as a witness unless backed by independent non-statement evidence.
        std::vector<std::string> effective_perceived_by;
        if (audience_authoritative) {
            effective_perceived_by = std::move(perceived_by);
        } else {
            for (const auto& cog : perceived_by) {
                if (cog == stmt_holder_id) {
                    effective_perceived_by.push_back(cog);
                    continue;
                }
                const auto w = cognizer::check_non_statement_witness(
                    conn.raw(), tenant_id, cog, engram_ref_id);
                if (w.authorized || !w.saw_metadata) {
                    effective_perceived_by.push_back(cog);
                }
            }
        }

        if (!effective_perceived_by.empty()) {
            // 1. record_explicit_told for each authorized perceived_by cognizer.
            frontier.record_explicit_told(
                tenant_id, effective_perceived_by, stmt_id, engram_ref_id, observed_at, conn);
            stats.frontier_facts_written += static_cast<int>(effective_perceived_by.size());

            // 2. record_presence_from_statement.
            frontier.record_presence_from_statement(
                tenant_id, effective_perceived_by, engram_ref_id, observed_at, conn);
            stats.presence_log_writes += static_cast<int>(effective_perceived_by.size());

            // 3. update_last_seen_at for each cognizer in effective_perceived_by.
            for (const auto& cognizer_id : effective_perceived_by) {
                hub.update_last_seen_at(cognizer_id, tenant_id, observed_at);
                stats.last_seen_updates++;
            }
        }
    }

    // P3.a2 + M5 对称二阶信念生产端：在 frontier / presence_log / last_seen
    // 记账之后触发（保证首条语句在场已落库，且无 engram_ref 的遗留单测夹具仍能
    // 抵达二阶入口；内部自带权威受众/独立目击门控、永久幂等与双限流，异常自吞）。
    {
        const auto so = second_order::maybe_persist_second_order(
            conn, tenant_id, stmt_id, audience_authoritative);
        if (so.persisted) {
            stats.second_order_written +=
                so.persisted_count > 0 ? so.persisted_count : 1;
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

    std::string fallback_observed_at = iso8601_utc(std::chrono::system_clock::now());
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
    auto add_json_array_recipients = [&](std::string_view json_text, std::string_view ts) {
        if (json_text.empty()) return false;
        const auto parsed = nlohmann::json::parse(
            json_text, nullptr, /*allow_exceptions=*/false);
        if (!parsed.is_array() || parsed.empty()) return false;
        bool added = false;
        for (const auto& item : parsed) {
            if (item.is_string()) {
                record_min_ts(recipient_earliest_ts, item.get_ref<const std::string&>(),
                              ts, fallback_observed_at);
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
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
            throw starling::persistence::detail::make_sqlite_error(
                conn.raw(), "belief_tracker: source_unit_meta audience prepare");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, engram_id);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            const std::string aud = column_text_exact(h.get(), 0);
            const std::string obs = column_text_exact(h.get(), 1);
            (void)add_json_array_recipients(aud, !obs.empty() ? std::string_view(obs)
                                                              : std::string_view(fallback_observed_at));
        }
    }

    if (starling::persistence::detail::table_exists(conn.raw(), "events")) {
        const bool has_aud_col =
            starling::persistence::detail::column_exists(conn.raw(), "events", "audience_json");
        const char* sql = has_aud_col
            ? "SELECT COALESCE(holder_id, ''), COALESCE(audience_json, '') FROM events "
              "WHERE tenant_id = ?1 AND engram_ref = ?2"
            : "SELECT COALESCE(holder_id, ''), '' FROM events "
              "WHERE tenant_id = ?1 AND engram_ref = ?2";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
            throw starling::persistence::detail::make_sqlite_error(
                conn.raw(), "belief_tracker: events recipient prepare");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, engram_id);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            const std::string holder = column_text_exact(h.get(), 0);
            const std::string aud = column_text_exact(h.get(), 1);
            if (!add_json_array_recipients(aud, fallback_observed_at)) {
                record_min_ts(recipient_earliest_ts, holder, fallback_observed_at, fallback_observed_at);
            }
        }
    }

    if (starling::persistence::detail::table_exists(conn.raw(), "source_documents")) {
        const char* sql =
            "SELECT COALESCE(holder_id, ''), COALESCE(registered_at, '') FROM source_documents "
            "WHERE tenant_id = ?1 AND engram_ref = ?2";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
            throw starling::persistence::detail::make_sqlite_error(
                conn.raw(), "belief_tracker: source_documents recipient prepare");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, engram_id);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            const std::string holder = column_text_exact(h.get(), 0);
            const std::string reg = column_text_exact(h.get(), 1);
            record_min_ts(recipient_earliest_ts, holder,
                          !reg.empty() ? std::string_view(reg) : std::string_view(fallback_observed_at),
                          fallback_observed_at);
        }
    }

    {
        const char* sql =
            "SELECT COALESCE(cognizer_id, ''), COALESCE(observed_at, '') FROM cognizer_presence_log "
            "WHERE tenant_id = ?1 AND engram_id = ?2";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
            throw starling::persistence::detail::make_sqlite_error(
                conn.raw(), "belief_tracker: presence recipient prepare");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, engram_id);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            const std::string cog = column_text_exact(h.get(), 0);
            const std::string obs = column_text_exact(h.get(), 1);
            record_min_ts(recipient_earliest_ts, cog, obs, fallback_observed_at);
        }
    }

    {
        std::string escaped;
        escaped.reserve(engram_id.size());
        for (const char ch : engram_id) {
            if (ch == '\\' || ch == '%' || ch == '_') escaped.push_back('\\');
            escaped.push_back(ch);
        }
        const std::string like_pattern = "%" + escaped + "%";
        const char* sql =
            "SELECT COALESCE(holder_id, ''), COALESCE(evidence_json, '[]'), "
            "       COALESCE(perceived_by_json, '[]'), "
            "       COALESCE(NULLIF(observed_at, ''), created_at) "
            "FROM statements "
            "WHERE tenant_id = ?1 AND evidence_json LIKE ?2 ESCAPE '\\' "
            "  AND consolidation_state <> 'forgotten' "
            "  AND review_status NOT IN ('rejected', 'pending_review')";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr) != SQLITE_OK)
            throw starling::persistence::detail::make_sqlite_error(
                conn.raw(), "belief_tracker: statement recipient prepare");
        StmtHandle h(raw);
        bind_sv(h.get(), 1, tenant_id);
        bind_sv(h.get(), 2, like_pattern);
        while (sqlite3_step(h.get()) == SQLITE_ROW) {
            const std::string holder = column_text_exact(h.get(), 0);
            const std::string ev = column_text_exact(h.get(), 1);
            const std::string pb = column_text_exact(h.get(), 2);
            const std::string stmt_ts = column_text_exact(h.get(), 3);
            const auto refs = nlohmann::json::parse(
                ev.empty() ? "[]" : ev, nullptr, /*allow_exceptions=*/false);
            bool matches_engram = false;
            if (refs.is_array()) {
                for (const auto& item : refs) {
                    if (!item.is_object()) continue;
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
            if (!matches_engram) continue;
            const std::string_view eff_ts = !stmt_ts.empty()
                ? std::string_view(stmt_ts)
                : std::string_view(fallback_observed_at);
            if (!add_json_array_recipients(pb, eff_ts)) {
                record_min_ts(recipient_earliest_ts, holder, eff_ts, fallback_observed_at);
            }
        }
    }

    if (recipient_earliest_ts.empty()) {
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
