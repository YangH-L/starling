#include "starling/neocortex/persona_container.hpp"
#include "starling/security/reader_policy.hpp"
#include "starling/persistence/stmt.hpp"
#include "starling/bus/outbox_writer.hpp"
#include "starling/evidence/uuid_v4.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
namespace starling::neocortex {
using Json=nlohmann::json;
using persistence::Stmt;
namespace {
std::string col(sqlite3_stmt* s,int i) {const auto* p=sqlite3_column_text(s,i);return p?std::string(p,p+sqlite3_column_bytes(s,i)):std::string();}
Json parse(std::string text) {auto j=Json::parse(text,nullptr,false);return j.is_object()?j:Json::object();}
}
PersonaContainer::PersonaContainer(persistence::SqliteAdapter& adapter):adapter_(adapter){}
void PersonaContainer::rebuild(persistence::Connection& conn,std::string_view tenant_id,
 std::string_view holder_id,const std::vector<AnchorStatement>& sources,std::string_view now_iso) {
 if(tenant_id.empty()||holder_id.empty()||now_iso.empty()) throw std::invalid_argument("persona scope/time required");
 persistence::TransactionGuard tx(conn); // SAVEPOINT-safe subscriber path
 const std::string tenant(tenant_id),holder(holder_id),at(now_iso),key=tenant+"\x1f"+holder;
 Stmt get(conn.raw(),"SELECT id,version,content_json FROM containers WHERE tenant_id=? AND holder_id=? AND kind='persona'");
 get.bind(tenant,holder);const bool found=get.step_row();
 const std::string id=found?col(get.raw(),0):evidence::generate_uuid_v4();
 const auto version=found?sqlite3_column_int64(get.raw(),1):0;
 const auto old=found?parse(col(get.raw(),2)):Json::object();
 const auto cached=version_cache_.find(key);
 if(cached!=version_cache_.end()&&cached->second!=version) throw ConcurrentRebuildError();
 // A public source cannot influence a private slot's arbitration or vice versa.
 struct Group {std::string dimension;security::ReaderLabel label;std::vector<AnchorStatement> anchors;};
 std::map<std::string,Group> groups;
 for(const auto& source:sources) {
  auto label=security::statement_label(adapter_,tenant,source.stmt_id,at);
  if(label.readers.empty()) continue;
  const auto group_key=Json::array({source.dimension,label.readers,label.valid_to}).dump();
  auto& group=groups[group_key];group.dimension=source.dimension;group.label=std::move(label);group.anchors.push_back(source);
 }
 Json slots=Json::array(),dimensions=Json::object();
 for(const auto& [ignored,g]:groups) {
  (void)ignored;
  const AnchorStatement* self=nullptr;const AnchorStatement* profile=nullptr;
  std::vector<std::string> ids;
  for(const auto& anchor:g.anchors) {
   ids.push_back(anchor.stmt_id);
   auto*& best=anchor.anchor_type=="self_model_anchor"?self:profile;
   if(!best||anchor.confidence>best->confidence||(anchor.confidence==best->confidence&&anchor.stmt_id<best->stmt_id)) best=&anchor;
  }
  ids=security::canonical(std::move(ids));
  const bool diverged=self&&profile&&self->value!=profile->value&&std::abs(self->confidence-profile->confidence)>=kDivergeThreshold;
  const auto* best=self?self:profile;
  Json slot={{"dimension",g.dimension},{"value",diverged?Json(nullptr):Json(best->value)},
   {"confidence",diverged?0:best->confidence},{"suspected_diverge",diverged},
   {"source_statement_ids",ids},{"readers",g.label.readers},{"valid_from",at},{"valid_to",g.label.valid_to}};
  slots.push_back(slot);
  // Compatibility shape is stored only; scoped reads always use the slots below.
  if(!dimensions.contains(g.dimension)) dimensions[g.dimension]=slot;
  if(diverged) {
   bus::BusEvent ev;ev.tenant_id=tenant;ev.event_type="persona.suspected_diverge";ev.primary_id=holder;ev.aggregate_id=holder;
   ev.payload_json=Json{{"dimension",g.dimension}}.dump();
   ev.idempotency_key=bus::compute_idempotency_key(ev.event_type,holder,holder,"",bus::compute_window_bucket(ev.event_type,std::chrono::system_clock::now()));
   bus::OutboxWriter(conn).append_already_delivered(ev);
  }
 }
 Json history=old.value("history",Json::array());
 if(old.contains("slots")) {
  const auto from=old.value("valid_from",std::string());
  if(at<from) throw std::invalid_argument("persona rebuild cannot backdate a materialized version");
  if(at>from) history.push_back(Json{{"valid_from",from},{"valid_to",at},{"slots",old["slots"]}});
 }
 const auto content=Json{{"dimensions",dimensions},{"slots",slots},{"valid_from",at},{"history",history}}.dump();
 const auto scope=Json{{"model","DLM-reader-intersection"}}.dump();
 if(!found) {
  Stmt put(conn.raw(),"INSERT INTO containers(id,tenant_id,kind,holder_id,scope_descriptor,content_json,version,created_at,updated_at) VALUES(?,?,'persona',?,?,?,1,?,?)");
  put.bind(id,tenant,holder,scope,content,at,at);put.step_done();
 } else {
  Stmt put(conn.raw(),"UPDATE containers SET content_json=?,scope_descriptor=?,version=version+1,updated_at=? WHERE tenant_id=? AND holder_id=? AND kind='persona' AND version=?");
  put.bind(content,scope,at,tenant,holder,static_cast<std::int64_t>(version));put.step_done();if(sqlite3_changes(conn.raw())!=1) throw ConcurrentRebuildError();
 }
 tx.commit();version_cache_[key]=version+1;
}
PersonaView PersonaContainer::read(persistence::Connection& conn,std::string_view tenant_id,
 std::string_view holder_id,const std::vector<std::string>& audience_parties,std::string_view as_of) {
 PersonaView view;view.tenant_id=tenant_id;view.holder_id=holder_id;
 auto audience=audience_parties;if(audience.empty()) audience.push_back(std::string(holder_id));
 const auto at=as_of.empty()?security::utc_now():std::string(as_of);
 security::ReaderPolicy policy(adapter_,std::string(tenant_id),audience,at);
 Stmt get(conn.raw(),"SELECT content_json,version FROM containers WHERE tenant_id=? AND holder_id=? AND kind='persona'");
 get.bind(tenant_id,holder_id);if(!get.step_row()) return view;
 auto data=parse(col(get.raw(),0));view.version=sqlite3_column_int(get.raw(),1);view.found=true;
 Json slots=Json::array();
 if(data.value("valid_from",std::string())<=at) slots=data.value("slots",Json::array());
 else if(data.contains("history")&&data["history"].is_array()) for(const auto& version:data["history"])
  if(version.value("valid_from",std::string())<=at&&at<version.value("valid_to",std::string())) slots=version.value("slots",Json::array());
 if(!slots.is_array()) return view; // legacy unlabelled snapshots cannot be exported
 std::map<std::string,double> scores;
 for(const auto& slot:slots) {
  try {
   if(!security::covers(slot.at("readers").get<security::Readers>(),audience)
      ||slot.at("valid_from").get<std::string>()>at) continue;
   const auto until=slot.value("valid_to",std::string());if(!until.empty()&&at>=until) continue;
   const auto ids=slot.at("source_statement_ids").get<std::vector<std::string>>();
   if(ids.empty()||!std::all_of(ids.begin(),ids.end(),[&](const auto& s){return policy.statement(s);})) continue;
   const auto dimension=slot.at("dimension").get<std::string>();
   if(slot.value("suspected_diverge",false)) {view.source_statement_ids[dimension]=ids;continue;}
   if(!slot.at("value").is_string()) continue;
   const double score=slot.value("confidence",0.0);
   if(!scores.contains(dimension)||score>scores[dimension]) {
    scores[dimension]=score;view.dimensions[dimension]=slot["value"].get<std::string>();view.source_statement_ids[dimension]=ids;
   }
  } catch(const Json::exception&) {continue;}
 }
 return view;
}
}
