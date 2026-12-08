// test_common_ground_read.cpp -- P2.e CommonGroundContainer.read
#include "starling/neocortex/common_ground_container.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include "starling/tom/common_ground.hpp"
#include "starling/tom/common_ground_writer.hpp"
#include <gtest/gtest.h>
#include <sqlite3.h>
#include <chrono>
#include <string>

using starling::neocortex::CommonGroundContainer;
using starling::neocortex::CommonGroundView;
using starling::persistence::Connection;
using starling::persistence::SqliteAdapter;

namespace {
void seed_stmt(sqlite3* db, const std::string& id, const std::string& obj,
               const std::string& perceived_by_json = R"(["alice","bob"])",
               int audience_authoritative = 1) {
    std::string s =
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,subject_kind,"
        "subject_id,predicate,object_kind,object_value,canonical_object_hash,"
        "canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,"
        "affect_json,activation,last_accessed,provenance,perceived_by_json,audience_authoritative,"
        "consolidation_state,review_status,created_at,updated_at) VALUES('" + id +
        "','default','alice','first_person','cognizer','bob','knows','str','" + obj + "','" +
        std::string(64,'a') + "','v1','believes','pos',0.9,'2026-06-01T09:00:00Z',0.5,'{}',0.0,"
        "'2026-06-01T09:00:00Z','user_input','" + perceived_by_json + "'," +
        std::to_string(audience_authoritative) +
        ",'consolidated','approved','2026-06-01T09:00:00Z','2026-06-01T09:00:00Z')";
    sqlite3_exec(db, s.c_str(), nullptr, nullptr, nullptr);
}
// common_ground columns: id, tenant_id, statement_id, status, parties_json,
// grounded_at, last_confirmed_at, superseded_by, expired_at, audit_actor,
// created_at, updated_at  (parties_json has DEFAULT '[]'; others nullable)
void seed_cg(sqlite3* db, const std::string& sid, const std::string& status) {
    // P3.a2 起 pair 形 cg_ref("alice::bob")按 parties 过滤,种子行必须挂
    // 对应 parties(此前 DEFAULT '[]' 依赖全租户镜像缺陷,roadmap 登记修复)。
    std::string s = "INSERT INTO common_ground(id,tenant_id,statement_id,status,"
        "parties_json,created_at,updated_at)"
        " VALUES('cg-" + sid + "','default','" + sid + "','" + status +
        "','[\"alice\",\"bob\"]','2026-06-01T09:00:00Z','2026-06-01T09:00:00Z')";
    sqlite3_exec(db, s.c_str(), nullptr, nullptr, nullptr);
}

void seed_cg_parties(sqlite3* db, const std::string& id,
                     const std::string& sid, const std::string& parties_json) {
    sqlite3_stmt* raw = nullptr;
    const char* sql =
        "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,"
        "created_at,updated_at) VALUES(?,'default',?,'grounded',?,"
        "'2026-06-01T09:00:00Z','2026-06-01T09:00:00Z')";
    ASSERT_EQ(SQLITE_OK, sqlite3_prepare_v2(db, sql, -1, &raw, nullptr));
    sqlite3_bind_text(raw, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(raw, 2, sid.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(raw, 3, parties_json.c_str(), -1, SQLITE_TRANSIENT);
    EXPECT_EQ(SQLITE_DONE, sqlite3_step(raw));
    sqlite3_finalize(raw);
}
}  // namespace

TEST(CommonGroundRead, RebuildThenRead) {
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    seed_stmt(db, "s1", "auth");
    seed_cg(db, "s1", "grounded");
    CommonGroundContainer cg(*adapter);
    cg.rebuild(conn, "default", "alice::bob", "2026-06-01T09:00:00Z");

    CommonGroundView v = cg.read(conn, "default", "alice::bob");
    EXPECT_TRUE(v.found);
    ASSERT_EQ(v.grounded.size(), 1u);
    EXPECT_NE(v.grounded[0].find("auth"), std::string::npos);  // rendered contains object
}

TEST(CommonGroundRead, MissingReturnsNotFound) {
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    CommonGroundContainer cg(*adapter);
    CommonGroundView v = cg.read(conn, "default", "none::none");
    EXPECT_FALSE(v.found);
}

TEST(CommonGroundRead, PartyLookupTreatsSqlWildcardsLiterally) {
    auto adapter = SqliteAdapter::open(":memory:");
    sqlite3* db = adapter->connection().raw();
    seed_stmt(db, "wild", "exact", R"(["a%","b_"])");
    seed_stmt(db, "lookalike", "wrong", R"(["ax","bZ"])");
    seed_cg_parties(db, "cg-wild", "wild", R"(["a%","b_"])" );
    seed_cg_parties(db, "cg-lookalike", "lookalike", R"(["ax","bZ"])" );

    const auto rows = starling::tom::common_ground::query(
        *adapter, "a%", "b_", "default", "2026-06-01T10:00:00Z");
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].statement_id, "wild");
}

TEST(CommonGroundRead, ExcludesPoisonedUnwitnessedOrForgottenRows) {
    auto adapter = SqliteAdapter::open(":memory:");
    sqlite3* db = adapter->connection().raw();
    seed_stmt(db, "ok-shared", "shared fact", R"(["alice","bob"])");
    seed_stmt(db, "alice-only", "alice secret", R"(["alice"])");
    seed_stmt(db, "forgotten-shared", "forgotten secret", R"(["alice","bob"])");
    sqlite3_exec(db, "UPDATE statements SET consolidation_state='forgotten' WHERE id='forgotten-shared'",
                 nullptr, nullptr, nullptr);
    seed_cg(db, "ok-shared", "grounded");
    seed_cg(db, "alice-only", "grounded");
    seed_cg(db, "forgotten-shared", "grounded");

    const auto rows = starling::tom::common_ground::query(
        *adapter, "bob", "alice", "default", "2026-06-01T10:00:00Z");
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].statement_id, "ok-shared");
}

