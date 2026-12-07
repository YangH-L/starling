#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/migration_runner.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/prospective/commitment_engine.hpp"
#include "starling/tom/mentalizing.hpp"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace starling::tom::mentalizing {
namespace {

constexpr const char* kTenant = "t1";
constexpr const char* kAsOf = "2026-06-12T12:00:00Z";

std::unique_ptr<persistence::SqliteAdapter> make_adapter() {
    auto adapter = persistence::SqliteAdapter::open(":memory:");
    persistence::MigrationRunner(adapter->connection().raw()).migrate_to_latest();
    return adapter;
}

void seed_engram(persistence::Connection& conn, const std::string& id) {
    persistence::Stmt st(
        conn.raw(),
        "INSERT INTO engrams(id,tenant_id,content_hash,source_kind,ingest_policy,"
        "ingest_mode,privacy_class,retention_mode,created_at,adapter_name,"
        "adapter_version,source_item_id,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving) "
        "VALUES(?1,'t1','hash-x','user_input','store','whole_record',"
        "'internal','audit_retain','2026-06-01T00:00:00Z','direct','1',?1,'1',0,'[]',1)");
    st.bind(id);
    st.step_done();
}

void seed_commitment(persistence::Connection& conn,
                     const std::string& id,
                     const std::string& holder,
                     const std::string& object_value,
                     const std::string& evidence_json,
                     const std::string& consolidation = "consolidated",
                     const std::string& review = "approved",
                     const std::string& valid_from_sql = "''",
                     const std::string& valid_to_sql = "''",
                     const std::string& cmt_state = "ACTIVE",
                     const std::string& deadline = "2026-06-20T00:00:00Z") {
    const std::string sql =
        "INSERT INTO statements("
        "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
        "predicate,object_kind,object_value,canonical_object_hash,"
        "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
        "valid_from,valid_to,salience,affect_json,activation,last_accessed,"
        "provenance,evidence_json,source_spans_json,perceived_by_json,"
        "consolidation_state,review_status,derived_from_json,derived_depth,"
        "nesting_depth,created_at,updated_at) VALUES("
        "?1,'t1',?2,'first_person','cognizer','bob','promises','str',?3,"
        "?4,'v1','commits','pos',0.9,'2026-06-10T10:00:00Z'," +
        valid_from_sql + "," + valid_to_sql +
        ",0.5,'{}',0.0,'2026-06-10T10:00:00Z','user_input',?5,'[]','[]',"
        "?6,?7,'[]',0,0,'2026-06-10T10:00:00Z','2026-06-10T10:00:00Z')";
    {
        persistence::Stmt st(conn.raw(), sql.c_str());
        st.bind(id, holder, object_value, "h-" + id, evidence_json, consolidation, review);
        st.step_done();
    }
    {
        persistence::Stmt cm(
            conn.raw(),
            "INSERT INTO commitments(tenant_id,stmt_id,state,broken_count,deadline,"
            "created_at,updated_at) VALUES('t1',?1,?2,0,?3,"
            "'2026-06-10T10:00:00Z','2026-06-10T10:00:00Z')");
        cm.bind(id, cmt_state, deadline);
        cm.step_done();
    }
}

std::set<std::string> ids_of(const std::vector<CommitmentFact>& facts) {
    std::set<std::string> ids;
    for (const auto& f : facts) {
        ids.insert(f.stmt.id);
    }
    return ids;
}

}  // namespace

