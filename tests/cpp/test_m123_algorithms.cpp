#include "starling/retrieval/budget_router.hpp"
#include "starling/retrieval/episode_gist.hpp"
#include "starling/retrieval/state_chain.hpp"
#include "starling/retrieval/context_pack.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <set>
using namespace starling::retrieval;
namespace {
SlotObservation ob(std::string id,std::string value,std::string time,std::string chunk="") {
    return {id,"default","alice","daily budget","has_value",value,chunk,"",time,"pos"};
}
}
TEST(M123Budget, ProtectedFloorFirstFitAndCausalCaps) {
    BudgetRequest a{"summarize timeline",100,{{.9,"s1",50000},{.89,"s2",12000},{.88,"s3",12000}}};
    BudgetRequest b{"where",100,{{.9,"s1",8000},{.5,"s1",8000},{.1,"s1",8000}}};
    const auto result=BudgetRouter().route_all({a,b},0,26000);
    ASSERT_EQ(result.size(),2U);
    EXPECT_GE(result[0].budget,26000U);EXPECT_GE(result[1].budget,26000U);
    EXPECT_LE(result[0].used_bytes+result[1].used_bytes,52000U);
    const auto ff=BudgetRouter::first_fit(a,26000);
    EXPECT_EQ(ff.selected,(std::vector<std::size_t>{1,2}));
    EXPECT_THROW(BudgetRouter().route_all({a,b},0,1000),std::invalid_argument);
    EXPECT_THROW(BudgetRouter({8000,128000}),std::invalid_argument);
}
TEST(M123Budget, NativeFeaturesUseTop50GeometryAndQueryOnly) {
    BudgetRequest r;
    r.question="Summarize events in chronological order";
    for(int i=0;i<60;++i) r.candidates.push_back({.8-i*.001,std::to_string(i%5),100});
    const auto f=BudgetRouter::features(r);
    EXPECT_NEAR(f.s1_minus_s30,.029,1e-10);
    EXPECT_NEAR(f.h_sess_50,std::log(5.0),1e-10);
    EXPECT_TRUE(f.summary);EXPECT_TRUE(f.ordering);
    EXPECT_GT(f.weight,0);
}
TEST(M123Gist, SentencePairingPreservesUTF8AndRejectsInfeasiblePairs) {
    const auto b=balance_sentences("第一句。第二句话。\n未完","甲句。乙句。\n未完",100,256);
    EXPECT_LE(b.left.size()>b.right.size()?b.left.size()-b.right.size():b.right.size()-b.left.size(),256U);
    EXPECT_EQ(b.left.back(),'\n');
    EXPECT_EQ(b.left.find("未完"),std::string::npos);
    EXPECT_THROW(balance_sentences(std::string(400,'a')+".","b.",500,256),std::invalid_argument);
    EXPECT_THROW(balance_sentences("unfinished","complete.",100),std::invalid_argument);
}
TEST(M123Gist, PhysicalIsolationACLAndAllSourcesMustBeVisible) {
    auto adapter=starling::persistence::SqliteAdapter::open(":memory:");
    auto& conn=adapter->connection();
    conn.exec("INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,source_item_id,content_hash,payload_inline,retention_mode,created_at) "
              "VALUES('e1','default','test','test','test','test','e1','hash1','source','audit_retain','2024-01-01'),"
              "('e2','default','test','test','test','test','e2','hash2','source','audit_retain','2024-01-01')");
    starling::cognizer::KnowledgeFrontier frontier(*adapter);
    frontier.record_presence_from_statement("default",{"alice","bob"},"e1","2024-01-01",conn);
    EpisodeGistStore store(*adapter);
    EpisodeGist gist{"g1","default","ep","Plans remain plans.","2024-02-01",{"e1","e2"},{"alice","bob"}};
    EXPECT_THROW(store.put(gist),std::invalid_argument);
    frontier.record_presence_from_statement("default",{"alice","bob"},"e2","2024-01-01",conn);
    store.put(gist);
    EXPECT_NO_THROW(store.put(gist));
    auto forged=gist;forged.text="different";
    EXPECT_THROW(store.put(forged),std::invalid_argument);
    EXPECT_EQ(store.visible("default","alice","2025-01-01").size(),1U);
    frontier.record_explicit_negation("default","bob","","e2","2024-03-01",conn);
    frontier.record_presence_from_statement("default",{"alice"},"e2","2024-01-01",conn);
    EXPECT_EQ(store.visible("default","alice","2025-01-01").size(),1U);
    EXPECT_TRUE(store.visible("default","bob","2025-01-01").empty());
    EXPECT_TRUE(store.visible("default","carol","2025-01-01").empty());
    EXPECT_TRUE(store.visible("other","alice","2025-01-01").empty());
    EXPECT_TRUE(store.visible("default","alice","2024-01-15").empty());
    frontier.record_explicit_negation("default","alice","","e2","2024-03-01",conn);
    EXPECT_TRUE(store.visible("default","alice","2025-01-01").empty());
    EXPECT_EQ(store.visible("default","alice","2024-02-15").size(),1U);
    sqlite3_stmt* raw=nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(conn.raw(),"SELECT count(*) FROM statements",-1,&raw,nullptr),SQLITE_OK);
    ASSERT_EQ(sqlite3_step(raw),SQLITE_ROW);EXPECT_EQ(sqlite3_column_int(raw,0),0);sqlite3_finalize(raw);
    conn.exec("UPDATE engrams SET erased_at='2024-02-10' WHERE id='e1'");
    EXPECT_TRUE(store.visible("default","alice","2024-02-15").empty());
    conn.exec("DROP TABLE cognizer_presence_log");
    EXPECT_THROW(store.visible("default","alice","2025-01-01"),std::exception);
}
TEST(M123State, CollectionAndDimensionAndGenericGuards) {
    auto a=ob("a","61 years old","2024-01-01","e1"),b=ob("b","$85000","2024-02-01","e2");
    EXPECT_FALSE(type_slot({a,b}).functional);
    a.value="3.10";b.value="version 3.10";
    EXPECT_FALSE(type_slot({a,b}).functional);
    a.value="40 hour";b.value="8 hour";a.subject=b.subject="sprint 1";
    EXPECT_FALSE(type_slot({a,b}).functional);
    a.subject=b.subject="work";a.predicate=b.predicate="prefers";
    EXPECT_FALSE(type_slot({a,b}).functional);
    a.predicate=b.predicate="located_at";a.value="Paris";b.value="April 9, 2024";
    EXPECT_FALSE(type_slot({a,b}).functional);
    a.value="bangkok";b.value="ho chi minh city to bangkok";
    EXPECT_FALSE(type_slot({a,b}).functional);
    a=ob("a","1 hour","2024-01-01","e1");b=ob("b","60 minute","2024-02-01","e2");
    EXPECT_FALSE(type_slot({a,b}).functional);
}
TEST(M123State, SameChunkDirectionOverridesIdentifiersAndRejectsContrast) {
    auto newer=ob("first","4 minute","2024-01-01","e1"),older=ob("second","12 minute","2024-01-01","e1");
    older.source_text=newer.source_text="Already reduced the runtime from 12 minutes to 4 minutes.";
    auto edges=build_state_chain({newer,older});
    ASSERT_EQ(edges.size(),1U);EXPECT_EQ(edges[0].newer_id,"first");EXPECT_EQ(edges[0].older_id,"second");
    older.source_text=newer.source_text="It takes 4 minutes or 12 minutes.";
    EXPECT_TRUE(build_state_chain({newer,older}).empty());
    older.engram_ref=newer.engram_ref="";
    EXPECT_TRUE(build_state_chain({newer,older}).empty());
}
TEST(M123State, TimeAwareMarkersAndCrossEntityCollision) {
    auto a=ob("a","3 hour","2024-01-01","e1"),b=ob("b","2 hour","2024-02-01","e2");
    a.source_text=b.source_text="JWT access token expiry.";
    ASSERT_EQ(build_state_chain({a,b}).size(),1U);
    b.source_text="password_reset_tokens expire after 2 hours.";
    EXPECT_TRUE(build_state_chain({a,b}).empty());
    EXPECT_EQ(state_marker("2024-01-01","2024-03-01","2024-02-01"),"[CURRENT]");
    EXPECT_EQ(state_marker("2024-01-01","2024-03-01","2024-03-01"),"[SUPERSEDED valid_to=2024-03-01]");
    EXPECT_TRUE(state_marker("2024-04-01","","2024-03-01").empty());
}

