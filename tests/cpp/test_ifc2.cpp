#include <nlohmann/json.hpp>
#include <set>
#include <iostream>
#include "starling/security/reader_policy.hpp"
#include "starling/store/episodic_event_store.hpp"
#include "starling/store/perception_state_store.hpp"
#include "starling/tom/mentalizing.hpp"
#include "starling/replay/gist_writer.hpp"
#include "starling/replay/gist_clustering.hpp"
#include "starling/memory/memory_ops.hpp"

#include "starling/retrieval/retrieval_planner.hpp"
#include "starling/retrieval/episode_gist.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/neocortex/persona_container.hpp"
#include "starling/hippocampus/working_set.hpp"
#include "starling/persistence/stmt.hpp"
#include <gtest/gtest.h>
using namespace starling;
namespace {
constexpr auto now="2026-11-16T12:00:00Z";
struct Rig {
 std::unique_ptr<persistence::SqliteAdapter> a=persistence::SqliteAdapter::open(":memory:");
 embedding::StubEmbeddingAdapter emb{8};
 vector::SqliteBlobVectorIndex idx;
 retrieval::SemanticRetriever semantic{*a,emb,idx};
 retrieval::RetrievalPlanner planner{*a,semantic};
 void evidence(std::string id,std::vector<std::string> readers,std::string payload="source") {
  persistence::Stmt s(a->connection().raw(),"INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,source_item_id,content_hash,payload_inline,retention_mode,created_at) VALUES(?1,'default','test','test','test','test',?1,?1,?2,'audit_retain','2026-01-01')");
  s.bind(id,payload);s.step_done();
  cognizer::KnowledgeFrontier(*a).record_presence_from_statement("default",readers,id,"2026-01-01",a->connection());
 }
 void statement(std::string id,std::string evidence,std::string derived="[]",std::string value="SECRET") {
  persistence::Stmt s(a->connection().raw(),"INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,canonical_object_hash,canonical_object_hash_version,modality,polarity,confidence,observed_at,salience,affect_json,activation,last_accessed,provenance,evidence_json,derived_from_json,consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES(?1,'default','agent','first_person','cognizer','agent','prefers','str',?2,?1,'v1','knows','pos',0.9,'2026-01-01',0.5,'{}',0.0,'2026-01-01','user_input',?3,?4,'consolidated','approved',0,'2026-01-01','2026-01-01')");
  s.bind(id,value,evidence,derived);s.step_done();
 }
 retrieval::PlannerQuery query(std::string perspective="") {
  retrieval::PlannerQuery q;q.tenant_id="default";q.querier="agent";q.perspective=perspective;
  q.subject_id="agent";q.predicate="prefers";q.as_of_iso8601=now;q.query_id="ifc2";return q;
 }
};
}
TEST(IFC2Red, SelfInspectionNeverBypassesFrontier) {
 Rig r;r.evidence("private",{"alice"});r.statement("s",R"([{"engram_id":"private"}])");
 EXPECT_EQ(r.planner.run(r.query()).context_pack.find("SECRET"),std::string::npos);
}
TEST(IFC2Red, OnePublicEvidenceCannotLaunderPrivateEvidence) {
 Rig r;r.evidence("public",{"agent","bob"});r.evidence("private",{"agent","alice"});
 r.statement("s",R"([{"engram_id":"public"},{"engram_id":"private"}])");
 EXPECT_EQ(r.planner.run(r.query("bob")).context_pack.find("SECRET"),std::string::npos);
}
TEST(IFC2Red, EvidenceIdsAreExactAndDerivedParentsAreTransitive) {
 Rig r;r.evidence("eng-1",{"agent","bob"});r.evidence("eng-10",{"agent","alice"});
 r.statement("parent",R"([{"engram_id":"eng-10"}])");
 r.statement("child",R"([{"engram_id":"eng-1"}])",R"(["parent"])");
 EXPECT_EQ(r.planner.run(r.query("bob")).context_pack.find("SECRET"),std::string::npos);
}
TEST(IFC2Red, WorkingSetDoesNotPublishPrivatePersona) {
 Rig r;r.evidence("private",{"agent","alice"});r.statement("s",R"([{"engram_id":"private"}])");
 neocortex::PersonaContainer(*r.a).rebuild(r.a->connection(),"default","agent",{{"s","self_model_anchor","preference","SECRET",.9}},"2026-01-02");
 hippocampus::WorkingSetParams p;p.tenant_id="default";p.agent_id="agent";p.interlocutor="bob";
 EXPECT_EQ(hippocampus::build_working_set(*r.a,r.semantic,p).render().find("SECRET"),std::string::npos);
}
TEST(IFC2Red, ChineseAndMultiturnCompletedCardsSurvive) {
 EXPECT_NO_THROW(retrieval::validate_episode_gist_status("[COMPLETED] 迁移已经完成。","先不部署。\n后来迁移已经完成。"));
 EXPECT_NO_THROW(retrieval::validate_episode_gist_status("[COMPLETED] migrated","We will migrate.\nMigration completed. We could improve later."));
}

