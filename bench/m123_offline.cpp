#include "starling/retrieval/budget_router.hpp"
#include "starling/retrieval/state_chain.hpp"
#ifndef STARLING_M123_PURE_ONLY
#include "starling/replay/replay_scheduler.hpp"
#include "starling/replay/consolidation_ops.hpp"
#include "starling/persistence/sqlite_adapter.hpp"
#endif
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <numeric>
#include <stdexcept>
using Json=nlohmann::json;
using namespace starling;
namespace {
std::string read(const std::filesystem::path& p) {
    std::ifstream f(p);if(!f) throw std::runtime_error("input unavailable");
    return {std::istreambuf_iterator<char>(f),{}};
}
void save(const std::filesystem::path& p,const Json& j) {
    std::ofstream f(p);if(!f) throw std::runtime_error("output unavailable");f<<j.dump(2)<<'\n';
}
std::string col(sqlite3_stmt* s,int i) {
    const auto* p=sqlite3_column_text(s,i);
    return p?std::string(p,p+sqlite3_column_bytes(s,i)):std::string();
}
#ifndef STARLING_M123_PURE_ONLY
Json distribution(sqlite3* db) {
    sqlite3_stmt* s=nullptr;
    const char* sql="WITH b AS (SELECT consolidation_state,NTILE(10) OVER (ORDER BY rowid) d FROM statements) "
        "SELECT d,count(*),sum(consolidation_state='consolidated') FROM b GROUP BY d ORDER BY d";
    if(sqlite3_prepare_v2(db,sql,-1,&s,nullptr)!=SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
    std::vector<int> counts(10),population(10);
    while(sqlite3_step(s)==SQLITE_ROW) {
        const auto i=static_cast<std::size_t>(sqlite3_column_int(s,0)-1);
        population.at(i)=sqlite3_column_int(s,1);counts.at(i)=sqlite3_column_int(s,2);
    }
    sqlite3_finalize(s);
    std::vector<sqlite3_int64> selected;
    sqlite3_stmt* ids=nullptr;
    if(sqlite3_prepare_v2(db,"SELECT rowid FROM statements WHERE consolidation_state='consolidated' ORDER BY rowid",
        -1,&ids,nullptr)!=SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
    while(sqlite3_step(ids)==SQLITE_ROW) selected.push_back(sqlite3_column_int64(ids,0));
    sqlite3_finalize(ids);
    return {{"counts",counts},{"population",population},{"selected_rowids",selected}};

}
void replay_eval(const std::filesystem::path& dir,const std::filesystem::path& migration,
                 const std::filesystem::path& output) {
    const auto required=std::filesystem::path("/home/vm/starling/m123-algos-20261115/ro_dbs");
    if(std::filesystem::canonical(dir)!=required) throw std::invalid_argument("only isolated ro_dbs accepted");
    Json results=Json::array();
    for(int cid=1;cid<=35;++cid) {
        const auto p=dir/("conv"+std::to_string(cid)+".db");
        if(std::filesystem::is_symlink(p)||std::filesystem::canonical(p).parent_path()!=required)
            throw std::invalid_argument("snapshot file must stay inside isolated ro_dbs");
        sqlite3* source=nullptr;
        if(sqlite3_open_v2(p.c_str(),&source,SQLITE_OPEN_READONLY|SQLITE_OPEN_URI,nullptr)!=SQLITE_OK)
            throw std::runtime_error("readonly snapshot open failed");
        auto before=distribution(source);
        const auto counts=before["counts"].get<std::vector<int>>();
        const int quota=std::accumulate(counts.begin(),counts.end(),0);
        Json arms;
        for(bool debiased:{false,true}) {
            auto a=persistence::SqliteAdapter::open(":memory:");
            auto& conn=a->connection();
            auto* backup=sqlite3_backup_init(conn.raw(),"main",source,"main");
            if(!backup) throw std::runtime_error("in-memory backup init failed");
            const int rc=sqlite3_backup_step(backup,-1);
            const int finish=sqlite3_backup_finish(backup);
            if(rc!=SQLITE_DONE||finish!=SQLITE_OK) throw std::runtime_error("in-memory backup failed");
            conn.exec(read(migration));
            conn.exec("UPDATE statements SET consolidation_state='volatile',replay_count=0,last_replayed=NULL");
            replay::ReplayScheduler scheduler(*a);
            int done=0;
            while(done<quota) {
                const int n=std::min(3,quota-done);
                if(debiased) {
                    const auto stats=scheduler.run_batch(conn,n,"2026-11-15T12:00:00Z");
                    if(stats.compressed!=n) throw std::runtime_error("replay quota mismatch");
                    done+=stats.compressed;
                } else {
                    sqlite3_stmt* st=nullptr;
                    const char* sql="SELECT id,tenant_id FROM statements WHERE consolidation_state='volatile' "
                        "AND provenance IN ('user_input','tom_inferred') "
                        "ORDER BY COALESCE(last_replayed,''),rowid LIMIT ?";
                    if(sqlite3_prepare_v2(conn.raw(),sql,-1,&st,nullptr)!=SQLITE_OK)
                        throw std::runtime_error(sqlite3_errmsg(conn.raw()));
                    sqlite3_bind_int(st,1,n);
                    std::map<std::string,std::vector<std::string>> groups;
                    while(sqlite3_step(st)==SQLITE_ROW) groups[col(st,1)].push_back(col(st,0));
                    sqlite3_finalize(st);
                    int affected=0;
                    for(const auto& [tenant,ids]:groups)
                        affected+=replay::op_compress(conn,ids,tenant,"hb1-offline-"+std::to_string(done)).affected;
                    if(affected!=n) throw std::runtime_error("HB1 quota mismatch");
                    done+=affected;
                }
            }
            auto d=distribution(conn.raw());
            d["compressed"]=done;
            sqlite3_stmt* check=nullptr;
            sqlite3_prepare_v2(conn.raw(),"SELECT count(*) FROM statements WHERE consolidation_state='volatile' "
                "AND last_replayed IS NOT NULL",-1,&check,nullptr);
            if(sqlite3_step(check)==SQLITE_ROW) d["remaining_volatile_replayed"]=sqlite3_column_int(check,0);
            sqlite3_finalize(check);
            arms[debiased?"M3_native":"HB1_native"]=std::move(d);
        }
        sqlite3_close(source);
        results.push_back({{"conversation_id",cid},{"quota",quota},{"actual",before},{"arms",arms}});
        std::cerr<<"M3 conv"<<cid<<" quota="<<quota<<" complete\n";
        save(output,results);
    }
}
#endif
}
int main(int argc,char** argv) {
    try {
        if(argc<4) throw std::invalid_argument("mode input output [migration]");
        const std::string mode=argv[1];
#ifndef STARLING_M123_PURE_ONLY
        if(mode=="m3") {
            if(argc!=5) throw std::invalid_argument("m3 requires migration");
            replay_eval(argv[2],argv[4],argv[3]);return 0;
        }
#endif
        const auto data=Json::parse(read(argv[2]));
        Json out;
        if(mode=="m1") {
            std::vector<retrieval::BudgetRequest> requests;
            for(const auto& q:data.at("requests")) {
                retrieval::BudgetRequest r;
                r.question=q.at("question");r.fixed_bytes=q.at("fixed_bytes");
                for(const auto& c:q.at("candidates"))
                    r.candidates.push_back({c.at("score"),c.at("session"),c.at("bytes")});
                requests.push_back(std::move(r));
            }
            for(const auto& [name,config]:data.at("routes").items()) {
                Json arm=Json::array();
                const auto result=retrieval::BudgetRouter({config.value("b_min",26000U),config.value("b_max",128000U)}).route_all(
                    requests,config.at("alpha").get<double>(),config.at("hard_cap").get<std::size_t>());
                for(const auto& s:result) arm.push_back({{"budget",s.budget},{"bytes",s.used_bytes},{"selected",s.selected},
                    {"features",{{"s1_minus_s30",s.features.s1_minus_s30},{"h_sess_50",s.features.h_sess_50},
                        {"h_score_50",s.features.h_score_50},{"summary",s.features.summary},
                        {"ordering",s.features.ordering},{"weight",s.features.weight}}}});
                out[name]=std::move(arm);
            }
        } else if(mode=="m2") {
            out=Json::array();
            for(const auto& group:data) {
                std::vector<retrieval::SlotObservation> obs;
                for(const auto& o:group.at("observations")) obs.push_back({
                    o.at("id"),o.at("tenant"),o.at("holder"),o.at("subject"),o.at("predicate"),o.at("value"),
                    o.at("engram"),o.at("text"),o.at("observed_at"),o.value("polarity","pos")});
                const auto type=retrieval::type_slot(obs);
                Json edges=Json::array();
                for(const auto& e:retrieval::build_state_chain(obs)) edges.push_back({
                    {"newer",e.newer_id},{"older",e.older_id},{"effective_at",e.effective_at},{"dimension",e.dimension}});
                out.push_back({{"group_id",group.at("group_id")},{"functional",type.functional},
                    {"reason",type.reason},{"dimension",type.dimension},{"edges",edges}});
            }
        } else throw std::invalid_argument("unknown mode");
        save(argv[3],out);
    } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
