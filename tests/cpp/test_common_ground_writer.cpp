// test_common_ground_writer.cpp — CommonGroundWriter 5 Grounding Acts tests.
//
// TC-CGW-001  AssertCreatesAssertedUnack
// TC-CGW-002  AcknowledgeGrounds
// TC-CGW-003  RepairDiverges
// TC-CGW-004  WithdrawRecants
// TC-CGW-005  SupersedeSetsSupersededBy
// TC-CGW-006  TimeoutDowngrades

#include "starling/tom/common_ground_writer.hpp"
#include "starling/embedding/embedding_adapter.hpp"
#include "starling/hippocampus/working_set.hpp"
#include "starling/neocortex/common_ground_container.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/retrieval/semantic_retriever.hpp"
#include "starling/schema/common_ground_scope.hpp"
#include "starling/tom/common_ground.hpp"
#include "starling/vector/vector_index.hpp"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <memory>
#include <string>

using namespace starling::tom;
using starling::persistence::SqliteAdapter;

namespace {

std::unique_ptr<SqliteAdapter> open_fresh() {
    return SqliteAdapter::open(":memory:");
}

// Read a single text column from a query.
std::string scol(sqlite3* db, const std::string& q) {
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db, q.c_str(), -1, &s, nullptr);
    sqlite3_step(s);
    const auto* txt = sqlite3_column_text(s, 0);
    std::string v = txt ? reinterpret_cast<const char*>(txt) : "";
    sqlite3_finalize(s);
    return v;
}

// Read a single int column from a query.
int icol(sqlite3* db, const std::string& q) {
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db, q.c_str(), -1, &s, nullptr);
    sqlite3_step(s);
    int v = sqlite3_column_int(s, 0);
    sqlite3_finalize(s);
    return v;
}

void seed_stmt(sqlite3* db, const std::string& id,
               const std::string& tenant = "default") {
    const std::string sql =
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,"
        "subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,"
        "confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,created_at,updated_at) VALUES('" + id + "','" + tenant +
        "','alice','first_person','cognizer','bob','knows','str','x','h-" + id +
        "','v1','believes','pos',0.9,'2026-05-30T00:00:00Z',0.5,'{}',0.0,"
        "'2026-05-30T00:00:00Z','user_input','2026-05-30T00:00:00Z',"
        "'2026-05-30T00:00:00Z')";
    ASSERT_EQ(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
}

std::string assert_cg(CommonGroundWriter& writer,
                      starling::persistence::Connection& conn,
                      const std::string& stmt_id,
                      const std::vector<std::string>& parties,
                      const std::string& now) {
    seed_stmt(conn.raw(), stmt_id);
    return writer.assert_(conn, "default", stmt_id, parties, now);
}

}  // namespace

// ── TC-CGW-001: AssertCreatesAssertedUnack ────────────────────────────────────

TEST(CommonGroundWriter, AssertCreatesAssertedUnack) {
    auto adapter = open_fresh();
    auto& conn   = adapter->connection();
    CommonGroundWriter writer(*adapter);

    const std::string now = "2026-05-30T10:00:00Z";
    std::string cg_id = assert_cg(writer, conn, "stmt-001", {"alice", "bob"}, now);

    EXPECT_FALSE(cg_id.empty());

    // common_ground row should exist with status asserted_unack
    std::string status = scol(conn.raw(),
        "SELECT status FROM common_ground WHERE id='" + cg_id + "'");
    EXPECT_EQ(status, "asserted_unack");

    // grounding_acts audit row should exist with act='assert'
    int act_count = icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts"
        " WHERE common_ground_id='" + cg_id + "' AND act='assert'");
    EXPECT_EQ(act_count, 1);
}

// ── TC-CGW-002: AcknowledgeGrounds ───────────────────────────────────────────

TEST(CommonGroundWriter, AcknowledgeGrounds) {
    auto adapter = open_fresh();
    auto& conn   = adapter->connection();
    CommonGroundWriter writer(*adapter);

    const std::string now1 = "2026-05-30T10:00:00Z";
    const std::string now2 = "2026-05-30T10:01:00Z";

    std::string cg_id = assert_cg(writer, conn, "stmt-002", {}, now1);
    writer.acknowledge(conn, cg_id, "alice", now2);

    std::string status = scol(conn.raw(),
        "SELECT status FROM common_ground WHERE id='" + cg_id + "'");
    EXPECT_EQ(status, "grounded");

    std::string grounded_at = scol(conn.raw(),
        "SELECT grounded_at FROM common_ground WHERE id='" + cg_id + "'");
    EXPECT_EQ(grounded_at, now2);

    int act_count = icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts"
        " WHERE common_ground_id='" + cg_id + "' AND act='acknowledge'");
    EXPECT_EQ(act_count, 1);
}

// ── TC-CGW-003: RepairDiverges ────────────────────────────────────────────────

TEST(CommonGroundWriter, RepairDiverges) {
    auto adapter = open_fresh();
    auto& conn   = adapter->connection();
    CommonGroundWriter writer(*adapter);

    const std::string now1 = "2026-05-30T10:00:00Z";
    const std::string now2 = "2026-05-30T10:02:00Z";

    std::string cg_id = assert_cg(writer, conn, "stmt-003", {}, now1);
    writer.repair(conn, cg_id, "bob", now2);

    std::string status = scol(conn.raw(),
        "SELECT status FROM common_ground WHERE id='" + cg_id + "'");
    EXPECT_EQ(status, "suspected_diverge");

    int act_count = icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts"
        " WHERE common_ground_id='" + cg_id + "' AND act='repair'");
    EXPECT_EQ(act_count, 1);
}