TEST(M123State, DecimalTransitionsStayWithinOneSentenceAndRejectReversals) {
    auto a=ob("a","1.5 kg","2024-01-01","e"),b=ob("b","2 kg","2024-01-01","e");
    a.source_text=b.source_text="Changed from 1.5 kg to 2 kg.";
    auto edges=build_state_chain({a,b});
    ASSERT_EQ(edges.size(),1U);EXPECT_EQ(edges[0].newer_id,"b");
    a.source_text=b.source_text="Moved from 1.5 kg. We might move to 2 kg.";
    EXPECT_TRUE(build_state_chain({a,b}).empty());
    a.source_text=b.source_text="Changed from 1.5 kg to 2 kg, then back from 2 kg to 1.5 kg.";
    EXPECT_TRUE(build_state_chain({a,b}).empty());
    a.value="version 3.10";b.value="3.11";a.subject=b.subject="runtime version";
    a.source_text=b.source_text="Updated from version 3.10 to 3.11.";
    edges=build_state_chain({a,b});
    ASSERT_EQ(edges.size(),1U);EXPECT_EQ(edges[0].newer_id,"b");
}

TEST(M123State, RepeatedOldValueEvidenceIsFullySuperseded) {
    auto a=ob("a","$40","2024-01-01","e1"),b=ob("b","$40","2024-01-02","e2");
    auto c=ob("c","$20","2024-02-01","e3");
    const auto edges=build_state_chain({a,b,c});
    ASSERT_EQ(edges.size(),2U);
    std::set<std::string> older;
    for(const auto& edge:edges) {
        EXPECT_EQ(edge.newer_id,"c");EXPECT_EQ(edge.effective_at,"2024-02-01");
        older.insert(edge.older_id);
    }
    EXPECT_EQ(older,(std::set<std::string>{"a","b"}));
}

