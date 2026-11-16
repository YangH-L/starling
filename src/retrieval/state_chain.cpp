#include "starling/retrieval/state_chain.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include <algorithm>
#include <sstream>
#include <nlohmann/json.hpp>
#include "starling/cognizer/knowledge_frontier.hpp"
#include <cmath>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <tuple>
namespace starling::retrieval {
namespace {
std::string lower(std::string s) {
    for(char& c:s) if(c>='A'&&c<='Z') c=static_cast<char>(c+32);
    return s;
}
bool matches(const std::string& s,const char* p) {return std::regex_search(s,std::regex(p));}
struct Scalar { std::string dimension,key; double number=0; bool numeric=false; };
Scalar scalar(const std::string& value) {
    auto s=lower(value);
    s=std::regex_replace(s,std::regex(R"(([0-9]),(?=[0-9]{3}(?:[^0-9]|$)))"),"$1");
    Scalar out;
    out.key=s;
    if(matches(s,R"(\b(serial|primary key|not null|varchar|integer|boolean|timestamp|foreign key)\b|[=])"))
        return out;
    std::smatch m;
    if(std::regex_search(s,m,std::regex(R"(-?[0-9]+(?:\.[0-9]+)?)"))) {
        out.number=std::stod(m.str());out.numeric=true;
    }
    if(!out.numeric) return out;
    if(matches(s,R"([$]|€|£|¥|\b(usd|eur|gbp|thb|vnd|dollar|baht|dong))")) {
        out.dimension="currency:USD";
        if(matches(s,R"(€|\beur\b)")) out.dimension="currency:EUR";
        if(matches(s,R"(£|\bgbp\b)")) out.dimension="currency:GBP";
        if(matches(s,R"(¥|\bcny\b)")) out.dimension="currency:CNY";
        if(matches(s,R"(\b(thb|baht)\b)")) out.dimension="currency:THB";
        if(matches(s,R"(\b(vnd|dong)\b)")) out.dimension="currency:VND";
    } else if(s.find('%')!=std::string::npos) out.dimension="percentage";
    else if(matches(s,R"(\b[0-9.]+\s*(kb|mb|gb|tb|bytes?)\b)")) {
        out.dimension="memory_storage";
        for(const auto& [unit,factor]:std::map<std::string,double>{{"kb",1024},{"mb",1048576},{"gb",1073741824.0},{"tb",1099511627776.0}})
            if(s.find(unit)!=std::string::npos) out.number*=factor;
    } else if(matches(s,R"(\b(years?\s+old|yo|yrs?\s+old)\b)")) out.dimension="age";
    else if(matches(s,R"(^[0-9]{1,2}(:[0-9]{2})?\s*(am|pm)$)")) {out.dimension="clock_time";out.numeric=false;}
    else if(matches(s,R"(\b(january|february|march|april|may|june|july|august|september|october|november|december|jan|feb|mar|apr|jun|jul|aug|sep|sept|oct|nov|dec)\b|\b20[0-9]{2}-[0-9]{2}-[0-9]{2}\b|\bq[1-4]\b)")) {out.dimension="date_or_period";out.numeric=false;}
    else if(matches(s,R"(\b[0-9.]+\s*(mg|g|grams?|kg|kilograms?|lbs?|pounds?|oz)\b)")) {
        out.dimension="weight_mass";
        if(matches(s,R"(\b(kg|kilograms?)\b)")) out.number*=1000;
        else if(matches(s,R"(\b(mg)\b)")) out.number/=1000;
        else if(matches(s,R"(\b(lbs?|pounds?)\b)")) out.number*=453.59237;
        else if(matches(s,R"(\boz\b)")) out.number*=28.349523;
    } else if(matches(s,R"(^[0-9.]+\s*(ms|milliseconds?|s|sec|seconds?|min|minutes?|h|hr|hours?|days?|weeks?|months?)\b)")) {
        out.dimension="duration";
        if(matches(s,R"((hours?|hr|h)\b)")) out.number*=3600;
        else if(matches(s,R"((minutes?|min)\b)")) out.number*=60;
        else if(matches(s,R"((days?)\b)")) out.number*=86400;
        else if(matches(s,R"((weeks?)\b)")) out.number*=604800;
        else if(matches(s,R"((months?)\b)")) out.dimension="duration_calendar_month";
        else if(matches(s,R"((ms|milliseconds?)\b)")) out.number/=1000;
    } else if(matches(s,R"(\b(celsius|fahrenheit|kelvin|degrees)\b|°[cf])")) {
        out.dimension=matches(s,R"(fahrenheit|°f)")?"temperature:F":
            (s.find("kelvin")!=std::string::npos?"temperature:K":"temperature:C");
    } else if(matches(s,R"(^(v|version\s*)?[0-9]+\.[0-9]+(\.[0-9]+)*$)")) {
        out.dimension="version";out.numeric=false;
    } else if(matches(s,R"(\b(times?\s+a\s+(day|week|month|year)|daily|weekly|monthly|annually|per\s+(day|week|month|year))\b)")) {
        out.dimension="frequency";out.numeric=false;
    }
    auto key=s;
    key=std::regex_replace(key,std::regex(R"(^(a |an |the |version\s*|v(?=[0-9])))"),"");
    key=std::regex_replace(key,std::regex(R"(\s+years?\s+old$)"),"");
    out.key=out.numeric&&!out.dimension.empty()?std::to_string(out.number):key;
    return out;
}
bool generic(const std::string& s) {
    return matches(lower(s),R"(^([a-z]|p\([^)]*\)|[a-z]+\s+[0-9]+|[a-z]+\s+and\s+[a-z]+|user|assistant|we|team)$)");
}
bool mention(const std::string& value,const std::string& segment) {
    const auto s=scalar(value);
    if(s.dimension.empty()) {
        auto head=lower(segment);
        const std::string_view punctuation=" \t\r\n.,;:!?)]}\"'`(";
        while(!head.empty()&&punctuation.find(head.front())!=std::string_view::npos) head.erase(0,1);
        const auto key=lower(value);
        if(key.empty()||!head.starts_with(key)) return false;
        if(head.size()==key.size()) return true;
        const auto tail=std::string_view(head).substr(key.size());
        return punctuation.find(tail.front())!=std::string_view::npos
            ||tail.starts_with("。")||tail.starts_with("！")||tail.starts_with("？");
    }
    if(s.dimension=="date_or_period") {
        auto key=lower(value);
        key=std::regex_replace(key,std::regex(R"(,?\s*20[0-9]{2})"),"");
        return lower(segment).find(key)!=std::string::npos;
    }
    // Later clauses (e.g. saving $15/month) cannot change the value dimension.
    const std::string_view punctuation=" \t\r\n.,;:)]\"'`(";
    const auto bound=std::min<std::size_t>(segment.size(),256);
    for(std::size_t end=1;end<=bound;++end) {
        const bool decimal=end<segment.size() && segment[end]=='.'
            && end>0 && segment[end-1]>='0' && segment[end-1]<='9'
            && end+1<segment.size() && segment[end+1]>='0' && segment[end+1]<='9';
        const bool boundary=end==segment.size() || punctuation.find(segment[end])!=std::string_view::npos;
        if(!boundary || decimal) continue;
        auto prefix=segment.substr(0,end);
        while(!prefix.empty()&&punctuation.find(prefix.front())!=std::string_view::npos) prefix.erase(0,1);
        while(!prefix.empty()&&punctuation.find(prefix.back())!=std::string_view::npos) prefix.pop_back();
        const auto candidate=scalar(prefix);
        // A bare decimal is also syntactically a version until its unit arrives.
        if(candidate.dimension=="version"&&s.dimension!="version"&&!prefix.starts_with("v")) continue;
        if(!candidate.dimension.empty())
            return !s.dimension.empty()&&s.dimension==candidate.dimension&&s.key==candidate.key;
    }
    return false;
}
int direction(const SlotObservation& a,const SlotObservation& b) {
    // Sentence boundaries preserve decimal/version dots. A transition may not
    // borrow its "from" and "to" from different sentences.
    const auto text=lower(a.source_text);
    const std::regex pat(R"(\bfrom\s+(.+?)\s+to\s+(.+?)(?=\bfrom\b|$))");
    int result=0;
    auto inspect=[&](const std::string& sentence) {
        for(std::sregex_iterator i(sentence.begin(),sentence.end(),pat),end;i!=end;++i) {
            const auto left=(*i)[1].str(),right=(*i)[2].str();
            const bool forward=mention(a.value,left)&&mention(b.value,right);
            const bool reverse=mention(b.value,left)&&mention(a.value,right);
            if(forward==reverse) continue;
            const int d=forward?1:-1;
            if(result!=0&&result!=d) return false;
            result=d;
        }
        return true;
    };
    std::size_t start=0;
    auto digit=[](char c){return c>='0'&&c<='9';};
    for(std::size_t i=0;i<text.size();++i) {
        const bool decimal=text[i]=='.'&&i>0&&i+1<text.size()&&digit(text[i-1])&&digit(text[i+1]);
        const bool wide=text.compare(i,3,"。")==0||text.compare(i,3,"！")==0||text.compare(i,3,"？")==0;
        const bool boundary=wide||text[i]=='\n'||text[i]=='!'||text[i]=='?'||(text[i]=='.'&&!decimal);
        if(!boundary) continue;
        const std::size_t end=i+(wide?3U:1U);
        if(!inspect(text.substr(start,end-start))) return 0;
        start=end;if(wide)i+=2;
    }
    if(start<text.size()&&!inspect(text.substr(start))) return 0;
    return result;
}
// Conservative shallow noun-phrase identity. The same extracted slot may
// describe distinct entities; retain the full subject phrase and modifiers.
// No corpus IDs, product names, or lexical aliases are used here.
std::string entity_scope(const SlotObservation& o) {
    auto text=lower(o.source_text);
    if(text.empty()) return lower(o.subject);
    text=std::regex_replace(text,std::regex("_")," ");
    const std::regex finite(R"(\b(is|are|was|were|has|have|had|will|can|could|should|must|does|do|did|[a-z]+s?\s+after)\b)");
    std::smatch m;
    if(std::regex_search(text,m,finite)) text=text.substr(0,static_cast<std::size_t>(m.position()));
    else {
        const auto end=text.find_first_of("0123456789.,;:!?\n");
        if(end!=std::string::npos) text.resize(end);
    }
    text=std::regex_replace(text,std::regex(R"(\b(the|a|an|now|currently|previously|already)\b)"),"");
    text=std::regex_replace(text,std::regex(R"(\s+)")," ");
    while(!text.empty()&&text.front()==' ') text.erase(0,1);
    while(!text.empty()&&text.back()==' ') text.pop_back();
    return text.empty()?lower(o.subject):text;
}
}
SlotType type_slot(const std::vector<SlotObservation>& obs) {
    if(obs.empty()) return {false,"","insufficient_values"};
    const auto& a=obs.front();
    for(const auto& o:obs)
        if(o.tenant_id!=a.tenant_id||o.holder_id!=a.holder_id||o.subject!=a.subject||o.predicate!=a.predicate
           ||lower(o.polarity)!="pos")
            return {false,"","scope_or_polarity_mismatch"};
    const auto p=lower(a.predicate);
    static const std::set<std::string> blacklist={
        "has_property","prefers","likes","wants","is_a","knows","use","uses","tell","ask","plan","plans_to",
        "promises","depends_on","related_to","responsible_for","part_of","member_of","doubts","implement",
        "review","requires","includes","contains","schedule"};
    if(blacklist.contains(p)) return {false,"","tier3_collection"};
    static const std::set<std::string> whitelist={
        "lives_in","resides_in","located_in","located_at","current_location","location","home_address","address","timezone",
        "works_at","employed_by","employer","current_employer","works_as","job_title","role","current_role","occupation",
        "position","title","major","degree_program","marital_status","relationship_status","status","current_status",
        "project_status","stage","phase","current_phase","version","current_version","os","operating_system",
        "primary_language","priority","severity","age","salary","income","budget","total_budget","monthly_budget",
        "daily_budget","price","cost","weight","goal_weight","savings_goal","target_amount","gpa","grade","frequency",
        "deadline","due_date","target_date","start_date","end_date","scheduled_for","sleep_schedule","wake_time","bedtime"};
    if(p!="has_value"&&!whitelist.contains(p)) return {false,"","unknown_predicate"};
    std::set<std::string> dims,values;
    for(const auto& o:obs) {
        const auto s=scalar(o.value);
        dims.insert(s.dimension); values.insert(s.dimension+":"+s.key);
    }
    if(obs.size()>1 && values.size()<2) return {false,"","duplicate"};
    // Spatial route/granularity variants such as "bangkok" versus
    // "ho chi minh city to bangkok" are not evidence of relocation.
    for(std::size_t i=0;i<obs.size();++i) for(std::size_t j=i+1;j<obs.size();++j) {
        const auto x=scalar(obs[i].value),y=scalar(obs[j].value);
        if(x.dimension.empty()&&y.dimension.empty()&&x.key!=y.key&&!x.key.empty()&&!y.key.empty()
            &&(x.key.find(y.key)!=std::string::npos||y.key.find(x.key)!=std::string::npos))
            return {false,"","text_granularity_duplicate"};
    }

    if(p=="has_value") {
        if(generic(a.subject)) return {false,"","generic_subject"};
        if(dims.size()!=1||dims.contains("")) return {false,"","heterogeneous_or_untyped"};
        return {true,*dims.begin(),"tier2_scalar"};
    }
    if(p=="located_at"||p=="located_in"||p=="lives_in"||p=="resides_in"||p=="location") {
        for(const auto& d:dims) if(d=="date_or_period"||d=="clock_time"||d.starts_with("currency:"))
            return {false,"","spatial_type_error"};
    }
    if(dims.size()>1) return {false,"","tier1_heterogeneous"};
    return {true,dims.contains("")?"canonical_text":*dims.begin(),"tier1_whitelist"};
}
std::vector<SupersedesEdge> build_state_chain(const std::vector<SlotObservation>& obs) {
    const auto type=type_slot(obs);
    if(!type.functional) return {};
    std::vector<const SlotObservation*> sorted;
    for(const auto& o:obs) sorted.push_back(&o);
    std::sort(sorted.begin(),sorted.end(),[](const auto* a,const auto* b){
        return std::tie(a->observed_at,a->engram_ref,a->id)<std::tie(b->observed_at,b->engram_ref,b->id);
    });
    std::vector<SupersedesEdge> out;
    std::set<std::string> old_mentions;
    for(std::size_t i=0;i<sorted.size();++i) for(std::size_t j=i+1;j<sorted.size();++j) {
        const auto& a=*sorted[i];const auto& b=*sorted[j];
        if(a.engram_ref.empty()||a.engram_ref!=b.engram_ref) continue;
        const int d=direction(a,b);
        const auto& newer=d>0?b:a;const auto& older=d>0?a:b;
        if(d && newer.id!=older.id && !newer.observed_at.empty() && !older.observed_at.empty()) {
            old_mentions.insert(older.id);
            out.push_back({newer.id,older.id,newer.observed_at,type.dimension});
        }
    }
    // Repeated confirmations are one active state cohort. On a real change,
    // supersede every supporting observation, not just the last duplicate.
    std::vector<const SlotObservation*> active;
    for(const auto* o:sorted) {
        if(old_mentions.contains(o->id)) continue;
        std::vector<const SlotObservation*> survivors;
        for(const auto* prior:active) {
            const bool changed=scalar(prior->value).key!=scalar(o->value).key;
            const bool ordered=prior->engram_ref!=o->engram_ref
                && !prior->observed_at.empty() && prior->observed_at<o->observed_at;
            if(prior->id!=o->id && changed && ordered && entity_scope(*prior)==entity_scope(*o)) {
                out.push_back({o->id,prior->id,o->observed_at,type.dimension});
            } else survivors.push_back(prior);
        }
        active=std::move(survivors);
        active.push_back(o);
    }
    // A multi-step same-chunk reversal can form a cycle even when no
    // individual pair reverses twice. Reject that ambiguous state graph.
    std::map<std::string,std::vector<std::string>> adjacency;
    std::map<std::string,std::size_t> indegree;
    for(const auto& edge:out) {
        adjacency[edge.newer_id].push_back(edge.older_id);
        indegree.try_emplace(edge.newer_id,0);
        ++indegree[edge.older_id];
    }
    std::vector<std::string> ready;
    for(const auto& [id,degree]:indegree) if(degree==0) ready.push_back(id);
    std::size_t removed=0;
    while(!ready.empty()) {
        auto id=std::move(ready.back());ready.pop_back();++removed;
        for(const auto& next:adjacency[id]) if(--indegree[next]==0) ready.push_back(next);
    }
    if(removed!=indegree.size()) return {};
    return out;
}
#ifndef STARLING_M123_PURE_ONLY
void project_state_chain(persistence::Connection& conn,const std::vector<SlotObservation>& obs) {
    if(obs.empty()) return;
    std::vector<SlotObservation> validated=obs;
    for(auto& o:validated) {
        sqlite3_stmt* raw=nullptr;
        const char* sql="SELECT e.payload_inline,(SELECT MAX(m.observed_at) FROM source_unit_meta m "
            "WHERE m.tenant_id=e.tenant_id AND m.engram_ref=e.id AND m.provenance='source_time') "
            "FROM statements s JOIN engrams e ON e.tenant_id=s.tenant_id AND e.id=?1 "
            "WHERE s.tenant_id=?2 AND s.id=?3 AND s.holder_id=?4 AND s.subject_id=?5 "
            "AND s.predicate=?6 AND s.object_value=?7 AND lower(s.polarity)='pos' "
            "AND e.erased_at IS NULL AND e.retention_mode='audit_retain' "
            "AND EXISTS(SELECT 1 FROM json_each(s.evidence_json) j "
            "WHERE COALESCE(json_extract(j.value,'$.engram_id'),json_extract(j.value,'$.engram_ref'))=e.id "
            "AND (json_extract(j.value,'$.engram_id') IS NULL OR json_extract(j.value,'$.engram_ref') IS NULL "
            "OR json_extract(j.value,'$.engram_id')=json_extract(j.value,'$.engram_ref')))";
        if(sqlite3_prepare_v2(conn.raw(),sql,-1,&raw,nullptr)!=SQLITE_OK)
            throw persistence::detail::make_sqlite_error(conn.raw(),"state projection evidence prepare");
        persistence::StmtHandle st(raw);
        const std::vector<std::string> values={o.engram_ref,o.tenant_id,o.id,o.holder_id,o.subject,o.predicate,o.value};
        for(std::size_t i=0;i<values.size();++i)
            persistence::detail::bind_sv(raw,static_cast<int>(i+1),values[i]);
        if(sqlite3_step(raw)!=SQLITE_ROW) throw std::invalid_argument("state projection identity/source mismatch");
        auto text=[](sqlite3_stmt* s,int i) {
            const auto* p=sqlite3_column_text(s,i);
            return p?std::string(p,p+sqlite3_column_bytes(s,i)):std::string();
        };
        o.observed_at=text(raw,1);
        if(o.observed_at.empty()) throw std::invalid_argument("state projection requires source time");
        o.source_text.clear();
        const auto payload=text(raw,0);
        std::istringstream source(payload);
        std::string line;
        while(std::getline(source,line)) {
            const auto pos=line.find(' ');
            if(!line.starts_with("@starling/source-turn")||pos==std::string::npos) continue;
            const auto unit=nlohmann::json::parse(line.substr(pos+1),nullptr,false);
            if(unit.is_object()&&unit.contains("text")&&unit["text"].is_string())
                o.source_text+=unit["text"].get<std::string>()+"\n";
        }
        if(o.source_text.empty()) o.source_text=payload; // legacy plain-text source payload
    }
    const auto edges=build_state_chain(validated);

    // SAVEPOINT also works when called by an existing write transaction.
    conn.exec("SAVEPOINT left_state_projection");
    try {
        for(const auto& e:edges) {
            sqlite3_stmt* raw=nullptr;
            if(sqlite3_prepare_v2(conn.raw(),"INSERT INTO left_state_supersedes "
                "(tenant_id,newer_id,older_id,effective_at,slot_dimension) VALUES(?,?,?,?,?) "
                "ON CONFLICT DO NOTHING",-1,&raw,nullptr)!=SQLITE_OK)
                throw persistence::detail::make_sqlite_error(conn.raw(),"state chain prepare");
            persistence::StmtHandle st(raw);
            persistence::detail::bind_sv(raw,1,obs.front().tenant_id);
            persistence::detail::bind_sv(raw,2,e.newer_id);persistence::detail::bind_sv(raw,3,e.older_id);
            persistence::detail::bind_sv(raw,4,e.effective_at);persistence::detail::bind_sv(raw,5,e.dimension);
            if(sqlite3_step(raw)!=SQLITE_DONE) throw persistence::detail::make_sqlite_error(conn.raw(),"state chain write");
        }
        conn.exec("RELEASE left_state_projection");
    } catch(...) {conn.exec("ROLLBACK TO left_state_projection");conn.exec("RELEASE left_state_projection");throw;}
}

std::vector<SlotObservation> visible_slot_observations(persistence::SqliteAdapter& adapter,
    const StatementRow& row,std::string_view observer,std::string_view as_of) {
    cognizer::KnowledgeFrontier frontier(adapter);
    const auto allowed=frontier.visible_engrams_at(row.tenant_id,observer,as_of);
    auto* db=adapter.connection().raw();
    sqlite3_stmt* raw=nullptr;
    const char* sql="SELECT s.id,s.object_value,s.observed_at,s.evidence_json,s.polarity "
        "FROM statements s WHERE tenant_id=? AND holder_id=? AND subject_id=? AND predicate=? "
        "AND review_status NOT IN ('rejected','pending_review')";
    if(sqlite3_prepare_v2(db,sql,-1,&raw,nullptr)!=SQLITE_OK)
        throw persistence::detail::make_sqlite_error(db,"visible state slot prepare");
    persistence::StmtHandle st(raw);
    using persistence::detail::bind_sv;
    bind_sv(raw,1,row.tenant_id);bind_sv(raw,2,row.holder_id);bind_sv(raw,3,row.subject_id);
    bind_sv(raw,4,row.predicate);
    auto column=[](sqlite3_stmt* s,int i) {
        const auto* p=sqlite3_column_text(s,i);
        return p?std::string(p,p+sqlite3_column_bytes(s,i)):std::string();
    };
    std::vector<SlotObservation> out;
    int rc=SQLITE_OK;
    while((rc=sqlite3_step(raw))==SQLITE_ROW) {
        SlotObservation o;
        o.id=column(raw,0);o.tenant_id=row.tenant_id;o.holder_id=row.holder_id;
        o.subject=row.subject_id;o.predicate=row.predicate;o.value=column(raw,1);
        o.polarity=column(raw,4);
        const auto evidence=nlohmann::json::parse(column(raw,3),nullptr,false);
        if(!evidence.is_array()||evidence.empty()) continue;
        bool visible=true;
        for(const auto& e:evidence) {
            if(!e.is_object()) {visible=false;break;}
            const auto id_key=e.contains("engram_id")?"engram_id":"engram_ref";
            if(!e.contains(id_key)||!e[id_key].is_string()) {visible=false;break;}
            const auto id=e[id_key].get<std::string>();
            if(e.contains("engram_id")&&e.contains("engram_ref")
                && e["engram_id"]!=e["engram_ref"]) {visible=false;break;}

            if(!allowed.contains(id)) {visible=false;break;}
            sqlite3_stmt* eraw=nullptr;
            if(sqlite3_prepare_v2(db,"SELECT e.payload_inline,(SELECT MAX(m.observed_at) FROM source_unit_meta m "
                "WHERE m.tenant_id=e.tenant_id AND m.engram_ref=e.id AND m.provenance='source_time') "
                "FROM engrams e WHERE tenant_id=? AND id=? "
                "AND erased_at IS NULL AND retention_mode='audit_retain'",
                -1,&eraw,nullptr)!=SQLITE_OK) throw persistence::detail::make_sqlite_error(db,"state source prepare");
            persistence::StmtHandle es(eraw);
            bind_sv(eraw,1,row.tenant_id);bind_sv(eraw,2,id);
            if(sqlite3_step(eraw)!=SQLITE_ROW) {visible=false;break;}
            const auto anchor=column(eraw,1);
            if(anchor.empty()||anchor>as_of) {visible=false;break;}
            o.observed_at=std::max(o.observed_at,anchor);
            const auto payload=column(eraw,0);
            if(o.engram_ref.empty()) o.engram_ref=id;
            else if(o.engram_ref!=id) o.engram_ref=""; // multi-source cannot imply same-chunk direction
            std::string source_text;
            std::istringstream input(payload);
            std::string line;
            while(std::getline(input,line)) {
                const auto pos=line.find(' ');
                if(line.starts_with("@starling/source-turn")&&pos!=std::string::npos) {
                    const auto unit=nlohmann::json::parse(line.substr(pos+1),nullptr,false);
                    if(unit.is_object()&&unit.contains("text")&&unit["text"].is_string())
                        source_text+=unit["text"].get<std::string>()+"\n";
                }
            }
            o.source_text+=source_text.empty()?payload:source_text;
        }
        if(evidence.size()!=1) o.engram_ref.clear();
        if(visible) out.push_back(std::move(o));
    }
    if(rc!=SQLITE_DONE) throw persistence::detail::make_sqlite_error(db,"visible state slot step");
    return out;
}

#endif
std::string state_marker(std::string_view observed,std::string_view superseded,std::string_view as_of) {
    if(as_of.empty()||observed.empty()||observed>as_of) return "";
    if(!superseded.empty()&&superseded<=as_of)
        return "[SUPERSEDED valid_to="+std::string(superseded)+"]";
    return "[CURRENT]";
}
}
