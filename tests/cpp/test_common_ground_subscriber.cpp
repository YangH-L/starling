// test_common_ground_subscriber.cpp — CommonGroundSubscriber grounding lifecycle.
//
// TC-CGS-001  AssertCreatesAssertedUnack
//             scope_parties>=2 statement.written -> common_ground asserted_unack.
// TC-CGS-002  OtherPartyRestatementGrounds
//             other party restates same proposition (same polarity) -> grounded.
// TC-CGS-003  OppositePolarityRepairs
//             other party restates opposite polarity -> suspected_diverge.
// TC-CGS-004  ContainerRebuilt
//             after a tick, common_ground container (holder_id='bob::self') non-empty.

#include "starling/tom/common_ground_subscriber.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/connection.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/schema/common_ground_scope.hpp"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <memory>
#include <string>

using namespace starling::tom;
using starling::persistence::Connection;
using starling::persistence::SqliteAdapter;
using starling::persistence::StmtHandle;

namespace {

std::unique_ptr<SqliteAdapter> open_fresh() {
    return SqliteAdapter::open(":memory:");
}

std::string scol(sqlite3* db, const std::string& q) {
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db, q.c_str(), -1, &s, nullptr);
    sqlite3_step(s);
    const auto* txt = sqlite3_column_text(s, 0);
    std::string v = txt ? reinterpret_cast<const char*>(txt) : "";
    sqlite3_finalize(s);
    return v;
}

int icol(sqlite3* db, const std::string& q) {
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db, q.c_str(), -1, &s, nullptr);
    sqlite3_step(s);
    int v = sqlite3_column_int(s, 0);
    sqlite3_finalize(s);
    return v;
}

std::string container_content(sqlite3* db, const std::string& holder_id) {
    sqlite3_stmt* raw = nullptr;
    const char* sql =
        "SELECT content_json FROM containers "
        "WHERE tenant_id='default' AND kind='common_ground' AND holder_id=?";
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK) return {};
    StmtHandle h(raw);
    sqlite3_bind_text(h.get(), 1, holder_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(h.get()) != SQLITE_ROW) return {};
    const auto* text = sqlite3_column_text(h.get(), 0);
    return text ? reinterpret_cast<const char*>(text) : "";
}

// Insert a statement row carrying scope_parties_json (covers required NOT NULL cols).
void insert_statement(Connection& conn,
                      const std::string& stmt_id,
                      const std::string& holder_id,
                      const std::string& polarity,
                      const std::string& scope_parties_json,
                      const std::string& tenant_id = "default",
                      const std::string& subject_id = "bob",
                      const std::string& predicate = "p",
                      const std::string& hash = "h",
                      const std::string& perceived_by_json = "") {
    const std::string effective_perceived =
        perceived_by_json.empty() ? scope_parties_json : perceived_by_json;
    const char* sql =
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,"
        "subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,"
        "polarity,confidence,observed_at,salience,affect_json,activation,"
        "last_accessed,provenance,consolidation_state,review_status,"
        "perceived_by_json,scope_parties_json,audience_authoritative,created_at,updated_at"
        ") VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,1,?,?)";
    sqlite3_stmt* raw = nullptr;
    ASSERT_EQ(SQLITE_OK, sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr));
    StmtHandle h(raw);
    int i = 1;
    auto bs = [&](const std::string& v) {
        sqlite3_bind_text(h.get(), i++, v.c_str(), -1, SQLITE_TRANSIENT);
    };
    auto bd = [&](double v) { sqlite3_bind_double(h.get(), i++, v); };
    bs(stmt_id);
    bs(tenant_id);
    bs(holder_id);
    bs("first_person");
    bs("entity");                 // subject_kind
    bs(subject_id);
    bs(predicate);
    bs("str");                    // object_kind
    bs("val");                    // object_value
    bs(hash);                     // canonical_object_hash
    bs("v1");
    bs("believes");               // modality
    bs(polarity);
    bd(0.8);                      // confidence
    bs("2026-01-01T00:00:00Z");   // observed_at
    bd(0.5);                      // salience
    bs("{}");                     // affect_json
    bd(1.0);                      // activation
    bs("2026-01-01T00:00:00Z");   // last_accessed
    bs("user_input");             // provenance
    bs("consolidated");           // consolidation_state
    bs("approved");               // review_status
    bs(effective_perceived);      // perceived_by_json
    bs(scope_parties_json);       // scope_parties_json
    bs("2026-01-01T00:00:00Z");   // created_at
    bs("2026-01-01T00:00:00Z");   // updated_at
    ASSERT_EQ(SQLITE_DONE, sqlite3_step(h.get()));
}

