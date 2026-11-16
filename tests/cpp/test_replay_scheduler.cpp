#include "starling/replay/replay_scheduler.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include <gtest/gtest.h>
#include <sqlite3.h>
#include <string>
#include <vector>

using namespace starling::replay;
using starling::persistence::SqliteAdapter;

namespace {

// ── Seed helpers ────────────────────────────────────────────────────────────

void seed_volatile(sqlite3* db, const std::string& id,
                   const std::string& created_at,
                   double salience = 0.8,
                   int replay_count = 0,
                   const std::string& provenance = "user_input",
                   const std::string& tenant = "default") {
    std::string sql =
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,"
        "subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,"
        "confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,consolidation_state,review_status,replay_count,"
        "created_at,updated_at) VALUES('" + id + "','" + tenant + "','alice','first_person',"
        "'cognizer','bob','knows','str','x','" + std::string(64,'a') + "','v1',"
        "'assumes','pos',0.9,'2025-01-01T00:00:00Z'," + std::to_string(salience) +
        ",'{}',0.0,'" + created_at + "','" + provenance + "',"
        "'volatile','approved'," + std::to_string(replay_count) +
        ",'" + created_at + "','" + created_at + "')";
    sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
}

void seed_consolidated(sqlite3* db, const std::string& id,
                       const std::string& last_accessed,
                       double salience = 0.0,
                       const std::string& tenant = "default") {
    std::string sql =
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,"
        "subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,"
        "confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,consolidation_state,review_status,replay_count,"
        "created_at,updated_at) VALUES('" + id + "','" + tenant + "','alice','first_person',"
        "'cognizer','bob','knows','str','x','" + std::string(64,'a') + "','v1',"
        "'assumes','pos',0.9,'2025-01-01T00:00:00Z'," + std::to_string(salience) +
        ",'{}',0.0,'" + last_accessed + "','user_input',"
        "'consolidated','approved',0,"
        "'2025-01-01T00:00:00Z','2025-01-01T00:00:00Z')";
    sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
}

int icol(sqlite3* db, const std::string& q) {
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db, q.c_str(), -1, &s, nullptr);
    sqlite3_step(s);
    int v = sqlite3_column_int(s, 0);
    sqlite3_finalize(s);
    return v;
}

std::string scol(sqlite3* db, const std::string& q) {
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db, q.c_str(), -1, &s, nullptr);
    sqlite3_step(s);
    std::string v;
    const auto* t = sqlite3_column_text(s, 0);
    if (t) v = reinterpret_cast<const char*>(t);
    sqlite3_finalize(s);
    return v;
}

}  // namespace

// ── Test 1: enforce_oscillation_guard → replay_count=5 becomes consolidated+pending_review ──

TEST(ReplayScheduler, OscillationGuard_HighReplayCount_Forced) {
    auto a = SqliteAdapter::open(":memory:");
    auto& c = a->connection();
    // Seed a VOLATILE stmt with replay_count=5
    seed_volatile(c.raw(), "stmt1", "2026-05-01T00:00:00Z", 0.8, 5);

    ReplayScheduler sched(*a);
    const int count = sched.enforce_oscillation_guard(c);
    EXPECT_EQ(count, 1);

    EXPECT_EQ(scol(c.raw(),
        "SELECT consolidation_state FROM statements WHERE id='stmt1'"),
        "consolidated");
    EXPECT_EQ(scol(c.raw(),
        "SELECT review_status FROM statements WHERE id='stmt1'"),
        "pending_review");
    EXPECT_EQ(icol(c.raw(),
        "SELECT COUNT(*) FROM bus_events "
        "WHERE event_type='statement.consolidation_forced' AND primary_id='stmt1'"),
        1);
}

// ── Test 2: enforce_oscillation_guard → replay_count=4 → unchanged ──