// ── TC-CGW-004: WithdrawRecants ───────────────────────────────────────────────

TEST(CommonGroundWriter, WithdrawRecants) {
    auto adapter = open_fresh();
    auto& conn   = adapter->connection();
    CommonGroundWriter writer(*adapter);

    const std::string now1 = "2026-05-30T10:00:00Z";
    const std::string now2 = "2026-05-30T10:03:00Z";

    std::string cg_id = assert_cg(writer, conn, "stmt-004", {}, now1);
    writer.withdraw(conn, cg_id, "alice", now2);

    std::string status = scol(conn.raw(),
        "SELECT status FROM common_ground WHERE id='" + cg_id + "'");
    EXPECT_EQ(status, "recanted");

    int act_count = icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts"
        " WHERE common_ground_id='" + cg_id + "' AND act='withdraw'");
    EXPECT_EQ(act_count, 1);
}

// ── TC-CGW-005: SupersedeSetsSupersededBy ─────────────────────────────────────

TEST(CommonGroundWriter, SupersedeSetsSupersededBy) {
    auto adapter = open_fresh();
    auto& conn   = adapter->connection();
    CommonGroundWriter writer(*adapter);

    const std::string now1    = "2026-05-30T10:00:00Z";
    const std::string now2    = "2026-05-30T10:04:00Z";
    const std::string new_stmt = "stmt-new-001";

    std::string cg_id = assert_cg(writer, conn, "stmt-005", {}, now1);
    seed_stmt(conn.raw(), new_stmt);
    writer.acknowledge(conn, cg_id, "bob", now2);
    writer.supersede_ground(conn, cg_id, new_stmt, now2);

    std::string superseded_by = scol(conn.raw(),
        "SELECT superseded_by FROM common_ground WHERE id='" + cg_id + "'");
    EXPECT_EQ(superseded_by, new_stmt);

    int act_count = icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts"
        " WHERE common_ground_id='" + cg_id + "' AND act='supersede'");
    EXPECT_EQ(act_count, 1);
}

// ── TC-CGW-006: TimeoutDowngrades ─────────────────────────────────────────────

TEST(CommonGroundWriter, TimeoutDowngrades) {
    auto adapter = open_fresh();
    auto& conn   = adapter->connection();
    CommonGroundWriter writer(*adapter);

    const std::string now = "2026-05-30T12:00:00Z";

    // Seed an old asserted_unack row (25h ago = 2026-05-29T11:00:00Z).
    const std::string old_now = "2026-05-29T11:00:00Z";
    std::string old_cg = assert_cg(writer, conn, "stmt-old", {}, old_now);

    // Seed a fresh asserted_unack row (1h ago = 2026-05-30T11:00:00Z).
    const std::string fresh_now = "2026-05-30T11:00:00Z";
    std::string fresh_cg = assert_cg(writer, conn, "stmt-fresh", {}, fresh_now);

    // Sweep with now = 2026-05-30T12:00:00Z (cutoff = 2026-05-29T12:00:00Z)
    int downgraded = writer.sweep_timeout_downgrade(conn, now);

    EXPECT_EQ(downgraded, 1) << "Exactly one row should be downgraded";

    std::string old_status = scol(conn.raw(),
        "SELECT status FROM common_ground WHERE id='" + old_cg + "'");
    EXPECT_EQ(old_status, "suspected_diverge");

    std::string fresh_status = scol(conn.raw(),
        "SELECT status FROM common_ground WHERE id='" + fresh_cg + "'");
    EXPECT_EQ(fresh_status, "asserted_unack")
        << "Fresh row should NOT be downgraded";
}