// Insert a statement.written bus_events row directly (deterministic outbox_sequence).
void insert_bus_event(Connection& conn,
                      const std::string& event_id,
                      const std::string& stmt_id,
                      int outbox_sequence,
                      const std::string& tenant_id = "default") {
    const char* sql =
        "INSERT INTO bus_events("
        "event_id,tenant_id,event_type,primary_id,aggregate_id,"
        "outbox_sequence,idempotency_key,payload_json,created_at"
        ") VALUES (?,?,?,?,?,?,?,?,?)";
    sqlite3_stmt* raw = nullptr;
    ASSERT_EQ(SQLITE_OK, sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr));
    StmtHandle h(raw);
    int i = 1;
    auto bs = [&](const std::string& v) {
        sqlite3_bind_text(h.get(), i++, v.c_str(), -1, SQLITE_TRANSIENT);
    };
    bs(event_id);
    bs(tenant_id);
    bs("statement.written");
    bs(stmt_id);             // primary_id = statement id
    bs(stmt_id);             // aggregate_id
    sqlite3_bind_int(h.get(), i++, outbox_sequence);
    bs("ikey-" + event_id);  // idempotency_key
    bs("{}");                // payload_json
    bs("2026-06-06T00:00:00Z");  // created_at
    ASSERT_EQ(SQLITE_DONE, sqlite3_step(h.get()));
}

}  // namespace

// ── TC-CGS-001: AssertCreatesAssertedUnack ────────────────────────────────────

TEST(CommonGroundSubscriber, AssertCreatesAssertedUnack) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();

    insert_statement(conn, "S1", "self", "pos", "[\"bob\",\"self\"]");
    insert_bus_event(conn, "ev1", "S1", 1);

    int n = CommonGroundSubscriber::tick_one_batch(
        *adapter, adapter->connection(), "2026-06-06T10:00:00Z");
    EXPECT_EQ(n, 1);

    int cnt = icol(conn.raw(),
        "SELECT COUNT(*) FROM common_ground WHERE status='asserted_unack'");
    EXPECT_EQ(cnt, 1);
}

// ── TC-CGS-002: OtherPartyRestatementGrounds ──────────────────────────────────

TEST(CommonGroundSubscriber, OtherPartyRestatementGrounds) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();

    // S1 asserted by self.
    insert_statement(conn, "S1", "self", "pos", "[\"bob\",\"self\"]");
    insert_bus_event(conn, "ev1", "S1", 1);
    CommonGroundSubscriber::tick_one_batch(
        *adapter, adapter->connection(), "2026-06-06T10:00:00Z");

    // S2: bob restates the same proposition (same subj/pred/hash, same polarity).
    insert_statement(conn, "S2", "bob", "pos", "[\"bob\",\"self\"]");
    insert_bus_event(conn, "ev2", "S2", 2);
    CommonGroundSubscriber::tick_one_batch(
        *adapter, adapter->connection(), "2026-06-06T10:01:00Z");

    std::string status = scol(conn.raw(),
        "SELECT status FROM common_ground WHERE statement_id='S1'");
    EXPECT_EQ(status, "grounded");

    // No second asserted row for S2 (it acknowledged, not re-asserted).
    int cnt = icol(conn.raw(), "SELECT COUNT(*) FROM common_ground");
    EXPECT_EQ(cnt, 1);
}

// ── TC-CGS-003: OppositePolarityRepairs ───────────────────────────────────────