TEST(ReplayScheduler, OscillationGuard_LowReplayCount_Unchanged) {
    auto a = SqliteAdapter::open(":memory:");
    auto& c = a->connection();
    seed_volatile(c.raw(), "stmt2", "2026-05-01T00:00:00Z", 0.8, 4);

    ReplayScheduler sched(*a);
    const int count = sched.enforce_oscillation_guard(c);
    EXPECT_EQ(count, 0);

    EXPECT_EQ(scol(c.raw(),
        "SELECT consolidation_state FROM statements WHERE id='stmt2'"),
        "volatile");
    EXPECT_EQ(icol(c.raw(),
        "SELECT COUNT(*) FROM bus_events "
        "WHERE event_type='statement.consolidation_forced'"),
        0);
}

// ── Test 3: sweep_volatile_ttl → old stmt archived, recent unchanged ──

TEST(ReplayScheduler, SweepVolatileTTL_OldArchived_RecentUnchanged) {
    auto a = SqliteAdapter::open(":memory:");
    auto& c = a->connection();

    // created_at 8 days before now=2026-05-27。salience 0.4 < θ_buffer 0.6,
    // 不在 Affect Buffer(P3.a3 起高 salience 成员豁免 TTL,见下一测试)。
    seed_volatile(c.raw(), "old_stmt", "2026-05-19T00:00:00Z", 0.4, 0);
    // created_at 2 days before now
    seed_volatile(c.raw(), "new_stmt", "2026-05-25T00:00:00Z", 0.4, 0);

    ReplayScheduler sched(*a);
    const int count = sched.sweep_volatile_ttl(c, "2026-05-27T00:00:00Z");
    EXPECT_EQ(count, 1);

    EXPECT_EQ(scol(c.raw(),
        "SELECT consolidation_state FROM statements WHERE id='old_stmt'"),
        "archived");
    EXPECT_EQ(scol(c.raw(),
        "SELECT consolidation_state FROM statements WHERE id='new_stmt'"),
        "volatile");
    EXPECT_EQ(icol(c.raw(),
        "SELECT COUNT(*) FROM bus_events "
        "WHERE event_type='statement.archived' AND primary_id='old_stmt'"),
        1);
    EXPECT_EQ(icol(c.raw(),
        "SELECT COUNT(*) FROM bus_events "
        "WHERE event_type='statement.archived' AND primary_id='new_stmt'"),
        0);
}

// ── P3.a3: Affect Buffer 成员豁免 TTL(spec 10_replay "AND not in Affect
// Buffer")——高 salience 超期 volatile 不被兜底归档,留给 Replay 优先采样。──

TEST(ReplayScheduler, SweepVolatileTTL_AffectBufferMemberExempt) {
    auto a = SqliteAdapter::open(":memory:");
    auto& c = a->connection();

    // 两条都超期 8 天:hot(0.9 ≥ θ 0.6)在 buffer → 豁免;dull(0.3)归档。
    seed_volatile(c.raw(), "hot_stmt",  "2026-05-19T00:00:00Z", 0.9, 0);
    seed_volatile(c.raw(), "dull_stmt", "2026-05-19T00:00:00Z", 0.3, 0);

    ReplayScheduler sched(*a);
    const int count = sched.sweep_volatile_ttl(c, "2026-05-27T00:00:00Z");
    EXPECT_EQ(count, 1);
    EXPECT_EQ(scol(c.raw(),
        "SELECT consolidation_state FROM statements WHERE id='hot_stmt'"),
        "volatile");
    EXPECT_EQ(scol(c.raw(),
        "SELECT consolidation_state FROM statements WHERE id='dull_stmt'"),
        "archived");
}

// ── Test 4: tick_online counter increments, sampling on 3rd call ──

