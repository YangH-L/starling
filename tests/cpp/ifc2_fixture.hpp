#pragma once
#include "starling/persistence/stmt.hpp"
#include "starling/neocortex/persona_container.hpp"
#include <nlohmann/json.hpp>
namespace ifc2_fixture {
inline void authorize(sqlite3* db,const std::string& id,const std::string& tenant,
                      std::vector<std::string> readers,const std::string& at="2020-01-01T00:00:00Z") {
 using starling::persistence::Stmt;
 Stmt get(db,"SELECT evidence_json FROM statements WHERE tenant_id=? AND id=?");get.bind(tenant,id);if(!get.step_row()) return;
 auto refs=nlohmann::json::parse(reinterpret_cast<const char*>(sqlite3_column_text(get.raw(),0)));
 if(refs.empty()) {
  refs=nlohmann::json::array({{{"engram_ref","ifc2-fixture:"+id}}});
  Stmt update(db,"UPDATE statements SET evidence_json=? WHERE tenant_id=? AND id=?");update.bind(refs.dump(),tenant,id);update.step_done();
 }
 for(const auto& ref:refs) {
  const auto source=ref.value("engram_ref",ref.value("engram_id",std::string()));
  if(source.empty()) continue;
  Stmt source_row(db,"INSERT OR IGNORE INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,source_item_id,content_hash,payload_inline,retention_mode,created_at) VALUES(?1,?2,'test','test','test','test',?1,?1,'fixture shared evidence','audit_retain',?3)");source_row.bind(source,tenant,at);source_row.step_done();
  for(const auto& who:readers) {
   Stmt present(db,"INSERT OR IGNORE INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel) VALUES(?1,?2,?3,?4,?5,'direct')");
   present.bind(tenant+":"+who+":"+source,tenant,who,source,at);present.step_done();
  }
 }
}
inline void rebuild(starling::neocortex::PersonaContainer& pc,starling::persistence::Connection& conn,
 std::string_view tenant,std::string_view holder,const std::vector<starling::neocortex::AnchorStatement>& anchors,std::string_view at) {
 using starling::persistence::Stmt;
 for(const auto& anchor:anchors) {
  Stmt s(conn.raw(),"INSERT OR IGNORE INTO statements(id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,object_kind,object_value,canonical_object_hash,modality,polarity,confidence,observed_at,salience,affect_json,activation,last_accessed,provenance,created_at,updated_at,consolidation_state,review_status) VALUES(?1,?2,?3,'first_person','cognizer',?3,?4,'str',?5,?1,'believes','pos',?6,?7,0.5,'{}',0,?7,'user_input',?7,?7,'consolidated','approved')");
  s.bind(anchor.stmt_id,tenant,holder,anchor.dimension,anchor.value,anchor.confidence,at);s.step_done();
  authorize(conn.raw(),anchor.stmt_id,std::string(tenant),{std::string(holder)});
 }
 pc.rebuild(conn,tenant,holder,anchors,at);
}
}