TEST(CommonGroundSubscriber, OppositePolarityRepairs) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();

    insert_statement(conn, "S1", "self", "pos", "[\"bob\",\"self\"]");
    insert_bus_event(conn, "ev1", "S1", 1);
    CommonGroundSubscriber::tick_one_batch(
        *adapter, adapter->connection(), "2026-06-06T10:00:00Z");

    // S2: bob restates with OPPOSITE polarity -> repair.
    insert_statement(conn, "S2", "bob", "neg", "[\"bob\",\"self\"]");
    insert_bus_event(conn, "ev2", "S2", 2);
    CommonGroundSubscriber::tick_one_batch(
        *adapter, adapter->connection(), "2026-06-06T10:01:00Z");

    std::string status = scol(conn.raw(),
        "SELECT status FROM common_ground WHERE statement_id='S1'");
    EXPECT_EQ(status, "suspected_diverge");
}

// ── TC-CGS-005: CoPresenceGroundsAfterThreeRounds ────────────────────────────
//
// S1 asserted by self (scope ["bob","self"], pred=p, hash=h1).
// After the assert event the entry has rounds_since_assert=1.
// Two more events in the SAME scope but DIFFERENT subject/pred/hash (so they
// do NOT ack/repair S1) push rounds to 2, then 3 → auto-grounded.

TEST(CommonGroundSubscriber, CoPresenceGroundsAfterThreeRounds) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();

    // Event 1: self asserts S1 (subject=bob, pred=p, hash=h1).
    insert_statement(conn, "S1", "self", "pos", "[\"bob\",\"self\"]",
                     "default", "bob", "p", "h1");
    insert_bus_event(conn, "ev1", "S1", 1);
    CommonGroundSubscriber::tick_one_batch(
        *adapter, adapter->connection(), "2026-06-06T10:00:00Z");
    // rounds_since_assert should be 1 now, not yet grounded.
    EXPECT_EQ("asserted_unack", scol(conn.raw(),
        "SELECT status FROM common_ground WHERE statement_id='S1'"));
    EXPECT_EQ(1, icol(conn.raw(),
        "SELECT rounds_since_assert FROM common_ground WHERE statement_id='S1'"));

    // Event 2: different proposition in same scope (subject=carol, pred=q, hash=h2).
    // No match against S1 → new asserted_unack (S2). Bumps both S1 and S2 rounds.
    insert_statement(conn, "S2", "self", "pos", "[\"bob\",\"self\"]",
                     "default", "carol", "q", "h2");
    insert_bus_event(conn, "ev2", "S2", 2);
    CommonGroundSubscriber::tick_one_batch(
        *adapter, adapter->connection(), "2026-06-06T10:01:00Z");
    // S1 rounds=2, still asserted_unack.
    EXPECT_EQ("asserted_unack", scol(conn.raw(),
        "SELECT status FROM common_ground WHERE statement_id='S1'"));
    EXPECT_EQ(2, icol(conn.raw(),
        "SELECT rounds_since_assert FROM common_ground WHERE statement_id='S1'"));

    // Event 3: another different proposition in same scope (subject=dave, pred=r, hash=h3).
    insert_statement(conn, "S3", "self", "pos", "[\"bob\",\"self\"]",
                     "default", "dave", "r", "h3");
    insert_bus_event(conn, "ev3", "S3", 3);
    CommonGroundSubscriber::tick_one_batch(
        *adapter, adapter->connection(), "2026-06-06T10:02:00Z");
    // S1 rounds=3 → auto-grounded via co-presence.
    EXPECT_EQ("grounded", scol(conn.raw(),
        "SELECT status FROM common_ground WHERE statement_id='S1'"));
    // Grounding act with actor='copresence' should exist for S1's cg entry.
    int act_cnt = icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts WHERE act='acknowledge' AND actor_cognizer_id='copresence'");
    EXPECT_GE(act_cnt, 1);
}

TEST(CommonGroundSubscriber, EscapedPartyIdsAdvanceCoPresenceRounds) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    const std::vector<std::string> parties{R"(a"lice)", R"(b\ob)"};
    const std::string parties_json =
        starling::schema::common_ground_parties_json(parties);

    for (int i = 1; i <= 3; ++i) {
        const std::string id = "Q" + std::to_string(i);
        insert_statement(conn, id, parties[0], "pos", parties_json,
                         "default", "subject-" + id, "pred-" + id, "hash-" + id);
        insert_bus_event(conn, "ev-" + id, id, i);
        CommonGroundSubscriber::tick_one_batch(
            *adapter, conn, "2026-06-06T10:0" + std::to_string(i) + ":00Z");
    }

    EXPECT_EQ("grounded", scol(conn.raw(),
        "SELECT status FROM common_ground WHERE statement_id='Q1'"));
    EXPECT_NE(container_content(
        conn.raw(), starling::schema::common_ground_ref(parties)).find("Q1"),
        std::string::npos);
}