TEST(CommonGroundWriter, TimeoutSweepRecordsAuditActAndHistoricalReplay) {
    auto adapter = open_fresh();
    auto& conn   = adapter->connection();
    CommonGroundWriter writer(*adapter);

    const std::string t_assert = "2026-05-29T10:00:00Z";
    const std::string t_before = "2026-05-30T09:00:00Z";
    const std::string t_sweep  = "2026-05-30T12:00:00Z";
    ASSERT_EQ(sqlite3_exec(conn.raw(),
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,"
        "subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,"
        "confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,perceived_by_json,audience_authoritative,created_at,updated_at) "
        "VALUES('stmt-to-hist','default','alice','first_person','cognizer','bob','knows',"
        "'str','x','h-stmt-to-hist','v1','believes','pos',0.9,'2026-05-29T10:00:00Z',0.5,"
        "'{}',0.0,'2026-05-29T10:00:00Z','user_input','[\"alice\",\"bob\"]',1,"
        "'2026-05-29T10:00:00Z','2026-05-29T10:00:00Z')",
        nullptr, nullptr, nullptr), SQLITE_OK);
    const std::string cg_id = writer.assert_(conn, "default", "stmt-to-hist", {"alice", "bob"}, t_assert);

    ASSERT_EQ(writer.sweep_timeout_downgrade(conn, t_sweep), 1);

    EXPECT_EQ(icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts WHERE common_ground_id='" + cg_id + "' AND act='timeout'"), 1);

    // P2 #4: Historical read BEFORE timeout sweep stays 'asserted_unack'; AT/AFTER sweep sees 'suspected_diverge'.
    const auto before_rows = common_ground::query(*adapter, "alice", "bob", "default", t_before);
    ASSERT_EQ(before_rows.size(), 1u);
    EXPECT_EQ(before_rows[0].status, "asserted_unack");

    const auto at_rows = common_ground::query(*adapter, "alice", "bob", "default", t_sweep);
    ASSERT_EQ(at_rows.size(), 1u);
    EXPECT_EQ(at_rows[0].status, "suspected_diverge");
}

// ── P3.a2: 七幕补全(expire / unground / 人工确认) ───────────────────────────

TEST(CommonGroundWriter, ExpireGroundOnlyFromGrounded) {
    auto adapter = open_fresh();
    auto& conn   = adapter->connection();
    CommonGroundWriter writer(*adapter);
    const std::string now = "2026-06-12T10:00:00Z";

    std::string cg = assert_cg(writer, conn, "stmt-x", {"alice"}, now);
    // 未 grounded 时 expire 是 no-op(状态机不允许 asserted_unack → expired)。
    writer.expire_ground(conn, cg, "policy", now);
    EXPECT_EQ(scol(conn.raw(),
        "SELECT status FROM common_ground WHERE id='" + cg + "'"),
        "asserted_unack");

    writer.acknowledge(conn, cg, "bob", now);
    writer.expire_ground(conn, cg, "policy", now);
    EXPECT_EQ(scol(conn.raw(),
        "SELECT status FROM common_ground WHERE id='" + cg + "'"), "expired");
    EXPECT_EQ(scol(conn.raw(),
        "SELECT expired_at FROM common_ground WHERE id='" + cg + "'"), now);
    EXPECT_EQ(icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts WHERE common_ground_id='" + cg +
        "' AND act='expire'"), 1);
}

TEST(CommonGroundWriter, UngroundBackToSuspectedDiverge) {
    auto adapter = open_fresh();
    auto& conn   = adapter->connection();
    CommonGroundWriter writer(*adapter);
    const std::string now = "2026-06-12T10:00:00Z";

    std::string cg = assert_cg(writer, conn, "stmt-y", {"alice"}, now);
    writer.acknowledge(conn, cg, "bob", now);
    writer.unground(conn, cg, "erasure", now);
    EXPECT_EQ(scol(conn.raw(),
        "SELECT status FROM common_ground WHERE id='" + cg + "'"),
        "suspected_diverge");
    EXPECT_EQ(icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts WHERE common_ground_id='" + cg +
        "' AND act='unground'"), 1);
}

TEST(CommonGroundWriter, ManualAcknowledgeKeepsAuditActor) {
    auto adapter = open_fresh();
    auto& conn   = adapter->connection();
    CommonGroundWriter writer(*adapter);
    const std::string now = "2026-06-12T10:00:00Z";

    std::string cg = assert_cg(writer, conn, "stmt-z", {"alice"}, now);
    writer.acknowledge_manual(conn, cg, "reviewer-jane", now);
    EXPECT_EQ(scol(conn.raw(),
        "SELECT status FROM common_ground WHERE id='" + cg + "'"), "grounded");
    EXPECT_EQ(scol(conn.raw(),
        "SELECT audit_actor FROM common_ground WHERE id='" + cg + "'"),
        "reviewer-jane");
}

TEST(CommonGroundWriter, AssertRejectsMissingOrCrossTenantStatement) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    CommonGroundWriter writer(*adapter);
    seed_stmt(conn.raw(), "shared", "other");

    EXPECT_THROW(
        writer.assert_(conn, "default", "shared", {"alice", "bob"},
                       "2026-06-12T10:00:00Z"),
        std::invalid_argument);
    EXPECT_EQ(icol(conn.raw(), "SELECT COUNT(*) FROM common_ground"), 0);
    EXPECT_EQ(icol(conn.raw(), "SELECT COUNT(*) FROM grounding_acts"), 0);
}

TEST(CommonGroundWriter, MigrationRejectsCrossTenantSupersededReferenceOnInsert) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    seed_stmt(conn.raw(), "current", "default");
    seed_stmt(conn.raw(), "replacement", "other");

    const char* sql =
        "INSERT INTO common_ground("
        "id,tenant_id,statement_id,status,parties_json,superseded_by,created_at,updated_at) "
        "VALUES('cg-cross','default','current','grounded','[]','replacement',"
        "'2026-06-12T10:00:00Z','2026-06-12T10:00:00Z')";
    EXPECT_EQ(sqlite3_exec(conn.raw(), sql, nullptr, nullptr, nullptr), SQLITE_CONSTRAINT);
    EXPECT_EQ(icol(conn.raw(), "SELECT COUNT(*) FROM common_ground"), 0);
}