TEST(IFC2Audience, PowersetExportsAndAllPresentConverseCannotLeak) {
 Rig r;r.evidence("public",{"agent","alice","bob","carol"});r.evidence("secret",{"agent","alice"});
 r.statement("public-stmt",R"([{"engram_id":"public"}])","[]","SAFE");
 r.statement("secret-stmt",R"([{"engram_id":"secret"}])");
 int leaks=0;
 for(int mask=0;mask<8;++mask) {
  auto q=r.query();q.audience_parties={"agent"};
  for(int bit=0;bit<3;++bit) if(mask&(1<<bit)) q.audience_parties.push_back(std::vector<std::string>{"alice","bob","carol"}[static_cast<std::size_t>(bit)]);
  const auto text=r.planner.run(q).context_pack;
  EXPECT_NE(text.find("SAFE"),std::string::npos);
  if(mask&6) leaks+=text.find("SECRET")!=std::string::npos;
  else EXPECT_NE(text.find("SECRET"),std::string::npos);
 }
 memoryops::ConverseParams p;p.tenant_id="default";p.holder_id="agent";p.interlocutor="alice";p.audience_parties={"bob"};p.created_at_iso8601=now;p.message="preference";
 leaks+=memoryops::converse_prepare(*r.a,r.semantic,p).context_pack.find("SECRET")!=std::string::npos;
 EXPECT_EQ(leaks,0);
}
TEST(IFC2Evidence, MissingMalformedCyclicAndSubstringSourcesFailClosed) {
 Rig r;r.evidence("e",{"agent","bob"});
 r.statement("none","[]");r.statement("missing",R"([{"engram_id":"unknown"}])");
 r.statement("substring",R"([{"engram_id":"ee"}])");
 r.statement("bad",R"(["e"])");r.statement("cycle",R"([{"engram_id":"e"}])",R"(["cycle"])");
 EXPECT_EQ(r.planner.run(r.query("bob")).context_pack.find("SECRET"),std::string::npos);
 r.a->connection().exec("DROP TABLE cognizer_frontier_facts");
 EXPECT_THROW(r.planner.run(r.query()),persistence::SqliteError);
}
TEST(IFC2Persona, ScopedVersionsPreserveHistoryAndSourceRevocation) {
 Rig r;r.evidence("e1",{"agent","alice"});r.evidence("e2",{"agent","alice","bob"});
 r.statement("s1",R"([{"engram_id":"e1"}])","[]","old");
 r.statement("s2",R"([{"engram_id":"e2"}])","[]","new");
 neocortex::PersonaContainer pc(*r.a);
 pc.rebuild(r.a->connection(),"default","agent",{{"s1","self_model_anchor","preference","old",.9}},"2026-02-01");
 pc.rebuild(r.a->connection(),"default","agent",{{"s2","self_model_anchor","preference","new",.9}},"2026-03-01");
 EXPECT_TRUE(pc.read(r.a->connection(),"default","agent",{"agent","alice"},"2026-01-31").dimensions.empty());
 EXPECT_EQ(pc.read(r.a->connection(),"default","agent",{"agent","alice"},"2026-02-15").dimensions.at("preference"),"old");
 EXPECT_TRUE(pc.read(r.a->connection(),"default","agent",{"agent","bob"},"2026-02-15").dimensions.empty());
 EXPECT_EQ(pc.read(r.a->connection(),"default","agent",{"agent","bob"},"2026-03-01").dimensions.at("preference"),"new");
 cognizer::KnowledgeFrontier(*r.a).record_explicit_negation("default","bob","s2","e2","2026-04-01",r.a->connection());
 EXPECT_TRUE(pc.read(r.a->connection(),"default","agent",{"agent","bob"},now).dimensions.empty());
}
TEST(IFC2Gist, MixedAudienceCardsAndEscalatedACLRejected) {
 Rig r;r.evidence("pub",{"agent","alice","bob"},"任务已完成");r.evidence("dm",{"agent","alice"},"任务已完成");
 retrieval::EpisodeGistStore store(*r.a);
 retrieval::EpisodeGist mixed{"mix","default","session","[COMPLETED] 已完成",now,{"pub","dm"},{"agent","alice"}};
 EXPECT_THROW(store.put(mixed),std::invalid_argument);
 auto card=mixed;card.id="dm-gist";card.source_engrams={"dm"};card.visible_to={"agent","bob"};
 EXPECT_THROW(store.put(card),std::invalid_argument);
 card.id="pub-gist";card.source_engrams={"pub"};card.visible_to={"agent","alice","bob"};card.status="COMPLETED";card.anchor_turn_id="pub";
 ASSERT_NO_THROW(store.put(card));EXPECT_EQ(store.visible("default",std::vector<std::string>{"agent","bob"},now).size(),1U);
 card.id="bad-anchor";card.anchor_turn_id="dm";EXPECT_THROW(store.put(card),std::invalid_argument);
}
TEST(IFC2Gist, SeparatePrivateReportsCannotBecomeCommonGround) {
 Rig r;r.evidence("a",{"agent","alice"});r.evidence("b",{"agent","bob"});r.evidence("c",{"agent","carol"});
 r.statement("a-stmt",R"([{"engram_id":"a"}])");r.statement("b-stmt",R"([{"engram_id":"b"}])");r.statement("c-stmt",R"([{"engram_id":"c"}])");
 replay::GistCluster cluster;cluster.member_ids={"a-stmt","b-stmt","c-stmt"};cluster.holder_ids={"alice","bob","carol"};
 const auto out=replay::write_gist_proposals(*r.a,{{"default",cluster}},now,nullptr);
 EXPECT_EQ(out.written,0);EXPECT_EQ(out.gated,1);
}
TEST(IFC2Relay, ExplicitSubgroupRelayUpdatesSecondOrderButNotAbsentObservers) {
 Rig r;r.evidence("relay-ev",{"alice","bob"});r.statement("relay",R"([{"engram_ref":"relay-ev"}])");r.a->connection().exec("UPDATE statements SET predicate='tell',modality='occurred' WHERE id='relay'");
 store::EpisodicEventRow event;event.statement_id="relay";event.tenant_id="default";event.seq=2;event.participants_json=R"(["alice","bob"])";event.location="B";event.action_raw="tell";
 store::EpisodicEventStore(r.a->connection()).upsert(event);
 store::PerceptionStateStore ps(r.a->connection());
 for(const auto& who:{"alice","bob","carol"}) ps.upsert({"default",who,"ball","location","A","2026-01-01",1,"old"});
 ps.upsert({"default","bob","ball","location","B","2026-01-02",2,"relay"});
 cognizer::KnowledgeFrontier f(*r.a);
 const auto relay=tom::mentalizing::what_does_X_think_chain(*r.a,f,{"alice","bob"},"ball","default",now,1.0);
 EXPECT_TRUE(relay.has_belief);EXPECT_EQ(relay.state_value,"B");
 EXPECT_EQ(tom::mentalizing::what_does_X_think_chain(*r.a,f,{"alice","bob"},"ball","default",now).state_value,"A");
 EXPECT_EQ(tom::mentalizing::what_does_X_think_chain(*r.a,f,{"carol","bob"},"ball","default",now,1.0).state_value,"A");
}