TEST(CommonGroundSubscriber, DelimiterBearingPartyIdsUseDistinctContainers) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    const std::vector<std::string> first{"a::b", "c"};
    const std::vector<std::string> second{"a", "b::c"};

    insert_statement(conn, "D1", "a::b", "pos",
                     starling::schema::common_ground_parties_json(first),
                     "default", "subject-D1", "pred-D1", "hash-D1");
    insert_bus_event(conn, "ev-D1", "D1", 1);
    CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:00:00Z");

    insert_statement(conn, "D2", "a", "pos",
                     starling::schema::common_ground_parties_json(second),
                     "default", "subject-D2", "pred-D2", "hash-D2");
    insert_bus_event(conn, "ev-D2", "D2", 2);
    CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:01:00Z");

    const std::string first_ref = starling::schema::common_ground_ref(first);
    const std::string second_ref = starling::schema::common_ground_ref(second);
    ASSERT_NE(first_ref, second_ref);
    const std::string first_content = container_content(conn.raw(), first_ref);
    const std::string second_content = container_content(conn.raw(), second_ref);
    EXPECT_NE(first_content.find("D1"), std::string::npos);
    EXPECT_EQ(first_content.find("D2"), std::string::npos);
    EXPECT_NE(second_content.find("D2"), std::string::npos);
    EXPECT_EQ(second_content.find("D1"), std::string::npos);
}

TEST(CommonGroundSubscriber, EquivalentStatementsDoNotCrossPartyScopes) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    const std::vector<std::string> first{"a::b", "c"};
    const std::vector<std::string> second{"a", "b::c"};

    insert_statement(conn, "X1", "a::b", "pos",
                     starling::schema::common_ground_parties_json(first),
                     "default", "topic", "knows", "same-hash");
    insert_bus_event(conn, "ev-X1", "X1", 1);
    CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:00:00Z");

    insert_statement(conn, "X2", "a", "pos",
                     starling::schema::common_ground_parties_json(second),
                     "default", "topic", "knows", "same-hash");
    insert_bus_event(conn, "ev-X2", "X2", 2);
    CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:01:00Z");

    EXPECT_EQ("asserted_unack", scol(conn.raw(),
        "SELECT status FROM common_ground WHERE statement_id='X1'"));
    EXPECT_EQ(icol(conn.raw(), "SELECT COUNT(*) FROM common_ground"), 2);
}

TEST(CommonGroundSubscriber, LegacyUnsortedPartiesAreNormalizedWhenRoundsAdvance) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    insert_statement(conn, "L0", "self", "pos", R"(["self","bob"])",
                     "default", "legacy", "old", "legacy-hash");
    conn.exec(
        "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,"
        "created_at,updated_at) VALUES("
        "'cg-L0','default','L0','asserted_unack','[\"self\",\"bob\"]',"
        "'2026-06-06T09:00:00Z','2026-06-06T09:00:00Z')");

    insert_statement(conn, "L1", "self", "pos", R"(["bob","self"])",
                     "default", "new", "new", "new-hash");
    insert_bus_event(conn, "ev-L1", "L1", 1);
    CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:00:00Z");

    EXPECT_EQ(1, icol(conn.raw(),
        "SELECT rounds_since_assert FROM common_ground WHERE id='cg-L0'"));
    EXPECT_EQ(R"(["bob","self"])", scol(conn.raw(),
        "SELECT parties_json FROM common_ground WHERE id='cg-L0'"));
}

