// test_commitment_pending.cpp -- P2.e CommitmentEngine.pending
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/prospective/commitment_engine.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/tom/mentalizing.hpp"
#include <gtest/gtest.h>
#include <sqlite3.h>
#include <string>

using starling::persistence::Connection;
using starling::persistence::SqliteAdapter;
using starling::prospective::CommitmentEngine;
using starling::prospective::CommitmentView;

namespace {
void seed_commit_stmt(sqlite3* db, const std::string& id, const std::string& obj) {
    std::string s =
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,subject_kind,"
        "subject_id,predicate,object_kind,object_value,canonical_object_hash,"
        "canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
        "affect_json,activation,last_accessed,provenance,consolidation_state,review_status,"
        "created_at,updated_at) VALUES('" + id + "','default','alice','first_person','cognizer',"
        "'bob','owes','str','" + obj + "','" + std::string(64,'a') + "','v1','commits','pos',"
        "0.9,'2026-06-01T09:00:00Z',0.5,'{}',0.0,'2026-06-01T09:00:00Z','user_input',"
        "'consolidated','approved','2026-06-01T09:00:00Z','2026-06-01T09:00:00Z')";
    sqlite3_exec(db, s.c_str(), nullptr, nullptr, nullptr);
}
void seed_fired_trigger(sqlite3* db, const std::string& cid) {
    std::string s = "INSERT INTO commitment_triggers(id,commitment_stmt_id,tenant_id,kind,"
        "spec_json,status,created_at) VALUES('t-" + cid + "','" + cid +
        "','default','time','{}','fired','2026-06-01T09:00:00Z')";
    sqlite3_exec(db, s.c_str(), nullptr, nullptr, nullptr);
}
}  // namespace

TEST(CommitmentPending, ActiveTowardInterlocutorWithFired) {
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    seed_commit_stmt(db, "c1", "design doc");
    CommitmentEngine ce(*adapter);
    ce.create_from_statement(conn, "c1", "default", "2026-06-01T08:00:00Z", "2026-06-01T07:00:00Z");
    seed_fired_trigger(db, "c1");

    auto rows = ce.pending(conn, "default", "alice", "bob");
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].stmt_id, "c1");
    EXPECT_EQ(rows[0].state, "ACTIVE");
    EXPECT_TRUE(rows[0].fired);
    EXPECT_EQ(rows[0].object_value, "design doc");
    EXPECT_EQ(rows[0].subject_id, "bob");
}

TEST(CommitmentPending, InterlocutorFilterExcludesOthers) {
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    seed_commit_stmt(db, "c1", "design doc");   // subject_id='bob'
    CommitmentEngine ce(*adapter);
    ce.create_from_statement(conn, "c1", "default", "", "2026-06-01T07:00:00Z");
    auto rows = ce.pending(conn, "default", "alice", "carol");  // does not match bob
    EXPECT_TRUE(rows.empty());
}

TEST(CommitmentPending, NegativePolarityAndFiredAtAndTransitionHistory) {
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    seed_commit_stmt(db, "c-neg", "leak secrets");
    sqlite3_exec(db, "UPDATE statements SET polarity='neg' WHERE id='c-neg'", nullptr, nullptr, nullptr);

    CommitmentEngine ce(*adapter);
    ce.create_from_statement(conn, "c-neg", "default", "2026-06-02T00:00:00Z", "2026-06-01T07:00:00Z");
    sqlite3_exec(db,
        "INSERT INTO commitment_triggers(id,commitment_stmt_id,tenant_id,kind,spec_json,status,fired_at,created_at) "
        "VALUES('t-neg','c-neg','default','time','{}','fired','2026-06-01T12:00:00Z','2026-06-01T07:00:00Z')",
        nullptr, nullptr, nullptr);
    ASSERT_TRUE(ce.fulfill(conn, "c-neg", "default", "2026-06-05T00:00:00Z"));

    const auto before_fire = ce.pending(conn, "default", "alice", "bob", "2026-06-01T10:00:00Z");
    ASSERT_EQ(before_fire.size(), 1u);
    EXPECT_EQ(before_fire[0].polarity, "neg");
    EXPECT_FALSE(before_fire[0].fired);

    const auto after_fire = ce.pending(conn, "default", "alice", "bob", "2026-06-02T00:00:00Z");
    ASSERT_EQ(after_fire.size(), 1u);
    EXPECT_EQ(after_fire[0].polarity, "neg");
    EXPECT_TRUE(after_fire[0].fired);

    EXPECT_TRUE(ce.pending(conn, "default", "alice", "bob", "2026-06-06T00:00:00Z").empty());
}