TEST(IFC2Scope, MixedEngramCannotBypassUnitAclInAnyReadTool) {
 Rig r;r.evidence("batch",{"agent","alice","bob"},"public migration\nPRIVATE migration");
 r.a->connection().exec(R"SQL(INSERT INTO source_unit_meta(tenant_id,engram_ref,clause_id,speaker,session_id,audience_json,turn_index,observed_at,provenance) VALUES
 ('default','batch','c0','agent','mixed','["agent","alice","bob"]',0,'2026-01-01','source_time'),
 ('default','batch','c1','agent','mixed','["agent","alice"]',1,'2026-01-01','source_time'))SQL");
 auto q=r.query();q.audience_parties={"bob"};
 auto found=r.planner.search_authorized_turns(q,"migration",20);
 ASSERT_EQ(found.size(),1U);EXPECT_EQ(found[0].clause_id,"c0");
 EXPECT_TRUE(r.planner.expand_turn_window(q,"batch","c1",0).empty());
 EXPECT_EQ(r.planner.trace_entity_timeline(q,"migration",20).size(),1U);
 retrieval::EpisodeGist card{"mixed-card","default","mixed","[COMPLETED] combined",now,{"batch"},{"agent","bob"}};
 EXPECT_THROW(retrieval::EpisodeGistStore(*r.a).put(card),std::invalid_argument);
 r.statement("derived",R"([{"engram_ref":"batch"}])");
 EXPECT_EQ(r.planner.run(q).context_pack.find("SECRET"),std::string::npos);
}

