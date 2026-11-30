#include "starling/security/reader_policy.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/stmt.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <stdexcept>
namespace starling::security {
using persistence::Stmt;
using Json=nlohmann::json;
namespace {
std::string col(sqlite3_stmt* s,int i) {const auto* p=sqlite3_column_text(s,i);return p?std::string(p,p+sqlite3_column_bytes(s,i)):std::string();}
bool interval(const std::string& from,const std::string& to,const std::string& at) {
 return (from.empty()||from<=at)&&(to.empty()||at<to);
}
}
Readers canonical(Readers readers) {
 if(std::any_of(readers.begin(),readers.end(),[](const auto& x){return x.empty()||x=="*";}))
  throw std::invalid_argument("IFC requires explicit reader identities");
 std::sort(readers.begin(),readers.end());readers.erase(std::unique(readers.begin(),readers.end()),readers.end());return readers;
}
bool covers(const Readers& readers,const Readers& audience) {
 const auto r=canonical(readers),a=canonical(audience);
 return !a.empty()&&std::includes(r.begin(),r.end(),a.begin(),a.end());
}
std::string utc_now() {
 const auto t=std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
 std::tm tm{};
#ifdef _WIN32
 gmtime_s(&tm,&t);
#else
 gmtime_r(&t,&tm);
#endif
 char out[32];std::strftime(out,sizeof(out),"%Y-%m-%dT%H:%M:%SZ",&tm);return out;
}
ReaderPolicy::ReaderPolicy(persistence::SqliteAdapter& adapter,std::string tenant,Readers audience,std::string as_of)
 :ReaderPolicy(adapter.connection(),std::move(tenant),std::move(audience),std::move(as_of)) {}
ReaderPolicy::ReaderPolicy(persistence::Connection& conn,std::string tenant,Readers audience,std::string as_of)
 :conn_(conn),tenant_(std::move(tenant)),as_of_(std::move(as_of)),audience_(canonical(std::move(audience))) {
 if(tenant_.empty()||as_of_.empty()||audience_.empty()) throw std::invalid_argument("IFC missing tenant/audience/as_of");
 bool first=true;
 for(const auto& party:audience_) {
  std::unordered_set<std::string> v;
  Stmt frontier(conn_.raw(),"SELECT engram_id FROM cognizer_presence_log WHERE tenant_id=?1 AND cognizer_id=?2 AND observed_at<=?3 AND COALESCE(channel,'')!='occluded' UNION SELECT source_engram_id FROM cognizer_frontier_facts WHERE tenant_id=?1 AND cognizer_id=?2 AND asserted_at<=?3 AND fact_kind IN ('explicit_told','accessible_source','membership') AND source_engram_id IS NOT NULL EXCEPT SELECT source_engram_id FROM cognizer_frontier_facts WHERE tenant_id=?1 AND cognizer_id=?2 AND asserted_at<=?3 AND fact_kind='explicit_not_told' AND source_engram_id IS NOT NULL");
  frontier.bind(tenant_,party,as_of_);while(frontier.step_row()) v.insert(col(frontier.raw(),0));
  if(first) {visible_=std::move(v);first=false;}
  else std::erase_if(visible_,[&](const auto& id){return !v.contains(id);});
 }
 // Even a stale presence entry cannot resurrect erased, future or unretained text.
 std::erase_if(visible_,[&](const auto& id){return !engram(id);});
}
bool ReaderPolicy::engram(const std::string& id) const {
 if(!visible_.contains(id)) return false;
 Stmt s(conn_.raw(),"SELECT created_at FROM engrams WHERE tenant_id=? AND id=? AND erased_at IS NULL AND retention_mode='audit_retain'");
 s.bind(tenant_,id);if(!s.step_row()||col(s.raw(),0)>as_of_) return false;
 Stmt light(conn_.raw(),"SELECT readers_json,valid_time,channel_kind FROM engram_ifc_labels WHERE tenant_id=? AND engram_ref=?");
 light.bind(tenant_,id);
 if(light.step_row()) {
  if(col(light.raw(),2)=="occluded") return false;
  auto j=Json::parse(col(light.raw(),0),nullptr,false);
  if(!j.is_array()||col(light.raw(),1)>as_of_) return false;
  try {if(!covers(j.get<Readers>(),audience_)) return false;}catch(const Json::exception&){return false;}
 }
 return true;
}
bool ReaderPolicy::visit(const std::string& id,std::unordered_set<std::string>& path,std::size_t& fuel,bool historical,bool bound_observed_at) const {
 if(fuel==0||path.size()>=128||!path.insert(id).second) return false;
 --fuel;
 Stmt s(conn_.raw(),"SELECT evidence_json,derived_from_json,valid_from,valid_to,observed_at,consolidation_state,review_status FROM statements WHERE tenant_id=? AND id=?");
 s.bind(tenant_,id);if(!s.step_row()) return false;
 if(!interval(col(s.raw(),2),historical?std::string():col(s.raw(),3),as_of_)||(bound_observed_at&&col(s.raw(),4)>as_of_)
    ||col(s.raw(),5)=="forgotten"||col(s.raw(),6)=="rejected"||col(s.raw(),6)=="pending_review") return false;
 const auto evidence=Json::parse(col(s.raw(),0),nullptr,false),parents=Json::parse(col(s.raw(),1),nullptr,false);
 if(!evidence.is_array()||!parents.is_array()||(evidence.empty()&&parents.empty())) return false;
 for(const auto& ref:evidence) {
  if(!ref.is_object()) return false;
  const auto key=ref.contains("engram_ref")?"engram_ref":"engram_id";
  if(!ref.contains(key)||!ref[key].is_string()) return false;
  if(ref.contains("engram_ref")&&ref.contains("engram_id")&&ref["engram_ref"]!=ref["engram_id"]) return false;
  const auto source=ref[key].get<std::string>();
  if(source.empty()&&!parents.empty()) continue;
  if(!engram(source)) return false;
  Stmt units(conn_.raw(),"SELECT audience_json,observed_at FROM source_unit_meta WHERE tenant_id=? AND engram_ref=?");units.bind(tenant_,source);
  while(units.step_row()) {
   const auto readers=Json::parse(col(units.raw(),0),nullptr,false);
   if(!readers.is_array()||col(units.raw(),1).empty()||col(units.raw(),1)>as_of_) return false;
   try {if(!covers(readers.get<Readers>(),audience_)) return false;}catch(const Json::exception&) {return false;}
  }
 }
 for(const auto& parent:parents) {
  if(!parent.is_string()||!visit(parent.get<std::string>(),path,fuel,historical,bound_observed_at)) return false;
 }
 path.erase(id);return true;
}
bool ReaderPolicy::statement(const std::string& id,bool historical,bool bound_observed_at) const {std::unordered_set<std::string> path;std::size_t fuel=4096;return visit(id,path,fuel,historical,bound_observed_at);}
Readers engram_readers(persistence::SqliteAdapter& adapter,const std::string& tenant,const std::string& id,const std::string& as_of) {
 Stmt s(adapter.connection().raw(),"SELECT cognizer_id FROM cognizer_presence_log WHERE tenant_id=?1 AND engram_id=?2 UNION SELECT cognizer_id FROM cognizer_frontier_facts WHERE tenant_id=?1 AND source_engram_id=?2");
 s.bind(tenant,id);Readers r;
 while(s.step_row()) {auto p=col(s.raw(),0);if(ReaderPolicy(adapter,tenant,{p},as_of).engram(id)) r.push_back(p);}
 return canonical(std::move(r));
}
ReaderLabel statement_label(persistence::SqliteAdapter& adapter,const std::string& tenant,const std::string& id,const std::string& as_of) {
 Stmt candidates(adapter.connection().raw(),"SELECT cognizer_id FROM cognizer_presence_log WHERE tenant_id=?1 UNION SELECT cognizer_id FROM cognizer_frontier_facts WHERE tenant_id=?1");
 candidates.bind(tenant);ReaderLabel label;label.valid_from=as_of;
 while(candidates.step_row()) {auto p=col(candidates.raw(),0);if(ReaderPolicy(adapter,tenant,{p},as_of).statement(id)) label.readers.push_back(p);}
 Stmt s(adapter.connection().raw(),"SELECT valid_to FROM statements WHERE tenant_id=? AND id=?");s.bind(tenant,id);if(s.step_row()) label.valid_to=col(s.raw(),0);
 label.readers=canonical(std::move(label.readers));return label;
}
}