TEST(CommonGroundWriter, TerminalStateCannotBeAcknowledgedOrAudited) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    CommonGroundWriter writer(*adapter);
    const std::string now = "2026-06-12T10:00:00Z";
    std::string cg = assert_cg(writer, conn, "stmt-terminal", {"alice", "bob"}, now);
    writer.withdraw(conn, cg, "alice", now);
    writer.acknowledge(conn, cg, "bob", now);

    EXPECT_EQ(scol(conn.raw(),
        "SELECT status FROM common_ground WHERE id='" + cg + "'"), "recanted");
    EXPECT_EQ(icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts WHERE common_ground_id='" + cg +
        "' AND act='acknowledge'"), 0);

    writer.acknowledge(conn, "missing-cg", "bob", now);
    EXPECT_EQ(icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts WHERE common_ground_id='missing-cg'"), 0);
}

TEST(CommonGroundWriter, Year1TimeoutSweepSkipsCleanlyWithoutCrash) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    CommonGroundWriter writer(*adapter);
    const std::string cg = assert_cg(writer, conn, "stmt-y1", {"alice", "bob"}, "0001-01-01T00:05:00Z");

    EXPECT_EQ(writer.sweep_timeout_downgrade(conn, "0001-01-01T00:10:00Z"), 0);
    EXPECT_EQ(scol(conn.raw(), "SELECT status FROM common_ground WHERE id='" + cg + "'"), "asserted_unack");
}