TEST(ReplayScheduler, TickOnline_SamplingOnThirdCall) {
    auto a = SqliteAdapter::open(":memory:");
    auto& c = a->connection();

    // Seed 3 volatile stmts so sampling has material
    seed_volatile(c.raw(), "v1", "2026-05-27T00:00:00Z", 0.9, 0);
    seed_volatile(c.raw(), "v2", "2026-05-27T00:00:00Z", 0.8, 0);
    seed_volatile(c.raw(), "v3", "2026-05-27T00:00:00Z", 0.7, 0);

    ReplayScheduler sched(*a);

    // Call 1: counter=1, no sampling
    auto stats1 = sched.tick_online(c, "2026-05-27T10:00:00Z");
    EXPECT_EQ(stats1.sampled, 0);
    EXPECT_TRUE(stats1.replay_batch_id.empty());
    EXPECT_EQ(icol(c.raw(),
        "SELECT online_trigger_counter FROM replay_scheduler_state WHERE id=1"),
        1);

    // Call 2: counter=2, no sampling
    auto stats2 = sched.tick_online(c, "2026-05-27T10:00:01Z");
    EXPECT_EQ(stats2.sampled, 0);
    EXPECT_EQ(icol(c.raw(),
        "SELECT online_trigger_counter FROM replay_scheduler_state WHERE id=1"),
        2);

    // Call 3: counter reaches 3, sampling runs, counter resets to 0
    auto stats3 = sched.tick_online(c, "2026-05-27T10:00:02Z");
    EXPECT_GT(stats3.sampled, 0);
    EXPECT_FALSE(stats3.replay_batch_id.empty());
    EXPECT_EQ(icol(c.raw(),
        "SELECT online_trigger_counter FROM replay_scheduler_state WHERE id=1"),
        0);
    // A replay_ledger row should have been written
    EXPECT_EQ(icol(c.raw(),
        "SELECT COUNT(*) FROM replay_ledger WHERE mode='online'"),
        1);
}

// ── 账本租户归属(迁移 0036):单租户批次记租户,跨租户批次记 NULL ──

std::string ledger_tenant(sqlite3* db, const std::string& batch_id) {
    sqlite3_stmt* s = nullptr;
    const std::string q = "SELECT COALESCE(tenant_id,'<NULL>') FROM replay_ledger "
                          "WHERE replay_batch_id='" + batch_id + "'";
    sqlite3_prepare_v2(db, q.c_str(), -1, &s, nullptr);
    std::string out = "<missing>";
    if (sqlite3_step(s) == SQLITE_ROW) {
        out = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
    }
    sqlite3_finalize(s);
    return out;
}

TEST(ReplayScheduler, LedgerRecordsTenantForSingleTenantBatch) {
    auto a = SqliteAdapter::open(":memory:");
    auto& c = a->connection();
    seed_volatile(c.raw(), "t1", "2026-05-27T00:00:00Z", 0.9, 0, "user_input", "acme");
    seed_volatile(c.raw(), "t2", "2026-05-27T00:00:00Z", 0.8, 0, "user_input", "acme");
    ReplayScheduler sched(*a);

    sched.tick_online(c, "2026-05-27T10:00:00Z");
    sched.tick_online(c, "2026-05-27T10:00:01Z");
    const auto stats = sched.tick_online(c, "2026-05-27T10:00:02Z");

    ASSERT_FALSE(stats.replay_batch_id.empty());
    EXPECT_EQ(ledger_tenant(c.raw(), stats.replay_batch_id), "acme");
}

TEST(ReplayScheduler, LedgerTenantIsNullWhenBatchSpansTenants) {
    auto a = SqliteAdapter::open(":memory:");
    auto& c = a->connection();
    seed_volatile(c.raw(), "t1", "2026-05-27T00:00:00Z", 0.9, 0, "user_input", "acme");
    seed_volatile(c.raw(), "t2", "2026-05-27T00:00:00Z", 0.9, 0, "user_input", "other");
    ReplayScheduler sched(*a);

    sched.tick_online(c, "2026-05-27T10:00:00Z");
    sched.tick_online(c, "2026-05-27T10:00:01Z");
    const auto stats = sched.tick_online(c, "2026-05-27T10:00:02Z");

    ASSERT_FALSE(stats.replay_batch_id.empty());
    // 一个批次无法归属单个租户 → NULL,而不是随便挑一个。
    EXPECT_EQ(ledger_tenant(c.raw(), stats.replay_batch_id), "<NULL>");
}