TEST(M123State, TrailingMoneyDoesNotMaskExplicitMemoryTransition) {
    auto a=ob("a","1024mb","2024-01-01","e"),b=ob("b","512mb","2024-01-01","e");
    a.source_text=b.source_text="Reduced memory allocation from 1024MB to 512MB, saving $15/month without latency impact.";
    const auto edges=build_state_chain({a,b});
    ASSERT_EQ(edges.size(),1U);
    EXPECT_EQ(edges[0].newer_id,"b");EXPECT_EQ(edges[0].older_id,"a");
}

TEST(M123State, CanonicalTextTransitionRequiresExactLeadingValue) {
    auto a=ob("a","London","2024-01-01","e"),b=ob("b","Paris","2024-01-01","e");
    a.predicate=b.predicate="lives_in";
    a.source_text=b.source_text="Moved from London to Paris, near the office.";
    auto edges=build_state_chain({a,b});
    ASSERT_EQ(edges.size(),1U);EXPECT_EQ(edges[0].newer_id,"b");
    a.source_text=b.source_text="Moved from London to Parisian quarters.";
    EXPECT_TRUE(build_state_chain({a,b}).empty());
}

TEST(M123State, CyclicLocalTransitionsAndMissingSourceTimeFailClosed) {
    auto a=ob("a","$40","2024-01-01","e"),b=ob("b","$20","2024-01-01","e");
    auto c=ob("c","$10","2024-01-01","e");
    a.source_text=b.source_text=c.source_text="Changed from $40 to $20, then from $20 to $10, then from $10 to $40.";
    EXPECT_TRUE(build_state_chain({a,b,c}).empty());
    a.source_text=b.source_text="Changed from $40 to $20.";
    a.observed_at.clear();b.observed_at.clear();
    EXPECT_TRUE(build_state_chain({a,b}).empty());
    EXPECT_TRUE(state_marker("","","2025-01-01").empty());
}

