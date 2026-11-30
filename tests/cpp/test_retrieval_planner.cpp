#include "ifc2_fixture.hpp"
// RetrievalPlanner 7 步管线(13_retrieval.md)。fixtures 直接 SQL 写
// statements(模式照 test_common_ground_read.cpp);StubEmbeddingAdapter
// 走真语义路径零网络。
#include "starling/retrieval/retrieval_planner.hpp"
#include "starling/memory/memory_ops.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/retrieval/state_chain.hpp"
#include "starling/retrieval/episode_gist.hpp"

#include "starling/embedding/embedding_adapter.hpp"
#include "starling/persistence/migration_runner.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/vector/vector_index.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <sstream>
#include <memory>
#include <set>
#include <string>

namespace starling::retrieval {

namespace {

constexpr const char* kNow = "2026-06-12T10:00:00Z";

std::unique_ptr<persistence::SqliteAdapter> make_adapter() {
    auto a = persistence::SqliteAdapter::open(":memory:");
    persistence::MigrationRunner(a->connection().raw()).migrate_to_latest();
    return a;
}

void insert_statement(persistence::Connection& conn, const char* id,
                      const char* holder, const char* subject,
                      const char* predicate, const char* object,
                      const char* state = "consolidated",
                      double salience = 0.5,
                      const char* observed = "2026-06-10T00:00:00Z") {
    char sql[1200];
    std::snprintf(sql, sizeof(sql),
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,"
        "subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,"
        "confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,evidence_json,consolidation_state,review_status,"
        "nesting_depth,created_at,updated_at) VALUES("
        "'%s','default','%s','FIRST_PERSON','cognizer','%s','%s','str','%s',"
        "'h-%s','v1','KNOWS','POS',0.9,'%s',%f,'{}',0.0,'%s','user_input',"
        "'[{\"engram_id\":\"eng-%s\"}]','%s','approved',0,'%s','%s')",
        id, holder, subject, predicate, object, id, observed, salience,
        observed, id, state, observed, observed);
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(conn.raw(), sql, nullptr, nullptr, &err), SQLITE_OK)
        << (err ? err : "");
    ifc2_fixture::authorize(conn.raw(),id,"default",{holder,"cog-self"});
}

struct Rig {
    std::unique_ptr<persistence::SqliteAdapter> a = make_adapter();
    embedding::StubEmbeddingAdapter emb{8};
    vector::SqliteBlobVectorIndex idx;
    SemanticRetriever semantic{*a, emb, idx};
    RetrievalPlanner planner{*a, semantic};

    PlannerQuery q(QueryIntent intent) {
        PlannerQuery p;
        p.tenant_id = "default"; p.querier = "cog-self";
        p.intent = intent; p.as_of_iso8601 = kNow;
        p.trace_id = "tr-1"; p.query_id = "qy-1";
        return p;
    }
};

}  // namespace

TEST(RetrievalPlanner, FactLookupSevenStepsAndReceipt) {
    Rig rig;
    insert_statement(rig.a->connection(), "s1", "cog-self", "Bob",
                     "responsible_for", "auth");
    auto q = rig.q(QueryIntent::FACT_LOOKUP);
    q.subject_id = "Bob"; q.predicate = "responsible_for";
    const auto r = rig.planner.run(q);
    ASSERT_FALSE(r.abstained);
    ASSERT_EQ(r.entries.size(), 1u);
    EXPECT_EQ(r.entries[0].row.id, "s1");
    EXPECT_EQ(r.entries[0].label, ContextPackLabel::FACT);
    // 7 步各留痕。
    ASSERT_EQ(r.receipt.plan_steps.size(), 7u);
    EXPECT_EQ(r.receipt.plan_steps[0].step, "parse");
    EXPECT_EQ(r.receipt.plan_steps[6].step, "abstain");
    EXPECT_EQ(r.receipt.intent_name, "FACT_LOOKUP");
    EXPECT_EQ(r.receipt.sufficiency_status, Sufficiency::SUFFICIENT);
    EXPECT_FALSE(r.receipt.scope_plan.steps.empty());
    EXPECT_FALSE(r.receipt.score_breakdown.empty());
    EXPECT_NE(r.context_pack.find("[FACT]"), std::string::npos);
    // 中心化 emit:每条返回行一条 recalled。
    EXPECT_EQ(r.receipt.emitted_events.size(), 1u);
}