TEST(CommonGroundSubscriber, NaryPartiesAdvanceRoundsAndRemainScoped) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    const std::vector<std::string> parties{"alice", "bob", "carol"};
    const std::string parties_json =
        starling::schema::common_ground_parties_json(parties);

    for (int i = 1; i <= 3; ++i) {
        const std::string id = "N" + std::to_string(i);
        insert_statement(conn, id, "alice", "pos", parties_json,
                         "default", "subject-" + id, "pred-" + id, "hash-" + id);
        insert_bus_event(conn, "ev-" + id, id, i);
        CommonGroundSubscriber::tick_one_batch(
            *adapter, conn, "2026-06-06T11:0" + std::to_string(i) + ":00Z");
    }

    EXPECT_EQ("grounded", scol(conn.raw(),
        "SELECT status FROM common_ground WHERE statement_id='N1'"));
    const std::string ref = starling::schema::common_ground_ref(parties);
    EXPECT_TRUE(ref.starts_with("cg:v1:"));
    const std::string content = container_content(conn.raw(), ref);
    EXPECT_NE(content.find("N1"), std::string::npos);
}

// ── TC-CGS-004: ContainerRebuilt ──────────────────────────────────────────────

TEST(CommonGroundSubscriber, ContainerRebuilt) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();

    insert_statement(conn, "S1", "self", "pos", "[\"bob\",\"self\"]");
    insert_bus_event(conn, "ev1", "S1", 1);
    CommonGroundSubscriber::tick_one_batch(
        *adapter, adapter->connection(), "2026-06-06T10:00:00Z");

    // cg_ref = sorted parties "bob::self".
    std::string content = scol(conn.raw(),
        "SELECT content_json FROM containers "
        "WHERE kind='common_ground' AND holder_id='bob::self'");
    EXPECT_FALSE(content.empty());
    // Contains the asserted statement id.
    EXPECT_NE(content.find("S1"), std::string::npos);
}

// ── P3.a2: superseding 联动 + 超时降级接线 ───────────────────────────────────

namespace {
void insert_superseded_event(Connection& conn,
                             const std::string& event_id,
                             const std::string& old_id,
                             const std::string& new_id,
                             int outbox_sequence,
                             const std::string& tenant_id = "default") {
    const char* sql =
        "INSERT INTO bus_events("
        "event_id,tenant_id,event_type,primary_id,aggregate_id,"
        "outbox_sequence,idempotency_key,payload_json,created_at"
        ") VALUES (?,?,'statement.superseded',?,?,?,?,?,?)";
    sqlite3_stmt* raw = nullptr;
    ASSERT_EQ(SQLITE_OK, sqlite3_prepare_v2(conn.raw(), sql, -1, &raw, nullptr));
    StmtHandle h(raw);
    int i = 1;
    auto bs = [&](const std::string& v) {
        sqlite3_bind_text(h.get(), i++, v.c_str(), -1, SQLITE_TRANSIENT);
    };
    bs(event_id);
    bs(tenant_id);
    bs(new_id);              // primary_id = new statement(arbitration 同款)
    bs(new_id);
    sqlite3_bind_int(h.get(), i++, outbox_sequence);
    bs("ikey-" + event_id);
    bs("{\"old_stmt_id\":\"" + old_id + "\",\"new_stmt_id\":\"" + new_id + "\"}");
    bs("2026-06-12T00:00:00Z");
    ASSERT_EQ(SQLITE_DONE, sqlite3_step(h.get()));
}
}  // namespace

TEST(CommonGroundSubscriber, SupersededGroundedEntryGetsSupersedeGround) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();

    // S1(self 断言)+ S2(bob 同命题同极性复述)→ grounded。
    insert_statement(conn, "S1", "self", "pos", "[\"bob\",\"self\"]");
    insert_bus_event(conn, "ev1", "S1", 1);
    insert_statement(conn, "S2", "bob", "pos", "[\"bob\",\"self\"]");
    insert_bus_event(conn, "ev2", "S2", 2);
    CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-12T10:00:00Z");
    ASSERT_EQ(scol(conn.raw(),
        "SELECT status FROM common_ground WHERE statement_id='S1'"), "grounded");

    // 仲裁产生 S3 取代 S1 → statement.superseded → cg 标 superseded_by=S3。
    insert_statement(conn, "S3", "self", "pos", "[\"bob\",\"self\"]");
    insert_superseded_event(conn, "ev3", "S1", "S3", 3);
    CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-12T10:05:00Z");

    EXPECT_EQ(scol(conn.raw(),
        "SELECT superseded_by FROM common_ground WHERE statement_id='S1'"), "S3");
    EXPECT_EQ(icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts WHERE act='supersede' AND statement_id='S3'"), 1);
}

