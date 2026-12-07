#include "starling/tom/common_ground_subscriber.hpp"
#include "starling/tom/common_ground_writer.hpp"
#include "starling/neocortex/common_ground_container.hpp"

#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/schema/common_ground_scope.hpp"

#include <sqlite3.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace starling::tom {

using starling::persistence::detail::bind_sv;
using starling::persistence::detail::column_text_exact;
using starling::persistence::detail::make_sqlite_error;
using starling::persistence::StmtHandle;

namespace {
std::string col(sqlite3_stmt* h, int i) {
    return column_text_exact(h, i);
}

// Highest outbox sequence currently in bus_events (0 when empty).
int outbox_head(sqlite3* dbh) {
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(dbh, "SELECT COALESCE(MAX(outbox_sequence), 0) FROM bus_events",
                           -1, &raw, nullptr) != SQLITE_OK) {
        throw make_sqlite_error(dbh, "cg_subscriber: read outbox head prepare");
    }
    StmtHandle handle(raw);
    return sqlite3_step(handle.get()) == SQLITE_ROW ? sqlite3_column_int(handle.get(), 0) : 0;
}

std::optional<std::string> ref_from_parties_json(std::string_view parties_json) {
    const auto parties = schema::parse_common_ground_parties_json(parties_json);
    if (!parties || parties->size() < 2) return std::nullopt;
    return schema::common_ground_ref(*parties);
}

bool statement_witnessed_by_all_parties(std::string_view perceived_by_json,
                                        std::string_view consolidation_state,
                                        std::string_view review_status,
                                        const std::vector<std::string>& parties) {
    if (parties.size() < 2) return false;
    if (consolidation_state == "forgotten") return false;
    if (review_status == "rejected" || review_status == "pending_review") return false;
    const auto parsed = nlohmann::json::parse(
        perceived_by_json.empty() ? "[]" : perceived_by_json,
        nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_array() || parsed.empty()) return false;
    std::vector<std::string> witnesses;
    witnesses.reserve(parsed.size());
    for (const auto& item : parsed) {
        if (item.is_string()) witnesses.push_back(item.get<std::string>());
    }
    for (const auto& party : parties) {
        if (std::find(witnesses.begin(), witnesses.end(), party) == witnesses.end()) {
            return false;
        }
    }
    return true;
}
}  // namespace

