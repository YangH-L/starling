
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
