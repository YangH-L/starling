// sub-project B phase 1 Task 1.2: PerceptionReconstructor 实现。
//
// 后置管线:扫描一个租户的全部 OCCURRED 事件,在一条 (observed_at, seq) 时间线上
// 重建场景级在场时间线(默认全员在场;enter/leave 覆盖),并把每个物理 location
// 事件的结果位置写入在场见证者的 perception_state(append-only,幂等 upsert)。
// 事件已在前面的管线提交,故本类在自己的顶层 TransactionGuard 里跑——失败回滚
// 也不会动到已提交的事件(TransactionGuard 析构默认 rollback,需显式 .commit(),
// 镜像 src/extractor/episodic_extractor.cpp 的提交语义)。
//
// 注:TransactionGuard 声明在 persistence/connection.hpp(无独立 transaction_guard.hpp),
// 已由 perception_reconstructor.hpp 传递包含。
#include "starling/cognizer/perception_reconstructor.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/store/perception_state_store.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/timestamp_util.hpp"
#include <sqlite3.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
namespace starling::cognizer {
namespace {
struct ScanEvent {
    std::string stmt_id, actor, predicate, theme, observed_at, location, participants_json,
        evidence_json;
    long long seq = 0;
};
// The OCCURRED statement's evidence_json is a JSON array of evidence anchors. The
// episodic write path records the engram as {"engram_ref": "<id>", ...}; some test
// fixtures use {"engram_id": "<id>"}. Return the first anchor's engram id, or "".
std::vector<std::string> engram_ids_of(std::string_view evidence_json) {
    std::vector<std::string> out;
    if (evidence_json.empty()) {
        return out;
    }
    auto j = nlohmann::json::parse(evidence_json, nullptr, /*allow_exceptions=*/false);
    if (!j.is_array()) {
        return out;
    }
    for (const auto& a : j) {
        if (!a.is_object()) continue;
        if (auto ref_it = a.find("engram_ref");
            ref_it != a.end() && ref_it->is_string() && !ref_it->get_ref<const std::string&>().empty()) {
            out.push_back(ref_it->get<std::string>());
        } else if (auto it2 = a.find("engram_id");
                   it2 != a.end() && it2->is_string() && !it2->get_ref<const std::string&>().empty()) {
            out.push_back(it2->get<std::string>());
        }
    }
    return out;
}
std::string engram_id_of(const std::string& evidence_json) {
    auto ids = engram_ids_of(evidence_json);
    return ids.empty() ? std::string() : std::move(ids.front());
}
bool evidence_mentions_engram(std::string_view evidence_json, std::string_view engram_id) {
    const auto ids = engram_ids_of(evidence_json);
    return std::ranges::any_of(ids, [&](const std::string& candidate_id) {
        return candidate_id == engram_id;
    });
}
bool json_array_contains_str(std::string_view arr_json,
                             std::string_view needle,
                             bool* non_empty_out = nullptr) {
    if (non_empty_out != nullptr) {
        *non_empty_out = false;
    }
    if (arr_json.empty()) {
        return false;
    }
    const auto parsed = nlohmann::json::parse(arr_json, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array()) {
        return false;
    }
    bool any = false;
    bool found = false;
    for (const auto& item : parsed) {
        if (item.is_string() && !item.get_ref<const std::string&>().empty()) {
            any = true;
            if (item.get_ref<const std::string&>() == needle) {
                found = true;
            }
        }
    }
    if (non_empty_out != nullptr) {
        *non_empty_out = any;
    }
    return found;
}
bool is_leave(const std::string& p) { return p == "leave" || p == "exit" || p == "depart"; }
bool is_enter(const std::string& p) { return p == "enter" || p == "return" || p == "arrive"; }
bool is_presence_change(const std::string& p) { return is_leave(p) || is_enter(p); }
// tell/inform: informational channel — does NOT establish physical presence (N1).
bool is_tell(const std::string& p) { return p == "tell" || p == "inform"; }
// Content channel (phase 4: unexpected contents). see/look read a closed labelled
// container's APPARENT content; open/reveal expose its ACTUAL content. Both carry
// the content value in the location field and write state_dim="content". Unlike
// tell, the see/open actor IS physically present, so they stay in the physical cast.
bool is_see(const std::string& p) { return p == "see" || p == "look"; }
bool is_reveal(const std::string& p) { return p == "open" || p == "reveal"; }
bool is_content(const std::string& p) { return is_see(p) || is_reveal(p); }
// close: hides container contents (physical state change only) — no new location
// or content knowledge is conveyed to witnesses, so write NO perception row.
bool is_close(const std::string& p) { return p == "close"; }
// Task 5.1: feed the cognizers who perceived an event into the KnowledgeFrontier
// presence_log, anchored on the event's engram. No-op if no frontier (adapter-less
// ctor), no perceivers, or the OCCURRED statement carries no engram in evidence_json.
void record_frontier(KnowledgeFrontier* frontier, std::string_view tenant,
                     const std::set<std::string>& perceived_set,
                     const std::string& evidence_json, const std::string& observed_at,
                     persistence::Connection& conn) {
    if (frontier == nullptr || perceived_set.empty()) return;
    const std::string engram_id = engram_id_of(evidence_json);
    if (engram_id.empty()) return;
    const std::vector<std::string> perceived_by(perceived_set.begin(), perceived_set.end());
    frontier->record_presence_from_statement(tenant, perceived_by, engram_id, observed_at, conn);
}
std::vector<std::string> participants_of(const ScanEvent& ev) {
    std::vector<std::string> ps;
    if (!ev.actor.empty()) ps.push_back(ev.actor);
    if (!ev.participants_json.empty()) {
        auto j = nlohmann::json::parse(ev.participants_json, nullptr, /*allow_exceptions=*/false);
        if (j.is_array()) for (auto& p : j) if (p.is_string()) ps.push_back(p.get<std::string>());
    }
    return ps;
}
}  // namespace

PerceptionReconstructor::PerceptionReconstructor(persistence::Connection& conn) : conn_(conn) {}

PerceptionReconstructor::PerceptionReconstructor(persistence::Connection& conn,
                                                 persistence::SqliteAdapter& adapter)
    : conn_(conn), adapter_(&adapter) {}

void PerceptionReconstructor::reconstruct(std::string_view tenant) {
    reconstruct_impl(tenant, nullptr, false);
}

void PerceptionReconstructor::reconstruct_strict(
        std::string_view tenant, const std::vector<std::string>& initial_present) {
    reconstruct_impl(tenant, &initial_present, true);
}

void PerceptionReconstructor::reconstruct_impl(
        std::string_view tenant, const std::vector<std::string>* initial_present,
        bool typed_dimensions) {
    sqlite3* db = conn_.raw();
    // 1. Scan ALL OCCURRED events for the tenant on one timeline (observed_at, seq).
    //    evidence_json carries the engram anchor used for does_X_know awareness (5.1).
    const char* sql =
        "SELECT s.id, s.subject_id, s.predicate, s.object_value, s.observed_at, "
        "e.seq, e.location, e.participants_json, s.evidence_json "
        "FROM statements s JOIN episodic_events e "
        "ON e.statement_id=s.id AND e.tenant_id=s.tenant_id "
        "WHERE s.tenant_id=? "
        "  AND LOWER(COALESCE(s.modality, '')) = 'occurred' "
        "  AND COALESCE(s.consolidation_state, '') <> 'forgotten' "
        "  AND COALESCE(s.review_status, '') NOT IN ('rejected', 'pending_review') "
        "ORDER BY COALESCE(starling_ts_key(COALESCE(NULLIF(s.observed_at, ''), s.created_at)), "
        "                  COALESCE(NULLIF(s.observed_at, ''), s.created_at)) ASC, "
        "         e.seq ASC, s.rowid ASC";
    std::vector<ScanEvent> events;
    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
            throw persistence::detail::make_sqlite_error(db, "PerceptionReconstructor scan prepare");
        persistence::StmtHandle h(raw);
        persistence::detail::bind_sv(h.get(), 1, tenant);
        auto col = [&](int i) {
            const auto* t = sqlite3_column_text(h.get(), i);
            return t ? std::string(reinterpret_cast<const char*>(t)) : std::string();
        };
        int rc;
        while ((rc = sqlite3_step(h.get())) == SQLITE_ROW) {
            ScanEvent ev;
            ev.stmt_id = col(0); ev.actor = col(1); ev.predicate = col(2); ev.theme = col(3);
            ev.observed_at = col(4); ev.seq = sqlite3_column_int64(h.get(), 5);
            ev.location = col(6); ev.participants_json = col(7); ev.evidence_json = col(8);
            events.push_back(std::move(ev));
        }
        if (rc != SQLITE_DONE)
            throw persistence::detail::make_sqlite_error(db, "PerceptionReconstructor scan step");
    }