int CommonGroundSubscriber::tick_one_batch(persistence::SqliteAdapter& adapter,
                                           persistence::Connection& conn,
                                           std::string_view now_iso,
                                           int batch_size) {
    sqlite3* db = conn.raw();
    // 1. read checkpoint
    int last_seq = 0;
    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db,
            "SELECT last_processed_outbox_sequence FROM common_ground_subscriber_checkpoint WHERE id=1",
            -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "cg_subscriber: read checkpoint prepare");
        StmtHandle h(raw);
        if (sqlite3_step(h.get()) == SQLITE_ROW) last_seq = sqlite3_column_int(h.get(), 0);
    }
    // 2. read statement.written / statement.superseded events after checkpoint
    //    (P3.a2:superseding 是 CommonGround 过时治理的主触发器,spec 09_tom §5)
    struct Ev { std::string stmt_id, tenant, type, payload; int seq; };
    std::vector<Ev> evs;
    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db,
            "SELECT primary_id, tenant_id, event_type, COALESCE(payload_json,''), "
            "outbox_sequence FROM bus_events "
            "WHERE outbox_sequence > ? AND event_type IN "
            "('statement.written','statement.superseded') "
            "ORDER BY outbox_sequence LIMIT ?", -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "cg_subscriber: read events prepare");
        StmtHandle h(raw);
        sqlite3_bind_int(h.get(), 1, last_seq);
        sqlite3_bind_int(h.get(), 2, batch_size);
        while (sqlite3_step(h.get()) == SQLITE_ROW)
            evs.push_back({col(h.get(), 0), col(h.get(), 1), col(h.get(), 2),
                           col(h.get(), 3), sqlite3_column_int(h.get(), 4)});
    }

    CommonGroundWriter writer(adapter);
    neocortex::CommonGroundContainer container(adapter);
    int max_seq = last_seq;
    std::vector<std::pair<std::string, std::string>> rebuilt;   // (tenant, cg_ref) 去重

    // 超时降级(T=24h)每批运行——时间驱动,与事件无关;受影响 pair 先收集
    // 再 sweep,容器随后统一重建。
    {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db,
            "SELECT tenant_id, parties_json FROM common_ground "
            "WHERE status='asserted_unack' AND created_at < ?",
            -1, &raw, nullptr) == SQLITE_OK) {
            StmtHandle h(raw);
            // cutoff 与 writer.sweep_timeout_downgrade 同口径(now-24h)。
            // 直接复用 writer 的扫描:先粗收集所有 asserted_unack 的 pair,
            // sweep 后只有真降级的行影响容器;多重建无害(幂等)。
            bind_sv(h.get(), 1, now_iso);   // created_at < now 的超集,sweep 内部再判 24h
            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                const std::string tenant = col(h.get(), 0);
                if (const auto ref = ref_from_parties_json(col(h.get(), 1)))
                    rebuilt.emplace_back(tenant, *ref);
            }
        }
        if (writer.sweep_timeout_downgrade(conn, now_iso) == 0) {
            rebuilt.clear();   // 没有任何降级,无需为此重建
        }
    }
    // Events of other types are ignored by design. Once the batch is not full no
    // statement.written/superseded event can remain, so the cursor may follow the outbox head.
    const bool idle = evs.empty() && rebuilt.empty();
    const int head_seq = (static_cast<int>(evs.size()) < batch_size) ? outbox_head(db) : last_seq;

    for (const auto& ev : evs) {
        max_seq = ev.seq;
        // ── superseding → SupersedeGround 联动(grounded 旧共识标记被取代)──
        if (ev.type == "statement.superseded") {
            std::string old_id, new_id;
            try {
                auto p = nlohmann::json::parse(ev.payload);
                old_id = p.value("old_stmt_id", "");
                new_id = p.value("new_stmt_id", "");
            } catch (...) {}
            if (old_id.empty() || new_id.empty()) continue;
            struct Hit { std::string cg_id, parties; };
            std::vector<Hit> hits;
            {
                sqlite3_stmt* raw = nullptr;
                if (sqlite3_prepare_v2(db,
                    "SELECT id, parties_json FROM common_ground "
                    "WHERE tenant_id=? AND statement_id=? AND status='grounded' "
                    "AND superseded_by IS NULL",
                    -1, &raw, nullptr) != SQLITE_OK)
                    throw make_sqlite_error(db, "cg_subscriber: superseded select");
                StmtHandle h(raw);
                bind_sv(h.get(), 1, ev.tenant);
                bind_sv(h.get(), 2, old_id);
                while (sqlite3_step(h.get()) == SQLITE_ROW)
                    hits.push_back({col(h.get(), 0), col(h.get(), 1)});
            }
            for (const auto& hit : hits) {
                writer.supersede_ground(conn, hit.cg_id, new_id, now_iso);
                if (const auto ref = ref_from_parties_json(hit.parties))
                    rebuilt.emplace_back(ev.tenant, *ref);
            }
            continue;
        }
        std::string holder, subject_id, predicate, hash, polarity, sp_json;
        std::string perceived_by_json, consolidation_state, review_status;
        {
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(db,
                "SELECT holder_id, subject_id, predicate, canonical_object_hash, polarity, "
                "       COALESCE(scope_parties_json,''), COALESCE(perceived_by_json,'[]'), "
                "       consolidation_state, review_status "
                "FROM statements WHERE id=? AND tenant_id=?",
                -1, &raw, nullptr) != SQLITE_OK)
                throw make_sqlite_error(db, "cg_subscriber: load statement prepare");
            StmtHandle h(raw);
            bind_sv(h.get(), 1, ev.stmt_id);
            bind_sv(h.get(), 2, ev.tenant);
            if (sqlite3_step(h.get()) != SQLITE_ROW) continue;
            holder = col(h.get(), 0); subject_id = col(h.get(), 1); predicate = col(h.get(), 2);
            hash = col(h.get(), 3); polarity = col(h.get(), 4); sp_json = col(h.get(), 5);
            perceived_by_json = col(h.get(), 6);
            consolidation_state = col(h.get(), 7);
            review_status = col(h.get(), 8);
        }
        std::vector<std::string> parties;
        if (const auto parsed = schema::parse_common_ground_parties_json(sp_json))
            parties = *parsed;
        if (parties.size() < 2) continue;
        if (!statement_witnessed_by_all_parties(
                perceived_by_json, consolidation_state, review_status, parties)) {
            continue;
        }

        struct Match { std::string cg_id, asserter, polarity, parties_json, pb_json, state, review; };
        std::vector<Match> matches;
        {
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(db,
                "SELECT cg.id, st.holder_id, st.polarity, cg.parties_json, "
                "       COALESCE(st.perceived_by_json,'[]'), st.consolidation_state, st.review_status "
                "FROM common_ground cg "
                "JOIN statements st ON st.id=cg.statement_id AND st.tenant_id=cg.tenant_id "
                "WHERE cg.tenant_id=? AND cg.status='asserted_unack' "
                "  AND st.subject_id=? AND st.predicate=? AND st.canonical_object_hash=?",
                -1, &raw, nullptr) != SQLITE_OK)
                throw make_sqlite_error(db, "cg_subscriber: match prepare");
            StmtHandle h(raw);
            bind_sv(h.get(), 1, ev.tenant);
            bind_sv(h.get(), 2, subject_id);
            bind_sv(h.get(), 3, predicate);
            bind_sv(h.get(), 4, hash);
            while (sqlite3_step(h.get()) == SQLITE_ROW)
                matches.push_back({col(h.get(), 0), col(h.get(), 1),
                                   col(h.get(), 2), col(h.get(), 3),
                                   col(h.get(), 4), col(h.get(), 5), col(h.get(), 6)});
        }

        bool handled = false;
        for (const auto& m : matches) {
            const auto match_parties =
                schema::parse_common_ground_parties_json(m.parties_json);
            if (!match_parties || *match_parties != parties) continue;
            if (!statement_witnessed_by_all_parties(m.pb_json, m.state, m.review, parties)) {
                continue;
            }
            if (m.asserter == holder) continue;            // 同一方不算确认/repair
            if (m.polarity == polarity) writer.acknowledge(conn, m.cg_id, holder, now_iso);  // #1/#3
            else                        writer.repair(conn, m.cg_id, holder, now_iso);        // 矛盾
            handled = true;
        }
        // 无另一方匹配 → 新命题入库。注：若仅自己先前断言过同命题（matches 全 asserter==holder），
        // 也走这里再 assert_——本期接受（重复 asserted_unack）；去重细则留后续。
        if (!handled) {
            writer.assert_(conn, ev.tenant, ev.stmt_id, parties, now_iso);
        }
        // #2 共同在场推定：仅对 perceived_by 覆盖 parties 且未遗忘/拒绝的 asserted_unack
        // 条目推进轮次，防止私密陈述通过共在场计数被错误 grounded。
        const std::string parties_js = schema::common_ground_parties_json(parties);
        {
            std::vector<std::string> scope_rows;
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(db,
                "SELECT cg.id, cg.parties_json, COALESCE(st.perceived_by_json,'[]'), "
                "       st.consolidation_state, st.review_status "
                "FROM common_ground cg "
                "JOIN statements st ON st.id=cg.statement_id AND st.tenant_id=cg.tenant_id "
                "WHERE cg.tenant_id=? AND cg.status='asserted_unack'",
                -1, &raw, nullptr) != SQLITE_OK)
                throw make_sqlite_error(db, "cg_subscriber: select rounds scope prepare");
            StmtHandle h(raw);
            bind_sv(h.get(), 1, ev.tenant);
            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                const auto row_parties =
                    schema::parse_common_ground_parties_json(col(h.get(), 1));
                if (row_parties && *row_parties == parties &&
                    statement_witnessed_by_all_parties(
                        col(h.get(), 2), col(h.get(), 3), col(h.get(), 4), parties)) {
                    scope_rows.push_back(col(h.get(), 0));
                }
            }

            for (const auto& id : scope_rows) {
                sqlite3_stmt* update_raw = nullptr;
                if (sqlite3_prepare_v2(db,
                    "UPDATE common_ground "
                    "SET rounds_since_assert=rounds_since_assert+1, parties_json=? "
                    "WHERE id=? AND tenant_id=? AND status='asserted_unack'",
                    -1, &update_raw, nullptr) != SQLITE_OK)
                    throw make_sqlite_error(db, "cg_subscriber: bump rounds prepare");
                StmtHandle update(update_raw);
                bind_sv(update.get(), 1, parties_js);
                bind_sv(update.get(), 2, id);
                bind_sv(update.get(), 3, ev.tenant);
                if (sqlite3_step(update.get()) != SQLITE_DONE)
                    throw make_sqlite_error(db, "cg_subscriber: bump rounds step");
            }
        }
        {
            // 达 N=3 → grounded（co-presence），逐条 acknowledge 前核对 statement witness 与状态。
            std::vector<std::string> due;
            sqlite3_stmt* raw = nullptr;
            if (sqlite3_prepare_v2(db,
                "SELECT cg.id, COALESCE(st.perceived_by_json,'[]'), "
                "       st.consolidation_state, st.review_status "
                "FROM common_ground cg "
                "JOIN statements st ON st.id=cg.statement_id AND st.tenant_id=cg.tenant_id "
                "WHERE cg.tenant_id=? AND cg.status='asserted_unack' "
                "  AND cg.parties_json=? AND cg.rounds_since_assert >= 3",
                -1, &raw, nullptr) != SQLITE_OK)
                throw make_sqlite_error(db, "cg_subscriber: copresence select prepare");
            StmtHandle h(raw);
            bind_sv(h.get(), 1, ev.tenant);
            bind_sv(h.get(), 2, parties_js);
            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                if (statement_witnessed_by_all_parties(
                        col(h.get(), 1), col(h.get(), 2), col(h.get(), 3), parties)) {
                    due.push_back(col(h.get(), 0));
                }
            }
            for (const auto& id : due) writer.acknowledge(conn, id, "copresence", now_iso);
        }
        rebuilt.emplace_back(ev.tenant, schema::common_ground_ref(parties));
    }

    // 3. rebuild affected containers（去重）
    std::sort(rebuilt.begin(), rebuilt.end());
    rebuilt.erase(std::unique(rebuilt.begin(), rebuilt.end()), rebuilt.end());
    for (const auto& [tenant, ref] : rebuilt) container.rebuild(conn, tenant, ref, now_iso);

    // 4. advance checkpoint: to the last event read, or to the outbox head when none can remain
    const int next_seq = std::max(max_seq, head_seq);
    if (!idle || next_seq > last_seq) {
        sqlite3_stmt* raw = nullptr;
        if (sqlite3_prepare_v2(db,
            "UPDATE common_ground_subscriber_checkpoint SET last_processed_outbox_sequence=?, last_updated_at=? WHERE id=1",
            -1, &raw, nullptr) != SQLITE_OK)
            throw make_sqlite_error(db, "cg_subscriber: advance checkpoint prepare");
        StmtHandle h(raw);
        sqlite3_bind_int(h.get(), 1, next_seq);
        bind_sv(h.get(), 2, now_iso);
        if (sqlite3_step(h.get()) != SQLITE_DONE)
            throw make_sqlite_error(db, "cg_subscriber: advance checkpoint step");
    }
    return static_cast<int>(evs.size());
}

}  // namespace starling::tom
