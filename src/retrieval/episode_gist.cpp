#include "starling/retrieval/episode_gist.hpp"
#include "starling/cognizer/knowledge_frontier.hpp"
#include "starling/persistence/sqlite_handles.hpp"
#include "starling/persistence/sqlite_helpers.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <stdexcept>
#include <regex>
#include <map>
#include <set>
#include <cmath>
#include <cctype>
namespace starling::retrieval {
namespace {
using persistence::StmtHandle;
using persistence::detail::bind_sv;
StmtHandle prepare(sqlite3* db,const char* sql) {
    sqlite3_stmt* raw=nullptr;
    if(sqlite3_prepare_v2(db,sql,-1,&raw,nullptr)!=SQLITE_OK)
        throw persistence::detail::make_sqlite_error(db,"episode gist prepare");
    return StmtHandle(raw);
}
std::string column(sqlite3_stmt* st,int i) {
    const auto* p=sqlite3_column_text(st,i);
    return p?std::string(p,p+sqlite3_column_bytes(st,i)):std::string();
}
std::vector<std::size_t> boundaries(std::string_view s,std::size_t cap) {
    std::vector<std::size_t> out;
    for(std::size_t i=0;i<s.size() && i<cap;++i) {
        std::size_t end=0;
        if(s[i]=='\n') end=i+1;
        else if((s[i]=='.'||s[i]=='!'||s[i]=='?') &&
            (i+1==s.size() || s[i+1]==' ' || s[i+1]=='\n' || s[i+1]=='\r')) end=i+1;
        else if(s.substr(i,3)=="。"||s.substr(i,3)=="！"||s.substr(i,3)=="？") end=i+3;
        if(end && end<=cap) out.push_back(end);
    }
    return out;
}
}

namespace {
std::string lowercase(std::string_view text) {
    std::string s(text);
    for(char& c:s) if(c>='A'&&c<='Z') c=static_cast<char>(c+32);
    return s;
}
std::map<std::string,double> terms(std::string_view text) {
    std::map<std::string,double> out;
    std::string token;
    auto flush=[&] {if(!token.empty()) {++out[token];token.clear();}};
    for (const char character : lowercase(text)) {
        const auto byte = static_cast<unsigned char>(character);
        if (std::isalnum(byte) != 0 || byte >= 128) {
            token += character;
        } else {
            flush();
        }
    }
    flush();return out;
}
}
std::string episode_gist_status(std::string_view text) {
    const auto s=lowercase(text);
    const bool completed=s.find("[completed]")!=std::string::npos;
    const bool pending=s.find("[planned]")!=std::string::npos||s.find("[attempted]")!=std::string::npos
        ||s.find("[planned/attempted]")!=std::string::npos;
    if(completed&&pending) throw std::invalid_argument("contradictory gist status tags");
    return completed?"COMPLETED":"PLANNED/ATTEMPTED";
}
void validate_episode_gist_status(std::string_view text,std::string_view source_text) {
    if(episode_gist_status(text)!="COMPLETED") return;
    const auto source=lowercase(source_text);
    const std::regex pending(R"(\b(not|never|unable|failed|pending|planned|attempted|will|would|could|should|might|plan|planning|intend|intends|try|trying|attempt)\b)");
    const std::regex done(R"(\b(completed|finished|done|succeeded)\b)");
    if(std::regex_search(source,pending)||!std::regex_search(source,done))
        throw std::invalid_argument("completed gist requires explicit non-negated source completion");
}
std::vector<EpisodeGist> rank_episode_gists(std::vector<EpisodeGist> gists,
                                         std::string_view query,std::size_t top_k) {
    const auto q=terms(query);
    if(q.empty()||top_k==0||gists.empty()) return {};
    std::vector<std::map<std::string,double>> docs;
    std::map<std::string,double> df;
    std::vector<double> lengths;
    double avg=0;
    for(const auto& gist:gists) {
        auto t=terms(gist.text);double len=0;
        for(const auto& [word,count]:t) {++df[word];len+=count;}
        avg+=len;lengths.push_back(len);docs.push_back(std::move(t));
    }
    avg=std::max(1.0,avg/static_cast<double>(gists.size()));
    struct Hit {std::size_t index;double score;};
    std::vector<Hit> hits;
    for(std::size_t i=0;i<docs.size();++i) {
        double score=0;
        for(const auto& [word,count]:q) {
            (void)count;
            const auto it=docs[i].find(word);if(it==docs[i].end()) continue;
            const double tf=it->second;
            const double idf=std::log(1+(static_cast<double>(gists.size())-df[word]+0.5)/(df[word]+0.5));
            score+=idf*tf*2.2/(tf+1.2*(0.25+0.75*lengths[i]/avg));
        }
        if(score>0) hits.push_back({i,score});
    }
    const auto k=std::min(top_k,hits.size());
    std::partial_sort(hits.begin(),hits.begin()+static_cast<std::ptrdiff_t>(k),hits.end(),[&](const Hit& a,const Hit& b) {
        if(a.score!=b.score) return a.score>b.score;
        return gists[a.index].id<gists[b.index].id;
    });
    std::vector<EpisodeGist> out;
    for(std::size_t i=0;i<k;++i) out.push_back(std::move(gists[hits[i].index]));
    return out;
}
void EpisodeGistStore::put(const EpisodeGist& g) {
    if(g.id.empty()||g.tenant_id.empty()||g.episode_id.empty()||g.text.empty()
        ||g.created_at.empty()||g.source_engrams.empty()||g.visible_to.empty()
        ||std::any_of(g.source_engrams.begin(),g.source_engrams.end(),[](const auto& x){return x.empty();})
        ||std::any_of(g.visible_to.begin(),g.visible_to.end(),[](const auto& x){return x.empty()||x=="*";}))
        throw std::invalid_argument("gist requires tenant, sources, explicit ACL and timestamp");
    auto* db=adapter_.connection().raw();
    std::string status_sources;
    for(const auto& id:g.source_engrams) {
        auto st=prepare(db,"SELECT payload_inline FROM engrams WHERE tenant_id=? AND id=? AND erased_at IS NULL "
                           "AND retention_mode='audit_retain' AND created_at<=?");
        bind_sv(st.get(),1,g.tenant_id);bind_sv(st.get(),2,id);bind_sv(st.get(),3,g.created_at);
        if(sqlite3_step(st.get())!=SQLITE_ROW) throw std::invalid_argument("gist source not retained");
        status_sources+=column(st.get(),0)+"\n";
    }
    validate_episode_gist_status(g.text,status_sources);
    auto st=prepare(db,"INSERT INTO left_episode_gists "
        "(tenant_id,id,episode_id,text,source_engrams,visible_to,created_at) VALUES(?,?,?,?,?,?,?) "
        "ON CONFLICT(tenant_id,id) DO NOTHING");
    const auto sources=nlohmann::json(g.source_engrams).dump();
    const auto acl=nlohmann::json(g.visible_to).dump();
    bind_sv(st.get(),1,g.tenant_id);bind_sv(st.get(),2,g.id);bind_sv(st.get(),3,g.episode_id);
    bind_sv(st.get(),4,g.text);bind_sv(st.get(),5,sources);bind_sv(st.get(),6,acl);bind_sv(st.get(),7,g.created_at);
    if(sqlite3_step(st.get())!=SQLITE_DONE) throw persistence::detail::make_sqlite_error(db,"gist put");
    auto existing=prepare(db,"SELECT episode_id,text,source_engrams,visible_to,created_at "
        "FROM left_episode_gists WHERE tenant_id=? AND id=?");
    bind_sv(existing.get(),1,g.tenant_id);bind_sv(existing.get(),2,g.id);
    if(sqlite3_step(existing.get())!=SQLITE_ROW
        ||column(existing.get(),0)!=g.episode_id||column(existing.get(),1)!=g.text
        ||column(existing.get(),2)!=sources||column(existing.get(),3)!=acl
        ||column(existing.get(),4)!=g.created_at)
        throw std::invalid_argument("gist idempotency conflict");

}
std::vector<EpisodeGist> EpisodeGistStore::visible(
    std::string_view tenant,std::string_view observer,std::string_view as_of) const {
    if(tenant.empty()||observer.empty()||as_of.empty()) throw std::invalid_argument("explicit gist scope required");
    cognizer::KnowledgeFrontier frontier(adapter_);
    const auto allowed=frontier.visible_engrams_at(tenant,observer,as_of);
    auto* db=adapter_.connection().raw();
    auto st=prepare(db,"SELECT id,episode_id,text,source_engrams,visible_to,created_at "
        "FROM left_episode_gists g WHERE tenant_id=?1 AND created_at<=?2 "
        "AND EXISTS(SELECT 1 FROM json_each(g.visible_to) WHERE type='text' AND value=?3) "
        "ORDER BY created_at,id");
    bind_sv(st.get(),1,tenant);bind_sv(st.get(),2,as_of);bind_sv(st.get(),3,observer);
    std::vector<EpisodeGist> out;
    int rc=SQLITE_OK;
    while((rc=sqlite3_step(st.get()))==SQLITE_ROW) {
        EpisodeGist g;
        g.id=column(st.get(),0);g.tenant_id=tenant;g.episode_id=column(st.get(),1);
        g.text=column(st.get(),2);g.source_engrams=nlohmann::json::parse(column(st.get(),3)).get<std::vector<std::string>>();
        g.visible_to=nlohmann::json::parse(column(st.get(),4)).get<std::vector<std::string>>();
        g.created_at=column(st.get(),5);
        bool ok=!g.source_engrams.empty();
        std::string status_sources;
        for(const auto& id:g.source_engrams) {
            if(!allowed.contains(id)) {ok=false;break;}
            auto source=prepare(db,"SELECT payload_inline FROM engrams WHERE tenant_id=? AND id=? AND erased_at IS NULL "
                                   "AND retention_mode='audit_retain' AND created_at<=?");
            bind_sv(source.get(),1,tenant);bind_sv(source.get(),2,id);bind_sv(source.get(),3,as_of);
            if(sqlite3_step(source.get())!=SQLITE_ROW) {ok=false;break;}
            status_sources+=column(source.get(),0)+"\n";
        }
        if(ok) {
            try {validate_episode_gist_status(g.text,status_sources);}
            catch(const std::invalid_argument&) {continue;}
            out.push_back(std::move(g));
        }
    }
    if(rc!=SQLITE_DONE) throw persistence::detail::make_sqlite_error(db,"gist visible");
    return out;
}
std::string render_episode_gist(const EpisodeGist& g) {
    // JSON escaping prevents injected labels/newlines and retains provenance.
    return "[EPISODE_GIST] ["+episode_gist_status(g.text)+"] ["+g.created_at+"] "+nlohmann::json(g.text).dump()
        +" {sources "+nlohmann::json(g.source_engrams).dump()+"}";
}
BalancedSentences balance_sentences(std::string_view a,std::string_view b,
                                    std::size_t cap,std::size_t tolerance) {
    if(tolerance>256) throw std::invalid_argument("sentence byte tolerance exceeds 256B");
    auto x=boundaries(a,cap),y=boundaries(b,cap);
    while(!x.empty()&&!y.empty()) {
        const auto l=x.back(),r=y.back();
        if((l>r?l-r:r-l)<=tolerance) return {std::string(a.substr(0,l)),std::string(b.substr(0,r))};
        if(l>r) x.pop_back(); else y.pop_back();
    }
    throw std::invalid_argument("no nonempty sentence-aligned equal-byte pair");
}
}