TEST(CommonGroundRead, HistoricalNonAuthoritativeRequiresIndependentTimelyWitness) {
    auto adapter = SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    sqlite3* db = conn.raw();
    // Legacy row (audience_authoritative=0) claiming ["alice","bob"] in perceived_by_json.
    seed_stmt(db, "s-leg-cg", "legacy fact", R"(["alice","bob"])", /*audience_authoritative=*/0);
    sqlite3_exec(db,
        "UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-leg-cg\"}]' WHERE id='s-leg-cg';"
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-leg-cg','default','user_provided','store','standard','public','src-cg',"
        "'facade','1','1',0,'[]',1,'hcg','keep','2026-06-01T09:00:00Z');",
        nullptr, nullptr, nullptr);
    seed_cg(db, "s-leg-cg", "grounded");

    // Without independent witness for BOTH alice and bob, legacy inferred audience must be excluded.
    EXPECT_TRUE(starling::tom::common_ground::query(
        *adapter, "alice", "bob", "default", "2026-06-02T00:00:00Z").empty());
    CommonGroundContainer cg(*adapter);
    cg.rebuild(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
    const auto empty_view = cg.read(conn, "default", "alice::bob");
    EXPECT_TRUE(empty_view.found);
    EXPECT_TRUE(empty_view.grounded.empty());

    // Authoritative presence witness arrives only at T2 = 2026-06-05T00:00:00Z.
    sqlite3_exec(db,
        "INSERT INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel,witness_provenance) VALUES"
        "('p-cg-a','default','alice','eng-leg-cg','2026-06-01T09:00:00Z','default','authoritative'),"
        "('p-cg-b','default','bob','eng-leg-cg','2026-06-05T00:00:00Z','default','authoritative');",
        nullptr, nullptr, nullptr);

    EXPECT_TRUE(starling::tom::common_ground::query(
        *adapter, "alice", "bob", "default", "2026-06-04T00:00:00Z").empty());
    const auto visible = starling::tom::common_ground::query(
        *adapter, "alice", "bob", "default", "2026-06-05T00:00:00Z");
    ASSERT_EQ(visible.size(), 1u);
    EXPECT_EQ(visible[0].statement_id, "s-leg-cg");

    cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
    EXPECT_EQ(cg.read(conn, "default", "alice::bob").grounded.size(), 1u);
}

TEST(CommonGroundRead, ExplicitNotToldErasureFutureActsAndUndatedWitness) {
    auto adapter = SqliteAdapter::open(":memory:");
    auto& conn = adapter->connection();
    sqlite3* db = conn.raw();
    starling::cognizer::KnowledgeFrontier frontier(*adapter);

    // 1. Materialized container + historical query must subtract explicit_not_told and erased engrams.
    seed_stmt(db, "s-not-told", "secret_plan", R"(["alice","bob"])", /*audience_authoritative=*/1);
    sqlite3_exec(db,
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-nt','default','user_provided','store','standard','public','src-nt',"
        "'facade','1','1',0,'[]',1,'hnt','keep','2026-06-01T09:00:00Z'),"
        "('eng-ud-cg','default','user_provided','store','standard','public','src-ucg',"
        "'facade','1','1',0,'[]',1,'hucg','keep','');"
        "UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-nt\"}]' WHERE id='s-not-told';",
        nullptr, nullptr, nullptr);
    seed_cg(db, "s-not-told", "grounded");

    CommonGroundContainer cg(*adapter);
    cg.rebuild(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
    EXPECT_EQ(cg.read(conn, "default", "alice::bob").grounded.size(), 1u);

    // At T=06-04, explicit_not_told for bob hides s-not-told both historically (>= 06-04) and in stale container!
    frontier.record_explicit_negation("default", "bob", "s-not-told", "eng-nt", "2026-06-04T00:00:00Z", conn);
    EXPECT_EQ(starling::tom::common_ground::query(
        *adapter, "alice", "bob", "default", "2026-06-03T00:00:00Z").size(), 1u);
    EXPECT_TRUE(starling::tom::common_ground::query(
        *adapter, "alice", "bob", "default", "2026-06-04T00:00:00Z").empty());
    EXPECT_TRUE(cg.read(conn, "default", "alice::bob").grounded.empty());

    // 2. Erasure filters materialized container read even when statement/CG row remain.
    seed_stmt(db, "s-erased", "erased_fact", R"(["alice","bob"])", /*audience_authoritative=*/1);
    sqlite3_exec(db,
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-er','default','user_provided','store','standard','public','src-er',"
        "'facade','1','1',0,'[]',1,'her','keep','2026-06-01T09:00:00Z');"
        "UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-er\"}]' WHERE id='s-erased';",
        nullptr, nullptr, nullptr);
    seed_cg(db, "s-erased", "grounded");
    cg.rebuild(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
    EXPECT_EQ(cg.read(conn, "default", "alice::bob").grounded.size(), 1u);
    sqlite3_exec(db, "UPDATE engrams SET erased_at='2026-06-03T00:00:00Z' WHERE id='eng-er'", nullptr, nullptr, nullptr);
    EXPECT_TRUE(cg.read(conn, "default", "alice::bob").grounded.empty());

    // 3. P1 #2: Undated witness must NOT authorize historical non-authoritative common ground.
    seed_stmt(db, "s-ud-cg", "undated fact", R"(["alice","bob"])", /*audience_authoritative=*/0);
    sqlite3_exec(db,
        "UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-ud-cg\"}]' WHERE id='s-ud-cg';"
        "INSERT INTO source_documents(tenant_id,holder_id,engram_ref,registered_at) VALUES"
        "('default','alice','eng-ud-cg',''), ('default','bob','eng-ud-cg','');",
        nullptr, nullptr, nullptr);
    seed_cg(db, "s-ud-cg", "grounded");
    EXPECT_TRUE(starling::tom::common_ground::query(
        *adapter, "alice", "bob", "default", "2026-06-05T00:00:00Z").empty());

    // 4. P2 #8: Future repair/supersede act on a legacy grounded row must NOT erase earlier grounded history!
    {
        auto adapter4 = SqliteAdapter::open(":memory:");
        sqlite3* db4 = adapter4->connection().raw();
        seed_stmt(db4, "s-rep-fut", "harbor_open", R"(["alice","bob"])", /*audience_authoritative=*/1);
        sqlite3_exec(db4,
            "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at) VALUES"
            "('cg-rep-fut','default','s-rep-fut','suspected_diverge','[\"alice\",\"bob\"]',"
            "'2026-06-01T09:00:00Z','2026-06-01T09:00:00Z','2026-06-05T00:00:00Z');"
            "INSERT INTO grounding_acts(id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at) VALUES"
            "('ga-fut-rep','default','cg-rep-fut','s-rep-fut','repair','bob','2026-06-05T00:00:00Z');",
            nullptr, nullptr, nullptr);
        const auto at_d3 = starling::tom::common_ground::query(
            *adapter4, "alice", "bob", "default", "2026-06-03T00:00:00Z");
        ASSERT_EQ(at_d3.size(), 1u);
        EXPECT_EQ(at_d3[0].statement_id, "s-rep-fut");
        EXPECT_EQ(at_d3[0].status, "grounded");
        const auto at_d5 = starling::tom::common_ground::query(
            *adapter4, "alice", "bob", "default", "2026-06-05T00:00:00Z");
        ASSERT_EQ(at_d5.size(), 1u);
        EXPECT_EQ(at_d5[0].status, "suspected_diverge");

        // P2 #3: Empty/unconfirmed grounded_at with a future repair act must stay asserted_unack, NOT grounded!
        seed_stmt(db4, "s-unack-fut", "harbor_draft", R"(["alice","bob"])", /*audience_authoritative=*/1);
        sqlite3_exec(db4,
            "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at) VALUES"
            "('cg-unack-fut','default','s-unack-fut','suspected_diverge','[\"alice\",\"bob\"]',"
            "NULL,'2026-06-01T09:00:00Z','2026-06-04T00:00:00Z');"
            "INSERT INTO grounding_acts(id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at) VALUES"
            "('ga-unack-rep','default','cg-unack-fut','s-unack-fut','repair','bob','2026-06-04T00:00:00Z');",
            nullptr, nullptr, nullptr);
        const auto unack_d3 = starling::tom::common_ground::query(
            *adapter4, "alice", "bob", "default", "2026-06-03T00:00:00Z");
        ASSERT_EQ(unack_d3.size(), 2u);
        for (const auto& row : unack_d3) {
            if (row.statement_id == "s-unack-fut") {
                EXPECT_EQ(row.status, "asserted_unack");
            }
        }
    }

    // 5. P1 #4: Materialized CommonGroundContainer::read filters expired valid_to & respects include_volatile!
    {
        auto adapter5 = SqliteAdapter::open(":memory:");
        Connection& conn5 = adapter5->connection();
        sqlite3* db5 = conn5.raw();
        seed_stmt(db5, "s-exp-pub", "temp_harbor_pass", R"(["alice","bob"])", /*audience_authoritative=*/1);
        seed_stmt(db5, "s-vol-pub", "volatile_signal", R"(["alice","bob"])", /*audience_authoritative=*/1);
        sqlite3_exec(db5,
            "UPDATE statements SET valid_to='2026-06-04T00:00:00Z' WHERE id='s-exp-pub';"
            "UPDATE statements SET consolidation_state='volatile' WHERE id='s-vol-pub';",
            nullptr, nullptr, nullptr);
        seed_cg(db5, "s-exp-pub", "grounded");
        seed_cg(db5, "s-vol-pub", "grounded");

        CommonGroundContainer cg5(*adapter5);
        cg5.rebuild(conn5, "default", "alice::bob", "2026-06-02T00:00:00Z");

        const auto v_valid = cg5.read(conn5, "default", "alice::bob", "2026-06-03T00:00:00Z", true);
        ASSERT_EQ(v_valid.grounded.size(), 2u);

        const auto v_expired = cg5.read(conn5, "default", "alice::bob", "2026-06-05T00:00:00Z", true);
        ASSERT_EQ(v_expired.grounded.size(), 1u);
        EXPECT_NE(v_expired.grounded[0].find("volatile_signal"), std::string::npos);

        const auto v_no_vol = cg5.read(conn5, "default", "alice::bob", "2026-06-05T00:00:00Z", false);
        EXPECT_TRUE(v_no_vol.grounded.empty());
    }
}

TEST(CommonGroundRead, HistoricalContainerReadIgnoresFutureAckRetainsPreWithdrawAndSurvivesV42Timeout) {
    // 1. P1 #4: Future day-5 ack + rebuild must NOT appear grounded on day 2;
    //    day-6 withdrawal + rebuild must STILL appear grounded on day 5!
    {
        auto adapter = SqliteAdapter::open(":memory:");
        Connection& conn = adapter->connection();
        sqlite3* db = conn.raw();
        seed_stmt(db, "s-cg-hist", "shared_dock_code", R"(["alice","bob"])", /*audience_authoritative=*/1);
        starling::tom::CommonGroundWriter writer(*adapter);
        const std::string cg_id = writer.assert_(
            conn, "default", "s-cg-hist", {"alice", "bob"}, "2026-06-04T00:00:00Z");
        writer.acknowledge(conn, cg_id, "bob", "2026-06-05T00:00:00Z");

        CommonGroundContainer cg(*adapter);
        cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");

        const auto at_day2 = cg.read(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
        EXPECT_TRUE(at_day2.found);
        EXPECT_TRUE(at_day2.grounded.empty());
        EXPECT_TRUE(at_day2.asserted_unack.empty());

        const auto at_day4 = cg.read(conn, "default", "alice::bob", "2026-06-04T12:00:00Z");
        EXPECT_TRUE(at_day4.grounded.empty());
        EXPECT_EQ(at_day4.asserted_unack.size(), 1u);

        writer.withdraw(conn, cg_id, "alice", "2026-06-06T00:00:00Z");
        cg.rebuild(conn, "default", "alice::bob", "2026-06-06T00:00:00Z");

        EXPECT_TRUE(cg.read(conn, "default", "alice::bob").grounded.empty());
        const auto at_day5 = cg.read(conn, "default", "alice::bob", "2026-06-05T12:00:00Z");
        ASSERT_EQ(at_day5.grounded.size(), 1u);
        EXPECT_NE(at_day5.grounded[0].find("shared_dock_code"), std::string::npos);
    }

    // 2. P2 #7: Upgraded v42 timeout row (status='suspected_diverge', day-1 assert act, no timeout act, updated_at=day-3)
    //    resolves to asserted_unack on day 2 and suspected_diverge on day 3 & day 4!
    {
        auto adapter = SqliteAdapter::open(":memory:");
        sqlite3* db = adapter->connection().raw();
        seed_stmt(db, "s-v42-to", "timeout_target", R"(["alice","bob"])", /*audience_authoritative=*/1);
        ASSERT_EQ(sqlite3_exec(db,
            "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at) VALUES"
            "('cg-v42-to','default','s-v42-to','suspected_diverge','[\"alice\",\"bob\"]',NULL,'2026-06-01T00:00:00Z','2026-06-03T00:00:00Z');"
            "INSERT INTO grounding_acts(id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at) VALUES"
            "('ga-v42-assert','default','cg-v42-to','s-v42-to','assert','','2026-06-01T00:00:00Z');",
            nullptr, nullptr, nullptr), SQLITE_OK);

        const auto d2 = starling::tom::common_ground::query(
            *adapter, "alice", "bob", "default", "2026-06-02T00:00:00Z");
        ASSERT_EQ(d2.size(), 1u);
        EXPECT_EQ(d2[0].status, "asserted_unack");

        for (const char* ts : {"2026-06-03T00:00:00Z", "2026-06-04T00:00:00Z"}) {
            const auto d = starling::tom::common_ground::query(
                *adapter, "alice", "bob", "default", ts);
            ASSERT_EQ(d.size(), 1u);
            EXPECT_EQ(d[0].status, "suspected_diverge") << ts;
        }
    }

    // 3. P2-7: Upgraded v42 timeout acknowledged on day 5 backfills day-3 timeout act so
    //    days 3-4 stay suspected_diverge while day 2 stays asserted_unack and day 5+ is grounded!
    {
        auto adapter = SqliteAdapter::open(":memory:");
        Connection& conn = adapter->connection();
        sqlite3* db = conn.raw();
        seed_stmt(db, "s-v42-to-ack", "reack_timeout_target", R"(["alice","bob"])",
                  /*audience_authoritative=*/1);
        ASSERT_EQ(sqlite3_exec(db,
            "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at) VALUES"
            "('cg-v42-to-ack','default','s-v42-to-ack','suspected_diverge','[\"alice\",\"bob\"]',NULL,'2026-06-01T00:00:00Z','2026-06-03T00:00:00Z');"
            "INSERT INTO grounding_acts(id,tenant_id,common_ground_id,statement_id,act,actor_cognizer_id,occurred_at) VALUES"
            "('ga-v42-to-assert','default','cg-v42-to-ack','s-v42-to-ack','assert','','2026-06-01T00:00:00Z');",
            nullptr, nullptr, nullptr), SQLITE_OK);

        starling::tom::CommonGroundWriter writer(*adapter);
        writer.acknowledge(conn, "cg-v42-to-ack", "bob", "2026-06-05T00:00:00Z");

        const auto q2 = starling::tom::common_ground::query(
            *adapter, "alice", "bob", "default", "2026-06-02T00:00:00Z");
        ASSERT_EQ(q2.size(), 1u);
        EXPECT_EQ(q2[0].status, "asserted_unack");

        for (const char* ts : {"2026-06-03T00:00:00Z", "2026-06-04T00:00:00Z"}) {
            const auto qd = starling::tom::common_ground::query(
                *adapter, "alice", "bob", "default", ts);
            ASSERT_EQ(qd.size(), 1u);
            EXPECT_EQ(qd[0].status, "suspected_diverge") << ts;
        }

        const auto q5 = starling::tom::common_ground::query(
            *adapter, "alice", "bob", "default", "2026-06-05T00:00:00Z");
        ASSERT_EQ(q5.size(), 1u);
        EXPECT_EQ(q5[0].status, "grounded");

        CommonGroundContainer cg(*adapter);
        cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
        EXPECT_EQ(cg.read(conn, "default", "alice::bob", "2026-06-02T00:00:00Z").asserted_unack.size(), 1u);
        EXPECT_EQ(cg.read(conn, "default", "alice::bob", "2026-06-04T00:00:00Z").suspected_diverge.size(), 1u);
        EXPECT_EQ(cg.read(conn, "default", "alice::bob", "2026-06-05T00:00:00Z").grounded.size(), 1u);
        EXPECT_EQ(cg.read(conn, "default", "alice::bob").grounded.size(), 1u);
    }

    // 4. P2-7: Legacy timeout row with 0 rows in grounding_acts, created_at=day 1,
    //    status='suspected_diverge', updated_at=day 3 -> day 2 is asserted_unack,
    //    days 3-4 are suspected_diverge BOTH before AND after a day-5 acknowledge!
    {
        auto adapter = SqliteAdapter::open(":memory:");
        Connection& conn = adapter->connection();
        sqlite3* db = conn.raw();
        seed_stmt(db, "s-empty-acts-to", "empty_acts_timeout_target", R"(["alice","bob"])",
                  /*audience_authoritative=*/1);
        ASSERT_EQ(sqlite3_exec(db,
            "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at) VALUES"
            "('cg-empty-to','default','s-empty-acts-to','suspected_diverge','[\"alice\",\"bob\"]',"
            "NULL,'2026-06-01T00:00:00Z','2026-06-03T00:00:00Z');",
            nullptr, nullptr, nullptr), SQLITE_OK);

        const auto pre_d2 = starling::tom::common_ground::query(
            *adapter, "alice", "bob", "default", "2026-06-02T00:00:00Z");
        ASSERT_EQ(pre_d2.size(), 1u);
        EXPECT_EQ(pre_d2[0].status, "asserted_unack");
        for (const char* ts : {"2026-06-03T00:00:00Z", "2026-06-04T00:00:00Z"}) {
            const auto pre_d = starling::tom::common_ground::query(
                *adapter, "alice", "bob", "default", ts);
            ASSERT_EQ(pre_d.size(), 1u);
            EXPECT_EQ(pre_d[0].status, "suspected_diverge") << ts;
        }

        starling::tom::CommonGroundWriter writer(*adapter);
        writer.acknowledge(conn, "cg-empty-to", "bob", "2026-06-05T00:00:00Z");

        const auto post_d2 = starling::tom::common_ground::query(
            *adapter, "alice", "bob", "default", "2026-06-02T00:00:00Z");
        ASSERT_EQ(post_d2.size(), 1u);
        EXPECT_EQ(post_d2[0].status, "asserted_unack");
        for (const char* ts : {"2026-06-03T00:00:00Z", "2026-06-04T00:00:00Z"}) {
            const auto post_d = starling::tom::common_ground::query(
                *adapter, "alice", "bob", "default", ts);
            ASSERT_EQ(post_d.size(), 1u);
            EXPECT_EQ(post_d[0].status, "suspected_diverge") << ts;
        }
        const auto post_d5 = starling::tom::common_ground::query(
            *adapter, "alice", "bob", "default", "2026-06-05T00:00:00Z");
        ASSERT_EQ(post_d5.size(), 1u);
        EXPECT_EQ(post_d5[0].status, "grounded");

        CommonGroundContainer cg(*adapter);
        cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
        EXPECT_EQ(cg.read(conn, "default", "alice::bob", "2026-06-02T00:00:00Z").asserted_unack.size(), 1u);
        EXPECT_EQ(cg.read(conn, "default", "alice::bob", "2026-06-03T00:00:00Z").suspected_diverge.size(), 1u);
        EXPECT_EQ(cg.read(conn, "default", "alice::bob", "2026-06-04T00:00:00Z").suspected_diverge.size(), 1u);
        EXPECT_EQ(cg.read(conn, "default", "alice::bob", "2026-06-05T00:00:00Z").grounded.size(), 1u);
    }
}

TEST(CommonGroundRead, LiveReadMatchesChronologicalReplayAndKeepsMaterializedLegacyAlongsideUnrelatedCg) {
    // 1. Additional P2 #2: Day-4 repair followed by late-arriving day-3 ack + rebuild:
    //    BOTH omitted as_of AND explicit current UTC resolve chronologically to suspected_diverge.
    {
        auto adapter = SqliteAdapter::open(":memory:");
        Connection& conn = adapter->connection();
        sqlite3* db = conn.raw();
        seed_stmt(db, "s-late-ack", "late_ack_dock", R"(["alice","bob"])",
                  /*audience_authoritative=*/1);
        starling::tom::CommonGroundWriter writer(*adapter);
        const std::string cg_id = writer.assert_(
            conn, "default", "s-late-ack", {"alice", "bob"}, "2026-06-01T00:00:00Z");
        writer.repair(conn, cg_id, "bob", "2026-06-04T00:00:00Z");
        writer.acknowledge(conn, cg_id, "bob", "2026-06-03T00:00:00Z");

        CommonGroundContainer cg(*adapter);
        cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");

        const std::string explicit_now =
            starling::persistence::detail::iso8601_utc(std::chrono::system_clock::now());
        const auto v_live = cg.read(conn, "default", "alice::bob");
        const auto v_exp = cg.read(conn, "default", "alice::bob", explicit_now);
        EXPECT_TRUE(v_live.grounded.empty());
        EXPECT_TRUE(v_exp.grounded.empty());
        ASSERT_EQ(v_live.suspected_diverge.size(), 1u);
        ASSERT_EQ(v_exp.suspected_diverge.size(), 1u);
        EXPECT_NE(v_live.suspected_diverge[0].find("late_ack_dock"), std::string::npos);
        EXPECT_NE(v_exp.suspected_diverge[0].find("late_ack_dock"), std::string::npos);
    }

    // 2. Additional P2 #3: Legacy materialized-only grounded schedule on day 2 + unrelated
    //    day-5 assert in common_ground for same party scope still returns day-2 schedule!
    {
        auto adapter = SqliteAdapter::open(":memory:");
        Connection& conn = adapter->connection();
        sqlite3* db = conn.raw();
        seed_stmt(db, "s-mat-legacy", "mat_legacy_ferry", R"(["alice","bob"])",
                  /*audience_authoritative=*/1);
        seed_stmt(db, "s-other-unack", "unrelated_new_draft", R"(["alice","bob"])",
                  /*audience_authoritative=*/1);
        ASSERT_EQ(sqlite3_exec(db,
            "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,"
            "content_json,version,created_at,updated_at) VALUES("
            "'c-mat-leg','default','common_ground','alice::bob','{}',"
            "'{\"grounded\":[\"s-mat-legacy\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
            "1,'2026-06-02T00:00:00Z','2026-06-02T00:00:00Z');",
            nullptr, nullptr, nullptr), SQLITE_OK);
        starling::tom::CommonGroundWriter writer(*adapter);
        (void)writer.assert_(conn, "default", "s-other-unack", {"alice", "bob"}, "2026-06-05T00:00:00Z");

        CommonGroundContainer cg(*adapter);
        const auto v_exp = cg.read(conn, "default", "alice::bob", "2026-06-06T00:00:00Z");
        ASSERT_EQ(v_exp.grounded.size(), 1u);
        EXPECT_NE(v_exp.grounded[0].find("mat_legacy_ferry"), std::string::npos);
        ASSERT_EQ(v_exp.asserted_unack.size(), 1u);
        EXPECT_NE(v_exp.asserted_unack[0].find("unrelated_new_draft"), std::string::npos);

        const auto v_live = cg.read(conn, "default", "alice::bob");
        ASSERT_EQ(v_live.grounded.size(), 1u);
        EXPECT_NE(v_live.grounded[0].find("mat_legacy_ferry"), std::string::npos);
        ASSERT_EQ(v_live.asserted_unack.size(), 1u);

        // Additional P2 #3: rebuild preserves materialized-only day-2 schedule in containers.content_json
        // AND day-2 read returns it while hiding day-5 assertion!
        cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
        {
            sqlite3_stmt* cr = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                db, "SELECT content_json FROM containers WHERE id='c-mat-leg'", -1, &cr, nullptr), SQLITE_OK);
            ASSERT_EQ(sqlite3_step(cr), SQLITE_ROW);
            const std::string cj = starling::persistence::detail::column_text_exact(cr, 0);
            sqlite3_finalize(cr);
            EXPECT_NE(cj.find("s-mat-legacy"), std::string::npos) << cj;
            EXPECT_NE(cj.find("s-other-unack"), std::string::npos) << cj;
        }
        const auto v_d2 = cg.read(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
        ASSERT_EQ(v_d2.grounded.size(), 1u);
        EXPECT_NE(v_d2.grounded[0].find("mat_legacy_ferry"), std::string::npos);
        EXPECT_TRUE(v_d2.asserted_unack.empty());
    }

    // 3. Additional P2 #2: Materialized container with created_at='2099-01-01T00:00:00Z' returns empty
    //    for BOTH omitted as_of AND explicit current UTC!
    {
        auto adapter = SqliteAdapter::open(":memory:");
        Connection& conn = adapter->connection();
        sqlite3* db = conn.raw();
        seed_stmt(db, "s-fut-container", "future_container_item", R"(["alice","bob"])",
                  /*audience_authoritative=*/1);
        ASSERT_EQ(sqlite3_exec(db,
            "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,"
            "content_json,version,created_at,updated_at) VALUES("
            "'c-fut-2099','default','common_ground','alice::bob','{}',"
            "'{\"grounded\":[\"s-fut-container\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
            "1,'2099-01-01T00:00:00Z','2099-01-01T00:00:00Z');",
            nullptr, nullptr, nullptr), SQLITE_OK);

        CommonGroundContainer cg(*adapter);
        const std::string explicit_now =
            starling::persistence::detail::iso8601_utc(std::chrono::system_clock::now());
        const auto v_omitted = cg.read(conn, "default", "alice::bob");
        const auto v_explicit = cg.read(conn, "default", "alice::bob", explicit_now);
        EXPECT_TRUE(v_omitted.found);
        EXPECT_TRUE(v_omitted.grounded.empty());
        EXPECT_TRUE(v_explicit.found);
        EXPECT_TRUE(v_explicit.grounded.empty());
    }
}

TEST(CommonGroundRead, ReassertSameStatementOnMaterializedLegacyContainerPreservesDay2BeforeAndAfterRebuild) {
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    seed_stmt(db, "s-same-sched", "harbor_ferry_schedule", R"(["alice","bob"])",
              /*audience_authoritative=*/1);
    ASSERT_EQ(sqlite3_exec(db,
        "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,"
        "content_json,version,created_at,updated_at) VALUES("
        "'c-reassert-leg','default','common_ground','alice::bob','{}',"
        "'{\"grounded\":[\"s-same-sched\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
        "1,'2026-06-02T00:00:00Z','2026-06-02T00:00:00Z');",
        nullptr, nullptr, nullptr), SQLITE_OK);

    // Day-5 reassertion of the EXACT SAME statement_id into common_ground.
    starling::tom::CommonGroundWriter writer(*adapter);
    (void)writer.assert_(conn, "default", "s-same-sched", {"alice", "bob"}, "2026-06-05T00:00:00Z");

    CommonGroundContainer cg(*adapter);

    // BEFORE rebuild: day 2 stays grounded (not asserted_unack), day 5 is asserted_unack (not grounded).
    const auto pre_d2 = cg.read(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
    ASSERT_EQ(pre_d2.grounded.size(), 1u);
    EXPECT_NE(pre_d2.grounded[0].find("harbor_ferry_schedule"), std::string::npos);
    EXPECT_TRUE(pre_d2.asserted_unack.empty());

    const auto pre_d5 = cg.read(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
    EXPECT_TRUE(pre_d5.grounded.empty());
    ASSERT_EQ(pre_d5.asserted_unack.size(), 1u);
    EXPECT_NE(pre_d5.asserted_unack[0].find("harbor_ferry_schedule"), std::string::npos);

    // AFTER rebuild: legacy_materialized preserves day-2 grounded across rebuilds while day 5 stays asserted_unack!
    cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
    const auto post_d2 = cg.read(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
    ASSERT_EQ(post_d2.grounded.size(), 1u);
    EXPECT_NE(post_d2.grounded[0].find("harbor_ferry_schedule"), std::string::npos);
    EXPECT_TRUE(post_d2.asserted_unack.empty());

    const auto post_d5 = cg.read(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
    EXPECT_TRUE(post_d5.grounded.empty());
    ASSERT_EQ(post_d5.asserted_unack.size(), 1u);
    EXPECT_NE(post_d5.asserted_unack[0].find("harbor_ferry_schedule"), std::string::npos);

    // Second rebuild on day 6 still retains day-2 legacy_materialized history.
    cg.rebuild(conn, "default", "alice::bob", "2026-06-06T00:00:00Z");
    const auto post2_d2 = cg.read(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
    ASSERT_EQ(post2_d2.grounded.size(), 1u);
    EXPECT_NE(post2_d2.grounded[0].find("harbor_ferry_schedule"), std::string::npos);
    EXPECT_TRUE(post2_d2.asserted_unack.empty());
}

TEST(CommonGroundRead, MaintenanceRebuildBeforeReassertionAtSameTimestampPreservesDay2Grounded) {
    // Round 9 Finding #6: Maintenance rebuild at D5 BEFORE s-sched is asserted at D5
    // bumps containers.updated_at to D5, yet records s-sched into legacy_materialized
    // so D2 stays grounded both immediately after assert_(D5) AND after subsequent rebuilds!
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    seed_stmt(db, "s-maint-sched", "harbor_maint_schedule", R"(["alice","bob"])",
              /*audience_authoritative=*/1);
    ASSERT_EQ(sqlite3_exec(db,
        "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,"
        "content_json,version,created_at,updated_at) VALUES("
        "'c-maint-leg','default','common_ground','alice::bob','{}',"
        "'{\"grounded\":[\"s-maint-sched\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
        "1,'2026-06-02T00:00:00Z','2026-06-02T00:00:00Z');",
        nullptr, nullptr, nullptr), SQLITE_OK);

    CommonGroundContainer cg(*adapter);
    // Maintenance rebuild at D5 BEFORE assert_(D5).
    cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");

    starling::tom::CommonGroundWriter writer(*adapter);
    (void)writer.assert_(conn, "default", "s-maint-sched", {"alice", "bob"}, "2026-06-05T00:00:00Z");

    auto verify = [&]() {
        const auto d2 = cg.read(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
        ASSERT_EQ(d2.grounded.size(), 1u);
        EXPECT_NE(d2.grounded[0].find("harbor_maint_schedule"), std::string::npos);
        EXPECT_TRUE(d2.asserted_unack.empty());

        const auto d5 = cg.read(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
        EXPECT_TRUE(d5.grounded.empty());
        ASSERT_EQ(d5.asserted_unack.size(), 1u);
        EXPECT_NE(d5.asserted_unack[0].find("harbor_maint_schedule"), std::string::npos);
    };

    verify();
    cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
    verify();
    cg.rebuild(conn, "default", "alice::bob", "2026-06-06T00:00:00Z");
    verify();
}

TEST(CommonGroundRead, Round9MaintenanceRebuildWithoutLegacyMatSurvivesRound10ReassertionAndNegativeControl) {
    // Round 10 P2 #7: Simulated Round 9 D5 maintenance rebuild (NO legacy_materialized key,
    // created_at=D2, updated_at=D5) -> Round 10 D5 reassertion -> second D5 rebuild preserves
    // D2 grounded; meanwhile a fresh D5 assert_ + D5 rebuild (asserted_unack) is NOT returned at D2!
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    seed_stmt(db, "s-r9-leg", "round9_ferry_sched", R"(["alice","bob"])",
              /*audience_authoritative=*/1);
    seed_stmt(db, "s-r10-fresh", "round10_fresh_unack", R"(["alice","bob"])",
              /*audience_authoritative=*/1);
    ASSERT_EQ(sqlite3_exec(db,
        "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,"
        "content_json,version,created_at,updated_at) VALUES("
        "'c-r9-maint','default','common_ground','alice::bob','{}',"
        "'{\"grounded\":[\"s-r9-leg\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
        "2,'2026-06-02T00:00:00Z','2026-06-05T00:00:00Z');",
        nullptr, nullptr, nullptr), SQLITE_OK);

    starling::tom::CommonGroundWriter writer(*adapter);
    (void)writer.assert_(conn, "default", "s-r9-leg", {"alice", "bob"}, "2026-06-05T00:00:00Z");
    (void)writer.assert_(conn, "default", "s-r10-fresh", {"alice", "bob"}, "2026-06-05T00:00:00Z");

    CommonGroundContainer cg(*adapter);
    auto verify = [&]() {
        const auto d2 = cg.read(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
        ASSERT_EQ(d2.grounded.size(), 1u);
        EXPECT_NE(d2.grounded[0].find("round9_ferry_sched"), std::string::npos);
        EXPECT_TRUE(d2.asserted_unack.empty());

        const auto d5 = cg.read(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
        EXPECT_TRUE(d5.grounded.empty());
        EXPECT_EQ(d5.asserted_unack.size(), 2u);
    };

    verify();
    cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
    verify();
    cg.rebuild(conn, "default", "alice::bob", "2026-06-06T00:00:00Z");
    verify();
}

TEST(CommonGroundRead, LaterGroundedItemAtD5RebuildNeverBackdatesToD2) {
    // Round 11 P2 #9: Grounding a second item on D5 and rebuilding at D5/D6 must NOT
    // backdate the D5-grounded item into D2 historical reads (while D2 item stays visible).
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    seed_stmt(db, "s-d2-old", "summer_schedule", R"(["alice","bob"])",
              /*audience_authoritative=*/1);
    seed_stmt(db, "s-d5-new", "winter_schedule", R"(["alice","bob"])",
              /*audience_authoritative=*/1);

    starling::tom::CommonGroundWriter writer(*adapter);
    CommonGroundContainer cg(*adapter);

    const std::string cid_old =
        writer.assert_(conn, "default", "s-d2-old", {"alice", "bob"}, "2026-06-02T00:00:00Z");
    writer.acknowledge(conn, cid_old, "bob", "2026-06-02T00:00:00Z");
    cg.rebuild(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");

    const std::string cid_new =
        writer.assert_(conn, "default", "s-d5-new", {"alice", "bob"}, "2026-06-05T00:00:00Z");
    writer.acknowledge(conn, cid_new, "bob", "2026-06-05T00:00:00Z");

    auto check_d2_only_summer = [&]() {
        const auto d2 = cg.read(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
        ASSERT_EQ(d2.grounded.size(), 1u);
        EXPECT_NE(d2.grounded[0].find("summer_schedule"), std::string::npos);
        const auto d5 = cg.read(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
        EXPECT_EQ(d5.grounded.size(), 2u);
    };

    check_d2_only_summer();
    cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
    check_d2_only_summer();
    cg.rebuild(conn, "default", "alice::bob", "2026-06-06T00:00:00Z");
    check_d2_only_summer();
}

TEST(CommonGroundRead, Round12D5AckOnCrossingContainerPreservesD2Grounded) {
    // Round 12 P2 #7: Acknowledging a reasserted summer statement at D5 on a pre-ledger
    // D2-created / D5-updated container (without legacy_materialized) must preserve D2
    // history immediately and across subsequent D5/D6 rebuilds, while a fresh D5 item
    // grounded at D5 still never backdates to D2.
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    seed_stmt(db, "s-r12-summer", "summer_schedule", R"(["alice","bob"])",
              /*audience_authoritative=*/1);
    seed_stmt(db, "s-r12-winter", "winter_schedule", R"(["alice","bob"])",
              /*audience_authoritative=*/1);
    ASSERT_EQ(sqlite3_exec(db,
        "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,"
        "content_json,version,created_at,updated_at) VALUES("
        "'c-r12-cross','default','common_ground','alice::bob','{}',"
        "'{\"grounded\":[\"s-r12-summer\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
        "2,'2026-06-02T00:00:00Z','2026-06-05T00:00:00Z');",
        nullptr, nullptr, nullptr), SQLITE_OK);

    starling::tom::CommonGroundWriter writer(*adapter);
    CommonGroundContainer cg(*adapter);

    const std::string cid_sum =
        writer.assert_(conn, "default", "s-r12-summer", {"alice", "bob"}, "2026-06-05T00:00:00Z");
    const std::string cid_win =
        writer.assert_(conn, "default", "s-r12-winter", {"alice", "bob"}, "2026-06-05T00:00:00Z");

    auto check_d2 = [&]() {
        const auto d2 = cg.read(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
        ASSERT_EQ(d2.grounded.size(), 1u);
        EXPECT_NE(d2.grounded[0].find("summer_schedule"), std::string::npos);
        EXPECT_TRUE(d2.asserted_unack.empty());
    };

    check_d2();
    writer.acknowledge(conn, cid_sum, "bob", "2026-06-05T00:00:00Z");
    writer.acknowledge(conn, cid_win, "bob", "2026-06-05T00:00:00Z");
    check_d2();
    cg.rebuild(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
    check_d2();
    const auto d5 = cg.read(conn, "default", "alice::bob", "2026-06-05T00:00:00Z");
    EXPECT_EQ(d5.grounded.size(), 2u);
    cg.rebuild(conn, "default", "alice::bob", "2026-06-06T00:00:00Z");
    check_d2();
}

TEST(CommonGroundRead, Round13WriterSnapshotBumpsVersionAndUpgradeAfterAssertPreservesD2) {
    // Round 13 P2 #6 & #7:
    // (a) assert_ snapshotting legacy_materialized bumps containers.version so a concurrent
    //     CAS rebuild reading the old version fails with ConcurrentRebuildError.
    // (b) When a DB was upgraded between a legacy D5 assert_ (no legacy_materialized) and
    //     a D5 acknowledge, acknowledge snapshots legacy_materialized and bumps version so
    //     D2 history survives immediately and across D5/D6 rebuilds.
    auto adapter = SqliteAdapter::open(":memory:");
    Connection& conn = adapter->connection();
    sqlite3* db = conn.raw();
    seed_stmt(db, "s-r13-cas", "summer_cas_schedule", R"(["alice","bob"])",
              /*audience_authoritative=*/1);
    seed_stmt(db, "s-r13-upg", "summer_upg_schedule", R"(["carol","dave"])",
              /*audience_authoritative=*/1);
    ASSERT_EQ(sqlite3_exec(db,
        "INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,"
        "content_json,version,created_at,updated_at) VALUES"
        "('c-r13-cas','default','common_ground','alice::bob','{}',"
        "'{\"grounded\":[\"s-r13-cas\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
        "2,'2026-06-02T00:00:00Z','2026-06-05T00:00:00Z'),"
        "('c-r13-upg','default','common_ground','carol::dave','{}',"
        "'{\"grounded\":[\"s-r13-upg\"],\"asserted_unack\":[],\"suspected_diverge\":[]}',"
        "2,'2026-06-02T00:00:00Z','2026-06-05T00:00:00Z');",
        nullptr, nullptr, nullptr), SQLITE_OK);

    starling::tom::CommonGroundWriter writer(*adapter);
    CommonGroundContainer cg(*adapter);

    // (a) assert_ bumps version 2 -> 3 when snapshotting legacy_materialized.
    (void)writer.assert_(conn, "default", "s-r13-cas", {"alice", "bob"}, "2026-06-05T00:00:00Z");
    const auto cas_view = cg.read(conn, "default", "alice::bob", "2026-06-02T00:00:00Z");
    EXPECT_EQ(cas_view.version, 3);
    ASSERT_EQ(cas_view.grounded.size(), 1u);
    EXPECT_NE(cas_view.grounded[0].find("summer_cas_schedule"), std::string::npos);

    // (b) Simulate legacy R12 D5 assert_ directly in common_ground without legacy_materialized.
    ASSERT_EQ(sqlite3_exec(db,
        "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,created_at,updated_at) "
        "VALUES('cg-r12-legacy','default','s-r13-upg','asserted_unack','[\"carol\",\"dave\"]',"
        "'2026-06-05T00:00:00Z','2026-06-05T00:00:00Z');"
        "INSERT INTO grounding_acts(id,tenant_id,common_ground_id,act,actor_cognizer_id,statement_id,occurred_at,metadata_json) "
        "VALUES('act-r12-legacy','default','cg-r12-legacy','assert','','s-r13-upg','2026-06-05T00:00:00Z','{}');",
        nullptr, nullptr, nullptr), SQLITE_OK);

    writer.acknowledge(conn, "cg-r12-legacy", "dave", "2026-06-05T00:00:00Z");
    auto check_upg_d2 = [&](int min_ver) {
        const auto d2 = cg.read(conn, "default", "carol::dave", "2026-06-02T00:00:00Z");
        EXPECT_GE(d2.version, min_ver);
        ASSERT_EQ(d2.grounded.size(), 1u);
        EXPECT_NE(d2.grounded[0].find("summer_upg_schedule"), std::string::npos);
    };
    check_upg_d2(3);
    cg.rebuild(conn, "default", "carol::dave", "2026-06-05T00:00:00Z");
    check_upg_d2(4);
    cg.rebuild(conn, "default", "carol::dave", "2026-06-06T00:00:00Z");
    check_upg_d2(5);
}