TEST(MentalizingVisible, WhoCommittedVisibleStrictIsolationAndUnboundedValidTo) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);

    seed_engram(conn, "eng-shared");
    seed_engram(conn, "eng-shared-extra");
    seed_engram(conn, "eng-bob-priv");
    frontier.record_explicit_told(
        kTenant, {"alice", "bob"}, "s-told", "eng-shared", "2026-06-10T09:00:00Z", conn);

    // 1. Holder-owned volatile commitment with valid_to='' and review_status='review_requested'.
    seed_commitment(conn, "c-alice-vol", "alice", "deliver 100%_gold report",
                    "[]", "volatile", "review_requested", "''", "''", "ACTIVE",
                    "2026-06-15T00:00:00Z");
    // 2. Holder-owned consolidated commitment with NULL valid_from / valid_to.
    seed_commitment(conn, "c-alice-cons", "alice", "deliver 100XYZgold report",
                    "[]", "consolidated", "approved", "NULL", "NULL", "created",
                    "2026-06-16T00:00:00Z");
    // 3. Other holder's commitment on shared frontier-visible engram (engram_ref).
    seed_commitment(conn, "c-bob-shared", "bob", "review 100%_gold spec",
                    R"([{"engram_ref":"eng-shared","status":"active"}])",
                    "consolidated", "approved", "''", "'2026-06-30T00:00:00Z'", "ACTIVE",
                    "2026-06-17T00:00:00Z");
    // 4. Other holder's private commitment: MUST BE HIDDEN from alice.
    seed_commitment(conn, "c-bob-priv", "bob", "secret 100%_gold plan",
                    R"([{"engram_ref":"eng-bob-priv"}])",
                    "consolidated", "approved");
    // 5. Substring-trap engram ids: must NOT match "eng-shared" via substring .find()!
    seed_commitment(conn, "c-carol-trap-prefix", "carol", "trap 100%_gold",
                    R"([{"engram_ref":"eng-shared-extra"}])",
                    "consolidated", "approved");
    seed_commitment(conn, "c-carol-trap-prose", "carol", "prose 100%_gold",
                    R"([{"note":"mentions eng-shared in text"}])",
                    "consolidated", "approved");
    // 6. Expired (valid_to <= as_of), future (valid_from > as_of), rejected, pending_review,
    //    and fulfilled commitments: all excluded.
    seed_commitment(conn, "c-expired", "alice", "expired 100%_gold",
                    "[]", "consolidated", "approved", "''", "'2026-06-12T00:00:00Z'");
    seed_commitment(conn, "c-future", "alice", "future 100%_gold",
                    "[]", "consolidated", "approved", "'2026-06-13T00:00:00Z'", "''");
    seed_commitment(conn, "c-rejected", "alice", "rejected 100%_gold",
                    "[]", "consolidated", "rejected");
    seed_commitment(conn, "c-pending", "alice", "pending 100%_gold",
                    "[]", "consolidated", "pending_review");
    seed_commitment(conn, "c-fulfilled", "alice", "fulfilled 100%_gold",
                    "[]", "consolidated", "approved", "''", "''", "FULFILLED");

    // Default include_volatile=true, empty about -> all 3 visible active commitments for alice.
    const auto all_alice = who_committed_visible(
        *adapter, frontier, "alice", "", kTenant, kAsOf);
    EXPECT_EQ(ids_of(all_alice),
              (std::set<std::string>{"c-alice-vol", "c-alice-cons", "c-bob-shared"}));

    // include_volatile=false excludes volatile rows.
    const auto stable_alice = who_committed_visible(
        *adapter, frontier, "alice", "", kTenant, kAsOf, /*include_volatile=*/false);
    EXPECT_EQ(ids_of(stable_alice),
              (std::set<std::string>{"c-alice-cons", "c-bob-shared"}));

    // Escapes % and _ in `about`: "100%_" matches "100%_gold", NOT "100XYZgold".
    const auto escaped_alice = who_committed_visible(
        *adapter, frontier, "alice", "100%_", kTenant, kAsOf);
    EXPECT_EQ(ids_of(escaped_alice),
              (std::set<std::string>{"c-alice-vol", "c-bob-shared"}));

    // Bob sees his own private commitment plus shared commitment, never carol's traps.
    const auto all_bob = who_committed_visible(
        *adapter, frontier, "bob", "", kTenant, kAsOf);
    EXPECT_EQ(ids_of(all_bob),
              (std::set<std::string>{"c-bob-shared", "c-bob-priv"}));
}