TEST(CommitmentPending, ReactivationHistoricalDeadlineAndPre42NullFiredNonTimeTrigger) {
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    seed_commit_stmt(db, "c-react", "ship release");
    seed_commit_stmt(db, "c-nontime", "wait on event");
    CommitmentEngine ce(*adapter);

    // P2 #6: Day 1 create(d1) -> Day 3 break -> Day 4 re-create(d2) -> Day 5 active with d2;
    // historical deadline queries see d1 on Day 2 and d2 on Day 4+.
    ce.create_from_statement(conn, "c-react", "default", "2026-06-10T00:00:00Z", "2026-06-01T00:00:00Z");
    ce.on_deadline_expired(conn, "c-react", "default", "2026-06-03T00:00:00Z");
    EXPECT_TRUE(ce.pending(conn, "default", "alice", "bob", "2026-06-03T12:00:00Z").empty());

    ce.create_from_statement(conn, "c-react", "default", "2026-06-20T00:00:00Z", "2026-06-04T00:00:00Z");
    const auto d2 = ce.pending(conn, "default", "alice", "bob", "2026-06-02T00:00:00Z");
    ASSERT_EQ(d2.size(), 1u);
    EXPECT_EQ(d2[0].deadline, "2026-06-10T00:00:00Z");
    const auto d5 = ce.pending(conn, "default", "alice", "bob", "2026-06-05T00:00:00Z");
    ASSERT_EQ(d5.size(), 1u);
    EXPECT_EQ(d5[0].state, "ACTIVE");
    EXPECT_EQ(d5[0].deadline, "2026-06-20T00:00:00Z");

    // P2 #7: Pre-42 fired non-time trigger with fired_at IS NULL must NOT backdate to created_at on pending(as_of).
    ce.create_from_statement(conn, "c-nontime", "default", "2026-06-25T00:00:00Z", "2026-06-01T00:00:00Z");
    sqlite3_exec(db,
        "INSERT INTO commitment_triggers(id,commitment_stmt_id,tenant_id,kind,spec_json,status,fired_at,created_at) "
        "VALUES('tr-pre42-event','c-nontime','default','event','{}','fired',NULL,'2026-06-01T00:00:00Z')",
        nullptr, nullptr, nullptr);
    const auto rows = ce.pending(conn, "default", "alice", "bob", "2026-06-05T00:00:00Z");
    bool saw_nontime = false;
    for (const auto& r : rows) {
        if (r.stmt_id == "c-nontime") {
            saw_nontime = true;
            EXPECT_FALSE(r.fired);
        }
    }
    EXPECT_TRUE(saw_nontime);
}