// ── Test 5: run_decay → consolidated old/low-salience stmt archived + event emitted ──
//           + duplicate candidate id only archived once

TEST(ReplayScheduler, RunDecay_ArchivesOldConsolidated) {
    auto a = SqliteAdapter::open(":memory:");
    auto& c = a->connection();

    seed_consolidated(c.raw(), "old_cons", "2025-01-01T00:00:00Z", 0.0);

    ReplayScheduler sched(*a);
    // Pass duplicate id to test deduplication
    const int archived = sched.run_decay(c, {{"default", "old_cons"},
                                              {"default", "old_cons"}},
                                          "2026-05-27T00:00:00Z");
    EXPECT_EQ(archived, 1);

    EXPECT_EQ(scol(c.raw(),
        "SELECT consolidation_state FROM statements WHERE id='old_cons'"),
        "archived");
    // statement.archived event emitted exactly once
    EXPECT_EQ(icol(c.raw(),
        "SELECT COUNT(*) FROM bus_events "
        "WHERE event_type='statement.archived' AND primary_id='old_cons'"),
        1);
}

TEST(ReplayScheduler, RunDecayIsTenantScopedForSharedStmtId) {
    auto a = SqliteAdapter::open(":memory:");
    auto& c = a->connection();

    seed_consolidated(c.raw(), "shared", "2025-01-01T00:00:00Z", 0.0, "tenant-a");
    seed_consolidated(c.raw(), "shared", "2025-01-01T00:00:00Z", 0.0, "tenant-b");

    ReplayScheduler sched(*a);
    const int archived = sched.run_decay(c, {{"tenant-a", "shared"}},
                                         "2026-05-27T00:00:00Z");
    EXPECT_EQ(archived, 1);
    EXPECT_EQ(icol(c.raw(),
        "SELECT COUNT(*) FROM statements WHERE id='shared' AND tenant_id='tenant-a' "
        "AND consolidation_state='archived'"), 1);
    EXPECT_EQ(scol(c.raw(),
        "SELECT consolidation_state FROM statements WHERE id='shared' "
        "AND tenant_id='tenant-b'"), "consolidated");
    EXPECT_EQ(icol(c.raw(),
        "SELECT COUNT(*) FROM bus_events WHERE event_type='statement.archived' "
        "AND primary_id='shared'"), 1);
}

// ── Test 6: run_idle writes a replay_ledger row with mode='idle' ──

TEST(ReplayScheduler, RunIdle_WritesLedger) {
    auto a = SqliteAdapter::open(":memory:");
    auto& c = a->connection();

    seed_volatile(c.raw(), "vi1", "2026-05-27T00:00:00Z", 0.9, 0);

    ReplayScheduler sched(*a);
    auto stats = sched.run_idle(c, "2026-05-27T10:00:00Z");
    EXPECT_GT(stats.sampled, 0);
    EXPECT_EQ(icol(c.raw(),
        "SELECT COUNT(*) FROM replay_ledger WHERE mode='idle'"),
        1);
}

TEST(ReplayScheduler, RunIdleCompressesMixedTenantBatch) {
    auto a = SqliteAdapter::open(":memory:");
    auto& c = a->connection();

    seed_volatile(c.raw(), "vi-a", "2026-05-27T00:00:00Z", 0.9, 0,
                  "user_input", "tenant-a");
    seed_volatile(c.raw(), "vi-b", "2026-05-27T00:00:00Z", 0.8, 0,
                  "user_input", "tenant-b");

    ReplayScheduler sched(*a);
    auto stats = sched.run_idle(c, "2026-05-27T10:00:00Z");

    EXPECT_EQ(stats.sampled, 2);
    EXPECT_EQ(stats.compressed, 2);
    EXPECT_EQ(icol(c.raw(),
        "SELECT COUNT(*) FROM statements WHERE consolidation_state='consolidated'"),
        2);
    EXPECT_EQ(icol(c.raw(),
        "SELECT COUNT(*) FROM bus_events WHERE event_type='statement.derived'"),
        2);
}