TEST(MentalizingVisible, WhatDoesXThinkYBelievesIncludeVolatile) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();

    {
        persistence::Stmt leaf(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,evidence_json,"
            "perceived_by_json,consolidation_state,review_status,nesting_depth,created_at,updated_at) "
            "VALUES('leaf-1','t1','bob','first_person','entity','proj','status',"
            "'str','ready','h-leaf','v1','believes','pos',0.8,"
            "'2026-06-10T09:00:00Z',0.5,'{}',0.0,'2026-06-10T09:00:00Z','user_input',"
            "'[]','[\"alice\",\"bob\"]','volatile','approved',0,'2026-06-10T09:00:00Z','2026-06-10T09:00:00Z')");
        leaf.step_done();
    }
    {
        persistence::Stmt outer(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "valid_from,valid_to,salience,affect_json,activation,last_accessed,"
            "provenance,evidence_json,consolidation_state,review_status,"
            "nesting_depth,created_at,updated_at) "
            "VALUES('outer-vol','t1','alice','first_person','cognizer','bob',"
            "'believes','statement','leaf-1','h-outer','v1','believes','pos',0.72,"
            "'2026-06-10T10:00:00Z','','',0.4,'{}',0.0,'2026-06-10T10:00:00Z',"
            "'tom_inferred','[]','volatile','approved',1,"
            "'2026-06-10T10:00:00Z','2026-06-10T10:00:00Z')");
        outer.step_done();
    }

    const auto without_vol = what_does_X_think_Y_believes(
        *adapter, "alice", "bob", kTenant, kAsOf);
    EXPECT_TRUE(without_vol.empty());

    const auto with_vol = what_does_X_think_Y_believes(
        *adapter, "alice", "bob", kTenant, kAsOf, 4, /*include_volatile=*/true);
    ASSERT_EQ(with_vol.size(), 1U);
    EXPECT_EQ(with_vol[0].outer.id, "outer-vol");
    EXPECT_EQ(with_vol[0].inner.id, "leaf-1");
    ASSERT_EQ(with_vol[0].chain.size(), 1U);
    EXPECT_EQ(with_vol[0].chain[0].id, "leaf-1");
}