TEST(CommonGroundWriter, LegacyGroundedWithoutAckActPreservesOriginalGroundedAtAndReplays) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    CommonGroundWriter writer(*adapter);
    ASSERT_EQ(sqlite3_exec(
        conn.raw(),
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "salience,affect_json,activation,last_accessed,provenance,perceived_by_json,audience_authoritative,"
        "created_at,updated_at) VALUES"
        "('stmt-leg-ack','default','alice','first_person','cognizer','bob','knows','str','x','h-stmt-leg-ack',"
        "'v1','believes','pos',0.9,'2026-05-30T00:00:00Z',0.5,'{}',0.0,'2026-05-30T00:00:00Z','user_input',"
        "'[\"alice\",\"bob\"]',1,'2026-05-30T00:00:00Z','2026-05-30T00:00:00Z')",
        nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(
        conn.raw(),
        "INSERT INTO common_ground("
        "id,tenant_id,statement_id,status,parties_json,grounded_at,last_confirmed_at,created_at,updated_at) VALUES"
        "('cg-leg-ack','default','stmt-leg-ack','grounded','[\"alice\",\"bob\"]',"
        "'2026-06-01T09:00:00Z','2026-06-01T09:00:00Z','2026-06-01T08:00:00Z','2026-06-01T09:00:00Z')",
        nullptr, nullptr, nullptr), SQLITE_OK);

    writer.acknowledge(conn, "cg-leg-ack", "bob", "2026-06-04T12:00:00Z");

    EXPECT_EQ(scol(conn.raw(), "SELECT status FROM common_ground WHERE id='cg-leg-ack'"), "grounded");
    EXPECT_EQ(scol(conn.raw(), "SELECT grounded_at FROM common_ground WHERE id='cg-leg-ack'"),
              "2026-06-01T09:00:00Z");
    EXPECT_EQ(scol(conn.raw(), "SELECT last_confirmed_at FROM common_ground WHERE id='cg-leg-ack'"),
              "2026-06-04T12:00:00Z");
    EXPECT_EQ(icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts WHERE common_ground_id='cg-leg-ack' AND act='acknowledge'"), 2);

    const auto d3 = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-03T00:00:00Z");
    ASSERT_EQ(d3.size(), 1u);
    EXPECT_EQ(d3[0].id, "cg-leg-ack");
    EXPECT_EQ(d3[0].status, "grounded");
}

TEST(CommonGroundWriter, LegacyGroundedBackfillsDay2AckEvenWhenLaterDay4AckExists) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    CommonGroundWriter writer(*adapter);
    ASSERT_EQ(sqlite3_exec(
        conn.raw(),
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "salience,affect_json,activation,last_accessed,provenance,perceived_by_json,audience_authoritative,"
        "created_at,updated_at) VALUES"
        "('stmt-leg-d4','default','alice','first_person','cognizer','bob','knows','str','x','h-stmt-leg-d4',"
        "'v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input',"
        "'[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z')",
        nullptr, nullptr, nullptr), SQLITE_OK);
    // Day 1 assert, legacy Day 2 grounded_at without Day 2 ack act, plus a Day 4 ack act.
    ASSERT_EQ(sqlite3_exec(
        conn.raw(),
        "INSERT INTO common_ground("
        "id,tenant_id,statement_id,status,parties_json,grounded_at,last_confirmed_at,created_at,updated_at) VALUES"
        "('cg-leg-d4','default','stmt-leg-d4','grounded','[\"alice\",\"bob\"]',"
        "'2026-06-02T00:00:00Z','2026-06-04T00:00:00Z','2026-06-01T00:00:00Z','2026-06-04T00:00:00Z');"
        "INSERT INTO grounding_acts("
        "id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at) VALUES"
        "('ga-d1','default','cg-leg-d4','stmt-leg-d4','assert','','2026-06-01T00:00:00Z'),"
        "('ga-d4','default','cg-leg-d4','stmt-leg-d4','acknowledge','bob','2026-06-04T00:00:00Z');",
        nullptr, nullptr, nullptr), SQLITE_OK);

    // Even BEFORE day-5 reaffirmation, day-3 query promotes legacy grounded_at -> grounded.
    const auto d3_before = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-03T00:00:00Z");
    ASSERT_EQ(d3_before.size(), 1u);
    EXPECT_EQ(d3_before[0].status, "grounded");

    // Day-5 reaffirmation backfills the missing day-2 acknowledge act despite day-4 ack existing!
    writer.acknowledge(conn, "cg-leg-d4", "bob", "2026-06-05T00:00:00Z");
    EXPECT_EQ(icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts WHERE common_ground_id='cg-leg-d4' AND act='acknowledge'"), 3);

    const auto d3_after = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-03T00:00:00Z");
    ASSERT_EQ(d3_after.size(), 1u);
    EXPECT_EQ(d3_after[0].status, "grounded");
}

TEST(CommonGroundWriter, LegacyGroundedAfterEarlierRepairPromotesBeforeAndAfterReaffirmation) {
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    CommonGroundWriter writer(*adapter);
    ASSERT_EQ(sqlite3_exec(
        conn.raw(),
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "salience,affect_json,activation,last_accessed,provenance,perceived_by_json,audience_authoritative,"
        "created_at,updated_at) VALUES"
        "('stmt-leg-rep','default','alice','first_person','cognizer','bob','knows','str','x','h-stmt-leg-rep',"
        "'v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input',"
        "'[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z')",
        nullptr, nullptr, nullptr), SQLITE_OK);
    // Day-1 assert, day-1.5 repair act, legacy day-2 grounded_at (no day-2 ack act), day-4 ack act.
    ASSERT_EQ(sqlite3_exec(
        conn.raw(),
        "INSERT INTO common_ground("
        "id,tenant_id,statement_id,status,parties_json,grounded_at,last_confirmed_at,created_at,updated_at) VALUES"
        "('cg-leg-rep','default','stmt-leg-rep','grounded','[\"alice\",\"bob\"]',"
        "'2026-06-02T00:00:00Z','2026-06-04T00:00:00Z','2026-06-01T00:00:00Z','2026-06-04T00:00:00Z');"
        "INSERT INTO grounding_acts("
        "id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at) VALUES"
        "('ga-rep-d1','default','cg-leg-rep','stmt-leg-rep','assert','','2026-06-01T00:00:00Z'),"
        "('ga-rep-d15','default','cg-leg-rep','stmt-leg-rep','repair','bob','2026-06-01T12:00:00Z'),"
        "('ga-rep-d4','default','cg-leg-rep','stmt-leg-rep','acknowledge','bob','2026-06-04T00:00:00Z');",
        nullptr, nullptr, nullptr), SQLITE_OK);

    // Day-1.75 (after repair, before legacy grounded_at) remains suspected_diverge.
    const auto d175_before = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-01T18:00:00Z");
    ASSERT_EQ(d175_before.size(), 1u);
    EXPECT_EQ(d175_before[0].status, "suspected_diverge");

    // Day-3 (after legacy grounded_at, BEFORE day-5 reaffirmation) promotes to grounded!
    const auto d3_before = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-03T00:00:00Z");
    ASSERT_EQ(d3_before.size(), 1u);
    EXPECT_EQ(d3_before[0].status, "grounded");

    // Day-5 reaffirmation backfills day-2 ack act and preserves day-3 grounded + day-1.75 suspected_diverge.
    writer.acknowledge(conn, "cg-leg-rep", "bob", "2026-06-05T00:00:00Z");
    EXPECT_EQ(icol(conn.raw(),
        "SELECT COUNT(*) FROM grounding_acts WHERE common_ground_id='cg-leg-rep' AND act='acknowledge'"), 3);

    const auto d175_after = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-01T18:00:00Z");
    ASSERT_EQ(d175_after.size(), 1u);
    EXPECT_EQ(d175_after[0].status, "suspected_diverge");

    const auto d3_after = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-03T00:00:00Z");
    ASSERT_EQ(d3_after.size(), 1u);
    EXPECT_EQ(d3_after[0].status, "grounded");
}

TEST(CommonGroundWriter, LegacyRepairAtExactGroundedAtAndPreActsRowBetweenCreatedAndGrounded) {
    // 1. New P2 #2: Legacy row repaired at exact grounded_at timestamp stays suspected_diverge
    //    at day 3 BOTH before AND after day-5 reaffirmation (synthetic backfilled ack sorts first!).
    {
        auto adapter = open_fresh();
        auto& conn = adapter->connection();
        CommonGroundWriter writer(*adapter);
        ASSERT_EQ(sqlite3_exec(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
            "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,perceived_by_json,audience_authoritative,"
            "created_at,updated_at) VALUES"
            "('stmt-same-ts','default','alice','first_person','cognizer','bob','knows','str','x','h-stmt-same-ts',"
            "'v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input',"
            "'[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
            "INSERT INTO common_ground("
            "id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at) VALUES"
            "('cg-same-ts','default','stmt-same-ts','suspected_diverge','[\"alice\",\"bob\"]',"
            "'2026-06-02T00:00:00Z','2026-06-01T00:00:00Z','2026-06-02T00:00:00Z');"
            "INSERT INTO grounding_acts("
            "id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at) VALUES"
            "('ga-st-d1','default','cg-same-ts','stmt-same-ts','assert','','2026-06-01T00:00:00Z'),"
            "('ga-st-d2','default','cg-same-ts','stmt-same-ts','repair','bob','2026-06-02T00:00:00Z');",
            nullptr, nullptr, nullptr), SQLITE_OK);

        const auto d3_before = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-03T00:00:00Z");
        ASSERT_EQ(d3_before.size(), 1u);
        EXPECT_EQ(d3_before[0].status, "suspected_diverge");

        writer.acknowledge(conn, "cg-same-ts", "bob", "2026-06-05T00:00:00Z");

        const auto d3_after = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-03T00:00:00Z");
        ASSERT_EQ(d3_after.size(), 1u);
        EXPECT_EQ(d3_after[0].status, "suspected_diverge");

        const auto d5_after = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-05T00:00:00Z");
        ASSERT_EQ(d5_after.size(), 1u);
        EXPECT_EQ(d5_after[0].status, "grounded");
    }

    // 2. New P2 #3: Pre-acts grounded row (created_at=D1, grounded_at=D2, 0 acts) returns
    //    asserted_unack at D1.5 BOTH before AND after day-5 reaffirmation or future expire/unground!
    {
        auto adapter = open_fresh();
        auto& conn = adapter->connection();
        CommonGroundWriter writer(*adapter);
        ASSERT_EQ(sqlite3_exec(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
            "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,perceived_by_json,audience_authoritative,"
            "created_at,updated_at) VALUES"
            "('stmt-pre-ack','default','alice','first_person','cognizer','bob','knows','str','x','h-stmt-pre-ack',"
            "'v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input',"
            "'[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('stmt-pre-exp','default','alice','first_person','cognizer','bob','knows','str','y','h-stmt-pre-exp',"
            "'v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input',"
            "'[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
            "INSERT INTO common_ground("
            "id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at) VALUES"
            "('cg-pre-ack','default','stmt-pre-ack','grounded','[\"alice\",\"bob\"]',"
            "'2026-06-02T00:00:00Z','2026-06-01T00:00:00Z','2026-06-02T00:00:00Z'),"
            "('cg-pre-exp','default','stmt-pre-exp','grounded','[\"alice\",\"bob\"]',"
            "'2026-06-02T00:00:00Z','2026-06-01T00:00:00Z','2026-06-02T00:00:00Z');",
            nullptr, nullptr, nullptr), SQLITE_OK);

        auto status_of = [&](const std::string& ts, const std::string& cg_id) -> std::string {
            for (const auto& row : common_ground::query(*adapter, "alice", "bob", "default", ts)) {
                if (row.id == cg_id) return row.status;
            }
            return "";
        };

        EXPECT_EQ(status_of("2026-06-01T12:00:00Z", "cg-pre-ack"), "asserted_unack");
        EXPECT_EQ(status_of("2026-06-02T12:00:00Z", "cg-pre-ack"), "grounded");
        EXPECT_EQ(status_of("2026-06-01T12:00:00Z", "cg-pre-exp"), "asserted_unack");

        writer.acknowledge(conn, "cg-pre-ack", "bob", "2026-06-05T00:00:00Z");
        writer.expire_ground(conn, "cg-pre-exp", "policy", "2026-06-05T00:00:00Z");

        EXPECT_EQ(status_of("2026-06-01T12:00:00Z", "cg-pre-ack"), "asserted_unack");
        EXPECT_EQ(status_of("2026-06-02T12:00:00Z", "cg-pre-ack"), "grounded");
        EXPECT_EQ(status_of("2026-06-01T12:00:00Z", "cg-pre-exp"), "asserted_unack");
        EXPECT_EQ(status_of("2026-06-02T12:00:00Z", "cg-pre-exp"), "grounded");
        EXPECT_EQ(status_of("2026-06-05T00:00:00Z", "cg-pre-exp"), "");
    }
}

TEST(CommonGroundWriter, UntaggedRound8SyntheticAckSortsBeforeRepairAndV13NullGroundedAtPreservesHistory) {
    // 1. Round 9 Finding #4: Untagged Round 8 synthetic acknowledge (actor='', statement_id=s,
    //    metadata_json='{}', rowid N+1) at exact D2 repair timestamp (rowid N) still resolves
    //    suspected_diverge on D3 BOTH before AND after a D7 acknowledgment!
    {
        auto adapter = open_fresh();
        auto& conn = adapter->connection();
        CommonGroundWriter writer(*adapter);
        ASSERT_EQ(sqlite3_exec(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
            "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,perceived_by_json,audience_authoritative,"
            "created_at,updated_at) VALUES"
            "('stmt-r8-untag','default','alice','first_person','cognizer','bob','knows','str','x','h-r8-untag',"
            "'v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input',"
            "'[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
            "INSERT INTO common_ground("
            "id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at) VALUES"
            "('cg-r8-untag','default','stmt-r8-untag','grounded','[\"alice\",\"bob\"]',"
            "'2026-06-02T00:00:00Z','2026-06-01T00:00:00Z','2026-06-05T00:00:00Z');"
            // Genuine D2 repair at lower rowid, untagged synthetic D2 ack at higher rowid, D5 genuine ack.
            "INSERT INTO grounding_acts("
            "id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at,metadata_json) VALUES"
            "('ga-u-d1','default','cg-r8-untag','stmt-r8-untag','assert','','2026-06-01T00:00:00Z','{}'),"
            "('ga-u-d2-rep','default','cg-r8-untag','','repair','bob','2026-06-02T00:00:00Z','{}'),"
            "('ga-u-d2-syn','default','cg-r8-untag','stmt-r8-untag','acknowledge','','2026-06-02T00:00:00Z','{}'),"
            "('ga-u-d5-ack','default','cg-r8-untag','','acknowledge','bob','2026-06-05T00:00:00Z','{}');",
            nullptr, nullptr, nullptr), SQLITE_OK);

        const auto d3_before = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-03T00:00:00Z");
        ASSERT_EQ(d3_before.size(), 1u);
        EXPECT_EQ(d3_before[0].status, "suspected_diverge");

        writer.acknowledge(conn, "cg-r8-untag", "bob", "2026-06-07T00:00:00Z");

        const auto d3_after = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-03T00:00:00Z");
        ASSERT_EQ(d3_after.size(), 1u);
        EXPECT_EQ(d3_after[0].status, "suspected_diverge");

        const auto d5_after = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-05T00:00:00Z");
        ASSERT_EQ(d5_after.size(), 1u);
        EXPECT_EQ(d5_after[0].status, "grounded");
    }

    // 2. Round 9 Finding #5: Pre-acts v13 grounded row with grounded_at IS NULL stays grounded
    //    on D2 BEFORE and AFTER D5 acknowledge, expire, repair, unground, withdraw, and supersede!
    {
        auto adapter = open_fresh();
        auto& conn = adapter->connection();
        CommonGroundWriter writer(*adapter);
        ASSERT_EQ(sqlite3_exec(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
            "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,perceived_by_json,audience_authoritative,"
            "created_at,updated_at) VALUES"
            "('s-v13-ack','default','alice','first_person','cognizer','bob','knows','str','a','hv13a','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('s-v13-exp','default','alice','first_person','cognizer','bob','knows','str','e','hv13e','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('s-v13-rep','default','alice','first_person','cognizer','bob','knows','str','r','hv13r','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('s-v13-ung','default','alice','first_person','cognizer','bob','knows','str','u','hv13u','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('s-v13-wdr','default','alice','first_person','cognizer','bob','knows','str','w','hv13w','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('s-v13-sup','default','alice','first_person','cognizer','bob','knows','str','s','hv13s','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('s-v13-new','default','alice','first_person','cognizer','bob','knows','str','n','hv13n','v1','believes','pos',0.9,'2026-06-05T00:00:00Z',0.5,'{}',0.0,'2026-06-05T00:00:00Z','user_input','[\"alice\",\"bob\"]',1,'2026-06-05T00:00:00Z','2026-06-05T00:00:00Z'),"
            "('s-v13-preexp','default','alice','first_person','cognizer','bob','knows','str','p','hv13p','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z','user_input','[\"alice\",\"bob\"]',1,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
            "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at) VALUES"
            "('cg-v13-ack','default','s-v13-ack','grounded','[\"alice\",\"bob\"]',NULL,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('cg-v13-exp','default','s-v13-exp','grounded','[\"alice\",\"bob\"]',NULL,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('cg-v13-rep','default','s-v13-rep','grounded','[\"alice\",\"bob\"]',NULL,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('cg-v13-ung','default','s-v13-ung','grounded','[\"alice\",\"bob\"]',NULL,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('cg-v13-wdr','default','s-v13-wdr','grounded','[\"alice\",\"bob\"]',NULL,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "('cg-v13-sup','default','s-v13-sup','grounded','[\"alice\",\"bob\"]',NULL,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            // Pre-existing expired v13 row with grounded_at=NULL and only a D5 expire act (read-only fallback path).
            "('cg-v13-preexp','default','s-v13-preexp','expired','[\"alice\",\"bob\"]',NULL,'2026-06-01T00:00:00Z','2026-06-05T00:00:00Z');"
            "INSERT INTO grounding_acts(id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at) VALUES"
            "('ga-v13-preexp','default','cg-v13-preexp','','expire','policy','2026-06-05T00:00:00Z');",
            nullptr, nullptr, nullptr), SQLITE_OK);

        auto status_of = [&](const std::string& ts, const std::string& cg_id) -> std::string {
            for (const auto& row : common_ground::query(*adapter, "alice", "bob", "default", ts)) {
                if (row.id == cg_id) return row.status;
            }
            return "";
        };

        for (const char* id : {"cg-v13-ack", "cg-v13-exp", "cg-v13-rep", "cg-v13-ung",
                               "cg-v13-wdr", "cg-v13-sup", "cg-v13-preexp"}) {
            EXPECT_EQ(status_of("2026-06-02T00:00:00Z", id), "grounded") << "before: " << id;
        }

        writer.acknowledge(conn, "cg-v13-ack", "bob", "2026-06-05T00:00:00Z");
        writer.expire_ground(conn, "cg-v13-exp", "policy", "2026-06-05T00:00:00Z");
        writer.repair(conn, "cg-v13-rep", "bob", "2026-06-05T00:00:00Z");
        writer.unground(conn, "cg-v13-ung", "erasure", "2026-06-05T00:00:00Z");
        writer.withdraw(conn, "cg-v13-wdr", "alice", "2026-06-05T00:00:00Z");
        writer.supersede_ground(conn, "cg-v13-sup", "s-v13-new", "2026-06-05T00:00:00Z");

        // Acknowledge preserves D1 as grounded_at rather than overwriting with D5.
        EXPECT_EQ(scol(conn.raw(), "SELECT grounded_at FROM common_ground WHERE id='cg-v13-ack'"),
                  "2026-06-01T00:00:00Z");

        for (const char* id : {"cg-v13-ack", "cg-v13-exp", "cg-v13-rep", "cg-v13-ung",
                               "cg-v13-wdr", "cg-v13-sup", "cg-v13-preexp"}) {
            EXPECT_EQ(status_of("2026-06-02T00:00:00Z", id), "grounded") << "after D5: " << id;
        }
        EXPECT_EQ(status_of("2026-06-05T00:00:00Z", "cg-v13-ack"), "grounded");
        EXPECT_EQ(status_of("2026-06-05T00:00:00Z", "cg-v13-exp"), "");
        EXPECT_EQ(status_of("2026-06-05T00:00:00Z", "cg-v13-rep"), "suspected_diverge");
        EXPECT_EQ(status_of("2026-06-05T00:00:00Z", "cg-v13-ung"), "suspected_diverge");
        EXPECT_EQ(status_of("2026-06-05T00:00:00Z", "cg-v13-wdr"), "");
        EXPECT_EQ(status_of("2026-06-05T00:00:00Z", "cg-v13-sup"), "");
    }
}

TEST(CommonGroundWriter, SyntheticAckTiedWithOriginalAssertAtD1PreservesD2GroundedEverywhere) {
    // Round 10 P2 #6: Original D1 assert + synthetic D1 acknowledge (legacy_backfill=true)
    // must sort assert (0) BEFORE synthetic acknowledge (1) BEFORE genuine acts (2),
    // preserving D2 grounded across ToM query, CommonGroundContainer::read, and build_working_set.
    auto adapter = open_fresh();
    auto& conn = adapter->connection();
    CommonGroundWriter writer(*adapter);
    ASSERT_EQ(sqlite3_exec(
        conn.raw(),
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "salience,affect_json,activation,last_accessed,provenance,perceived_by_json,audience_authoritative,"
        "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES"
        "('s-tie-d1','default','alice','first_person','cognizer','bob','knows','str','pier_ferry_d1',"
        "'h-tie-d1','v1','believes','pos',0.9,'2026-06-01T00:00:00Z',0.5,'{}',0.0,'2026-06-01T00:00:00Z',"
        "'user_input','[\"alice\",\"bob\"]',1,'consolidated','approved',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
        // Legacy grounded row with grounded_at=NULL that already had a D1 assert act.
        "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at) VALUES"
        "('cg-tie-d1','default','s-tie-d1','grounded','[\"alice\",\"bob\"]',NULL,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');"
        "INSERT INTO grounding_acts(id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at,metadata_json) VALUES"
        "('ga-tie-assert','default','cg-tie-d1','s-tie-d1','assert','','2026-06-01T00:00:00Z','{}');",
        nullptr, nullptr, nullptr), SQLITE_OK);

    // D5 repair backfills a synthetic D1 acknowledge tied at exact D1 timestamp with original assert.
    writer.repair(conn, "cg-tie-d1", "bob", "2026-06-05T00:00:00Z");

    const auto tom_d2 = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-02T00:00:00Z");
    ASSERT_EQ(tom_d2.size(), 1u);
    EXPECT_EQ(tom_d2[0].status, "grounded");

    const auto tom_d5 = common_ground::query(*adapter, "alice", "bob", "default", "2026-06-05T00:00:00Z");
    ASSERT_EQ(tom_d5.size(), 1u);
    EXPECT_EQ(tom_d5[0].status, "suspected_diverge");

    const std::string ref = starling::schema::common_ground_ref({"alice", "bob"});
    starling::neocortex::CommonGroundContainer cg(*adapter);
    cg.rebuild(conn, "default", ref, "2026-06-05T00:00:00Z");

    const auto read_d2 = cg.read(conn, "default", ref, "2026-06-02T00:00:00Z");
    ASSERT_EQ(read_d2.grounded.size(), 1u);
    EXPECT_NE(read_d2.grounded[0].find("pier_ferry_d1"), std::string::npos);
    EXPECT_TRUE(read_d2.asserted_unack.empty());

    starling::embedding::StubEmbeddingAdapter emb(8);
    starling::vector::SqliteBlobVectorIndex idx;
    starling::retrieval::SemanticRetriever retriever(*adapter, emb, idx);
    for (bool strict : {false, true}) {
        starling::hippocampus::WorkingSetParams wp;
        wp.tenant_id = "default";
        wp.agent_id = "bob";
        wp.interlocutor = "alice";
        wp.as_of = "2026-06-02T00:00:00Z";
        wp.strict_holder_scope = strict;
        const std::string rendered =
            starling::hippocampus::build_working_set(*adapter, retriever, wp).render();
        EXPECT_NE(rendered.find("pier_ferry_d1"), std::string::npos) << "strict=" << strict;
    }
}