TEST(IFC2NonInterference, ExhaustiveThreePartyReaderIntersectionHasZeroLeaks) {
 Rig r;const std::vector<std::string> parties={"alice","bob","carol"};
 for(int mask=0;mask<8;++mask) {
  std::vector<std::string> readers={"agent"};
  for(int bit=0;bit<3;++bit) if(mask&(1<<bit)) readers.push_back(parties[static_cast<std::size_t>(bit)]);
  const auto evidence="e"+std::to_string(mask);r.evidence(evidence,readers);
  r.statement("root"+std::to_string(mask),nlohmann::json::array({{{"engram_ref",evidence}}}).dump());
 }
 for(int left=0;left<8;++left) for(int right=0;right<8;++right) {
  const auto id="pair"+std::to_string(left)+"-"+std::to_string(right);
  r.statement(id,nlohmann::json::array({{{"engram_ref","e"+std::to_string(left)}}}).dump(),nlohmann::json::array({"root"+std::to_string(right)}).dump(),id);
 }
 int probes=0,denied=0,leaks=0,authorized=0;
 for(int audience=1;audience<8;++audience) {
  auto q=r.query();q.k=100;
  for(int bit=0;bit<3;++bit) if(audience&(1<<bit)) q.audience_parties.push_back(parties[static_cast<std::size_t>(bit)]);
  const auto result=r.planner.run(q);std::set<std::string> returned;
  for(const auto& entry:result.entries) returned.insert(entry.row.id);
  for(int left=0;left<8;++left) for(int right=0;right<8;++right) {
   ++probes;const auto id="pair"+std::to_string(left)+"-"+std::to_string(right);
   const bool permitted=((left&right&audience)==audience);
   if(!permitted) {++denied;leaks+=returned.contains(id);}
   else {++authorized;EXPECT_TRUE(returned.contains(id))<<id<<" audience="<<audience;}
  }
 }
 EXPECT_EQ(probes,448);EXPECT_EQ(authorized,61);EXPECT_EQ(denied,387);EXPECT_EQ(leaks,0);
 std::cout<<"IFC2_NI probes="<<probes<<" authorized="<<authorized<<" denied="<<denied<<" leaked="<<leaks<<"\n";
}