TEST(MentalizingVisible, NestedBeliefsExcludeForgottenRejectedUnwitnessedAndFutureRows) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);
    seed_engram(conn, "eng-bob-secret");
    seed_engram(conn, "eng-alice-bob-shared");
    frontier.record_presence_from_statement(
        kTenant, {"bob"}, "eng-bob-secret", "2026-06-01T00:00:00Z", conn);
    frontier.record_presence_from_statement(
        kTenant, {"alice", "bob"}, "eng-alice-bob-shared", "2026-06-01T00:00:00Z", conn);

    auto insert_stmt = [&](const std::string& id, const std::string& holder,
                           const std::string& subject, const std::string& pred,
                           const std::string& kind, const std::string& obj,
                           const std::string& observed_at, const std::string& evidence_json,
                           const std::string& perceived_by_json,
                           const std::string& state = "consolidated",
                           const std::string& review = "approved",
                           int nesting_depth = 0) {
        const std::string sql =
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,evidence_json,"
            "perceived_by_json,consolidation_state,review_status,nesting_depth,"
            "created_at,updated_at) VALUES("
            "?1,'t1',?2,'first_person','cognizer',?3,?4,?5,?6,?7,'v1','believes','pos',0.9,"
            "?8,0.5,'{}',0.0,?8,'user_input',?9,?10,?11,?12,?13,?8,?8)";
        persistence::Stmt st(conn.raw(), sql.c_str());
        st.bind(id, holder, subject, pred, kind, obj, "h-" + id,
                observed_at, evidence_json, perceived_by_json, state, review, nesting_depth);
        st.step_done();
    };

    // Valid chain: outer-ok -> inner-ok
    insert_stmt("inner-ok", "bob", "proj", "status", "str", "visible_ok_text",
                "2026-06-10T00:00:00Z", R"([{"engram_ref":"eng-alice-bob-shared"}])",
                R"(["alice","bob"])");
    insert_stmt("outer-ok", "alice", "bob", "believes", "statement", "inner-ok",
                "2026-06-10T00:00:00Z", "[]", R"(["alice"])", "consolidated", "approved", 1);

    // 1. Forgotten inner statement
    insert_stmt("inner-forgotten", "bob", "proj", "status", "str", "forgotten_secret",
                "2026-06-10T00:00:00Z", "[]", R"(["alice","bob"])", "forgotten", "approved");
    insert_stmt("outer-forgotten", "alice", "bob", "believes", "statement", "inner-forgotten",
                "2026-06-10T00:00:00Z", "[]", R"(["alice"])", "consolidated", "approved", 1);

    // 2. Rejected inner statement
    insert_stmt("inner-rejected", "bob", "proj", "status", "str", "rejected_secret",
                "2026-06-10T00:00:00Z", "[]", R"(["alice","bob"])", "consolidated", "rejected");
    insert_stmt("outer-rejected", "alice", "bob", "believes", "statement", "inner-rejected",
                "2026-06-10T00:00:00Z", "[]", R"(["alice"])", "consolidated", "approved", 1);

    // 3. Unwitnessed inner statement (bob-only engram & bob-only perceived_by)
    insert_stmt("inner-unwitnessed", "bob", "proj", "status", "str", "bob_private_text",
                "2026-06-10T00:00:00Z", R"([{"engram_ref":"eng-bob-secret"}])",
                R"(["bob"])");
    insert_stmt("outer-unwitnessed", "alice", "bob", "believes", "statement", "inner-unwitnessed",
                "2026-06-10T00:00:00Z", "[]", R"(["alice"])", "consolidated", "approved", 1);

    // 4. Future observation with NULL valid_from/valid_to (P2 #5)
    insert_stmt("inner-future", "bob", "proj", "status", "str", "future_inner_text",
                "2026-06-20T00:00:00Z", "[]", R"(["alice","bob"])");
    insert_stmt("outer-future", "alice", "bob", "believes", "statement", "inner-future",
                "2026-06-20T00:00:00Z", "[]", R"(["alice"])", "consolidated", "approved", 1);

    // 5. 2-level chain where mid (level 1) is visible, leaf (level 2) is forgotten -> stops before leaf
    insert_stmt("leaf-2-forgotten", "carol", "proj", "code", "str", "deep_forgotten_secret",
                "2026-06-10T00:00:00Z", "[]", R"(["alice","bob","carol"])", "forgotten", "approved");
    insert_stmt("mid-visible", "bob", "carol", "believes", "statement", "leaf-2-forgotten",
                "2026-06-10T00:00:00Z", "[]", R"(["alice","bob"])", "consolidated", "approved", 1);
    insert_stmt("outer-mid", "alice", "bob", "believes", "statement", "mid-visible",
                "2026-06-10T00:00:00Z", "[]", R"(["alice"])", "consolidated", "approved", 1);

    const auto got = what_does_X_think_Y_believes(
        *adapter, "alice", "bob", kTenant, "2026-06-12T12:00:00Z");
    std::set<std::string> out_ids;
    for (const auto& nb : got) {
        out_ids.insert(nb.outer.id);
        EXPECT_NE(nb.inner.object_value, "forgotten_secret");
        EXPECT_NE(nb.inner.object_value, "rejected_secret");
        EXPECT_NE(nb.inner.object_value, "bob_private_text");
        EXPECT_NE(nb.inner.object_value, "future_inner_text");
        for (const auto& lvl : nb.chain) {
            EXPECT_NE(lvl.id, "leaf-2-forgotten");
            EXPECT_NE(lvl.object_value, "deep_forgotten_secret");
        }
    }
    EXPECT_EQ(out_ids, (std::set<std::string>{"outer-ok", "outer-mid"}));

    // Once time reaches 2026-06-20T00:00:00Z, outer-future becomes visible.
    const auto got_later = what_does_X_think_Y_believes(
        *adapter, "alice", "bob", kTenant, "2026-06-20T00:00:00Z");
    std::set<std::string> later_ids;
    for (const auto& nb : got_later) later_ids.insert(nb.outer.id);
    EXPECT_TRUE(later_ids.contains("outer-future"));
}

