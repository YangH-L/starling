#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/migration_runner.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/tom/mentalizing.hpp"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <memory>
#include <set>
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
            "consolidation_state,review_status,nesting_depth,created_at,updated_at) "
            "VALUES('leaf-1','t1','bob','first_person','entity','proj','status',"
            "'str','ready','h-leaf','v1','believes','pos',0.8,"
            "'2026-06-10T09:00:00Z',0.5,'{}',0.0,'2026-06-10T09:00:00Z','user_input',"
            "'[]','volatile','approved',0,'2026-06-10T09:00:00Z','2026-06-10T09:00:00Z')");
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

}  // namespace starling::tom::mentalizing