TEST(ReplayScheduler, M3RealCompressionPreservesDecileCoverageAcrossRestarts) {
    auto adapter=SqliteAdapter::open(":memory:");
    auto& conn=adapter->connection();
    conn.exec("BEGIN");
    for(int i=0;i<1000;++i)
        seed_volatile(conn.raw(),"m3-"+std::to_string(i),"2026-05-27T00:00:00Z",0.0144);
    conn.exec("COMMIT");
    for(int pass=0;pass<60;++pass) {
        ReplayScheduler scheduler(*adapter); // cursor must survive object recreation
        const auto stats=scheduler.run_batch(conn,3,"2026-05-27T12:00:00Z");
        ASSERT_EQ(stats.compressed,3);
        EXPECT_EQ(icol(conn.raw(),"SELECT count(*) FROM statements WHERE consolidation_state='volatile' AND last_replayed IS NOT NULL"),0);
    }
    double sum=0,diff=0;
    std::vector<int> counts;
    for(int bucket=0;bucket<10;++bucket) {
        const int count=icol(conn.raw(),"SELECT count(*) FROM statements WHERE consolidation_state='consolidated' "
            "AND CAST(substr(id,4) AS INTEGER)/100="+std::to_string(bucket));
        counts.push_back(count);sum+=count;
        EXPECT_GT(count,0) << bucket;
    }
    for(int a:counts) for(int b:counts) diff+=std::abs(a-b);
    EXPECT_LT(diff/(20*sum),0.05);
}
TEST(ReplayScheduler, M3ConfigurationAndCooldownFailClosed) {
    auto adapter=SqliteAdapter::open(":memory:");
    EXPECT_THROW(ReplayScheduler(*adapter,ReplaySamplingConfig{0}),std::invalid_argument);
    seed_volatile(adapter->connection().raw(),"cool","2026-05-27T00:00:00Z",0.0144);
    adapter->connection().exec("UPDATE statements SET last_replayed='2026-05-27T12:00:00Z'");
    ReplayScheduler scheduler(*adapter);
    EXPECT_EQ(scheduler.run_batch(adapter->connection(),3,"2026-05-27T12:01:00Z").sampled,0);
}

TEST(ReplayScheduler, M3PriorityImprovesSalienceWithoutChangingDecileQuota) {
    std::vector<int> high;
    for(bool priority:{false,true}) {
        auto adapter=SqliteAdapter::open(":memory:");
        auto& conn=adapter->connection();
        conn.exec("BEGIN");
        for(int i=0;i<1000;++i)
            seed_volatile(conn.raw(),"prio-"+std::to_string(i),"2026-05-27T00:00:00Z",
                i%100<10?1.0:0.0144);
        conn.exec("COMMIT");
        ReplayScheduler scheduler(*adapter,ReplaySamplingConfig{10,priority,20261115});
        ASSERT_EQ(scheduler.run_batch(conn,200,"2026-05-27T12:00:00Z").compressed,200);
        high.push_back(icol(conn.raw(),"SELECT count(*) FROM statements WHERE "
            "consolidation_state='consolidated' AND CAST(substr(id,6) AS INTEGER)%100<10"));
        for(int bucket=0;bucket<10;++bucket)
            EXPECT_EQ(icol(conn.raw(),"SELECT count(*) FROM statements WHERE consolidation_state='consolidated' "
                "AND CAST(substr(id,6) AS INTEGER)/100="+std::to_string(bucket)),20);
    }
    EXPECT_GT(high[1],high[0]);
}