TEST(MentalizingVisible, SocialQueriesEnforceObservedAtAlongsideValidity) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);

    seed_commitment(conn, "c-fut", "alice", "future deliver ledger", "[]",
                    "consolidated", "approved", "NULL", "NULL", "ACTIVE", "2026-07-01T00:00:00Z");
    conn.exec("UPDATE statements SET observed_at='2026-06-20T00:00:00Z' WHERE id='c-fut'");

    EXPECT_TRUE(who_committed(*adapter, "deliver", kTenant, "2026-06-12T12:00:00Z").empty());
    EXPECT_TRUE(who_committed_visible(*adapter, frontier, "alice", "deliver", kTenant,
                                      "2026-06-12T12:00:00Z").empty());
    EXPECT_TRUE(predict_X_would(*adapter, "alice", "deliver", kTenant,
                                "2026-06-12T12:00:00Z").commitments.empty());

    EXPECT_EQ(who_committed(*adapter, "deliver", kTenant, "2026-06-20T00:00:00Z").size(), 1u);
    EXPECT_EQ(who_committed_visible(*adapter, frontier, "alice", "deliver", kTenant,
                                    "2026-06-20T00:00:00Z").size(), 1u);
    EXPECT_EQ(predict_X_would(*adapter, "alice", "deliver", kTenant,
                              "2026-06-20T00:00:00Z").commitments.size(), 1u);
}

TEST(MentalizingVisible, UnwitnessedEmptyPerceivedByForeignStatementBlockedAndDeeperTruncationRedacted) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();

    auto insert_stmt = [&](const std::string& id, const std::string& holder,
                           const std::string& subject, const std::string& pred,
                           const std::string& kind, const std::string& obj,
                           const std::string& observed_at, const std::string& evidence_json,
                           const std::string& perceived_by_json, int depth = 0) {
        persistence::Stmt st(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,evidence_json,"
            "perceived_by_json,consolidation_state,review_status,nesting_depth,"
            "created_at,updated_at) VALUES("
            "?1,'t1',?2,'first_person','cognizer',?3,?4,?5,?6,?7,'v1','believes','pos',0.9,"
            "?8,0.5,'{}',0.0,?8,'user_input',?9,?10,'consolidated','approved',?11,?8,?8)");
        st.bind(id, holder, subject, pred, kind, obj, "h-" + id,
                observed_at, evidence_json, perceived_by_json, depth);
        st.step_done();
    };

    // 1. Level-1 foreign statement with BOTH empty perceived_by and empty evidence_json must be blocked.
    insert_stmt("inner-bare-priv", "bob", "proj", "code", "str", "unwitnessed_secret",
                "2026-06-10T00:00:00Z", "[]", "[]", 0);
    insert_stmt("outer-bare", "alice", "bob", "believes", "statement", "inner-bare-priv",
                "2026-06-10T00:00:00Z", "[]", R"(["alice"])", 1);

    // 2. Deeper chain: mid-vis (seen by alice) -> secret-target-uuid (bob-only, empty perceived_by):
    // truncation stops before level 2 AND redacts mid-vis.object_value so target UUID is not leaked.
    insert_stmt("secret-target-uuid-999", "carol", "proj", "code", "str", "top_secret_carol",
                "2026-06-10T00:00:00Z", "[]", "[]", 0);
    insert_stmt("mid-vis", "bob", "carol", "believes", "statement", "secret-target-uuid-999",
                "2026-06-10T00:00:00Z", "[]", R"(["alice","bob"])", 1);
    insert_stmt("outer-deeper", "alice", "bob", "believes", "statement", "mid-vis",
                "2026-06-10T00:00:00Z", "[]", R"(["alice"])", 1);

    const auto got = what_does_X_think_Y_believes(
        *adapter, "alice", "bob", kTenant, "2026-06-12T12:00:00Z");
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].outer.id, "outer-deeper");
    EXPECT_EQ(got[0].inner.id, "mid-vis");
    EXPECT_EQ(got[0].inner.object_value, "[redacted]");
    ASSERT_EQ(got[0].chain.size(), 1u);
    EXPECT_EQ(got[0].chain[0].object_value, "[redacted]");
    EXPECT_EQ(got[0].inner.object_value.find("secret-target-uuid-999"), std::string::npos);
}