TEST(RetrievalPlanner, AbstainsOnEmptyWithLowScore) {
    Rig rig;
    auto q = rig.q(QueryIntent::FACT_LOOKUP);
    q.subject_id = "Nobody"; q.predicate = "responsible_for";
    const auto r = rig.planner.run(q);
    EXPECT_TRUE(r.abstained);
    EXPECT_EQ(r.receipt.abstention_reason, "low_score");
    EXPECT_EQ(r.receipt.sufficiency_status, Sufficiency::ABSTAINED);
    EXPECT_NE(r.context_pack.find("[ABSTAIN]"), std::string::npos);
    EXPECT_TRUE(r.receipt.emitted_events.empty());   // 拒答不发事件
}

TEST(RetrievalPlanner, BeliefOfOtherUsesTargetHolder) {
    Rig rig;
    insert_statement(rig.a->connection(), "s-alice", "Alice", "Bob",
                     "responsible_for", "deploy");
    auto q = rig.q(QueryIntent::BELIEF_OF_OTHER);
    q.target = "Alice";
    const auto r = rig.planner.run(q);
    ASSERT_FALSE(r.abstained);
    ASSERT_EQ(r.entries.size(), 1u);
    EXPECT_EQ(r.entries[0].row.holder_id, "Alice");
    // 他者视角 + 单证据 → HEARSAY 标签(分类器联动)。
    EXPECT_EQ(r.entries[0].label, ContextPackLabel::HEARSAY);
}

TEST(RetrievalPlanner, HistoryFollowsSupersedesChain) {
    Rig rig;
    auto& conn = rig.a->connection();
    insert_statement(conn, "old", "cog-self", "Bob", "responsible_for", "auth",
                     "archived", 0.4, "2026-05-01T00:00:00Z");
    insert_statement(conn, "new", "cog-self", "Bob", "responsible_for", "deploy",
                     "consolidated", 0.6, "2026-06-01T00:00:00Z");
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(conn.raw(),
        "INSERT INTO statement_edges(id,tenant_id,src_id,dst_id,edge_kind,"
        "weight,created_at) VALUES('e1','default','new','old','supersedes',"
        "1.0,'2026-06-01T00:00:00Z')", nullptr, nullptr, &err), SQLITE_OK)
        << (err ? err : "");
    auto q = rig.q(QueryIntent::HISTORY);
    q.subject_id = "Bob"; q.predicate = "responsible_for"; q.k = 10;
    const auto r = rig.planner.run(q);
    ASSERT_FALSE(r.abstained);
    EXPECT_EQ(r.entries.size(), 2u);
    // This fixture is not a graph regression: statement_main already returns both rows.
    q.intent = QueryIntent::FACT_LOOKUP;
    EXPECT_EQ(rig.planner.run(q).entries.size(), 2u);
}

