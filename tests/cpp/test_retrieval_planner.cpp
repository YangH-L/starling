// RetrievalPlanner 7 步管线(13_retrieval.md)。fixtures 直接 SQL 写
// statements(模式照 test_common_ground_read.cpp);StubEmbeddingAdapter
// 走真语义路径零网络。
#include "starling/retrieval/retrieval_planner.hpp"
#include "starling/memory/memory_ops.hpp"

#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/embedding/embedding_adapter.hpp"
#include "starling/embedding/embedding_worker.hpp"
#include "starling/persistence/migration_runner.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/retrieval/source_retriever.hpp"
#include "starling/tom/common_ground_writer.hpp"
#include "starling/vector/source_vector_index.hpp"
#include "starling/vector/vector_index.hpp"
#include "starling/vector/vector_math.hpp"
#include "starling/persistence/sqlite_helpers.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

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
                      const char* observed = "2026-06-10T00:00:00Z",
                      const char* perceived_by_json = "[]") {
    char sql[1400];
    std::snprintf(sql, sizeof(sql),
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,"
        "subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,"
        "confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,evidence_json,perceived_by_json,consolidation_state,review_status,"
        "nesting_depth,created_at,updated_at) VALUES("
        "'%s','default','%s','FIRST_PERSON','cognizer','%s','%s','str','%s',"
        "'h-%s','v1','KNOWS','POS',0.9,'%s',%f,'{}',0.0,'%s','user_input',"
        "'[{\"engram_id\":\"eng-%s\"}]','%s','%s','approved',0,'%s','%s')",
        id, holder, subject, predicate, object, id, observed, salience,
        observed, id, perceived_by_json, state, observed, observed);
    char* err = nullptr;
    ASSERT_EQ(sqlite3_exec(conn.raw(), sql, nullptr, nullptr, &err), SQLITE_OK)
        << (err ? err : "");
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
    cognizer::KnowledgeFrontier frontier(*rig.a);
    frontier.record_presence_from_statement(
        "default", {"cog-self", "Alice"}, "eng-s-alice",
        "2026-06-10T00:00:00Z", rig.a->connection());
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
    insert_statement(conn, "g1", "cog-self", "team", "knows", "v2 goal",
                     "consolidated", 0.5, "2026-06-10T00:00:00Z",
                     "[\"Alice\",\"cog-self\"]");
    insert_statement(conn, "u1", "cog-self", "team", "knows", "draft idea",
                     "consolidated", 0.5, "2026-06-10T00:00:00Z",
                     "[\"Alice\",\"cog-self\"]");
    ASSERT_EQ(sqlite3_exec(conn.raw(),
        "UPDATE statements SET audience_authoritative=1 WHERE id IN ('g1','u1')",
        nullptr, nullptr, nullptr), SQLITE_OK);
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
    for(const auto* id:{"future","expired","end_equal","start_equal","current","unbounded","empty","future_obs"}) {
        insert_statement(conn,id,"cog-self","Bob","responsible_for","auth");
        rig.idx.insert(conn,id,"default",vector);
    }
    // All eight real indexed statements must be reachable before applying bounds.
    const auto unbounded=rig.planner.run(q);
    ASSERT_EQ(unbounded.entries.size(),8u);
    ASSERT_EQ(unbounded.receipt.candidate_counts.fetched,8);
    conn.exec(R"SQL(
        UPDATE statements SET valid_from='2027-01-01T00:00:00Z' WHERE id='future';
        UPDATE statements SET valid_to='2026-06-11T00:00:00Z' WHERE id='expired';
        UPDATE statements SET valid_to='2026-06-12T10:00:00Z' WHERE id='end_equal';
        UPDATE statements SET valid_from='2026-06-12T10:00:00Z' WHERE id='start_equal';
        UPDATE statements SET valid_from='2026-01-01T00:00:00Z',valid_to='2027-01-01T00:00:00Z' WHERE id='current';
        UPDATE statements SET valid_from='',valid_to='' WHERE id='empty';
        UPDATE statements SET valid_from=NULL,valid_to=NULL,observed_at='2027-01-01T00:00:00Z' WHERE id='future_obs';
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
    // P2 #2: History traversal must also exclude future-observed statements with unbounded validity.
    q.intent=QueryIntent::HISTORY;
    q.text.clear();q.subject_id="Bob";q.predicate="responsible_for";
    const auto hist=rig.planner.run(q);
    for(const auto& entry:hist.entries) {
        EXPECT_NE(entry.row.id,"future_obs");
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
    insert_statement(rig.a->connection(), "pair", "cog-self", "Bob", "works", "AWS",
                     "consolidated", 0.5, "2026-06-10T00:00:00Z", R"(["cog-self","bob"])");
    ASSERT_EQ(sqlite3_exec(rig.a->connection().raw(),
        "UPDATE statements SET audience_authoritative=1 WHERE id='pair';"
        "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,grounded_at,created_at,updated_at)"
        " VALUES('cg-pair','default','pair','grounded','[\"cog-self\",\"bob\"]',"
        "'2026-06-11T00:00:00Z','2026-06-11T00:00:00Z','2026-06-11T00:00:00Z')",
        nullptr, nullptr, nullptr), SQLITE_OK);
    auto query = rig.q(QueryIntent::FACT_LOOKUP);
    query.subject_id = "Bob";
    query.predicate = "works";
    auto plan = rig.planner.run(query);
    ASSERT_EQ(plan.entries.size(), 1U);
    EXPECT_TRUE(plan.receipt.common_ground_degenerate);
    EXPECT_NE(plan.entries.at(0).label, ContextPackLabel::COMMON);
    query.target = "bob";
    plan = rig.planner.run(query);
    ASSERT_EQ(plan.entries.size(), 1U);
    EXPECT_FALSE(plan.receipt.common_ground_degenerate);
    EXPECT_EQ(plan.entries.at(0).label, ContextPackLabel::COMMON);
    query.target = "carol";
    plan = rig.planner.run(query);
    ASSERT_EQ(plan.entries.size(), 1U);
    EXPECT_FALSE(plan.receipt.common_ground_degenerate);
    EXPECT_NE(plan.entries.at(0).label, ContextPackLabel::COMMON);
    rig.idx.insert(rig.a->connection(), "pair", "default", rig.emb.embed("where works").vector);
    memoryops::ConverseParams params;
    params.tenant_id = "default";
    params.holder_id = "cog-self";
    params.created_at_iso8601 = kNow;
    params.message = "where works";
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
    query.subject_id = "Bob";
    query.predicate = "works";
    const auto before = rig.planner.run(query);
    ASSERT_EQ(sqlite3_exec(rig.a->connection().raw(),
        "UPDATE statements SET review_status='review_requested' WHERE id='review'",
        nullptr, nullptr, nullptr), SQLITE_OK);
    const auto after = rig.planner.run(query);
    EXPECT_EQ(before.context_pack, after.context_pack);
    EXPECT_TRUE(before.receipt.review_requested_ids.empty());
    EXPECT_EQ(after.receipt.review_requested_ids, std::vector<std::string>{"review"});
}

TEST(RetrievalPlanner, ObservedAtUpperBoundAppliesByDefaultAcrossAllPaths) {
    Rig rig;
    insert_statement(rig.a->connection(), "past", "cog-self", "Bob", "works", "past");
    insert_statement(rig.a->connection(), "future", "cog-self", "Bob", "works", "future",
                     "consolidated", 0.5, "2027-01-01T00:00:00Z");
    auto query = rig.q(QueryIntent::FACT_LOOKUP);
    EXPECT_TRUE(query.bound_statements_by_as_of);
    query.subject_id = "Bob";
    query.predicate = "works";
    const auto result = rig.planner.run(query);
    ASSERT_EQ(result.entries.size(), 1U);
    EXPECT_EQ(result.entries.at(0).row.id, "past");
    query.text = "where";
    rig.idx.insert(rig.a->connection(), "past", "default", rig.emb.embed(query.text).vector);
    rig.idx.insert(rig.a->connection(), "future", "default", rig.emb.embed(query.text).vector);
    query.subject_id.clear();
    query.predicate.clear();
    EXPECT_EQ(rig.planner.run(query).entries.size(), 1U);
    query.intent = QueryIntent::HISTORY;
    ASSERT_EQ(sqlite3_exec(rig.a->connection().raw(),
        "INSERT INTO statement_edges(id,tenant_id,src_id,dst_id,edge_kind,weight,created_at,metadata_json)"
        " VALUES('future-edge','default','past','future','supersedes',1.0,'2026-06-10T00:00:00Z','{}')",
        nullptr, nullptr, nullptr), SQLITE_OK);
    EXPECT_EQ(rig.planner.run(query).entries.size(), 1U);
    query.bound_statements_by_as_of = false;
    EXPECT_THROW((void)rig.planner.run(query), std::invalid_argument);
}

namespace {

void insert_statement_with_evidence(persistence::Connection& conn,
                                    const char* id,
                                    const char* holder,
                                    const char* subject,
                                    const char* predicate,
                                    const char* object,
                                    const char* evidence_json,
                                    const char* state = "consolidated",
                                    const char* review = "approved",
                                    const char* observed = "2026-06-10T00:00:00Z") {
    sqlite3_stmt* raw = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(
        conn.raw(),
        "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,"
        "subject_kind,subject_id,predicate,object_kind,object_value,"
        "canonical_object_hash,canonical_object_hash_version,modality,polarity,"
        "confidence,observed_at,salience,affect_json,activation,last_accessed,"
        "provenance,evidence_json,consolidation_state,review_status,"
        "nesting_depth,created_at,updated_at) VALUES("
        "?1,'default',?2,'FIRST_PERSON','cognizer',?3,?4,'str',?5,"
        "?6,'v1','KNOWS','POS',0.9,?7,0.5,'{}',0.0,?7,'user_input',"
        "?8,?9,?10,0,?7,?7)",
        -1, &raw, nullptr), SQLITE_OK) << sqlite3_errmsg(conn.raw());
    persistence::StmtHandle h(raw);
    const std::string hash = std::string("h-") + id;
    sqlite3_bind_text(h.get(), 1, id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(h.get(), 2, holder, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(h.get(), 3, subject, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(h.get(), 4, predicate, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(h.get(), 5, object, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(h.get(), 6, hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(h.get(), 7, observed, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(h.get(), 8, evidence_json, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(h.get(), 9, state, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(h.get(), 10, review, -1, SQLITE_TRANSIENT);
    ASSERT_EQ(sqlite3_step(h.get()), SQLITE_DONE) << sqlite3_errmsg(conn.raw());
}

class ControlledEmbedder : public embedding::EmbeddingAdapter {
public:
    embedding::EmbeddingResult embed(std::string_view text) override {
        if (!fail_text_.empty() && text == fail_text_) {
            fail_text_.clear();
            throw embedding::EmbeddingError("injected embed failure");
        }
        std::vector<float> vec(static_cast<std::size_t>(dim_), 0.0F);
        if (text.find("high_hit") != std::string_view::npos) {
            vec[0] = 0.8F;
            vec[1] = 0.6F;
        } else if (text.find("low_hit") != std::string_view::npos) {
            vec[0] = 0.2F;
            vec[1] = std::sqrt(1.0F - 0.04F);
        } else {
            vec[0] = 1.0F;
        }
        return embedding::EmbeddingResult{.vector = vec, .dim = dim_, .model = model_};
    }
    [[nodiscard]] int dim() const override { return dim_; }
    [[nodiscard]] std::string model() const override { return model_; }
    void set_model(std::string m) { model_ = std::move(m); }
    void fail_next(std::string_view text) { fail_text_ = std::string(text); }

private:
    int dim_ = 8;
    std::string model_ = "ctrl-v1";
    std::string fail_text_;
};

}  // namespace

TEST(RetrievalPlanner, MasksBeliefOfOtherAndPreferenceEvenWhenPerspectiveEqualsQuerier) {
    Rig rig;
    auto& conn = rig.a->connection();
    cognizer::KnowledgeFrontier frontier(*rig.a);

    // B has shared ("e1", "e2") and private ("e10") statements, plus a JSON substring trap.
    insert_statement_with_evidence(conn, "b-shared", "B", "Carol", "prefers", "tea",
                                   R"([{"engram_ref":"e1"}])");
    insert_statement_with_evidence(conn, "b-priv", "B", "Carol", "prefers", "secret_coffee",
                                   R"([{"engram_ref":"e10"}])");
    insert_statement_with_evidence(conn, "b-trap", "B", "Carol", "prefers", "trap_meta",
                                   R"([{"note":"e1","metadata":{"engram_ref":"e1"}}])");
    insert_statement_with_evidence(conn, "b-legacy", "B", "Carol", "likes", "jazz",
                                   R"([{"engram_id":"e2"}])");

    frontier.record_presence_from_statement("default", {"A", "B"}, "e1",
                                            "2026-06-10T00:00:00Z", conn);
    frontier.record_presence_from_statement("default", {"A", "B"}, "e2",
                                            "2026-06-10T00:00:00Z", conn);
    frontier.record_presence_from_statement("default", {"B"}, "e10",
                                            "2026-06-10T00:00:00Z", conn);

    // 1. BELIEF_OF_OTHER(target=B) with perspective == querier (A)
    auto q_belief = rig.q(QueryIntent::BELIEF_OF_OTHER);
    q_belief.querier = "A";
    q_belief.perspective = "A";
    q_belief.target = "B";
    const auto r_belief = rig.planner.run(q_belief);
    ASSERT_FALSE(r_belief.abstained);
    EXPECT_EQ(r_belief.receipt.frontier_masked_count, 0);
    std::set<std::string> belief_ids;
    for (const auto& entry : r_belief.entries) { belief_ids.insert(entry.row.id); }
    EXPECT_EQ(belief_ids, (std::set<std::string>{"b-shared", "b-legacy"}));

    // 2. PREFERENCE(target=B) with perspective == querier (A)
    auto q_pref = rig.q(QueryIntent::PREFERENCE);
    q_pref.querier = "A";
    q_pref.perspective = "A";
    q_pref.target = "B";
    const auto r_pref = rig.planner.run(q_pref);
    ASSERT_FALSE(r_pref.abstained);
    EXPECT_EQ(r_pref.receipt.frontier_masked_count, 0);
    ASSERT_EQ(r_pref.entries.size(), 1u);
    EXPECT_EQ(r_pref.entries[0].row.id, "b-shared");

    // 3. C saw nothing -> all filtered before disclosure -> indistinguishable from no match
    auto q_denied = rig.q(QueryIntent::BELIEF_OF_OTHER);
    q_denied.querier = "C";
    q_denied.perspective = "C";
    q_denied.target = "B";
    const auto r_denied = rig.planner.run(q_denied);
    EXPECT_TRUE(r_denied.abstained);
    EXPECT_EQ(r_denied.receipt.abstention_reason, "low_score");
    EXPECT_EQ(r_denied.receipt.frontier_masked_count, 0);
    EXPECT_EQ(r_denied.receipt.candidate_counts.fetched, 0);
    EXPECT_TRUE(r_denied.entries.empty());
}

TEST(RetrievalPlanner, IncludeVolatileReturnsUnconsolidatedStatements) {
    Rig rig;
    auto& conn = rig.a->connection();
    insert_statement_with_evidence(conn, "v-ok", "cog-self", "Bob", "knows", "rust",
                                   R"([{"engram_ref":"ev1"}])", "volatile", "approved");
    insert_statement_with_evidence(conn, "v-pend", "cog-self", "Bob", "knows", "rust",
                                   R"([{"engram_ref":"ev2"}])", "volatile", "pending_review");
    insert_statement_with_evidence(conn, "v-old", "cog-self", "Bob", "knows", "c++",
                                   R"([{"engram_ref":"ev0"}])", "volatile", "approved",
                                   "2026-06-09T00:00:00Z");
    conn.exec("UPDATE statements SET valid_to='2026-06-11T00:00:00Z' WHERE id='v-old'");
    conn.exec("INSERT INTO statement_edges(id,tenant_id,src_id,dst_id,edge_kind,weight,created_at) "
              "VALUES('ev-sup','default','v-ok','v-old','supersedes',1.0,'2026-06-10T00:00:00Z')");

    const auto vec = rig.emb.embed("Bob knows rust").vector;
    rig.idx.insert(conn, "v-ok", "default", vec);
    rig.idx.insert(conn, "v-pend", "default", vec);

    // Structured path
    auto q_struct = rig.q(QueryIntent::FACT_LOOKUP);
    q_struct.subject_id = "Bob";
    q_struct.predicate = "knows";
    EXPECT_TRUE(rig.planner.run(q_struct).entries.empty());
    EXPECT_TRUE(rig.planner.run(q_struct).abstained);

    q_struct.include_volatile = true;
    const auto r_struct = rig.planner.run(q_struct);
    ASSERT_FALSE(r_struct.abstained);
    ASSERT_EQ(r_struct.entries.size(), 1u);
    EXPECT_EQ(r_struct.entries[0].row.id, "v-ok");
    EXPECT_EQ(r_struct.entries[0].row.consolidation_state, "volatile");

    // Semantic path
    auto q_sem = rig.q(QueryIntent::FACT_LOOKUP);
    q_sem.text = "Bob knows rust";
    EXPECT_TRUE(rig.planner.run(q_sem).entries.empty());
    EXPECT_TRUE(rig.planner.run(q_sem).abstained);

    q_sem.include_volatile = true;
    const auto r_sem = rig.planner.run(q_sem);
    ASSERT_FALSE(r_sem.abstained);
    ASSERT_EQ(r_sem.entries.size(), 1u);
    EXPECT_EQ(r_sem.entries[0].row.id, "v-ok");

    // History path (supersedes traversal uses fetch_by_id)
    auto q_hist = rig.q(QueryIntent::HISTORY);
    q_hist.subject_id = "Bob";
    q_hist.predicate = "knows";
    EXPECT_TRUE(rig.planner.run(q_hist).entries.empty());

    q_hist.include_volatile = true;
    const auto r_hist = rig.planner.run(q_hist);
    ASSERT_FALSE(r_hist.abstained);
    std::set<std::string> hist_ids;
    for (const auto& entry : r_hist.entries) { hist_ids.insert(entry.row.id); }
    EXPECT_EQ(hist_ids, (std::set<std::string>{"v-old", "v-ok"}));
}

TEST(RetrievalPlanner, FilterSourceByTauDropsBeforeRRF) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    ControlledEmbedder emb;
    vector::SqliteBlobVectorIndex stmt_idx;
    vector::SqliteSourceVectorIndex source_idx;
    SemanticRetriever semantic(*adapter, emb, stmt_idx);
    RetrievalPlanner planner(*adapter, semantic);

    const std::string turns = nlohmann::json::array({
        {{"speaker", "alice"}, {"text", "high_hit secret plan"},
         {"session_id", "scene-1"}, {"turn_index", 0},
         {"audience", {"alice"}}, {"provenance", "source_time"},
         {"turn_id", nullptr}, {"observed_at", "2026-06-10T00:00:00Z"}},
        {{"speaker", "alice"}, {"text", "low_hit trivial note"},
         {"session_id", "scene-2"}, {"turn_index", 0},
         {"audience", {"alice"}}, {"provenance", "source_time"},
         {"turn_id", nullptr}, {"observed_at", "2026-06-10T00:00:00Z"}}
    }).dump();
    retain_source_turns(*adapter, "default", {"alice"}, turns, "2026-06-10T00:00:00Z");

    // Also add one consolidated statement so RRF score boost can be checked.
    insert_statement(conn, "s-stmt", "alice", "Bob", "likes", "tea");

    embedding::EmbeddingWorker worker(*adapter, emb, stmt_idx, embedding::WorkerConfig{}, &source_idx);
    const auto stats = worker.tick_one_batch(conn, "2026-06-10T01:00:00Z");
    ASSERT_EQ(stats.source_embedded, 2);

    std::string expected_high_cid;
    {
        sqlite3_stmt* raw = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
            conn.raw(),
            "SELECT content_id FROM source_unit_meta WHERE tenant_id='default' AND session_id='scene-1'",
            -1, &raw, nullptr), SQLITE_OK);
        persistence::StmtHandle h(raw);
        ASSERT_EQ(sqlite3_step(h.get()), SQLITE_ROW);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        expected_high_cid = reinterpret_cast<const char*>(sqlite3_column_text(h.get(), 0));
    }
    ASSERT_EQ(expected_high_cid.size(), 64u);

    SourceLaneDeps deps;
    deps.index = &source_idx;
    deps.embedder = &emb;
    deps.dim = emb.dim();
    deps.model = emb.model();
    deps.tau_source = 0.5;

    auto make_query = [&](bool filter_by_tau) {
        PlannerQuery q;
        q.tenant_id = "default";
        q.querier = "alice";
        q.intent = QueryIntent::FACT_LOOKUP;
        q.text = "probe";
        q.subject_id = "Bob";
        q.predicate = "likes";
        q.as_of_iso8601 = kNow;
        q.trace_id = "tr-1";
        q.query_id = filter_by_tau ? "qy-tau-on" : "qy-tau-off";
        q.source_lane = deps;
        q.filter_source_by_tau = filter_by_tau;
        return q;
    };

    // Legacy behavior (filter_source_by_tau = false): keeps both 0.8 and 0.2 hits.
    const auto r_legacy = planner.run(make_query(false));
    ASSERT_FALSE(r_legacy.abstained);
    ASSERT_EQ(r_legacy.source_entries.size(), 2u);
    EXPECT_NE(r_legacy.context_pack.find("low_hit trivial note"), std::string::npos);

    // Filtered behavior (filter_source_by_tau = true): drops 0.2 hit BEFORE RRF.
    const auto r_filtered = planner.run(make_query(true));
    ASSERT_FALSE(r_filtered.abstained);
    ASSERT_EQ(r_filtered.source_entries.size(), 1u);
    EXPECT_EQ(r_filtered.source_entries[0].text, "high_hit secret plan");
    EXPECT_NEAR(r_filtered.source_entries[0].score, 0.8, 1e-5);
    EXPECT_EQ(r_filtered.source_entries[0].rrf_rank, 1);
    EXPECT_EQ(r_filtered.source_entries[0].content_id, expected_high_cid);
    EXPECT_NE(r_filtered.context_pack.find("high_hit secret plan"), std::string::npos);
    EXPECT_EQ(r_filtered.context_pack.find("low_hit trivial note"), std::string::npos);

    // Sub-threshold-only source hit must NOT contribute RRF boost when filter_source_by_tau=true.
    conn.exec("UPDATE source_unit_vectors SET status='failed' WHERE engram_ref IN "
              "(SELECT engram_ref FROM source_unit_meta WHERE session_id='scene-1')");
    const auto r_low_legacy = planner.run(make_query(false));
    const auto r_low_filtered = planner.run(make_query(true));
    ASSERT_EQ(r_low_legacy.entries.size(), 1u);
    ASSERT_EQ(r_low_filtered.entries.size(), 1u);
    EXPECT_EQ(r_low_legacy.source_entries.size(), 1u);
    EXPECT_TRUE(r_low_filtered.source_entries.empty());
    EXPECT_EQ(r_low_filtered.context_pack.find("[SOURCE]"), std::string::npos);
    EXPECT_NEAR(r_low_legacy.entries[0].score - r_low_filtered.entries[0].score,
                1.0 / 61.0, 1e-9);

    // Fallback check for pre-0041 rows where source_unit_meta.content_id is empty.
    conn.exec("UPDATE source_unit_vectors SET status='embedded'");
    conn.exec("UPDATE source_unit_meta SET content_id='' WHERE session_id='scene-1'");
    const auto r_fallback = planner.run(make_query(true));
    ASSERT_EQ(r_fallback.source_entries.size(), 1u);
    EXPECT_EQ(r_fallback.source_entries[0].content_id, expected_high_cid);
}

TEST(RetrievalPlanner, StrictSemanticThrowsOnEmbedderFailure) {
    Rig rig;
    auto& conn = rig.a->connection();

    // 1. Semantic path failure
    auto q = rig.q(QueryIntent::FACT_LOOKUP);
    q.text = "who owns auth";
    rig.emb.fail_next(q.text);
    q.strict_semantic = false;
    const auto r_degraded = rig.planner.run(q);
    EXPECT_TRUE(r_degraded.abstained);
    ASSERT_EQ(r_degraded.receipt.degraded_paths.size(), 1u);
    EXPECT_EQ(r_degraded.receipt.degraded_paths[0].reason, "embedder_unavailable");

    rig.emb.fail_next(q.text);
    q.strict_semantic = true;
    EXPECT_THROW(rig.planner.run(q), RecallDegradedError);

    // 2. Source-lane embedder failure (even when semantic_index is not in scope_plan)
    ControlledEmbedder src_emb;
    vector::SqliteSourceVectorIndex source_idx;
    const std::string turns = nlohmann::json::array({
        {{"speaker", "cog-self"}, {"text", "high_hit log"},
         {"session_id", "scene-1"}, {"turn_index", 0},
         {"audience", {"cog-self"}}, {"provenance", "source_time"},
         {"turn_id", nullptr}, {"observed_at", "2026-06-10T00:00:00Z"}}
    }).dump();
    retain_source_turns(*rig.a, "default", {"cog-self"}, turns, "2026-06-10T00:00:00Z");

    SourceLaneDeps deps;
    deps.index = &source_idx;
    deps.embedder = &src_emb;
    deps.dim = src_emb.dim();
    deps.model = src_emb.model();
    deps.tau_source = 0.5;

    auto q_src = rig.q(QueryIntent::HISTORY);
    q_src.text = "probe";
    q_src.source_lane = deps;

    src_emb.fail_next("probe");
    q_src.strict_semantic = false;
    const auto r_src_deg = rig.planner.run(q_src);
    EXPECT_NE(r_src_deg.receipt.source_degraded_reason.find("source_lane_failed"),
              std::string::npos);

    src_emb.fail_next("probe");
    q_src.strict_semantic = true;
    EXPECT_THROW(rig.planner.run(q_src), RecallDegradedError);

    // 3. Source-lane embedder_mismatch
    q_src.source_lane->model = "other-model";
    q_src.strict_semantic = false;
    const auto r_mismatch = rig.planner.run(q_src);
    EXPECT_EQ(r_mismatch.receipt.source_degraded_reason, "embedder_mismatch");

    q_src.strict_semantic = true;
    EXPECT_THROW(rig.planner.run(q_src), RecallDegradedError);

    // 4. Empty visible engrams (no_visible_engrams) is NOT an embedding failure.
    q_src.source_lane->model = src_emb.model();
    q_src.querier = "newcomer";
    q_src.strict_semantic = true;
    const auto r_empty_vis = rig.planner.run(q_src);
    EXPECT_EQ(r_empty_vis.receipt.source_degraded_reason, "no_visible_engrams");
}

TEST(RetrievalPlanner, NewerPrivateRowsNeverDisplaceOlderVisibleRowsAtK1) {
    Rig rig;
    auto& conn = rig.a->connection();
    cognizer::KnowledgeFrontier frontier(*rig.a);

    // 1 older visible statement for B witnessed by A.
    insert_statement_with_evidence(conn, "b-old-visible", "B", "Carol", "likes", "tea",
                                   R"([{"engram_ref":"e-shared"}])");
    conn.exec("UPDATE statements SET observed_at='2026-06-01T00:00:00Z' WHERE id='b-old-visible'");
    frontier.record_presence_from_statement("default", {"A", "B"}, "e-shared",
                                            "2026-06-01T00:00:00Z", conn);

    // 10 newer private statements for B (exceeding k*5 = 5 LIMIT when k=1!).
    for (int i = 0; i < 10; ++i) {
        const std::string id = "b-new-priv-" + std::to_string(i);
        const std::string eng = "e-priv-" + std::to_string(i);
        insert_statement_with_evidence(conn, id.c_str(), "B", "Carol", "likes", "secret",
                                       ("[{" + std::string("\"engram_ref\":\"") + eng + "\"}]").c_str());
        const std::string ts = "2026-06-1" + std::to_string(i % 9) + "T00:00:00Z";
        conn.exec("UPDATE statements SET observed_at='" + ts + "' WHERE id='" + id + "'");
        frontier.record_presence_from_statement("default", {"B"}, eng, ts, conn);
    }

    auto q = rig.q(QueryIntent::BELIEF_OF_OTHER);
    q.querier = "A";
    q.perspective = "A";
    q.target = "B";
    q.k = 1;
    const auto r = rig.planner.run(q);
    EXPECT_FALSE(r.abstained);
    EXPECT_EQ(r.receipt.frontier_masked_count, 0);
    ASSERT_EQ(r.entries.size(), 1u);
    EXPECT_EQ(r.entries[0].row.id, "b-old-visible");

    // Semantic lane displacement test: 8 identical-text private rows in cog-self's store + 1 visible row.
    // Querying from A's perspective (perspective != querier) triggers frontier filtering on semantic_index.
    for (int i = 0; i < 8; ++i) {
        const std::string id = "sem-priv-" + std::to_string(i);
        const std::string eng = "e-sem-priv-" + std::to_string(i);
        insert_statement_with_evidence(conn, id.c_str(), "cog-self", "Carol", "role", "match topic",
                                       ("[{" + std::string("\"engram_ref\":\"") + eng + "\"}]").c_str(),
                                       "consolidated", "approved", "2026-06-10T00:00:00Z");
        rig.idx.insert(conn, id, "default", rig.emb.embed("match topic").vector);
        frontier.record_presence_from_statement("default", {"B"}, eng, "2026-06-10T00:00:00Z", conn);
    }
    insert_statement_with_evidence(conn, "sem-vis", "cog-self", "Carol", "role", "match topic",
                                   R"([{"engram_ref":"e-shared"}])",
                                   "consolidated", "approved", "2026-06-01T00:00:00Z");
    rig.idx.insert(conn, "sem-vis", "default", rig.emb.embed("match topic").vector);

    auto q_sem = rig.q(QueryIntent::FACT_LOOKUP);
    q_sem.querier = "cog-self";
    q_sem.perspective = "A";
    q_sem.text = "match topic";
    q_sem.k = 1;
    const auto r_sem = rig.planner.run(q_sem);
    EXPECT_FALSE(r_sem.abstained);
    EXPECT_EQ(r_sem.receipt.frontier_masked_count, 0);
    ASSERT_EQ(r_sem.entries.size(), 1u);
    EXPECT_EQ(r_sem.entries[0].row.id, "sem-vis");
}

TEST(RetrievalPlanner, PoisonedCommonGroundAndPrivateCommitmentsAndConflictsAreIsolated) {
    Rig rig;
    auto& conn = rig.a->connection();
    cognizer::KnowledgeFrontier frontier(*rig.a);

    // 1. P1 #2: Historical common_ground projection points to Alice-only secret statement AND shared one.
    insert_statement(conn, "cg-shared", "alice", "team", "knows", "shared plan",
                     "consolidated", 0.5, "2026-06-01T00:00:00Z", R"(["alice","bob"])");
    insert_statement(conn, "cg-secret", "alice", "vault", "code", "alice_private_code",
                     "consolidated", 0.5, "2026-06-01T00:00:00Z", R"(["alice"])");
    conn.exec("UPDATE statements SET audience_authoritative=1 WHERE id='cg-shared'");
    conn.exec(
        "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,"
        "grounded_at,created_at,updated_at) VALUES"
        "('cg-row-shared','default','cg-shared','grounded','[\"alice\",\"bob\"]',"
        "'2026-06-02T00:00:00Z','2026-06-02T00:00:00Z','2026-06-02T00:00:00Z'),"
        "('cg-row-secret','default','cg-secret','grounded','[\"alice\",\"bob\"]',"
        "'2026-06-02T00:00:00Z','2026-06-02T00:00:00Z','2026-06-02T00:00:00Z')");

    auto q_cg = rig.q(QueryIntent::COMMON_GROUND);
    q_cg.querier = "bob";
    q_cg.target = "alice";
    const auto r_cg = rig.planner.run(q_cg);
    ASSERT_FALSE(r_cg.abstained);
    ASSERT_EQ(r_cg.entries.size(), 1u);
    EXPECT_EQ(r_cg.entries[0].row.id, "cg-shared");
    EXPECT_EQ(r_cg.context_pack.find("alice_private_code"), std::string::npos);

    // 2. P1 #5: Private commitment in another holder / unwitnessed statement must not alter `todo=`,
    //    and a conflicts_with edge pointing to an invisible private statement must NOT trigger
    //    CONFLICT label or unresolved_conflict abstention.
    insert_statement(conn, "bob-fact", "bob", "server", "status", "healthy",
                     "consolidated", 0.8, "2026-06-01T00:00:00Z", R"(["bob"])");
    insert_statement(conn, "alice-priv-conflict", "alice", "server", "status", "failing",
                     "consolidated", 0.8, "2026-06-01T00:00:00Z", R"(["alice"])");
    insert_statement(conn, "alice-priv-cmt", "alice", "alice", "promises", "private promise",
                     "consolidated", 0.8, "2026-06-01T00:00:00Z", R"(["alice"])");
    conn.exec(
        "INSERT INTO commitments(tenant_id,stmt_id,state,broken_count,deadline,created_at,updated_at) VALUES"
        "('default','alice-priv-cmt','ACTIVE',0,'2026-06-15T00:00:00Z','2026-06-01T00:00:00Z','2026-06-01T00:00:00Z')");
    conn.exec(
        "INSERT INTO statement_edges(id,tenant_id,src_id,dst_id,edge_kind,weight,created_at) VALUES"
        "('edge-priv-cfl','default','bob-fact','alice-priv-conflict','conflicts_with',1.0,'2026-06-01T00:00:00Z')");

    auto q_fact = rig.q(QueryIntent::FACT_LOOKUP);
    q_fact.querier = "bob";
    q_fact.subject_id = "server";
    q_fact.predicate = "status";
    const auto r_fact = rig.planner.run(q_fact);
    ASSERT_FALSE(r_fact.abstained);
    ASSERT_EQ(r_fact.entries.size(), 1u);
    EXPECT_EQ(r_fact.entries[0].label, ContextPackLabel::FACT);
    EXPECT_EQ(r_fact.receipt.abstention_reason, "");
    bool saw_zero_todo = false;
    for (const auto& step : r_fact.receipt.plan_steps) {
        if (step.step == "ground") {
            EXPECT_NE(step.detail.find("todo=0"), std::string::npos) << step.detail;
            saw_zero_todo = true;
        }
    }
    EXPECT_TRUE(saw_zero_todo);

    // 3. P1 #5 masked semantic refill cap: 6 invisible neighbors + 1 visible row with k=1
    //    must keep fetched == 1 (never exposing extra final refill candidates).
    for (int i = 0; i < 6; ++i) {
        const std::string id = "mask-priv-" + std::to_string(i);
        const std::string eng = "eng-mask-" + std::to_string(i);
        insert_statement_with_evidence(conn, id.c_str(), "cog-self", "Bob", "likes", "masked_probe",
                                       ("[{" + std::string("\"engram_ref\":\"") + eng + "\"}]").c_str(),
                                       "consolidated", "approved", "2026-06-05T00:00:00Z");
        rig.idx.insert(conn, id, "default", rig.emb.embed("masked_probe").vector);
        frontier.record_presence_from_statement("default", {"cog-self"}, eng, "2026-06-05T00:00:00Z", conn);
    }
    insert_statement_with_evidence(conn, "mask-vis", "cog-self", "Bob", "likes", "masked_probe",
                                   R"([{"engram_ref":"eng-mask-vis"}])",
                                   "consolidated", "approved", "2026-06-01T00:00:00Z");
    rig.idx.insert(conn, "mask-vis", "default", rig.emb.embed("masked_probe").vector);
    frontier.record_presence_from_statement("default", {"alice", "cog-self"}, "eng-mask-vis",
                                            "2026-06-01T00:00:00Z", conn);

    auto q_masked_sem = rig.q(QueryIntent::FACT_LOOKUP);
    q_masked_sem.querier = "cog-self";
    q_masked_sem.perspective = "alice";
    q_masked_sem.text = "masked_probe";
    q_masked_sem.k = 1;
    const auto r_masked_sem = rig.planner.run(q_masked_sem);
    ASSERT_FALSE(r_masked_sem.abstained);
    EXPECT_EQ(r_masked_sem.receipt.candidate_counts.fetched, 1);

    // 4. P1 #10: Pre-existing misattributed row (holder=bob, perceived_by=["alice"]) hidden from bob.
    insert_statement(conn, "bob-misattr", "bob", "bob", "prefers", "secret_tea",
                     "consolidated", 0.9, "2026-06-01T00:00:00Z", R"(["alice"])");
    auto q_own = rig.q(QueryIntent::PREFERENCE);
    q_own.querier = "bob";
    const auto r_own = rig.planner.run(q_own);
    EXPECT_TRUE(r_own.abstained);
    EXPECT_TRUE(r_own.entries.empty());
}

TEST(RetrievalPlanner, HistoryExcludesFutureObservedUnboundedStatements) {
    Rig rig;
    auto& conn = rig.a->connection();
    insert_statement(conn, "hist-past", "cog-self", "Bob", "responsible_for", "v1",
                     "archived", 0.5, "2026-06-01T00:00:00Z");
    insert_statement(conn, "hist-future", "cog-self", "Bob", "responsible_for", "v2",
                     "consolidated", 0.6, "2026-06-20T00:00:00Z");
    conn.exec("INSERT INTO statement_edges(id,tenant_id,src_id,dst_id,edge_kind,weight,created_at) VALUES"
              "('e-hist-fut','default','hist-future','hist-past','supersedes',1.0,'2026-06-20T00:00:00Z')");

    auto q = rig.q(QueryIntent::HISTORY);
    q.subject_id = "Bob";
    q.predicate = "responsible_for";
    q.as_of_iso8601 = "2026-06-12T00:00:00Z";
    const auto res = rig.planner.run(q);
    ASSERT_FALSE(res.abstained);
    ASSERT_EQ(res.entries.size(), 1u);
    EXPECT_EQ(res.entries[0].row.id, "hist-past");
}

TEST(RetrievalPlanner, SourceVectorModelMismatchExcludesStaleModelAndDegradesStrictly) {
    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    ControlledEmbedder emb;
    emb.set_model("model-A");
    vector::SqliteBlobVectorIndex stmt_idx;
    vector::SqliteSourceVectorIndex source_idx;
    SemanticRetriever semantic(*adapter, emb, stmt_idx);
    RetrievalPlanner planner(*adapter, semantic);

    const std::string turns = nlohmann::json::array({
        {{"speaker", "alice"}, {"text", "model A calibrated utterance"},
         {"session_id", "scene-mod"}, {"turn_index", 0},
         {"audience", {"alice"}}, {"provenance", "source_time"},
         {"turn_id", nullptr}, {"observed_at", "2026-06-10T00:00:00Z"}},
    }).dump();
    ASSERT_FALSE(retrieval::retain_source_turns(
                     *adapter, "default", {"alice"}, turns, "2026-06-10T00:00:00Z")
                     .empty());
    insert_statement(conn, "s-mod", "alice", "Bob", "likes", "tea");

    embedding::EmbeddingWorker worker(*adapter, emb, stmt_idx, embedding::WorkerConfig{}, &source_idx);
    ASSERT_EQ(worker.tick_one_batch(conn, "2026-06-10T01:00:00Z").source_embedded, 1);

    // Recalibrate embedder & source lane to model-B (same 8-d dim) without re-embedding model-A vectors.
    emb.set_model("model-B");
    SourceLaneDeps deps;
    deps.index = &source_idx;
    deps.embedder = &emb;
    deps.dim = emb.dim();
    deps.model = "model-B";
    deps.tau_source = 0.5;

    PlannerQuery q;
    q.tenant_id = "default";
    q.querier = "alice";
    q.intent = QueryIntent::FACT_LOOKUP;
    q.text = "model A calibrated utterance";
    q.subject_id = "Bob";
    q.predicate = "likes";
    q.as_of_iso8601 = kNow;
    q.trace_id = "tr-mod";
    q.query_id = "qy-mod";
    q.source_lane = deps;
    q.filter_source_by_tau = true;

    q.strict_semantic = false;
    const auto relaxed = planner.run(q);
    EXPECT_TRUE(relaxed.source_entries.empty());
    EXPECT_EQ(relaxed.receipt.source_degraded_reason, "source_vector_model_mismatch");

    q.strict_semantic = true;
    EXPECT_THROW(planner.run(q), RecallDegradedError);
}

TEST(RetrievalPlanner, Schema40ArchivedV3WithoutTimezoneDecodesInReadOnlyAndMigratedModes) {
    namespace fs = std::filesystem;
    const fs::path tmp_dir =
        fs::temp_directory_path() / ("starling_s40_planner_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir);
    const std::string db_path = (tmp_dir / "s40_planner.db").string();

    const std::string archived_v3_payload =
        "@starling/source-turn-v3 {\"speaker\":\"alice\",\"text\":\"legacy harbor crane briefing\","
        "\"audience\":[\"alice\"],\"session_id\":\"s-s40\",\"turn_index\":0,"
        "\"provenance\":\"source_time\",\"turn_id\":null,\"observed_at\":\"2026-06-01T10:00:00\"}";
    const std::string expected_cid = legacy_raw_source_unit_content_id(
        "s-s40", 0, "alice", "legacy harbor crane briefing",
        {"alice"}, "2026-06-01T10:00:00", "source_time");

    {
        auto adapter = persistence::SqliteAdapter::open(db_path);
        auto& conn = adapter->connection();
        ControlledEmbedder emb;
        vector::SqliteBlobVectorIndex stmt_idx;
        vector::SqliteSourceVectorIndex source_idx;

        const std::string hash = "h-archived-v3";
        {
            sqlite3_stmt* raw = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                conn.raw(),
                "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
                "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
                "declared_transformations_json,byte_preserving,content_hash,retention_mode,payload_inline,created_at) "
                "VALUES('eng-s40-v3','default','user_provided','store','standard','internal',"
                "'s40-item','source_turns','1','1',0,'[]',1,?1,'audit_retain',?2,'2026-06-01T10:00:00Z')",
                -1, &raw, nullptr), SQLITE_OK);
            persistence::StmtHandle h(raw);
            sqlite3_bind_text(h.get(), 1, hash.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_blob(h.get(), 2, archived_v3_payload.data(),
                              static_cast<int>(archived_v3_payload.size()), SQLITE_TRANSIENT);
            ASSERT_EQ(sqlite3_step(h.get()), SQLITE_DONE);
        }
        conn.exec(
            "INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,"
            "audience_json,turn_index,observed_at,provenance,content_id) VALUES("
            "'default','eng-s40-v3','c0','alice','s-s40','[\"alice\"]',0,'2026-06-01T10:00:00',"
            "'source_time','');"
            "INSERT INTO source_unit_vectors(tenant_id,engram_ref,clause_id,status) VALUES("
            "'default','eng-s40-v3','c0','pending');");
        cognizer::KnowledgeFrontier frontier(*adapter);
        frontier.record_presence_from_statement(
            "default", {"alice"}, "eng-s40-v3", "2026-06-01T10:00:00Z", conn);
        insert_statement(conn, "s-s40-anchor", "alice", "Bob", "likes", "harbor");
        embedding::EmbeddingWorker worker(*adapter, emb, stmt_idx, embedding::WorkerConfig{}, &source_idx);
        ASSERT_EQ(worker.tick_one_batch(conn, "2026-06-01T10:05:00Z").source_embedded, 1);

        // Strip schema back to pre-0041 shape while keeping archived bytes & metadata.
        conn.exec("DROP TABLE shared_source_events;");
        conn.exec("DROP INDEX IF EXISTS idx_source_unit_meta_content_id;");
        conn.exec("ALTER TABLE source_unit_meta DROP COLUMN content_id;");
        conn.exec("ALTER TABLE events DROP COLUMN audience_json;");
        conn.exec("DELETE FROM schema_migrations WHERE version=41;");
        adapter->close();
    }

    auto run_planner = [&](persistence::SqliteAdapter& adapter) {
        ControlledEmbedder emb;
        vector::SqliteBlobVectorIndex stmt_idx;
        vector::SqliteSourceVectorIndex source_idx;
        SemanticRetriever semantic(adapter, emb, stmt_idx);
        RetrievalPlanner planner(adapter, semantic);
        SourceLaneDeps deps;
        deps.index = &source_idx;
        deps.embedder = &emb;
        deps.dim = emb.dim();
        deps.model = emb.model();
        deps.tau_source = 0.5;
        PlannerQuery q;
        q.tenant_id = "default";
        q.querier = "alice";
        q.intent = QueryIntent::FACT_LOOKUP;
        q.text = "harbor briefing";
        q.subject_id = "Bob";
        q.predicate = "likes";
        q.as_of_iso8601 = kNow;
        q.trace_id = "tr-s40";
        q.query_id = "qy-s40";
        q.source_lane = deps;
        q.filter_source_by_tau = false;
        return planner.run(q);
    };

    // 1. Read-only mode (no migration): decodes stored v3 without TZ cleanly.
    {
        auto ro = persistence::SqliteAdapter::open_read_only(
            db_path, persistence::ReadOnlyFreeze::Frozen);
        const auto res = run_planner(*ro);
        ASSERT_EQ(res.source_entries.size(), 1u);
        EXPECT_EQ(res.source_entries[0].text, "legacy harbor crane briefing");
        EXPECT_EQ(res.source_entries[0].content_id, expected_cid);
        ro->close();
    }

    // 2. Migrated read-write mode: backfill succeeds and planner returns identical source unit + ID.
    {
        auto rw = persistence::SqliteAdapter::open(db_path);
        const auto res = run_planner(*rw);
        ASSERT_EQ(res.source_entries.size(), 1u);
        EXPECT_EQ(res.source_entries[0].text, "legacy harbor crane briefing");
        EXPECT_EQ(res.source_entries[0].content_id, expected_cid);
        rw->close();
    }
    fs::remove_all(tmp_dir, ec);
}

TEST(RetrievalPlanner, ViewerPerspectiveSemanticRefillFutureEdgesAndHolderCutoff) {
    Rig rig;
    auto& conn = rig.a->connection();
    cognizer::KnowledgeFrontier frontier(*rig.a);

    // 1. P1 #4: Cross-holder BELIEF_OF_OTHER / PREFERENCE binds `perspective` ("caller"), NOT `target`!
    // Target holds a row from eng-target-only (visible to target, NOT caller) AND eng-caller-shared.
    insert_statement_with_evidence(conn, "t-secret", "target", "Bob", "prefers", "secret_hobby",
                                   R"([{"engram_ref":"eng-target-only"}])",
                                   "consolidated", "approved", "2026-06-01T00:00:00Z");
    insert_statement_with_evidence(conn, "t-shared", "target", "Bob", "prefers", "shared_tea",
                                   R"([{"engram_ref":"eng-caller-shared"}])",
                                   "consolidated", "approved", "2026-06-01T00:00:00Z");
    rig.idx.insert(conn, "t-secret", "default", rig.emb.embed("secret_hobby").vector);
    rig.idx.insert(conn, "t-shared", "default", rig.emb.embed("shared_tea").vector);
    frontier.record_presence_from_statement("default", {"target"}, "eng-target-only", "2026-06-01T00:00:00Z", conn);
    frontier.record_presence_from_statement("default", {"caller", "target"}, "eng-caller-shared", "2026-06-01T00:00:00Z", conn);

    auto q_boo = rig.q(QueryIntent::BELIEF_OF_OTHER);
    q_boo.querier = "target";
    q_boo.perspective = "caller";
    q_boo.target = "target";
    const auto r_boo = rig.planner.run(q_boo);
    ASSERT_FALSE(r_boo.abstained);
    ASSERT_EQ(r_boo.entries.size(), 1u);
    EXPECT_EQ(r_boo.entries[0].row.id, "t-shared");
    EXPECT_EQ(r_boo.context_pack.find("secret_hobby"), std::string::npos);

    auto q_pref = rig.q(QueryIntent::PREFERENCE);
    q_pref.querier = "target";
    q_pref.perspective = "caller";
    q_pref.target = "target";
    q_pref.text = "secret_hobby";
    const auto r_pref = rig.planner.run(q_pref);
    EXPECT_EQ(r_pref.context_pack.find("secret_hobby"), std::string::npos);

    // 2. P2 #3: Semantic refill past a window of claim_evidence_error rows (k=1).
    for (int i = 0; i < 8; ++i) {
        const std::string id = "s-bad-ev-" + std::to_string(i);
        insert_statement_with_evidence(
            conn, id.c_str(), "alice", "Carol", "likes", "refill_probe",
            R"([{"engram_ref":"eng-caller-shared"}])",
            "consolidated", "approved", "2026-06-10T00:00:00Z");
        sqlite3_stmt* bad_raw = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
            conn.raw(), "UPDATE statements SET semantic_claim_json='{\"broken\":true}' WHERE id=?1",
            -1, &bad_raw, nullptr), SQLITE_OK) << sqlite3_errmsg(conn.raw());
        persistence::StmtHandle bad_h(bad_raw);
        sqlite3_bind_text(bad_h.get(), 1, id.c_str(), -1, SQLITE_TRANSIENT);
        ASSERT_EQ(sqlite3_step(bad_h.get()), SQLITE_DONE) << sqlite3_errmsg(conn.raw());
        rig.idx.insert(conn, id, "default", rig.emb.embed("refill_probe").vector);
    }
    insert_statement_with_evidence(
        conn, "s-good-ev", "alice", "Carol", "likes", "refill_probe",
        R"([{"engram_ref":"eng-caller-shared"}])",
        "consolidated", "approved", "2026-06-01T00:00:00Z");
    auto lower = rig.emb.embed("refill_probe").vector;
    for (float& v : lower) v *= 0.8f;
    rig.idx.insert(conn, "s-good-ev", "default", lower);

    auto q_refill = rig.q(QueryIntent::FACT_LOOKUP);
    q_refill.querier = "alice";
    q_refill.text = "refill_probe";
    q_refill.k = 1;
    const auto r_refill = rig.planner.run(q_refill);
    ASSERT_FALSE(r_refill.abstained);
    ASSERT_EQ(r_refill.entries.size(), 1u);
    EXPECT_EQ(r_refill.entries[0].row.id, "s-good-ev");

    // 3. P2 #4: Future conflicts_with / supersedes edges created AFTER as_of are ignored at earlier as_of.
    insert_statement(conn, "f-now", "bob", "Harbor", "status", "open",
                     "consolidated", 0.8, "2026-06-01T00:00:00Z", R"(["bob"])");
    insert_statement(conn, "f-other", "bob", "Harbor", "status", "closed",
                     "consolidated", 0.8, "2026-06-01T00:00:00Z", R"(["bob"])");
    insert_statement(conn, "h-old", "bob", "Depot", "legacy_status", "retired",
                     "archived", 0.4, "2026-05-01T00:00:00Z", R"(["bob"])");
    insert_statement(conn, "h-new", "bob", "Depot", "status", "active",
                     "consolidated", 0.8, "2026-06-01T00:00:00Z", R"(["bob"])");
    conn.exec(
        "INSERT INTO statement_edges(id,tenant_id,src_id,dst_id,edge_kind,weight,created_at) VALUES"
        "('edge-fut-cfl','default','f-now','f-other','conflicts_with',1.0,'2026-06-20T00:00:00Z'),"
        "('edge-fut-sup','default','h-new','h-old','supersedes',1.0,'2026-06-20T00:00:00Z')");
    auto q_edge = rig.q(QueryIntent::FACT_LOOKUP);
    q_edge.querier = "bob";
    q_edge.subject_id = "Harbor";
    q_edge.predicate = "status";
    q_edge.as_of_iso8601 = "2026-06-12T00:00:00Z";
    const auto r_early_edge = rig.planner.run(q_edge);
    ASSERT_FALSE(r_early_edge.abstained);
    for (const auto& entry : r_early_edge.entries) {
        EXPECT_NE(entry.label, ContextPackLabel::CONFLICT);
    }
    EXPECT_EQ(r_early_edge.receipt.abstention_reason, "");

    q_edge.as_of_iso8601 = "2026-06-25T00:00:00Z";
    const auto r_later_edge = rig.planner.run(q_edge);
    EXPECT_TRUE(r_later_edge.abstained);
    EXPECT_EQ(r_later_edge.receipt.abstention_reason, "conflict_unresolved");

    auto q_hist = rig.q(QueryIntent::HISTORY);
    q_hist.querier = "bob";
    q_hist.subject_id = "Depot";
    q_hist.predicate = "status";
    q_hist.k = 10;
    q_hist.as_of_iso8601 = "2026-06-12T00:00:00Z";
    const auto r_hist_early = rig.planner.run(q_hist);
    ASSERT_FALSE(r_hist_early.abstained);
    ASSERT_EQ(r_hist_early.entries.size(), 1u);
    EXPECT_EQ(r_hist_early.entries[0].row.id, "h-new");

    q_hist.as_of_iso8601 = "2026-06-25T00:00:00Z";
    const auto r_hist_later = rig.planner.run(q_hist);
    ASSERT_FALSE(r_hist_later.abstained);
    EXPECT_EQ(r_hist_later.entries.size(), 2u);

    // 4. 0042 use_holder_cutoff: holder_read_cutoffs clamps effective as_of up to cutoff_ts when enabled.
    insert_statement(conn, "s-cutoff-item", "cut-holder", "Beacon", "color", "amber",
                     "consolidated", 0.9, "2026-06-15T00:00:00Z", R"(["cut-holder"])");
    conn.exec(
        "INSERT INTO holder_read_cutoffs(tenant_id,holder_id,cutoff_ts) "
        "VALUES('default','cut-holder','2026-06-20T00:00:00Z')");
    auto q_cut = rig.q(QueryIntent::FACT_LOOKUP);
    q_cut.querier = "cut-holder";
    q_cut.subject_id = "Beacon";
    q_cut.predicate = "color";
    q_cut.as_of_iso8601 = "2026-06-05T00:00:00Z";
    q_cut.use_holder_cutoff = false;
    EXPECT_TRUE(rig.planner.run(q_cut).abstained);
    q_cut.use_holder_cutoff = true;
    const auto r_cut = rig.planner.run(q_cut);
    ASSERT_FALSE(r_cut.abstained);
    ASSERT_EQ(r_cut.entries.size(), 1u);
    EXPECT_EQ(r_cut.entries[0].row.id, "s-cutoff-item");
}

TEST(RetrievalPlanner, CrossHolderOwnerCheckHintIneligibleSemanticRefillMalformedAsOfAndVolatileCg) {
    Rig rig;
    auto& conn = rig.a->connection();
    cognizer::KnowledgeFrontier frontier(*rig.a);
    conn.exec(
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-own','default','user_provided','store','standard','public','own','facade','1','1',0,'[]',1,'hown','keep','2026-06-01T00:00:00Z');");
    frontier.record_presence_from_statement("default", {"caller", "target"}, "eng-own", "2026-06-01T00:00:00Z", conn);

    // 1. P1 #4: Statement held by 'target' whose non-empty perceived_by_json includes 'caller'
    //    while OMITTING owning holder 'target' must be excluded in SQL before counting or returning!
    insert_statement(conn, "s-no-owner", "target", "Bob", "prefers", "omitted_owner_tea",
                     "consolidated", 0.9, "2026-06-01T00:00:00Z", R"(["caller"])");
    conn.exec("UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-own\"}]' WHERE id='s-no-owner'");
    rig.idx.insert(conn, "s-no-owner", "default", rig.emb.embed("omitted_owner_tea").vector);

    for (const QueryIntent intent : {QueryIntent::BELIEF_OF_OTHER, QueryIntent::PREFERENCE}) {
        auto q = rig.q(intent);
        q.querier = "target";
        q.perspective = "caller";
        q.target = "target";
        q.text = "omitted_owner_tea";
        const auto res = rig.planner.run(q);
        EXPECT_TRUE(res.abstained);
        EXPECT_EQ(res.receipt.candidate_counts.fetched, 0);
        EXPECT_EQ(res.context_pack.find("omitted_owner_tea"), std::string::npos);
    }
    SemanticRetrieverParams sp;
    sp.tenant_id = "default";
    sp.holder_id = "target";
    sp.viewer_id = "caller";
    sp.query_text = "omitted_owner_tea";
    sp.k = 5;
    EXPECT_TRUE(rig.semantic.vector_recall(conn, sp).rows.empty());

    // 2. P2 #5: Structured hint matches k ineligible claim_evidence_error rows -> must NOT trigger
    //    after_first_sufficient early-stop before semantic_index runs!
    for (int i = 0; i < 3; ++i) {
        const std::string id = "s-hint-bad-" + std::to_string(i);
        insert_statement(conn, id.c_str(), "alice", "Harbor", "prefers", "hint_bad",
                         "consolidated", 0.9, "2026-06-05T00:00:00Z", R"(["alice"])");
        conn.exec(("UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-own\"}]', "
                   "semantic_claim_json='{\"broken\":true}' WHERE id='" + id + "'").c_str());
    }
    insert_statement(conn, "s-hint-good-sem", "alice", "Port", "likes", "harbor espresso",
                     "consolidated", 0.9, "2026-06-05T00:00:00Z", R"(["alice"])");
    conn.exec("UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-own\"}]' WHERE id='s-hint-good-sem'");
    rig.idx.insert(conn, "s-hint-good-sem", "default", rig.emb.embed("Harbor").vector);

    auto q_hint = rig.q(QueryIntent::FACT_LOOKUP);
    q_hint.querier = "alice";
    q_hint.subject_id = "Harbor";
    q_hint.predicate = "prefers";
    q_hint.text = "Harbor";
    q_hint.k = 1;
    const auto r_hint = rig.planner.run(q_hint);
    ASSERT_FALSE(r_hint.abstained);
    ASSERT_EQ(r_hint.entries.size(), 1u);
    EXPECT_EQ(r_hint.entries[0].row.id, "s-hint-good-sem");
    EXPECT_NE(r_hint.receipt.stop_reason, "after_first_sufficient");

    // 3. P2 #19: Malformed as_of throws std::invalid_argument regardless of use_holder_cutoff.
    conn.exec("INSERT INTO holder_read_cutoffs(tenant_id,holder_id,cutoff_ts) VALUES('default','alice','2026-06-20T00:00:00Z')");
    for (bool use_cutoff : {false, true}) {
        auto q_bad = rig.q(QueryIntent::FACT_LOOKUP);
        q_bad.querier = "alice";
        q_bad.as_of_iso8601 = "not-a-time";
        q_bad.use_holder_cutoff = use_cutoff;
        EXPECT_THROW((void)rig.planner.run(q_bad), std::invalid_argument);
    }

    // 4. P3 #2: COMMON_GROUND excludes volatile rows when include_volatile=false and admits when true.
    insert_statement(conn, "s-cg-vol", "alice", "Pier", "opens", "sunrise",
                     "volatile", 0.9, "2026-06-05T00:00:00Z", R"(["alice","bob"])");
    conn.exec("UPDATE statements SET audience_authoritative=1, evidence_json='[{\"engram_ref\":\"eng-own\"}]' WHERE id='s-cg-vol'");
    tom::CommonGroundWriter cgw(*rig.a);
    const std::string cg_id = cgw.assert_(conn, "default", "s-cg-vol", {"alice", "bob"}, "2026-06-05T00:00:00Z");
    cgw.acknowledge(conn, cg_id, "bob", "2026-06-05T01:00:00Z");

    auto q_cg = rig.q(QueryIntent::COMMON_GROUND);
    q_cg.querier = "alice";
    q_cg.target = "bob";
    q_cg.include_volatile = false;
    EXPECT_TRUE(rig.planner.run(q_cg).abstained);
    q_cg.include_volatile = true;
    const auto r_cg = rig.planner.run(q_cg);
    ASSERT_FALSE(r_cg.abstained);
    ASSERT_EQ(r_cg.entries.size(), 1u);
    EXPECT_EQ(r_cg.entries[0].row.id, "s-cg-vol");
}

TEST(RetrievalPlanner, ZvecMaxWantRefillAndGroundPerceivedByOwnerGuard) {
    // 1. P2 #10: semantic_index max_want counts UNION of statement_vectors + zvec_vectors.
    class ZvecTableTestIndex final : public vector::VectorIndex {
    public:
        void insert(persistence::Connection& conn, std::string_view stmt_id,
                    std::string_view tenant_id, const std::vector<float>& vec) override {
            sqlite3_stmt* raw = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                conn.raw(),
                "INSERT INTO zvec_vectors(tenant_id,stmt_id,vector_blob,deleted) VALUES(?1,?2,?3,0)",
                -1, &raw, nullptr), SQLITE_OK);
            persistence::StmtHandle h(raw);
            persistence::detail::bind_sv(h.get(), 1, tenant_id);
            persistence::detail::bind_sv(h.get(), 2, stmt_id);
            const std::string blob = vector::to_blob(vec);
            sqlite3_bind_blob(h.get(), 3, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
            ASSERT_EQ(sqlite3_step(h.get()), SQLITE_DONE);
        }
        std::vector<vector::ScoredId> search_topk(persistence::Connection& conn,
                                                  const std::vector<float>& query, int k,
                                                  const vector::SearchScope& scope) override {
            if (k <= 0) return {};
            const std::string sql =
                "SELECT zv.stmt_id, zv.vector_blob FROM zvec_vectors zv "
                "JOIN statements s ON s.id=zv.stmt_id AND s.tenant_id=zv.tenant_id "
                "WHERE zv.tenant_id=:scope_tenant AND zv.deleted=0" +
                vector::search_scope_sql_where("s");
            sqlite3_stmt* raw = nullptr;
            EXPECT_EQ(sqlite3_prepare_v2(conn.raw(), sql.c_str(), -1, &raw, nullptr), SQLITE_OK);
            persistence::StmtHandle h(raw);
            const int tidx = sqlite3_bind_parameter_index(h.get(), ":scope_tenant");
            persistence::detail::bind_sv(h.get(), tidx, scope.tenant_id);
            vector::bind_search_scope_where(h.get(), scope);
            std::vector<vector::ScoredId> out;
            while (sqlite3_step(h.get()) == SQLITE_ROW) {
                std::string sid = persistence::detail::column_text_exact(h.get(), 0);
                const void* bp = sqlite3_column_blob(h.get(), 1);
                const int bb = sqlite3_column_bytes(h.get(), 1);
                std::string blob(static_cast<const char*>(bp), static_cast<std::size_t>(bb));
                out.push_back({std::move(sid), vector::cosine(query, vector::from_blob(blob))});
            }
            std::sort(out.begin(), out.end(),
                      [](const vector::ScoredId& a, const vector::ScoredId& b) { return a.score > b.score; });
            if (static_cast<int>(out.size()) > k) out.resize(static_cast<std::size_t>(k));
            return out;
        }
        void remove(persistence::Connection&, std::string_view, std::string_view) override {}
    };

    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    embedding::StubEmbeddingAdapter emb{8};
    ZvecTableTestIndex zv_idx;
    SemanticRetriever sem(*adapter, emb, zv_idx);
    RetrievalPlanner planner(*adapter, sem);
    cognizer::KnowledgeFrontier frontier(*adapter);
    conn.exec(
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-zv','default','user_provided','store','standard','public','zv','facade','1','1',0,'[]',1,'hzv','keep','2026-06-01T00:00:00Z');");
    frontier.record_presence_from_statement("default", {"alice", "bob"}, "eng-zv", "2026-06-01T00:00:00Z", conn);

    // 25 bad-claim higher-vector-score rows only in zvec_vectors (0 rows in statement_vectors) + 1 good row.
    const auto qv = emb.embed("zv_probe").vector;
    for (int i = 0; i < 25; ++i) {
        const std::string id = "s-zv-bad-" + std::to_string(i);
        insert_statement(conn, id.c_str(), "alice", "NoMatchSub", "prefers", "zv_probe",
                         "consolidated", 0.5, "2026-06-05T00:00:00Z", R"(["alice","bob"])");
        conn.exec(("UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-zv\"}]', "
                   "semantic_claim_json='{\"broken\":true}' WHERE id='" + id + "'").c_str());
        zv_idx.insert(conn, id, "default", qv);
    }
    insert_statement(conn, "s-zv-good", "alice", "Pier", "likes", "zv_probe",
                     "consolidated", 0.8, "2026-06-01T00:00:00Z", R"(["alice","bob"])");
    conn.exec("UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-zv\"}]' WHERE id='s-zv-good'");
    auto lower_vec = qv;
    lower_vec[0] += 0.2f;
    zv_idx.insert(conn, "s-zv-good", "default", lower_vec);

    PlannerQuery q;
    q.tenant_id = "default";
    q.querier = "alice";
    q.perspective = "alice";
    q.intent = QueryIntent::FACT_LOOKUP;
    q.subject_id = "NoMatchSub";
    q.predicate = "prefers";
    q.text = "zv_probe";
    q.as_of_iso8601 = kNow;
    q.k = 1;
    q.trace_id = "tr-zv";
    q.query_id = "qy-zv";
    const auto res_zv = planner.run(q);
    ASSERT_FALSE(res_zv.abstained);
    ASSERT_EQ(res_zv.entries.size(), 1u);
    EXPECT_EQ(res_zv.entries[0].row.id, "s-zv-good");

    // 2. P2 #14: Ground todos & conflicts exclude statements whose non-empty perceived_by_json
    //    includes viewer ('bob') while omitting owning holder ('alice').
    insert_statement(conn, "c-bad-pb", "alice", "alice", "promises", "hidden_todo",
                     "consolidated", 0.8, "2026-06-01T00:00:00Z", R"(["bob"])");
    insert_statement(conn, "c-good-pb", "alice", "alice", "promises", "visible_todo",
                     "consolidated", 0.8, "2026-06-01T00:00:00Z", R"(["alice","bob"])");
    conn.exec(
        "UPDATE statements SET modality='COMMITS', evidence_json='[{\"engram_ref\":\"eng-zv\"}]' "
        "WHERE id IN ('c-bad-pb','c-good-pb');"
        "INSERT INTO commitments(stmt_id,tenant_id,deadline,state,broken_count,created_at,updated_at) VALUES"
        "('c-bad-pb','default','2026-06-20T00:00:00Z','ACTIVE',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
        "('c-good-pb','default','2026-06-20T00:00:00Z','ACTIVE',0,'2026-06-01T00:00:00Z','2026-06-01T00:00:00Z');");

    insert_statement(conn, "s-cfl-bad", "alice", "Harbor", "status", "closed",
                     "consolidated", 0.8, "2026-06-01T00:00:00Z", R"(["bob"])");
    insert_statement(conn, "s-cfl-good", "alice", "Harbor", "status", "open",
                     "consolidated", 0.9, "2026-06-01T00:00:00Z", R"(["alice","bob"])");
    conn.exec(
        "UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-zv\"}]' WHERE id IN ('s-cfl-bad','s-cfl-good');"
        "INSERT INTO statement_edges(id,tenant_id,src_id,dst_id,edge_kind,weight,created_at) VALUES"
        "('e-pb-cfl','default','s-cfl-good','s-cfl-bad','conflicts_with',1.0,'2026-06-01T00:00:00Z');");

    PlannerQuery q_g;
    q_g.tenant_id = "default";
    q_g.querier = "alice";
    q_g.perspective = "bob";
    q_g.intent = QueryIntent::FACT_LOOKUP;
    q_g.subject_id = "Harbor";
    q_g.predicate = "status";
    q_g.as_of_iso8601 = kNow;
    q_g.k = 5;
    q_g.trace_id = "tr-g";
    q_g.query_id = "qy-g";
    const auto res_g = planner.run(q_g);
    ASSERT_FALSE(res_g.abstained);
    ASSERT_EQ(res_g.entries.size(), 1u);
    EXPECT_EQ(res_g.entries[0].row.id, "s-cfl-good");
    EXPECT_NE(res_g.entries[0].label, ContextPackLabel::CONFLICT);
    std::string ground_detail;
    for (const auto& st : res_g.receipt.plan_steps) {
        if (st.step == "ground") ground_detail = st.detail;
    }
    EXPECT_EQ(ground_detail, "common=0 todo=1 conflict=0");
}

TEST(RetrievalPlanner, ExternalOnlyVectorIndexRefillsWithEmptySqlVectorTables) {
    class ExternalOnlyTestIndex final : public vector::VectorIndex {
    public:
        struct Entry {
            std::string stmt_id;
            std::string tenant_id;
            std::vector<float> vec;
        };
        void insert(persistence::Connection&, std::string_view stmt_id,
                    std::string_view tenant_id, const std::vector<float>& vec) override {
            entries_.push_back({std::string(stmt_id), std::string(tenant_id), vec});
        }
        std::vector<vector::ScoredId> search_topk(persistence::Connection& conn,
                                                  const std::vector<float>& query, int k,
                                                  const vector::SearchScope& scope) override {
            if (k <= 0) return {};
            const std::string sql =
                "SELECT 1 FROM statements s WHERE s.id = :sid AND s.tenant_id = :scope_tenant" +
                vector::search_scope_sql_where("s");
            sqlite3_stmt* raw = nullptr;
            EXPECT_EQ(sqlite3_prepare_v2(conn.raw(), sql.c_str(), -1, &raw, nullptr), SQLITE_OK);
            persistence::StmtHandle h(raw);
            std::vector<vector::ScoredId> out;
            for (const auto& entry : entries_) {
                if (entry.tenant_id != scope.tenant_id) continue;
                sqlite3_reset(h.get());
                sqlite3_clear_bindings(h.get());
                const int sidx = sqlite3_bind_parameter_index(h.get(), ":sid");
                const int tidx = sqlite3_bind_parameter_index(h.get(), ":scope_tenant");
                persistence::detail::bind_sv(h.get(), sidx, entry.stmt_id);
                persistence::detail::bind_sv(h.get(), tidx, scope.tenant_id);
                vector::bind_search_scope_where(h.get(), scope);
                if (sqlite3_step(h.get()) == SQLITE_ROW) {
                    out.push_back({entry.stmt_id, vector::cosine(query, entry.vec)});
                }
            }
            std::sort(out.begin(), out.end(),
                      [](const vector::ScoredId& a, const vector::ScoredId& b) { return a.score > b.score; });
            if (static_cast<int>(out.size()) > k) out.resize(static_cast<std::size_t>(k));
            return out;
        }
        void remove(persistence::Connection&, std::string_view, std::string_view) override {}

    private:
        std::vector<Entry> entries_;
    };

    auto adapter = make_adapter();
    auto& conn = adapter->connection();
    embedding::StubEmbeddingAdapter emb{8};
    ExternalOnlyTestIndex ext_idx;
    SemanticRetriever sem(*adapter, emb, ext_idx);
    RetrievalPlanner planner(*adapter, sem);
    cognizer::KnowledgeFrontier frontier(*adapter);
    conn.exec(
        "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,"
        "source_item_id,adapter_name,adapter_version,source_version,chunk_index,"
        "declared_transformations_json,byte_preserving,content_hash,retention_mode,created_at) VALUES"
        "('eng-ext','default','user_provided','store','standard','public','ext','facade','1','1',0,'[]',1,'hext','keep','2026-06-01T00:00:00Z');");
    frontier.record_presence_from_statement("default", {"alice"}, "eng-ext", "2026-06-01T00:00:00Z", conn);

    const auto qv = emb.embed("ext_probe").vector;
    for (int i = 0; i < 25; ++i) {
        const std::string id = "s-ext-bad-" + std::to_string(i);
        insert_statement(conn, id.c_str(), "alice", "NoMatchSub", "prefers", "ext_probe",
                         "consolidated", 0.5, "2026-06-05T00:00:00Z", R"(["alice"])");
        conn.exec(("UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-ext\"}]', "
                   "semantic_claim_json='{\"broken\":true}' WHERE id='" + id + "'").c_str());
        ext_idx.insert(conn, id, "default", qv);
    }
    insert_statement(conn, "s-ext-good", "alice", "Pier", "likes", "ext_probe",
                     "consolidated", 0.8, "2026-06-01T00:00:00Z", R"(["alice"])");
    conn.exec("UPDATE statements SET evidence_json='[{\"engram_ref\":\"eng-ext\"}]' WHERE id='s-ext-good'");
    auto lower_vec = qv;
    lower_vec[0] += 0.2f;
    ext_idx.insert(conn, "s-ext-good", "default", lower_vec);

    auto count_sql = [&](const char* sql) {
        sqlite3_stmt* s = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(conn.raw(), sql, -1, &s, nullptr), SQLITE_OK);
        persistence::StmtHandle sh(s);
        EXPECT_EQ(sqlite3_step(s), SQLITE_ROW);
        return sqlite3_column_int(s, 0);
    };
    ASSERT_EQ(count_sql("SELECT COUNT(*) FROM statement_vectors"), 0);
    ASSERT_EQ(count_sql("SELECT COUNT(*) FROM zvec_vectors"), 0);

    PlannerQuery q;
    q.tenant_id = "default";
    q.querier = "alice";
    q.perspective = "alice";
    q.intent = QueryIntent::FACT_LOOKUP;
    q.subject_id = "NoMatchSub";
    q.predicate = "prefers";
    q.text = "ext_probe";
    q.as_of_iso8601 = kNow;
    q.k = 1;
    q.trace_id = "tr-ext";
    q.query_id = "qy-ext";
    const auto res = planner.run(q);
    ASSERT_FALSE(res.abstained);
    ASSERT_EQ(res.entries.size(), 1u);
    EXPECT_EQ(res.entries[0].row.id, "s-ext-good");
}

}  // namespace starling::retrieval
