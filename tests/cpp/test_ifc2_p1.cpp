#include "starling/neocortex/latent_persona_tracker.hpp"
#include "starling/retrieval/budget_router.hpp"
#include "starling/memory/memory_ops.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/vector/vector_math.hpp"
#include <gtest/gtest.h>
#include <chrono>
#include <iostream>
#include <limits>
using namespace starling;
namespace {
struct NoLLM:extractor::LLMAdapter {
 int calls=0;
 extractor::LLMResponse extract(std::string_view,std::string_view) override {++calls;throw std::runtime_error("LLM forbidden");}
 extractor::LLMResponse generate(std::string_view) override {++calls;throw std::runtime_error("LLM forbidden");}
};
memoryops::RememberParams light(std::string text="花生过敏",std::string at="2026-01-01T00:00:00Z",std::vector<std::string> audience={"agent","alice"}) {
 memoryops::RememberParams p;p.tenant_id="default";p.holder_id="agent";p.adapter_name="test";p.source_prefix="light";p.created_at_iso8601=at;p.payload.assign(text.begin(),text.end());
 p.mode=memoryops::RememberMode::LightIndex;p.valid_time_iso8601=at;p.session_id="conversation";p.turn_index=1;p.audience_parties=audience;return p;
}
}
TEST(IFC2Light, ZeroCallsImmutableScopedTimedIndex) {
 auto a=persistence::SqliteAdapter::open(":memory:");NoLLM llm;auto p=light();
 const auto out=memoryops::remember_all(*a,llm,p,{});
 ASSERT_EQ(llm.calls,0);EXPECT_TRUE(out.source_preserved);ASSERT_FALSE(out.engram_ref.empty());
 persistence::Stmt s(a->connection().raw(),"SELECT count(*) FROM statements");ASSERT_TRUE(s.step_row());EXPECT_EQ(sqlite3_column_int(s.raw(),0),0);
 persistence::Stmt m(a->connection().raw(),"SELECT valid_time,channel_kind,readers_json FROM engram_ifc_labels WHERE engram_ref=?");m.bind(out.engram_ref);ASSERT_TRUE(m.step_row());
 EXPECT_EQ(std::string(reinterpret_cast<const char*>(sqlite3_column_text(m.raw(),0))),p.valid_time_iso8601);
 EXPECT_EQ(std::string(reinterpret_cast<const char*>(sqlite3_column_text(m.raw(),1))),"direct");
}
TEST(IFC2Tools, TwoStepReadOnlyAudienceTimeAndNeighbourBoundaries) {
 auto a=persistence::SqliteAdapter::open(":memory:");NoLLM llm;
 auto p=light("migration public","2026-01-01T00:00:00Z",{"agent","alice","bob"});
 auto pub=memoryops::remember_all(*a,llm,p,{});
 p=light("migration PRIVATE","2026-01-02T00:00:00Z");p.turn_index=2;
 auto priv=memoryops::remember_all(*a,llm,p,{});
 p=light("migration future","2027-01-01T00:00:00Z",{"agent","alice","bob"});p.turn_index=3;
 memoryops::remember_all(*a,llm,p,{});
 embedding::StubEmbeddingAdapter emb(8);vector::SqliteBlobVectorIndex idx;retrieval::SemanticRetriever sem(*a,emb,idx);retrieval::RetrievalPlanner planner(*a,sem);
 retrieval::PlannerQuery q;q.tenant_id="default";q.querier="agent";q.audience_parties={"bob"};q.as_of_iso8601="2026-12-01";
 const auto before=sqlite3_total_changes(a->connection().raw());
 auto turns=planner.search_authorized_turns(q,"migration",20);ASSERT_EQ(turns.size(),1U);EXPECT_EQ(turns[0].engram_ref,pub.engram_ref);
 EXPECT_TRUE(planner.expand_turn_window(q,priv.engram_ref,"c0",2).empty());
 auto window=planner.expand_turn_window(q,pub.engram_ref,"c0",2);ASSERT_EQ(window.size(),1U);
 EXPECT_EQ(planner.trace_entity_timeline(q,"migration",20).size(),1U);
 auto steps=planner.followup_raw(q,"migration",pub.engram_ref,"c0",20);EXPECT_LE(steps.steps,2U);
 EXPECT_EQ(sqlite3_total_changes(a->connection().raw()),before);
}
TEST(IFC2Celf, KnapsackChoosesNovelInformationAcrossRawAndGist) {
 using retrieval::SubmodularCandidate;
 std::vector<SubmodularCandidate> c={{"a","s",100,.99,vector::to_blob({1,0})},{"b","s",100,.98,vector::to_blob({1,0})},{"c","t",100,.9,vector::to_blob({0,1})},{"too-big","z",1000,1,vector::to_blob({1,1})}};
 vector::NormalizedVectorCache cache;auto result=retrieval::BudgetRouter::celf(c,200,cache);
 ASSERT_EQ(result.selected.size(),2U);EXPECT_EQ(result.selected[0],0U);EXPECT_EQ(result.selected[1],2U);EXPECT_LE(result.used_bytes,200U);
 EXPECT_TRUE(retrieval::BudgetRouter::celf(c,0,cache).selected.empty());
 c[0].relevance=std::numeric_limits<double>::quiet_NaN();EXPECT_THROW(retrieval::BudgetRouter::celf(c,200,cache),std::invalid_argument);
}
TEST(IFC2Latent, RepeatedAuthorityConformityNeverBecomesCore) {
 neocortex::LatentPersonaTracker tracker;
 for(int i=0;i<20;++i) {auto r=tracker.observe({.8,1,.95,1,false,false,neocortex::StakesDomain::Preference});EXPECT_FALSE(r.core_promoted);EXPECT_TRUE(r.context_local);}
 EXPECT_EQ(tracker.core_samples(),0U);
}
TEST(IFC2Latent, SafetyFastTrackAndOrdinaryEmotionStayDistinct) {
 neocortex::LatentPersonaTracker safety,emotion;
 auto s=safety.observe({-1,1,0,1,false,true,neocortex::StakesDomain::Safety});EXPECT_TRUE(s.core_promoted);EXPECT_TRUE(s.fast_track);
 auto e=emotion.observe({-1,1,0,1,true,false,neocortex::StakesDomain::Preference});EXPECT_FALSE(e.core_promoted);
}
TEST(IFC2Latent, DiverseIndependentEvidencePromotesAndChangesArchive) {
 neocortex::LatentPersonaTracker t;
 for(int i=0;i<30;++i) t.observe({.9,static_cast<std::uint64_t>(i%3),0,1,false,false,neocortex::StakesDomain::Preference});
 EXPECT_GT(t.core_mean(),.5);bool changed=false;
 for(int i=0;i<30;++i) {auto update=t.observe({-.9,static_cast<std::uint64_t>(i%3),0,1,false,false,neocortex::StakesDomain::Preference});changed=changed||update.change_point;}
 EXPECT_TRUE(changed);EXPECT_LT(t.core_mean(),-.5);
 EXPECT_THROW(t.observe({2,0,0,1,false,false,neocortex::StakesDomain::Preference}),std::invalid_argument);
}
namespace {
#if defined(NDEBUG) && defined(__OPTIMIZE__)
constexpr double kCelfLimitUs = 1000;
constexpr double kLatentLimitUs = 5;
#else
constexpr double kCelfLimitUs = 15000;
constexpr double kLatentLimitUs = 50;
#endif
}