TEST(CommonGroundSubscriber, TimeoutSweepRunsInTick) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();

    // 25h 前的 asserted_unack(经正常事件路径建立,旧时间戳)。
    insert_statement(conn, "SOLD", "self", "pos", "[\"bob\",\"self\"]");
    insert_bus_event(conn, "ev-old", "SOLD", 1);
    CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-11T08:00:00Z");
    ASSERT_EQ(scol(conn.raw(),
        "SELECT status FROM common_ground WHERE statement_id='SOLD'"), "asserted_unack");

    // 零新事件的 tick,25h 后:sweep 在订阅者内自动运行 → 降级。
    CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-12T10:00:00Z");
    EXPECT_EQ(scol(conn.raw(),
        "SELECT status FROM common_ground WHERE statement_id='SOLD'"),
        "suspected_diverge");
}

// ── Checkpoint follows the outbox head, not only the last trigger event ──────

static void insert_event_of_type(Connection& conn, const std::string& event_id,
                                 const std::string& type, int outbox_sequence) {
    const std::string sql =
        "INSERT INTO bus_events(event_id,tenant_id,event_type,primary_id,aggregate_id,"
        "outbox_sequence,idempotency_key,payload_json,created_at) VALUES ('" + event_id +
        "','default','" + type + "','x','x'," + std::to_string(outbox_sequence) +
        ",'ikey-" + event_id + "','{}','2026-06-06T00:00:00Z')";
    ASSERT_EQ(SQLITE_OK, sqlite3_exec(conn.raw(), sql.c_str(), nullptr, nullptr, nullptr));
}

static int cg_checkpoint(Connection& conn) {
    return icol(conn.raw(),
        "SELECT last_processed_outbox_sequence FROM common_ground_subscriber_checkpoint WHERE id=1");
}

TEST(CommonGroundSubscriber, CheckpointAdvancesPastIrrelevantEvents) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    insert_statement(conn, "S1", "self", "pos", "[\"bob\",\"self\"]");
    insert_bus_event(conn, "ev1", "S1", 1);
    insert_event_of_type(conn, "ev2", "vector.embedded", 2);
    insert_event_of_type(conn, "ev3", "pipeline.run_started", 3);
    EXPECT_EQ(CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:00:00Z"), 1);
    EXPECT_EQ(cg_checkpoint(conn), 3);
}

TEST(CommonGroundSubscriber, CheckpointAdvancesWhenNoTriggerEventExists) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    insert_event_of_type(conn, "ev5", "vector.embedded", 5);
    EXPECT_EQ(CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:00:00Z"), 0);
    EXPECT_EQ(cg_checkpoint(conn), 5);
}