TEST(MentalizingVisible, NanosecondAndYear9999AsOfPrecision) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);
    seed_commitment(conn, "c-nano", "alice", "ship nano patch", "[]",
                    "consolidated", "approved", "NULL", "NULL", "ACTIVE", "2026-07-01T00:00:00Z");
    conn.exec("UPDATE statements SET observed_at='2026-06-01T02:00:00.123456789Z' WHERE id='c-nano'");
    conn.exec("UPDATE commitments SET created_at='2026-06-01T02:00:00.123456789Z' WHERE stmt_id='c-nano'");

    EXPECT_TRUE(who_committed_visible(
        *adapter, frontier, "alice", "nano", kTenant, "2026-06-01T02:00:00.123456781Z").empty());
    EXPECT_EQ(who_committed_visible(
        *adapter, frontier, "alice", "nano", kTenant, "2026-06-01T02:00:00.123456789Z").size(), 1u);
    EXPECT_EQ(who_committed_visible(
        *adapter, frontier, "alice", "nano", kTenant, "9999-12-31T23:59:59.5Z").size(), 1u);
}

TEST(MentalizingVisible, MaxUnwrapRedactsTargetUuidAtDepthOneAndSupportsHolderCutoffs) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);

    auto insert_stmt = [&](const std::string& id, const std::string& holder,
                           const std::string& subj, const std::string& pred,
                           const std::string& kind, const std::string& obj,
                           const std::string& observed_at, const std::string& pb_json,
                           int depth = 0) {
        persistence::Stmt st(
            conn.raw(),
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,evidence_json,"
            "perceived_by_json,consolidation_state,review_status,nesting_depth,"
            "created_at,updated_at) VALUES("
            "?1,'t1',?2,'first_person','cognizer',?3,?4,?5,?6,?7,'v1','believes','pos',0.9,"
            "?8,0.5,'{}',0.0,?8,'user_input','[]',?9,'consolidated','approved',?10,?8,?8)");
        st.bind(id, holder, subj, pred, kind, obj, "h-" + id, observed_at, pb_json, depth);
        st.step_done();
    };

    // P2 #1: 2-level chain with max_unwrap=1 must redact level-1 statement's target UUID child!
    insert_stmt("secret-uuid-beyond-cap", "carol", "vault", "code", "str", "secret_val",
                "2026-06-10T00:00:00Z", R"(["alice","bob","carol"])", 0);
    insert_stmt("mid-at-cap", "bob", "carol", "believes", "statement", "secret-uuid-beyond-cap",
                "2026-06-10T00:00:00Z", R"(["alice","bob"])", 1);
    insert_stmt("outer-at-cap", "alice", "bob", "believes", "statement", "mid-at-cap",
                "2026-06-10T00:00:00Z", R"(["alice"])", 2);

    const auto capped = what_does_X_think_Y_believes(
        *adapter, "alice", "bob", kTenant, "2026-06-12T00:00:00Z", /*max_unwrap=*/1);
    ASSERT_EQ(capped.size(), 1u);
    EXPECT_EQ(capped[0].outer.id, "outer-at-cap");
    EXPECT_EQ(capped[0].inner.id, "mid-at-cap");
    EXPECT_EQ(capped[0].inner.object_value, "[redacted]");
    ASSERT_EQ(capped[0].chain.size(), 1u);
    EXPECT_EQ(capped[0].chain[0].object_value, "[redacted]");

    // 0042 use_holder_cutoff for nested_beliefs + who_committed_visible:
    insert_stmt("leaf-cutoff", "bob", "beacon", "status", "str", "lit",
                "2026-06-20T00:00:00Z", R"(["alice","bob"])", 0);
    insert_stmt("outer-cutoff", "alice", "bob", "believes", "statement", "leaf-cutoff",
                "2026-06-20T00:00:00Z", R"(["alice"])", 1);
    seed_commitment(conn, "c-cutoff", "alice", "deliver cutoff patch", "[]",
                    "consolidated", "approved", "NULL", "NULL", "ACTIVE", "2026-07-01T00:00:00Z");
    conn.exec("UPDATE statements SET observed_at='2026-06-20T00:00:00Z' WHERE id='c-cutoff'");
    conn.exec("UPDATE commitments SET created_at='2026-06-20T00:00:00Z' WHERE stmt_id='c-cutoff'");
    conn.exec("INSERT INTO holder_read_cutoffs(tenant_id,holder_id,cutoff_ts) "
              "VALUES('t1','alice','2026-06-25T00:00:00Z')");

    // Query at as_of = 06-12: use_holder_cutoff=false hides both 06-20 items; use_holder_cutoff=true reveals them!
    EXPECT_EQ(what_does_X_think_Y_believes(
                  *adapter, "alice", "bob", kTenant, "2026-06-12T00:00:00Z",
                  4, false, /*use_holder_cutoff=*/false).size(), 1u);  // only outer-at-cap
    EXPECT_EQ(what_does_X_think_Y_believes(
                  *adapter, "alice", "bob", kTenant, "2026-06-12T00:00:00Z",
                  4, false, /*use_holder_cutoff=*/true).size(), 2u);   // + outer-cutoff

    EXPECT_TRUE(who_committed_visible(
        *adapter, frontier, "alice", "cutoff", kTenant, "2026-06-12T00:00:00Z",
        true, /*use_holder_cutoff=*/false).empty());
    EXPECT_EQ(who_committed_visible(
        *adapter, frontier, "alice", "cutoff", kTenant, "2026-06-12T00:00:00Z",
        true, /*use_holder_cutoff=*/true).size(), 1u);
}