TEST(M123State, CanonicalTextKeepsEmbeddedNumbers) {
    auto a=ob("a","Ubuntu 22.04","2024-01-01","e1");
    auto b=ob("b","Linux Mint 22.04","2024-02-01","e2");
    a.predicate=b.predicate="operating_system";
    EXPECT_TRUE(type_slot({a,b}).functional);
    const auto edges=build_state_chain({a,b});
    ASSERT_EQ(edges.size(),1U);EXPECT_EQ(edges[0].newer_id,"b");
}


TEST(UnifiedState, SubjectModifiersCannotSilentlyChangeEntity) {
    auto a=ob("a","3 hour","2024-01-01","e1"),b=ob("b","2 hour","2024-02-01","e2");
    a.subject=b.subject="lease lifetime";
    a.source_text="Temporary leases expire after 3 hours.";
    b.source_text="Permanent leases expire after 2 hours.";
    EXPECT_TRUE(build_state_chain({a,b}).empty());
    b.source_text="Temporary leases expire after 2 hours.";
    EXPECT_EQ(build_state_chain({a,b}).size(),1U);
}
TEST(UnifiedState, StandardValidToTag) {
    EXPECT_EQ(state_marker("2024-01-01","2024-02-01","2025-01-01"),
              "[SUPERSEDED valid_to=2024-02-01]");
}

TEST(UnifiedBudget, QueryIsIndependentOfFutureBatchAndHardCapIsHonored) {
    BudgetRequest a{"summarize",0,{{.9,"s1",27000}}};
    BudgetRequest b{"other",0,{{.1,"s2",100000}}};
    auto single=BudgetRouter().route(a,20000,64000);
    auto batch=BudgetRouter().route_all({a,b},20000,64000);
    EXPECT_EQ(single.budget,batch[0].budget);
    EXPECT_EQ(single.selected,batch[0].selected);
    EXPECT_GT(single.budget,32000U);
    EXPECT_LE(single.budget,64000U);
    EXPECT_THROW(BudgetRouter().route(a,INFINITY,64000),std::invalid_argument);
}
TEST(UnifiedGist, RelevanceTopKAndCompletionContract) {
    std::vector<EpisodeGist> g(13);
    for(std::size_t i=0;i<g.size();++i) {g[i].id=std::to_string(i);g[i].text="[PLANNED] unrelated meeting";}
    g.back().text="[COMPLETED] telescope calibration finished";
    auto ranked=rank_episode_gists(g,"telescope calibration",10);
    ASSERT_EQ(ranked.size(),1U);EXPECT_EQ(ranked.front().id,"12");
    EXPECT_TRUE(rank_episode_gists(g,"",10).empty());
    EXPECT_TRUE(rank_episode_gists(g,"meeting",0).empty());
    EXPECT_NO_THROW(validate_episode_gist_status("[COMPLETED] calibration finished","Calibration completed successfully."));
    EXPECT_THROW(validate_episode_gist_status("[COMPLETED] calibration finished","Calibration is not completed."),std::invalid_argument);
    EXPECT_THROW(validate_episode_gist_status("[COMPLETED] calibration finished","We plan to complete calibration."),std::invalid_argument);
    EXPECT_THROW(validate_episode_gist_status("[PLANNED] [COMPLETED] calibration","Calibration completed."),std::invalid_argument);
    EXPECT_EQ(episode_gist_status("Will attempt calibration."),"PLANNED/ATTEMPTED");
}