    // Collect ALL episodic engram IDs for this tenant — including events whose
    // statements are now rejected, pending_review, or forgotten — so rerunning
    // reconstruct/reconstruct_strict prunes stale perception_state and witnesses.
    std::set<std::string> all_episodic_engrams;
    bool has_any_episodic_events = !events.empty();
    {
        const char* all_ep_sql =
            "SELECT COALESCE(s.evidence_json, '') "
            "FROM episodic_events e "
            "LEFT JOIN statements s ON s.id = e.statement_id AND s.tenant_id = e.tenant_id "
            "WHERE e.tenant_id = ?1";
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db, all_ep_sql, -1, &raw, nullptr) != SQLITE_OK) {
            throw persistence::detail::make_sqlite_error(
                db, "PerceptionReconstructor all episodic scan prepare");
        }
        persistence::StmtHandle stmt(raw);
        persistence::detail::bind_sv(stmt.get(), 1, tenant);
        int step_rc = SQLITE_OK;
        while ((step_rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
            has_any_episodic_events = true;
            const std::string ev_json = persistence::detail::column_text_exact(stmt.get(), 0);
            for (const auto& eng_id : engram_ids_of(ev_json)) {
                all_episodic_engrams.insert(eng_id);
            }
        }
        if (step_rc != SQLITE_DONE) {
            throw persistence::detail::make_sqlite_error(
                db, "PerceptionReconstructor all episodic scan step");
        }
    }
    if (!has_any_episodic_events) {
        return;
    }

    // 2. Legacy reconstruction derives a physical cast from the complete
    // timeline. Strict reconstruction instead starts from the caller-provided
    // cast, so a participant appearing later is not backfilled into the past.
    std::set<std::string> cast;
    if (initial_present != nullptr) {
        cast.insert(initial_present->begin(), initial_present->end());
    } else {
        for (const auto& event : events) {
            if (is_tell(event.predicate)) { continue;
            }
            for (const auto& participant : participants_of(event)) {
                cast.insert(participant);
            }
        }
    }

    // 3. Walk events; present set defaults to the whole cast; enter/leave override;
    //    physical witnesses (present ∪ this event's actor/participants) learn the location.
    store::PerceptionStateStore ps(conn_);
    // Task 5.1: when an adapter is present, also feed each event's witnesses into the
    // KnowledgeFrontier presence_log so does_X_know() reflects event perception. The
    // frontier records on the OCCURRED statement's engram (from evidence_json).
    std::unique_ptr<KnowledgeFrontier> frontier;
    if (adapter_) frontier = std::make_unique<KnowledgeFrontier>(*adapter_);
    persistence::TransactionGuard tx(conn_);  // own top-level tx (events already committed)
    if (persistence::detail::table_exists(db, "perception_state")) {
        sqlite3_stmt* clr_raw = nullptr;
        const char* clr_sql =
            "DELETE FROM perception_state "
            "WHERE tenant_id = ?1 "
            "  AND source_event_id IN ("
            "      SELECT statement_id FROM episodic_events WHERE tenant_id = ?1"
            "  )";
        if (sqlite3_prepare_v2(db, clr_sql, -1, &clr_raw, nullptr) != SQLITE_OK) {
            throw persistence::detail::make_sqlite_error(
                db, "PerceptionReconstructor clear stale perception_state prepare");
        }
        persistence::StmtHandle clr_h(clr_raw);
        persistence::detail::bind_sv(clr_h.get(), 1, tenant);
        if (sqlite3_step(clr_h.get()) != SQLITE_DONE) {
            throw persistence::detail::make_sqlite_error(
                db, "PerceptionReconstructor clear stale perception_state step");
        }
    }
    std::set<std::string> present(cast.begin(), cast.end());
    // Room-scoping (multi-room fix): track each agent's current room so that physical
    // and content events are only witnessed by agents co-located with the event.
    // An empty string means "unknown/legacy single-room" and matches any event room.
    std::map<std::string, std::string> agent_room;
    auto room_of = [&](const std::string& agent) -> std::string {
        auto found = agent_room.find(agent);
        return found != agent_room.end() ? found->second : std::string();
    };
    // Two empty strings (one party unknown) → treated as same scene (legacy compat).
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    auto same_scene = [&](const std::string& w_room, const std::string& ev_room) -> bool {
        return w_room.empty() || ev_room.empty() || w_room == ev_room;
    };
    // L1b: themes whose ACTUAL content has been revealed by an open/reveal. A label's
    // apparent reading (see/look) seeds the initial content-BELIEF, but once the
    // container is opened the truth is authoritative: a later see/look that merely
    // re-states the label must NOT be re-emitted as a content perception at a higher
    // position (the cabbage->hat->cabbage thrash that made latest_actual / the deepest
    // chain belief pick the label instead of the opened truth).
    std::set<std::string> revealed_themes;
    std::unordered_map<std::string, std::set<std::string>> reconstructed_by_engram;
    for (const auto& eng_id : all_episodic_engrams) {
        reconstructed_by_engram[eng_id];
    }
    auto track_reconstructed = [&](const std::string& evidence_json,
                                   const std::set<std::string>& perceived) {
        const std::string eng_id = engram_id_of(evidence_json);
        if (eng_id.empty()) {
            return;
        }
        auto& allowed = reconstructed_by_engram[eng_id];
        allowed.insert(perceived.begin(), perceived.end());
    };
    long long position = 0;
    for (const auto& ev : events) {
        const auto evp = participants_of(ev);
        std::set<std::string> witnesses(present.begin(), present.end());
        for (const auto& p : evp) witnesses.insert(p);  // actor/participants present at their event
        // Cognizers who perceived THIS event (for the frontier presence_log, 5.1).
        std::set<std::string> perceived_set;
        if (is_tell(ev.predicate)) {
            // Told channel: recipient(s) = participants minus the teller (index 0).
            // Write each recipient's perception_state regardless of physical presence.
            // A tell is neither a presence change nor a physical witnessing.
            if (!ev.location.empty()) {
                for (std::size_t i = 1; i < evp.size(); ++i) {
                    store::PerceptionStateRow row;
                    row.tenant_id = std::string(tenant); row.cognizer_id = evp[i];
                    row.theme_id = ev.theme;
                    row.state_dim = typed_dimensions ? "reported_location" : "location";
                    row.state_value = ev.location;
                    row.observed_at = ev.observed_at; row.position = position; row.source_event_id = ev.stmt_id;
                    ps.upsert(row);
                    perceived_set.insert(evp[i]);  // the recipient learns the told engram
                }
            }
            track_reconstructed(ev.evidence_json, perceived_set);
            record_frontier(frontier.get(), tenant, perceived_set, ev.evidence_json, ev.observed_at, conn_);
            ++position; continue;  // skip presence update and physical witness branch
        } else if (is_presence_change(ev.predicate)) {
            // Those present in the same scene at the moment of an enter/leave witnessed it.
            const std::string actor_room = room_of(evp.empty() ? std::string() : evp[0]);
            std::string ev_room;
            if (!ev.location.empty()) {
                ev_room = ev.location;
            } else if (!ev.theme.empty()) {
                ev_room = ev.theme;
            } else if (is_leave(ev.predicate)) {
                ev_room = actor_room;
            }
            for (const auto& witness : witnesses) {
                if (std::ranges::find(evp, witness) != evp.end() ||
                    same_scene(room_of(witness), ev_room)) {
                    perceived_set.insert(witness);
                }
            }
            if (is_leave(ev.predicate)) {
                for (const auto& who : evp) { present.erase(who); }   // gone AFTER this
                // Do NOT clear agent_room on leave — present.erase already drops them
                // as a witness candidate; a later re-enter will update agent_room.
            } else {
                for (const auto& who : evp) {
                    present.insert(who);          // here from now
                    if (!ev_room.empty()) {
                        agent_room[who] = ev_room;   // room entered
                    }
                }
            }
        } else if (is_content(ev.predicate)) {  // content event (see/look apparent; open/reveal actual)
            // Present witnesses (present ∪ actor/participants) learn the container's
            // content. Ordered BEFORE the physical-location branch so a see/open writes
            // state_dim="content", not "location". The see/open actor is present.
            //
            // L1b: an open/reveal exposes the TRUTH and marks the theme revealed; a
            // see/look is only the APPARENT label reading. Once the truth is out, a
            // later see/look that re-states the label is suppressed — it must NOT be
            // re-emitted as a content perception after the opened truth (no A→B→A
            // content thrash). An apparent reading BEFORE the open is unaffected (it
            // seeds the initial content-belief). reveal always emits.
            const bool reveal = is_reveal(ev.predicate);
            const bool suppressed = !reveal && revealed_themes.count(ev.theme) != 0;
            if (!ev.location.empty() && !suppressed) {
                // Room-scope: compute the event's room from the actor (first participant).
                const std::string ev_room = room_of(evp.empty() ? std::string() : evp[0]);
                for (const auto& w : witnesses) {
                    if (!same_scene(room_of(w), ev_room)) { continue; }  // witness in a different room
                    store::PerceptionStateRow row;
                    row.tenant_id = std::string(tenant); row.cognizer_id = w;
                    row.theme_id = ev.theme; row.state_dim = "content"; row.state_value = ev.location;
                    row.observed_at = ev.observed_at; row.position = position; row.source_event_id = ev.stmt_id;
                    ps.upsert(row);
                    perceived_set.insert(w);
                }
            }
            if (reveal) revealed_themes.insert(ev.theme);  // truth established for this theme
        } else if (is_close(ev.predicate)) {
            // Closing a container hides its contents but conveys no new state to
            // witnesses — write no perception (physical state change only). Present
            // cognizers in the same scene still witnessed the act.
            const std::string ev_room = room_of(evp.empty() ? std::string() : evp[0]);
            for (const auto& witness : witnesses) {
                if (std::ranges::find(evp, witness) != evp.end() ||
                    same_scene(room_of(witness), ev_room)) {
                    perceived_set.insert(witness);
                }
            }
        } else if (!ev.location.empty()) {  // physical location event
            // Room-scope: compute the event's room from the actor (first participant).
            const std::string ev_room = room_of(evp.empty() ? std::string() : evp[0]);
            for (const auto& w : witnesses) {
                if (!same_scene(room_of(w), ev_room)) { continue; }  // witness in a different room
                store::PerceptionStateRow row;
                row.tenant_id = std::string(tenant); row.cognizer_id = w;
                row.theme_id = ev.theme;
                row.state_dim = typed_dimensions ? "observed_location" : "location";
                row.state_value = ev.location;
                row.observed_at = ev.observed_at; row.position = position; row.source_event_id = ev.stmt_id;
                ps.upsert(row);
                perceived_set.insert(w);
            }
        }
        track_reconstructed(ev.evidence_json, perceived_set);
        record_frontier(frontier.get(), tenant, perceived_set, ev.evidence_json, ev.observed_at, conn_);
        ++position;
    }
    if (adapter_ != nullptr && !reconstructed_by_engram.empty() &&
        persistence::detail::table_exists(db, "cognizer_presence_log")) {
        const bool has_source_unit_meta =
            persistence::detail::table_exists(db, "source_unit_meta");
        const bool has_source_documents =
            persistence::detail::table_exists(db, "source_documents");
        auto is_source_turn_engram = [&](std::string_view engram_id) -> bool {
            if (has_source_unit_meta) {
                sqlite3_stmt* src_raw = nullptr;
                if (sqlite3_prepare_v2(
                        db,
                        "SELECT 1 FROM source_unit_meta "
                        "WHERE tenant_id = ?1 AND engram_ref = ?2 LIMIT 1",
                        -1, &src_raw, nullptr) != SQLITE_OK) {
                    throw persistence::detail::make_sqlite_error(
                        db, "PerceptionReconstructor source_unit_meta check prepare");
                }
                persistence::StmtHandle src_stmt(src_raw);
                persistence::detail::bind_sv(src_stmt.get(), 1, tenant);
                persistence::detail::bind_sv(src_stmt.get(), 2, engram_id);
                if (sqlite3_step(src_stmt.get()) == SQLITE_ROW) {
                    return true;
                }
            }
            if (has_source_documents) {
                sqlite3_stmt* doc_raw = nullptr;
                if (sqlite3_prepare_v2(
                        db,
                        "SELECT 1 FROM source_documents "
                        "WHERE tenant_id = ?1 AND engram_ref = ?2 LIMIT 1",
                        -1, &doc_raw, nullptr) != SQLITE_OK) {
                    throw persistence::detail::make_sqlite_error(
                        db, "PerceptionReconstructor source_documents check prepare");
                }
                persistence::StmtHandle doc_stmt(doc_raw);
                persistence::detail::bind_sv(doc_stmt.get(), 1, tenant);
                persistence::detail::bind_sv(doc_stmt.get(), 2, engram_id);
                if (sqlite3_step(doc_stmt.get()) == SQLITE_ROW) {
                    return true;
                }
            }
            return false;
        };

        const bool has_events_table = persistence::detail::table_exists(db, "events");
        const bool has_events_holder =
            has_events_table && persistence::detail::column_exists(db, "events", "holder_id");
        const bool has_events_aud =
            has_events_table && persistence::detail::column_exists(db, "events", "audience_json");
        const bool has_events_obs =
            has_events_table && persistence::detail::column_exists(db, "events", "observed_at");
        const bool has_events_created =
            has_events_table && persistence::detail::column_exists(db, "events", "created_at");
        const bool has_frontier_facts =
            persistence::detail::table_exists(db, "cognizer_frontier_facts");

        // Returns nullopt if uncorroborated; empty string if corroborated by an
        // undated source (preserve existing row timestamp); or the earliest
        // corroborating UTC timestamp across all independent non-episodic sources.
        auto earliest_non_episodic_corroboration_ts =
            [&](std::string_view cog_id,
                std::string_view engram_id) -> std::optional<std::string> {
            bool corroborated = false;
            bool has_undated = false;
            std::string earliest_ts;
            auto record_ts = [&](std::string_view timestamp) {
                corroborated = true;
                if (timestamp.empty() || !persistence::canonical_utc_timestamp_key(timestamp).has_value()) {
                    has_undated = true;
                    return;
                }
                if (earliest_ts.empty()) {
                    earliest_ts = std::string(timestamp);
                } else {
                    const auto cmp = persistence::try_compare_timestamps(timestamp, earliest_ts);
                    if (cmp.has_value() && *cmp < 0) {
                        earliest_ts = std::string(timestamp);
                    }
                }
            };

            if (has_events_holder || has_events_aud) {
                std::string ts_expr = "''";
                if (has_events_obs && has_events_created) {
                    ts_expr = "COALESCE(NULLIF(observed_at, ''), COALESCE(created_at, ''))";
                } else if (has_events_obs) {
                    ts_expr = "COALESCE(observed_at, '')";
                } else if (has_events_created) {
                    ts_expr = "COALESCE(created_at, '')";
                }
                const std::string ev_sql = std::string("SELECT ") +
                    (has_events_holder ? "COALESCE(holder_id, '')" : "''") + ", " +
                    (has_events_aud ? "COALESCE(audience_json, '')" : "''") + ", " +
                    ts_expr +
                    " FROM events WHERE tenant_id = ?1 AND engram_ref = ?2";
                sqlite3_stmt* ev_raw = nullptr;
                if (sqlite3_prepare_v2(db, ev_sql.c_str(), -1, &ev_raw, nullptr) != SQLITE_OK) {
                    throw persistence::detail::make_sqlite_error(
                        db, "PerceptionReconstructor events corroboration prepare");
                }
                persistence::StmtHandle ev_stmt(ev_raw);
                persistence::detail::bind_sv(ev_stmt.get(), 1, tenant);
                persistence::detail::bind_sv(ev_stmt.get(), 2, engram_id);
                while (sqlite3_step(ev_stmt.get()) == SQLITE_ROW) {
                    const std::string holder = persistence::detail::column_text_exact(ev_stmt.get(), 0);
                    const std::string aud = persistence::detail::column_text_exact(ev_stmt.get(), 1);
                    const std::string obs_ts = persistence::detail::column_text_exact(ev_stmt.get(), 2);
                    bool non_empty_aud = false;
                    const bool in_aud = json_array_contains_str(aud, cog_id, &non_empty_aud);
                    if (in_aud || (!non_empty_aud && holder == cog_id)) {
                        record_ts(obs_ts);
                    }
                }
            }

            if (persistence::detail::table_exists(db, "statements")) {
                std::string escaped;
                escaped.reserve(engram_id.size());
                for (const char chr : engram_id) {
                    if (chr == '\\' || chr == '%' || chr == '_') {
                        escaped.push_back('\\');
                    }
                    escaped.push_back(chr);
                }
                const std::string like_pattern = "%" + escaped + "%";
                const char* st_sql =
                    "SELECT COALESCE(holder_id, ''), COALESCE(subject_id, ''), "
                    "       COALESCE(evidence_json, '[]'), COALESCE(perceived_by_json, '[]'), "
                    "       COALESCE(NULLIF(observed_at, ''), COALESCE(created_at, '')) "
                    "FROM statements "
                    "WHERE tenant_id = ?1 "
                    "  AND LOWER(COALESCE(modality, '')) <> 'occurred' "
                    "  AND COALESCE(consolidation_state, '') <> 'forgotten' "
                    "  AND COALESCE(review_status, '') NOT IN ('rejected', 'pending_review') "
                    "  AND evidence_json LIKE ?2 ESCAPE '\\'";
                sqlite3_stmt* stmt_raw = nullptr;
                if (sqlite3_prepare_v2(db, st_sql, -1, &stmt_raw, nullptr) != SQLITE_OK) {
                    throw persistence::detail::make_sqlite_error(
                        db, "PerceptionReconstructor statement corroboration prepare");
                }
                persistence::StmtHandle stmt_handle(stmt_raw);
                persistence::detail::bind_sv(stmt_handle.get(), 1, tenant);
                persistence::detail::bind_sv(stmt_handle.get(), 2, like_pattern);
                while (sqlite3_step(stmt_handle.get()) == SQLITE_ROW) {
                    const std::string holder = persistence::detail::column_text_exact(stmt_handle.get(), 0);
                    const std::string subj = persistence::detail::column_text_exact(stmt_handle.get(), 1);
                    const std::string evidence = persistence::detail::column_text_exact(stmt_handle.get(), 2);
                    const std::string perceived_by = persistence::detail::column_text_exact(stmt_handle.get(), 3);
                    const std::string obs_ts = persistence::detail::column_text_exact(stmt_handle.get(), 4);
                    if (!evidence_mentions_engram(evidence, engram_id)) {
                        continue;
                    }
                    bool non_empty_pb = false;
                    const bool in_pb = json_array_contains_str(perceived_by, cog_id, &non_empty_pb);
                    if (in_pb || (!non_empty_pb && (holder == cog_id || subj == cog_id))) {
                        record_ts(obs_ts);
                    }
                }
            }

            if (has_frontier_facts) {
                sqlite3_stmt* ff_raw = nullptr;
                if (sqlite3_prepare_v2(
                        db,
                        "SELECT COALESCE(asserted_at, '') FROM cognizer_frontier_facts "
                        "WHERE tenant_id = ?1 AND cognizer_id = ?2 AND source_engram_id = ?3 "
                        "  AND fact_kind IN ('explicit_told', 'accessible_source', 'membership')",
                        -1, &ff_raw, nullptr) != SQLITE_OK) {
                    throw persistence::detail::make_sqlite_error(
                        db, "PerceptionReconstructor frontier facts corroboration prepare");
                }
                persistence::StmtHandle ff_stmt(ff_raw);
                persistence::detail::bind_sv(ff_stmt.get(), 1, tenant);
                persistence::detail::bind_sv(ff_stmt.get(), 2, cog_id);
                persistence::detail::bind_sv(ff_stmt.get(), 3, engram_id);
                while (sqlite3_step(ff_stmt.get()) == SQLITE_ROW) {
                    record_ts(persistence::detail::column_text_exact(ff_stmt.get(), 0));
                }
            }

            if (!corroborated) {
                return std::nullopt;
            }
            if (has_undated) {
                return std::string();
            }
            return earliest_ts;
        };

        sqlite3_stmt* sel_raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT id, cognizer_id, COALESCE(observed_at, '') FROM cognizer_presence_log "
                "WHERE tenant_id = ?1 AND engram_id = ?2",
                -1, &sel_raw, nullptr) != SQLITE_OK) {
            throw persistence::detail::make_sqlite_error(
                db, "PerceptionReconstructor stale witness select prepare");
        }
        persistence::StmtHandle sel_h(sel_raw);

        sqlite3_stmt* del_raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "DELETE FROM cognizer_presence_log WHERE tenant_id = ?1 AND id = ?2",
                -1, &del_raw, nullptr) != SQLITE_OK) {
            throw persistence::detail::make_sqlite_error(
                db, "PerceptionReconstructor stale witness delete prepare");
        }
        persistence::StmtHandle del_h(del_raw);

        sqlite3_stmt* upd_raw = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "UPDATE cognizer_presence_log SET observed_at = ?1 "
                "WHERE tenant_id = ?2 AND id = ?3",
                -1, &upd_raw, nullptr) != SQLITE_OK) {
            throw persistence::detail::make_sqlite_error(
                db, "PerceptionReconstructor stale witness update prepare");
        }
        persistence::StmtHandle upd_h(upd_raw);

        for (const auto& [eng_id, allowed_cognizers] : reconstructed_by_engram) {
            if (is_source_turn_engram(eng_id)) {
                continue;
            }
            sqlite3_reset(sel_h.get());
            sqlite3_clear_bindings(sel_h.get());
            persistence::detail::bind_sv(sel_h.get(), 1, tenant);
            persistence::detail::bind_sv(sel_h.get(), 2, eng_id);
            struct PresenceEntry {
                std::string id;
                std::string observed_at;
            };
            std::unordered_map<std::string, std::vector<PresenceEntry>> by_cog;
            int step_rc = SQLITE_OK;
            while ((step_rc = sqlite3_step(sel_h.get())) == SQLITE_ROW) {
                std::string row_id = persistence::detail::column_text_exact(sel_h.get(), 0);
                std::string cog_id = persistence::detail::column_text_exact(sel_h.get(), 1);
                std::string row_obs = persistence::detail::column_text_exact(sel_h.get(), 2);
                if (!allowed_cognizers.contains(cog_id)) {
                    by_cog[std::move(cog_id)].push_back({std::move(row_id), std::move(row_obs)});
                }
            }
            if (step_rc != SQLITE_DONE) {
                throw persistence::detail::make_sqlite_error(
                    db, "PerceptionReconstructor stale witness select step");
            }
            std::vector<std::string> stale_ids;
            std::vector<std::pair<std::string, std::string>> retime_rows;
            for (const auto& [cog_id, entries] : by_cog) {
                const auto corrob_ts = earliest_non_episodic_corroboration_ts(cog_id, eng_id);
                if (!corrob_ts.has_value()) {
                    for (const auto& entry : entries) {
                        stale_ids.push_back(entry.id);
                    }
                    continue;
                }
                if (corrob_ts->empty()) {
                    continue;
                }
                std::vector<std::string> earlier_ids;
                bool has_exact_corrob_ts = false;
                for (const auto& entry : entries) {
                    const auto cmp = entry.observed_at.empty()
                        ? std::nullopt
                        : persistence::try_compare_timestamps(entry.observed_at, *corrob_ts);
                    if (!cmp.has_value() || *cmp < 0) {
                        earlier_ids.push_back(entry.id);
                    } else if (*cmp == 0) {
                        has_exact_corrob_ts = true;
                    }
                }
                if (has_exact_corrob_ts) {
                    for (const auto& row_id : earlier_ids) {
                        stale_ids.push_back(row_id);
                    }
                } else if (!earlier_ids.empty()) {
                    retime_rows.emplace_back(earlier_ids[0], *corrob_ts);
                    for (std::size_t i = 1; i < earlier_ids.size(); ++i) {
                        stale_ids.push_back(earlier_ids[i]);
                    }
                }
            }
            for (const auto& [row_id, new_ts] : retime_rows) {
                sqlite3_reset(upd_h.get());
                sqlite3_clear_bindings(upd_h.get());
                persistence::detail::bind_sv(upd_h.get(), 1, new_ts);
                persistence::detail::bind_sv(upd_h.get(), 2, tenant);
                persistence::detail::bind_sv(upd_h.get(), 3, row_id);
                if (sqlite3_step(upd_h.get()) != SQLITE_DONE) {
                    throw persistence::detail::make_sqlite_error(
                        db, "PerceptionReconstructor stale witness update step");
                }
            }
            for (const auto& stale_id : stale_ids) {
                sqlite3_reset(del_h.get());
                sqlite3_clear_bindings(del_h.get());
                persistence::detail::bind_sv(del_h.get(), 1, tenant);
                persistence::detail::bind_sv(del_h.get(), 2, stale_id);
                if (sqlite3_step(del_h.get()) != SQLITE_DONE) {
                    throw persistence::detail::make_sqlite_error(
                        db, "PerceptionReconstructor stale witness delete step");
                }
            }
        }
    }
    tx.commit();  // TransactionGuard dtor rolls back unless committed (see episodic_extractor.cpp).
}
}  // namespace starling::cognizer