TEST(MentalizingVisible, HistoricalDeadlineTransitionsAndMalformedAsOfThrowRegardlessOfCutoff) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    cognizer::KnowledgeFrontier frontier(*adapter);
    seed_commitment(conn, "c-dl", "alice", "ship deadline audit", "[]",
                    "consolidated", "approved", "NULL", "NULL", "ACTIVE", "2026-06-10T00:00:00Z");
    conn.exec("DELETE FROM commitments WHERE stmt_id='c-dl'");
    prospective::CommitmentEngine ce(*adapter);
    ce.create_from_statement(conn, "c-dl", kTenant, "2026-06-10T00:00:00Z", "2026-06-10T09:00:00Z");
    ce.on_deadline_expired(conn, "c-dl", kTenant, "2026-06-11T00:00:00Z");
    ce.create_from_statement(conn, "c-dl", kTenant, "2026-06-25T00:00:00Z", "2026-06-12T00:00:00Z");

    const auto at_d1 = who_committed_visible(
        *adapter, frontier, "alice", "deadline audit", kTenant, "2026-06-10T12:00:00Z");
    ASSERT_EQ(at_d1.size(), 1u);
    EXPECT_EQ(at_d1[0].deadline, "2026-06-10T00:00:00Z");

    const auto at_d3 = who_committed_visible(
        *adapter, frontier, "alice", "deadline audit", kTenant, "2026-06-13T00:00:00Z");
    ASSERT_EQ(at_d3.size(), 1u);
    EXPECT_EQ(at_d3[0].deadline, "2026-06-25T00:00:00Z");

    // P2 #19: Malformed as_of throws std::invalid_argument even when use_holder_cutoff=true.
    conn.exec("INSERT INTO holder_read_cutoffs(tenant_id,holder_id,cutoff_ts) "
              "VALUES('t1','alice','2026-06-30T00:00:00Z')");
    for (bool use_cutoff : {false, true}) {
        EXPECT_THROW((void)what_does_X_think_Y_believes(
                         *adapter, "alice", "bob", kTenant, "not-a-time", 4, false, use_cutoff),
                     std::invalid_argument);
        EXPECT_THROW((void)who_committed_visible(
                         *adapter, frontier, "alice", "", kTenant, "not-a-time", true, use_cutoff),
                     std::invalid_argument);
    }
}

}  // namespace starling::tom::mentalizing