TEST(CommonGroundSubscriber, FullBatchDoesNotSkipPendingTriggerEvents) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    insert_statement(conn, "S1", "self", "pos", "[\"bob\",\"self\"]", "default", "bob", "p", "h");
    insert_statement(conn, "S2", "self", "pos", "[\"bob\",\"self\"]", "default", "bob", "q", "h2");
    insert_bus_event(conn, "ev1", "S1", 1);
    insert_bus_event(conn, "ev2", "S2", 2);
    insert_event_of_type(conn, "ev3", "vector.embedded", 3);
    EXPECT_EQ(CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:00:00Z", 1), 1);
    EXPECT_EQ(cg_checkpoint(conn), 1);
    EXPECT_EQ(CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:01:00Z", 1), 1);
    EXPECT_EQ(cg_checkpoint(conn), 2);
    EXPECT_EQ(CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:02:00Z", 1), 0);
    EXPECT_EQ(cg_checkpoint(conn), 3);
}

TEST(CommonGroundSubscriber, NarrowPerceivedByDoesNotAssertOrAdvanceRounds) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();

    // 3 Alice statements claiming scope=["alice","bob"] while perceived_by=["alice"] ONLY:
    // CommonGroundSubscriber must never create/ground common_ground without mutual witness.
    insert_statement(conn, "P1", "alice", "pos", R"(["alice","bob"])",
                     "default", "alice", "secret", "h-p1", R"(["alice"])");
    insert_statement(conn, "P2", "alice", "pos", R"(["alice","bob"])",
                     "default", "alice", "secret2", "h-p2", R"(["alice"])");
    insert_statement(conn, "P3", "alice", "pos", R"(["alice","bob"])",
                     "default", "alice", "secret3", "h-p3", R"(["alice"])");
    insert_bus_event(conn, "ev-p1", "P1", 1);
    insert_bus_event(conn, "ev-p2", "P2", 2);
    insert_bus_event(conn, "ev-p3", "P3", 3);

    // tick_one_batch returns the count of consumed statement.* outbox events (3),
    // but none of them produce common_ground rows without mutual witness.
    EXPECT_EQ(CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:00:00Z"), 3);
    EXPECT_EQ(icol(conn.raw(), "SELECT COUNT(*) FROM common_ground"), 0);

    // Even if a pre-existing asserted_unack row exists for ["alice","bob"], an unwitnessed event
    // must NOT advance rounds_since_assert or acknowledge it.
    insert_statement(conn, "S-pub", "alice", "pos", R"(["alice","bob"])",
                     "default", "tea", "likes", "h-pub", R"(["alice","bob"])");
    insert_bus_event(conn, "ev-spub", "S-pub", 4);
    EXPECT_EQ(CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:01:00Z"), 1);
    ASSERT_EQ(icol(conn.raw(), "SELECT rounds_since_assert FROM common_ground WHERE statement_id='S-pub'"), 1);

    insert_statement(conn, "P4", "bob", "pos", R"(["alice","bob"])",
                     "default", "tea", "likes", "h-pub", R"(["bob"])");
    insert_bus_event(conn, "ev-p4", "P4", 5);
    EXPECT_EQ(CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:02:00Z"), 1);
    EXPECT_EQ(scol(conn.raw(), "SELECT status FROM common_ground WHERE statement_id='S-pub'"),
              "asserted_unack");
    EXPECT_EQ(icol(conn.raw(), "SELECT rounds_since_assert FROM common_ground WHERE statement_id='S-pub'"), 1);
}

TEST(CommonGroundSubscriber, HistoricalNonAuthoritativeDoesNotAssertOrAdvanceRounds) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();

    auto insert_unauth = [&](const std::string& id, const std::string& holder,
                             const std::string& pred, const std::string& hash) {
        insert_statement(conn, id, holder, "pos", R"(["alice","bob"])",
                         "default", "topic", pred, hash, R"(["alice","bob"])");
        ASSERT_EQ(SQLITE_OK, sqlite3_exec(
            conn.raw(),
            ("UPDATE statements SET audience_authoritative=0 WHERE id='" + id + "'").c_str(),
            nullptr, nullptr, nullptr));
    };

    // Uncorroborated legacy inferred statements (audience_authoritative=0) must NOT create common_ground.
    insert_unauth("L-unauth-1", "alice", "p1", "h1");
    insert_bus_event(conn, "ev-lu1", "L-unauth-1", 1);
    EXPECT_EQ(CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:00:00Z"), 1);
    EXPECT_EQ(icol(conn.raw(), "SELECT COUNT(*) FROM common_ground"), 0);

    // Pre-existing authoritative asserted_unack row must NOT advance rounds or acknowledge on uncorroborated restatement.
    insert_statement(conn, "S-auth", "alice", "pos", R"(["alice","bob"])",
                     "default", "topic", "p_auth", "h_auth", R"(["alice","bob"])");
    insert_bus_event(conn, "ev-sauth", "S-auth", 2);
    EXPECT_EQ(CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:01:00Z"), 1);
    ASSERT_EQ(icol(conn.raw(), "SELECT rounds_since_assert FROM common_ground WHERE statement_id='S-auth'"), 1);

    insert_unauth("L-unauth-ack", "bob", "p_auth", "h_auth");
    insert_bus_event(conn, "ev-lu2", "L-unauth-ack", 3);
    EXPECT_EQ(CommonGroundSubscriber::tick_one_batch(*adapter, conn, "2026-06-06T10:02:00Z"), 1);
    EXPECT_EQ(scol(conn.raw(), "SELECT status FROM common_ground WHERE statement_id='S-auth'"),
              "asserted_unack");
    EXPECT_EQ(icol(conn.raw(), "SELECT rounds_since_assert FROM common_ground WHERE statement_id='S-auth'"), 1);
}