TEST(CommitmentPending, LegacyRowSeedsTransitionsAndRenegotiateRejectsTerminalTarget) {
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    CommitmentEngine ce(*adapter);

    // 1. P2 #1a: Legacy commitments row (created before commitment_transitions existed) that transitions
    //    Day 1 create -> Day 3 break -> Day 4 reactivate must preserve Day 2/3.5/5 history!
    seed_commit_stmt(db, "c-v41-brk", "v41 legacy task");
    sqlite3_exec(db,
        "INSERT INTO commitments(stmt_id,tenant_id,deadline,state,broken_count,created_at,updated_at) VALUES"
        "('c-v41-brk','default','2026-06-10T00:00:00Z','ACTIVE',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');",
        nullptr, nullptr, nullptr);
    ce.on_deadline_expired(conn, "c-v41-brk", "default", "2026-06-03T00:00:00Z");
    ce.create_from_statement(conn, "c-v41-brk", "default", "2026-06-20T00:00:00Z", "2026-06-04T00:00:00Z");

    EXPECT_EQ(ce.pending(conn, "default", "alice", "bob", "2026-06-02T00:00:00Z").size(), 1u);
    EXPECT_TRUE(ce.pending(conn, "default", "alice", "bob", "2026-06-03T12:00:00Z").empty());
    EXPECT_EQ(ce.pending(conn, "default", "alice", "bob", "2026-06-05T00:00:00Z").size(), 1u);

    // 2. P2 #1b: Legacy v41 row with deadline June 13 edited on Day 4 to June 23 ->
    //    Day 2 pending, who_committed, and who_committed_visible ALL still report June 13!
    seed_commit_stmt(db, "c-v41-dl", "june edit target");
    sqlite3_exec(db,
        "INSERT INTO commitments(stmt_id,tenant_id,deadline,state,broken_count,created_at,updated_at) VALUES"
        "('c-v41-dl','default','2026-06-13T00:00:00Z','ACTIVE',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');",
        nullptr, nullptr, nullptr);
    ce.create_from_statement(conn, "c-v41-dl", "default", "2026-06-23T00:00:00Z", "2026-06-04T00:00:00Z");

    std::string d2_pending_dl;
    for (const auto& r : ce.pending(conn, "default", "alice", "bob", "2026-06-02T00:00:00Z")) {
        if (r.stmt_id == "c-v41-dl") d2_pending_dl = r.deadline;
    }
    EXPECT_EQ(d2_pending_dl, "2026-06-13T00:00:00Z");

    std::string d2_who_dl;
    for (const auto& f : starling::tom::mentalizing::who_committed(
             *adapter, "june edit target", "default", "2026-06-02T00:00:00Z")) {
        if (f.stmt.id == "c-v41-dl") d2_who_dl = f.deadline;
    }
    EXPECT_EQ(d2_who_dl, "2026-06-13T00:00:00Z");

    starling::cognizer::KnowledgeFrontier frontier(*adapter);
    std::string d2_vis_dl;
    for (const auto& f : starling::tom::mentalizing::who_committed_visible(
             *adapter, frontier, "alice", "june edit target", "default", "2026-06-02T00:00:00Z")) {
        if (f.stmt.id == "c-v41-dl") d2_vis_dl = f.deadline;
    }
    EXPECT_EQ(d2_vis_dl, "2026-06-13T00:00:00Z");

    // 3. P2 #2: renegotiate onto an already-FULFILLED target commitment B returns false and preserves FULFILLED!
    seed_commit_stmt(db, "c-term-a", "old obligation");
    seed_commit_stmt(db, "c-term-b", "fulfilled target");
    ce.create_from_statement(conn, "c-term-a", "default", "2026-06-10T00:00:00Z", "2026-06-01T00:00:00Z");
    ce.create_from_statement(conn, "c-term-b", "default", "2026-06-10T00:00:00Z", "2026-06-01T00:00:00Z");
    ASSERT_TRUE(ce.fulfill(conn, "c-term-b", "default", "2026-06-02T00:00:00Z"));

    EXPECT_FALSE(ce.renegotiate(conn, "c-term-a", "c-term-b", "default", "2026-06-03T00:00:00Z"));
    sqlite3_stmt* chk = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT state FROM commitments WHERE stmt_id='c-term-b'",
                                 -1, &chk, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(chk), SQLITE_ROW);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(sqlite3_column_text(chk, 0))), "FULFILLED");
    sqlite3_finalize(chk);

    bool saw_b_day5 = false;
    for (const auto& r : ce.pending(conn, "default", "alice", "bob", "2026-06-05T00:00:00Z")) {
        if (r.stmt_id == "c-term-b") saw_b_day5 = true;
    }
    EXPECT_FALSE(saw_b_day5);
}