TEST(RetrievalPlanner, CommitmentDueReturnsTodoLabel) {
    Rig rig;
    auto& conn = rig.a->connection();
    insert_statement(conn, "cmt", "cog-self", "cog-self", "promises", "ship Friday");
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(conn.raw(),
        "INSERT INTO commitments(tenant_id,stmt_id,state,broken_count,deadline,"
        "created_at,updated_at) VALUES('default','cmt','ACTIVE',0,"
        "'2026-06-13T00:00:00Z','2026-06-10T00:00:00Z','2026-06-10T00:00:00Z')",
        nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
    const auto r = rig.planner.run(rig.q(QueryIntent::COMMITMENT_DUE));
    ASSERT_FALSE(r.abstained);
    ASSERT_EQ(r.entries.size(), 1u);
    EXPECT_EQ(r.entries[0].label, ContextPackLabel::TODO);
    EXPECT_NE(r.context_pack.find("[TODO]"), std::string::npos);
}

TEST(RetrievalPlanner, PreferenceFiltersPredicate) {
    Rig rig;
    auto& conn = rig.a->connection();
    insert_statement(conn, "pref", "cog-self", "cog-self", "prefers", "dark roast");
    insert_statement(conn, "fact", "cog-self", "Bob", "responsible_for", "auth");
    const auto r = rig.planner.run(rig.q(QueryIntent::PREFERENCE));
    ASSERT_EQ(r.entries.size(), 1u);
    EXPECT_EQ(r.entries[0].row.predicate, "prefers");
}

TEST(RetrievalPlanner, NormLookupFiltersRegistryPredicates) {
    Rig rig;
    auto& conn = rig.a->connection();
    insert_statement(conn, "norm1", "cog-self", "team", "requires", "code review");
    insert_statement(conn, "norm2", "cog-self", "team", "forbids", "force push");
    insert_statement(conn, "fact", "cog-self", "Bob", "responsible_for", "auth");
    const auto r = rig.planner.run(rig.q(QueryIntent::NORM_LOOKUP));
    EXPECT_EQ(r.entries.size(), 2u);
}

TEST(RetrievalPlanner, CommonGroundIntentReturnsGroundedOnly) {
    Rig rig;
    auto& conn = rig.a->connection();
    insert_statement(conn, "g1", "cog-self", "team", "knows", "v2 goal");
    insert_statement(conn, "u1", "cog-self", "team", "knows", "draft idea");
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(conn.raw(),
        "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,"
        "grounded_at,created_at,updated_at) VALUES"
        "('cg1','default','g1','grounded','[\"Alice\",\"cog-self\"]',"
        "'2026-06-11T00:00:00Z','2026-06-11T00:00:00Z','2026-06-11T00:00:00Z'),"
        "('cg2','default','u1','asserted_unack','[\"Alice\",\"cog-self\"]',"
        "NULL,'2026-06-11T00:00:00Z','2026-06-11T00:00:00Z')",
        nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
    auto q = rig.q(QueryIntent::COMMON_GROUND);
    q.target = "Alice";
    const auto r = rig.planner.run(q);
    ASSERT_EQ(r.entries.size(), 1u);
    EXPECT_EQ(r.entries[0].row.id, "g1");
    EXPECT_EQ(r.entries[0].label, ContextPackLabel::COMMON);
}

TEST(RetrievalPlanner, MetaBeliefRequiresNestedRows) {
    Rig rig;
    auto& conn = rig.a->connection();
    insert_statement(conn, "flat", "cog-self", "Bob", "responsible_for", "auth");
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(conn.raw(),
        "UPDATE statements SET nesting_depth=1 WHERE id='flat'",
        nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
    const auto r = rig.planner.run(rig.q(QueryIntent::META_BELIEF));
    ASSERT_EQ(r.entries.size(), 1u);
    EXPECT_EQ(r.entries[0].row.id, "flat");
}

TEST(RetrievalPlanner, UnhintedFactLookupGoesSemanticOnly) {
    // 无 subject/predicate 提示时 statement_main 没有选择性(=按 holder 全量,
    // 触发早停把语义索引饿死)——主路必须是语义。本例库里无向量 → 语义空
    // → 结构化拒答;关键断言是路由本身。
    Rig rig;
    insert_statement(rig.a->connection(), "noise", "cog-self", "Bob",
                     "responsible_for", "auth");
    auto q = rig.q(QueryIntent::FACT_LOOKUP);
    q.text = "who owns the auth service";
    const auto r = rig.planner.run(q);
    ASSERT_EQ(r.receipt.scopes_searched.size(), 1u);
    EXPECT_EQ(r.receipt.scopes_searched[0], "semantic_index");
    EXPECT_TRUE(r.abstained);   // 无向量 → 语义零候选 → low_score
}

TEST(RetrievalPlanner, SemanticAndStructuredPathsShareHalfOpenStatementValidity) {
    Rig rig;
    auto& conn=rig.a->connection();
    auto q=rig.q(QueryIntent::FACT_LOOKUP);
    q.text="who owns the auth service";q.k=20;
    const auto vector=rig.emb.embed(q.text).vector;
    for(const auto* id:{"future","expired","end_equal","start_equal","current","unbounded","empty"}) {
        insert_statement(conn,id,"cog-self","Bob","responsible_for","auth");
        rig.idx.insert(conn,id,"default",vector);
    }
    // All seven real indexed statements must be reachable before applying bounds.
    const auto unbounded=rig.planner.run(q);
    ASSERT_EQ(unbounded.entries.size(),7u);
    ASSERT_EQ(unbounded.receipt.candidate_counts.fetched,7);
    conn.exec(R"SQL(
        UPDATE statements SET valid_from='2027-01-01T00:00:00Z' WHERE id='future';
        UPDATE statements SET valid_to='2026-06-11T00:00:00Z' WHERE id='expired';
        UPDATE statements SET valid_to='2026-06-12T10:00:00Z' WHERE id='end_equal';
        UPDATE statements SET valid_from='2026-06-12T10:00:00Z' WHERE id='start_equal';
        UPDATE statements SET valid_from='2026-01-01T00:00:00Z',valid_to='2027-01-01T00:00:00Z' WHERE id='current';
        UPDATE statements SET valid_from='',valid_to='' WHERE id='empty';
        UPDATE statements SET observed_at='2027-01-01T00:00:00Z' WHERE id='unbounded';
    )SQL");
    for(bool semantic:{true,false}) {
        SCOPED_TRACE(semantic?"semantic_index":"statement_main");
        if(!semantic) {q.text.clear();q.subject_id="Bob";q.predicate="responsible_for";}
        const auto result=rig.planner.run(q);
        std::set<std::string> ids;
        for(const auto& entry:result.entries) ids.insert(entry.row.id);
        EXPECT_EQ(ids,(std::set<std::string>{"start_equal","current","unbounded","empty"}));
        EXPECT_EQ(result.receipt.candidate_counts.fetched,4);
        EXPECT_EQ(result.receipt.candidate_counts.returned,4);
        ASSERT_FALSE(result.receipt.scopes_searched.empty());
        EXPECT_EQ(result.receipt.scopes_searched.front(),semantic?"semantic_index":"statement_main");
    }
}

TEST(RetrievalPlanner, RejectsScopeFilterMix) {
    Rig rig;
    auto q = rig.q(QueryIntent::BELIEF_OF_OTHER);
    q.target = "Alice";
    q.global_holder_filter = "cog-self";   // 全局 holder 与 step holder(Alice)冲突
    const auto r = rig.planner.run(q);
    EXPECT_TRUE(r.abstained);
    EXPECT_EQ(r.receipt.abstention_reason, "invalid_scope_filter_mix");
    EXPECT_TRUE(r.entries.empty());
}


TEST(RetrievalPlanner, Pr1aHistoryCompletesThreeGenerationsFromOneMainRow) {
    Rig rig; auto& conn = rig.a->connection();
    insert_statement(conn, "generation-1", "cog-self", "Bob", "responsible_for", "auth", "archived");
    insert_statement(conn, "generation-2", "cog-self", "Bob", "responsible_for", "deploy", "archived");
    insert_statement(conn, "generation-3", "cog-self", "Bob", "responsible_for", "review");
    conn.exec("UPDATE statements SET valid_to='2026-06-11T00:00:00Z' WHERE id IN ('generation-1','generation-2')");
    conn.exec("INSERT INTO statement_edges(id,tenant_id,src_id,dst_id,edge_kind,weight,created_at) VALUES"
              "('g32','default','generation-3','generation-2','supersedes',1.0,'2026-06-10T00:00:00Z'),"
              "('g21','default','generation-2','generation-1','supersedes',1.0,'2026-06-10T00:00:00Z')");
    auto q = rig.q(QueryIntent::FACT_LOOKUP);
    q.subject_id = "Bob"; q.predicate = "responsible_for"; q.k = 10;
    const auto main = rig.planner.run(q);
    ASSERT_EQ(main.entries.size(), 1U); ASSERT_EQ(main.entries[0].row.id, "generation-3");
    q.intent = QueryIntent::HISTORY;
    const auto history = rig.planner.run(q);
    ASSERT_FALSE(history.abstained);
    std::set<std::string> ids;
    for (const auto& entry : history.entries) ids.insert(entry.row.id);
    EXPECT_EQ(ids, (std::set<std::string>{"generation-1", "generation-2", "generation-3"}));
    EXPECT_EQ(history.entries.size(), 3U);
}

TEST(RetrievalPlanner, HistoryDoesNotCompleteOtherHoldersStatements) {
    for (const auto* holder : {"cog-self", "alice"}) {
        Rig rig;
        auto& conn = rig.a->connection();
        insert_statement(conn, "local", holder, "Bob", "responsible_for", "auth");
        insert_statement(conn, "foreign", "mallory", "Bob", "responsible_for",
                         "deploy", "archived");
        conn.exec("UPDATE statements SET valid_to='2026-06-11T00:00:00Z' WHERE id='foreign'");
        conn.exec("INSERT INTO statement_edges(id,tenant_id,src_id,dst_id,edge_kind,weight,created_at) "
                  "VALUES('cross-holder','default','local','foreign','supersedes',1.0,'2026-06-10T00:00:00Z')");
        auto q = rig.q(QueryIntent::HISTORY);
        q.querier = holder;
        q.global_holder_filter = holder;
        q.subject_id = "Bob";
        q.predicate = "responsible_for";
        q.k = 10;
        const auto history = rig.planner.run(q);
        ASSERT_FALSE(history.abstained);
        ASSERT_EQ(history.entries.size(), 1U);
        EXPECT_EQ(history.entries[0].row.id, "local");
        EXPECT_EQ(history.entries[0].row.holder_id, holder);
        EXPECT_EQ(history.receipt.candidate_counts.fetched, 1);
    }
}

TEST(RetrievalPlanner, HistoryCycleTerminatesWithoutDuplicateRows) {
    Rig rig;
    auto& conn = rig.a->connection();
    insert_statement(conn, "cycle-a", "cog-self", "Bob", "responsible_for", "auth");
    insert_statement(conn, "cycle-b", "cog-self", "Bob", "responsible_for", "deploy", "archived");
    conn.exec("UPDATE statements SET valid_to='2026-06-11T00:00:00Z' WHERE id='cycle-b'");
    conn.exec("INSERT INTO statement_edges(id,tenant_id,src_id,dst_id,edge_kind,weight,created_at) VALUES"
              "('ab','default','cycle-a','cycle-b','supersedes',1.0,'2026-06-10T00:00:00Z'),"
              "('ba','default','cycle-b','cycle-a','supersedes',1.0,'2026-06-10T00:00:00Z')");
    auto q = rig.q(QueryIntent::HISTORY);
    q.subject_id = "Bob";
    q.predicate = "responsible_for";
    q.k = 10;
    const auto history = rig.planner.run(q);
    ASSERT_FALSE(history.abstained);
    std::set<std::string> ids;
    for (const auto& entry : history.entries) { ids.insert(entry.row.id); }
    EXPECT_EQ(ids, (std::set<std::string>{"cycle-a", "cycle-b"}));
    EXPECT_EQ(history.entries.size(), 2U);
    EXPECT_EQ(history.receipt.candidate_counts.fetched, 2);
}


TEST(RetrievalPlanner, MissingPartnerDoesNotManufactureCommonGround) {
    Rig rig;
    insert_statement(rig.a->connection(), "pair", "cog-self", "Bob", "works", "AWS");
    ASSERT_EQ(sqlite3_exec(rig.a->connection().raw(),
        "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,created_at,updated_at)"
        " VALUES('cg-pair','default','pair','grounded','[\"cog-self\",\"bob\"]','2026','2026')",
        nullptr, nullptr, nullptr), SQLITE_OK);
    auto query = rig.q(QueryIntent::FACT_LOOKUP);
    query.subject_id = "Bob"; query.predicate = "works";
    auto plan = rig.planner.run(query);
    ASSERT_EQ(plan.entries.size(), 1U);
    EXPECT_NE(plan.entries[0].label, ContextPackLabel::COMMON);
    ifc2_fixture::authorize(rig.a->connection().raw(),"pair","default",{"cog-self","bob","carol"});
    query.target = "bob";
    plan = rig.planner.run(query);
    ASSERT_EQ(plan.entries.size(), 1U);
    EXPECT_EQ(plan.entries[0].label, ContextPackLabel::COMMON);
    query.target = "carol";
    plan = rig.planner.run(query);
    EXPECT_NE(plan.entries[0].label, ContextPackLabel::COMMON);
    rig.idx.insert(rig.a->connection(), "pair", "default", rig.emb.embed("where works").vector);
    memoryops::ConverseParams params;
    params.tenant_id = "default"; params.holder_id = "cog-self";
    params.created_at_iso8601 = kNow; params.message = "where works";
    EXPECT_EQ(memoryops::converse_prepare(*rig.a, rig.semantic, params).context_pack.find("[COMMON]"), std::string::npos);
    params.interlocutor = "bob";
    EXPECT_NE(memoryops::converse_prepare(*rig.a, rig.semantic, params).context_pack.find("[COMMON]"), std::string::npos);
    params.interlocutor = "carol";
    EXPECT_EQ(memoryops::converse_prepare(*rig.a, rig.semantic, params).context_pack.find("[COMMON]"), std::string::npos);
}

TEST(RetrievalPlanner, ReviewRequestedIsDisclosedInReceiptWithoutChangingContext) {
    Rig rig;
    insert_statement(rig.a->connection(), "review", "cog-self", "Bob", "works", "AWS");
    auto query = rig.q(QueryIntent::FACT_LOOKUP);
    query.subject_id = "Bob"; query.predicate = "works";
    const auto before = rig.planner.run(query);
    ASSERT_EQ(sqlite3_exec(rig.a->connection().raw(),
        "UPDATE statements SET review_status='review_requested' WHERE id='review'",
        nullptr, nullptr, nullptr), SQLITE_OK);
    const auto after = rig.planner.run(query);
    EXPECT_EQ(before.context_pack, after.context_pack);
    EXPECT_TRUE(before.receipt.review_requested_ids.empty());
    EXPECT_EQ(after.receipt.review_requested_ids, std::vector<std::string>{"review"});
}

TEST(RetrievalPlanner, OptionalObservedAtUpperBoundKeepsLegacyDefault) {
    Rig rig;
    insert_statement(rig.a->connection(), "past", "cog-self", "Bob", "works", "past");
    insert_statement(rig.a->connection(), "future", "cog-self", "Bob", "works", "future",
                     "consolidated", 0.5, "2027-01-01T00:00:00Z");
    auto query = rig.q(QueryIntent::FACT_LOOKUP);
    query.subject_id = "Bob"; query.predicate = "works";
    EXPECT_EQ(rig.planner.run(query).entries.size(), 2U);
    query.bound_statements_by_as_of = true;
    const auto result = rig.planner.run(query);
    ASSERT_EQ(result.entries.size(), 1U);
    EXPECT_EQ(result.entries[0].row.id, "past");
    query.text = "where";
    rig.idx.insert(rig.a->connection(), "past", "default", rig.emb.embed(query.text).vector);
    rig.idx.insert(rig.a->connection(), "future", "default", rig.emb.embed(query.text).vector);
    query.subject_id.clear(); query.predicate.clear();
    EXPECT_EQ(rig.planner.run(query).entries.size(), 1U);
    query.intent = QueryIntent::HISTORY;
    ASSERT_EQ(sqlite3_exec(rig.a->connection().raw(),
        "INSERT INTO statement_edges(id,tenant_id,src_id,dst_id,edge_kind,weight,created_at,metadata_json)"
        " VALUES('future-edge','default','past','future','supersedes',1.0,'2026','{}')",
        nullptr, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(rig.planner.run(query).entries.size(), 1U);
}

TEST(RetrievalPlanner, M2ContextPackUsesSourceTimeAndSuppressesFutureState) {
    for(bool plain:{false,true}) {
    SCOPED_TRACE(plain?"plain_source":"framed_source");
    Rig rig;
    auto& conn=rig.a->connection();
    insert_statement(conn,"m2old","cog-self","daily budget","has_value","$40");
    insert_statement(conn,"m2new","cog-self","daily budget","has_value","$20");
    conn.exec(R"SQL(
      INSERT OR REPLACE INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,
        retention_mode,source_item_id,content_hash,payload_inline,created_at) VALUES
        ('eng-m2old','default','test','test','test','test','audit_retain','m2old','a',
         '@starling/source-turn-v3 {"text":"Daily budget is $40."}','2024-01-01'),
        ('eng-m2new','default','test','test','test','test','audit_retain','m2new','b',
         '@starling/source-turn-v3 {"text":"Daily budget is now $20."}','2024-01-01');
      UPDATE statements SET evidence_json='[{"engram_ref":"eng-m2old"}]' WHERE id='m2old';
      UPDATE statements SET evidence_json='[{"engram_id":"eng-m2new"}]' WHERE id='m2new';
      INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,audience_json,
        observed_at,provenance) VALUES
        ('default','eng-m2old','c0','cog-self','s1','["cog-self"]','2024-01-01T00:00:00Z','source_time'),
        ('default','eng-m2new','c0','cog-self','s2','["cog-self"]','2024-02-01T00:00:00Z','source_time');
    )SQL");
    conn.exec("UPDATE statements SET observed_at='2024-01-01' WHERE id='m2old'; UPDATE statements SET observed_at='2024-02-01' WHERE id='m2new';");
    if(plain) conn.exec("UPDATE engrams SET payload_inline='Daily budget changed from $40 to $20.'");
    starling::cognizer::KnowledgeFrontier frontier(*rig.a);
    frontier.record_presence_from_statement("default",{"cog-self"},"eng-m2old","2024-01-01T00:00:00Z",conn);
    frontier.record_presence_from_statement("default",{"cog-self"},"eng-m2new","2024-02-01T00:00:00Z",conn);
    auto q=rig.q(QueryIntent::HISTORY);
    q.subject_id="daily budget";q.predicate="has_value";q.annotate_state_chains=true;
    q.as_of_iso8601="2024-01-15T00:00:00Z";
    auto early=rig.planner.run(q);
    EXPECT_NE(early.context_pack.find("[CURRENT]"),std::string::npos);
    EXPECT_EQ(early.context_pack.find("$20"),std::string::npos);
    q.as_of_iso8601="2024-03-01T00:00:00Z";
    auto late=rig.planner.run(q);
    EXPECT_NE(late.context_pack.find("[SUPERSEDED valid_to=2024-02-01T00:00:00Z]"),std::string::npos);
    EXPECT_NE(late.context_pack.find("[CURRENT]"),std::string::npos);
    ASSERT_EQ(late.entries.size(),2U);
    const auto observations=visible_slot_observations(*rig.a,late.entries.front().row,
        "cog-self",q.as_of_iso8601);
    ASSERT_EQ(observations.size(),2U);
    for(const auto& o:observations) EXPECT_FALSE(o.source_text.empty());
    project_state_chain(conn,observations);
    project_state_chain(conn,observations);
    sqlite3_stmt* check=nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(conn.raw(),"SELECT count(*) FROM left_state_supersedes",-1,&check,nullptr),SQLITE_OK);
    ASSERT_EQ(sqlite3_step(check),SQLITE_ROW);EXPECT_EQ(sqlite3_column_int(check,0),1);sqlite3_finalize(check);
    ASSERT_EQ(sqlite3_prepare_v2(conn.raw(),"SELECT count(*) FROM statements WHERE consolidation_state='archived'",-1,&check,nullptr),SQLITE_OK);
    ASSERT_EQ(sqlite3_step(check),SQLITE_ROW);EXPECT_EQ(sqlite3_column_int(check,0),0);sqlite3_finalize(check);

    }
}


TEST(RetrievalPlanner, M1IsolatedGistCanSupplyAuthorizedEvidenceWithoutRightRows) {
    Rig rig;
    auto& conn=rig.a->connection();
    conn.exec(R"SQL(
      INSERT OR REPLACE INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,
        retention_mode,source_item_id,content_hash,payload_inline,created_at)
      VALUES('gist-source','default','test','test','test','test','audit_retain','gist-source','g','source','2024-01-01');
    )SQL");
    starling::cognizer::KnowledgeFrontier frontier(*rig.a);
    frontier.record_presence_from_statement("default",{"cog-self"},"gist-source","2024-01-01",conn);
    EpisodeGistStore store(*rig.a);
    store.put({"gist","default","episode","An attempt remained an attempt.","2024-02-01",{"gist-source"},{"cog-self"}});
    auto q=rig.q(QueryIntent::FACT_LOOKUP);
    q.text="summarize the attempt";q.include_episode_gists=true;
    auto result=rig.planner.run(q);
    EXPECT_FALSE(result.abstained);
    EXPECT_TRUE(result.entries.empty());
    EXPECT_TRUE(result.source_entries.empty());
    EXPECT_NE(result.context_pack.find("[EPISODE_GIST]"),std::string::npos);
    EXPECT_EQ(result.receipt.sufficiency_status,Sufficiency::NEEDS_RAW);
    q.querier="outsider";
    EXPECT_EQ(rig.planner.run(q).context_pack.find("[EPISODE_GIST]"),std::string::npos);
}


TEST(RetrievalPlanner, GistTopKAndQuarterBudgetAreHardLimits) {
    Rig rig;auto& conn=rig.a->connection();
    conn.exec("INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,retention_mode,source_item_id,content_hash,payload_inline,created_at) "
              "VALUES('cap-source','default','test','test','test','test','audit_retain','cap-source','hash','Calibration is not completed.','2024-01-01')");
    starling::cognizer::KnowledgeFrontier frontier(*rig.a);
    frontier.record_presence_from_statement("default",{"cog-self"},"cap-source","2024-01-01",conn);
    EpisodeGistStore store(*rig.a);
    for(int i=0;i<30;++i) store.put({"g"+std::to_string(i),"default","episode",
        "[PLANNED] calibration "+std::string(1000,'x'),"2024-02-01",{"cap-source"},{"cog-self"}});
    EXPECT_THROW(store.put({"bad","default","episode","[COMPLETED] calibration","2024-02-01",{"cap-source"},{"cog-self"}}),std::invalid_argument);
    auto q=rig.q(QueryIntent::FACT_LOOKUP);q.include_episode_gists=true;q.text="calibration";
    q.gist_byte_cap=999999; // cannot bypass the absolute quarter cap
    const auto result=rig.planner.run(q);
    std::size_t bytes=0,count=0;
    std::istringstream lines(result.context_pack);std::string line;
    while(std::getline(lines,line)) if(line.starts_with("[EPISODE_GIST]")) {bytes+=line.size()+1;++count;}
    EXPECT_GT(count,0U);EXPECT_LE(count,10U);EXPECT_LE(bytes,8000U);
    q.gist_top_k=2;
    const auto two=rig.planner.run(q);count=0;std::size_t at=0;
    while((at=two.context_pack.find("[EPISODE_GIST]",at))!=std::string::npos) {++count;++at;}
    EXPECT_EQ(count,2U);
    q.gist_byte_cap=1;
    EXPECT_EQ(rig.planner.run(q).context_pack.find("[EPISODE_GIST]"),std::string::npos);
}
}  // namespace starling::retrieval