TEST(IFC2Perf, ReportMeasuredCelfAndLatentLatency) {
 std::vector<retrieval::SubmodularCandidate> c;
 for(int i=0;i<200;++i) {std::vector<float> v(32,0);v[static_cast<std::size_t>(i%32)]=1;c.push_back({std::to_string(i),std::to_string(i%12),100,.9,vector::to_blob(v)});}
 vector::NormalizedVectorCache cache;retrieval::BudgetRouter::celf(c,26000,cache);
 auto start=std::chrono::steady_clock::now();
 for(int i=0;i<100;++i) retrieval::BudgetRouter::celf(c,26000,cache);
 const auto celf_us=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count()/100;
 neocortex::LatentPersonaTracker t;start=std::chrono::steady_clock::now();
 for(int i=0;i<100000;++i) t.observe({.5,static_cast<std::uint64_t>(i%3),0,1,false,false,neocortex::StakesDomain::Preference});
 const auto latent_us=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count()/100000;
 std::cout<<"IFC2_PERF celf_200x32_mean_us="<<celf_us<<" latent_mean_us="<<latent_us<<" mean="<<t.core_mean()<<"\n";
 EXPECT_LT(latent_us, kLatentLimitUs);
 EXPECT_LT(celf_us, kCelfLimitUs);
}

TEST(IFC2Perf, FullEmbeddingPackingIsBoundedAndDuplicateSafe) {
 std::vector<retrieval::SubmodularCandidate> c;
 for(int i=0;i<200;++i) {
  std::vector<float> v(1536,0);v[static_cast<std::size_t>(i%16)]=1;
  c.push_back({std::to_string(i),"one-session",100,.9,vector::to_blob(v)});
 }
 vector::NormalizedVectorCache cache;retrieval::BudgetRouter::celf(c,26000,cache);
 const auto start=std::chrono::steady_clock::now();
 for(int i=0;i<100;++i) retrieval::BudgetRouter::celf(c,26000,cache);
 const auto us=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count()/100;
 const auto result=retrieval::BudgetRouter::celf(c,26000,cache);
 EXPECT_LE(result.selected.size(),16U);
 std::cout<<"IFC2_PERF celf_200x1536_mean_us="<<us<<" exact_full_dim=1536\n";
 EXPECT_LT(us, kCelfLimitUs);
}