TEST(CommitmentPending, SameSecondLegacyBrokenAndRenegotiatedUpsertIgnored) {
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    CommitmentEngine ce(*adapter);
    starling::cognizer::KnowledgeFrontier frontier(*adapter);

    // 1. P2 #4: Legacy row created and broken within identical Day-1 timestamp, then reactivated Day 4:
    //    Day-2 historical reads (pending, who_committed, who_committed_visible) MUST NOT resurrect ACTIVE!
    seed_commit_stmt(db, "c-same-sec", "same sec task");
    ASSERT_EQ(sqlite3_exec(
        db,
        "INSERT INTO commitments(stmt_id,tenant_id,deadline,state,broken_count,created_at,updated_at) VALUES"
        "('c-same-sec','default','2026-06-10T00:00:00Z','BROKEN',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');",
        nullptr, nullptr, nullptr), SQLITE_OK);
    ce.create_from_statement(conn, "c-same-sec", "default", "2026-06-20T00:00:00Z", "2026-06-04T00:00:00Z");

    EXPECT_TRUE(ce.pending(conn, "default", "alice", "bob", "2026-06-02T00:00:00Z").empty());
    EXPECT_TRUE(starling::tom::mentalizing::who_committed(
                    *adapter, "same sec task", "default", "2026-06-02T00:00:00Z")
                    .empty());
    EXPECT_TRUE(starling::tom::mentalizing::who_committed_visible(
                    *adapter, frontier, "alice", "same sec task", "default", "2026-06-02T00:00:00Z")
                    .empty());

    const auto d5 = ce.pending(conn, "default", "alice", "bob", "2026-06-05T00:00:00Z");
    ASSERT_EQ(d5.size(), 1u);
    EXPECT_EQ(d5[0].stmt_id, "c-same-sec");
    EXPECT_EQ(d5[0].deadline, "2026-06-20T00:00:00Z");

    // 2. P2 #5: Re-running create_from_statement on RENEGOTIATED commitment preserves RENEGOTIATED.
    seed_commit_stmt(db, "c-reneg-old", "old ship");
    seed_commit_stmt(db, "c-reneg-new", "new ship");
    ce.create_from_statement(conn, "c-reneg-old", "default", "2026-06-10T00:00:00Z", "2026-06-01T00:00:00Z");
    ce.create_from_statement(conn, "c-reneg-new", "default", "2026-06-20T00:00:00Z", "2026-06-02T00:00:00Z");
    ASSERT_TRUE(ce.renegotiate(conn, "c-reneg-old", "c-reneg-new", "default", "2026-06-03T00:00:00Z"));
    ce.create_from_statement(conn, "c-reneg-old", "default", "2026-06-25T00:00:00Z", "2026-06-04T00:00:00Z");

    sqlite3_stmt* chk = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(
        db, "SELECT state FROM commitments WHERE stmt_id='c-reneg-old'", -1, &chk, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(chk), SQLITE_ROW);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(sqlite3_column_text(chk, 0))), "RENEGOTIATED");
    sqlite3_finalize(chk);

    bool saw_old = false;
    bool saw_new = false;
    for (const auto& r : ce.pending(conn, "default", "alice", "bob", "2026-06-05T00:00:00Z")) {
        if (r.stmt_id == "c-reneg-old") saw_old = true;
        if (r.stmt_id == "c-reneg-new") saw_new = true;
    }
    EXPECT_FALSE(saw_old);
    EXPECT_TRUE(saw_new);
}

TEST(CommitmentPending, LiveTriggerModeFiltersFutureFiredAtWhileKeepingLegacyAndPastTriggers) {
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    CommitmentEngine ce(*adapter);

    seed_commit_stmt(db, "c-live-null", "legacy null fired_at");
    seed_commit_stmt(db, "c-live-empty", "empty fired_at");
    seed_commit_stmt(db, "c-live-past", "past fired_at");
    seed_commit_stmt(db, "c-live-future", "future fired_at");

    for (const char* cid : {"c-live-null", "c-live-empty", "c-live-past", "c-live-future"}) {
        ce.create_from_statement(conn, cid, "default", "2026-06-10T00:00:00Z", "2026-06-01T00:00:00Z");
    }

    ASSERT_EQ(sqlite3_exec(
        db,
        "INSERT INTO commitment_triggers(id,commitment_stmt_id,tenant_id,kind,spec_json,status,fired_at,created_at) VALUES"
        "('tr-lnull','c-live-null','default','time','{}','fired',NULL,'2026-06-01T00:00:00Z'),"
        "('tr-lempty','c-live-empty','default','event','{}','fired','','2026-06-01T00:00:00Z'),"
        "('tr-lpast','c-live-past','default','event','{}','fired','2026-06-03T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('tr-lfut','c-live-future','default','event','{}','fired','2099-01-01T00:00:00Z','2026-06-01T00:00:00Z');",
        nullptr, nullptr, nullptr), SQLITE_OK);

    const auto rows = ce.pending(
        conn, "default", "alice", "bob", "2026-06-05T00:00:00Z",
        /*include_volatile=*/false, /*live_trigger_mode=*/true);
    ASSERT_EQ(rows.size(), 4u);
    int checked = 0;
    for (const auto& r : rows) {
        if (r.stmt_id == "c-live-null" || r.stmt_id == "c-live-empty" || r.stmt_id == "c-live-past") {
            EXPECT_TRUE(r.fired) << r.stmt_id;
            ++checked;
        } else if (r.stmt_id == "c-live-future") {
            EXPECT_FALSE(r.fired) << r.stmt_id;
            ++checked;
        }
    }
    EXPECT_EQ(checked, 4);
}
