#include "starling/retrieval/budget_router.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
namespace starling::retrieval {
BudgetRouter::BudgetRouter(BudgetRouterConfig config): config_(config) {
    if(config.b_min<26000 || config.b_max<config.b_min)
        throw std::invalid_argument("BudgetRouter requires 26000B protected floor");
}
BudgetFeatures BudgetRouter::features(const BudgetRequest& r) {
    BudgetFeatures f;
    const auto n=std::min<std::size_t>(50,r.candidates.size());
    if(n) {
        std::map<std::string,std::size_t> sessions;
        double z=0;
        const double top=r.candidates.front().cosine;
        for(std::size_t i=0;i<n;++i) {
            if(!std::isfinite(r.candidates[i].cosine))
                throw std::invalid_argument("nonfinite cosine");
            ++sessions[r.candidates[i].session];
            z+=std::exp((r.candidates[i].cosine-top)/0.05);
        }
        f.s1_minus_s30=top-r.candidates[std::min<std::size_t>(29,n-1)].cosine;
        for(const auto& [session,count]:sessions) {
            (void)session;
            const double p=static_cast<double>(count)/static_cast<double>(n);
            f.h_sess_50-=p*std::log(p);
        }
        for(std::size_t i=0;i<n;++i) {
            const double p=std::exp((r.candidates[i].cosine-top)/0.05)/z;
            if(p>0) f.h_score_50-=p*std::log(p);
        }
    }
    auto q=r.question;
    for(char& c:q) if(c>='A'&&c<='Z') c=static_cast<char>(c+('a'-'A'));
    for(const std::string_view marker: {"summarize","summarise","summary","recap","overview","sum up","总结","概括","汇总","梳理"})
        f.summary=f.summary || q.find(marker)!=std::string::npos;
    for(const std::string_view marker: {"order","chronolog","timeline","sequence","排序","先后","时间线"})
        f.ordering=f.ordering || q.find(marker)!=std::string::npos;
    // Fixed before evaluation; no gold labels, ability names or fitted parameters.
    f.weight=0.01+10*std::max(0.0,0.15-f.s1_minus_s30)
        +0.5*f.h_score_50/std::log(50.0)+0.1*f.h_sess_50/std::log(50.0)
        +0.1*static_cast<double>(f.summary)+0.1*static_cast<double>(f.ordering);
    return f;
}
BudgetSelection BudgetRouter::first_fit(const BudgetRequest& r,std::size_t budget) {
    if(r.fixed_bytes>budget) throw std::invalid_argument("fixed context exceeds cap");
    BudgetSelection out;
    out.budget=budget; out.used_bytes=r.fixed_bytes;
    for(std::size_t i=0;i<r.candidates.size();++i) {
        const auto cost=r.candidates[i].bytes;
        if(cost>budget-out.used_bytes) continue;
        out.used_bytes+=cost; out.selected.push_back(i);
    }
    return out;
}
BudgetSelection BudgetRouter::route(const BudgetRequest& r,double alpha,std::size_t hard_cap) const {
    if(!std::isfinite(alpha)||alpha<0 || hard_cap<std::max(config_.b_min,r.fixed_bytes))
        throw std::invalid_argument("infeasible protected per-query budget");
    auto f=features(r);
    const auto cap=static_cast<std::size_t>(std::min(static_cast<double>(std::min(config_.b_max,hard_cap)),
        static_cast<double>(std::max(config_.b_min,r.fixed_bytes))+alpha*f.weight));
    auto result=first_fit(r,cap);result.features=f;return result;
}
std::vector<BudgetSelection> BudgetRouter::route_all(
    const std::vector<BudgetRequest>& requests,double alpha,std::size_t hard_cap) const {
    std::vector<BudgetSelection> out;
    out.reserve(requests.size());
    for(const auto& request:requests) out.push_back(route(request,alpha,hard_cap));
    return out;
}
BudgetSelection BudgetRouter::celf(const std::vector<SubmodularCandidate>& c,std::size_t budget,
 vector::NormalizedVectorCache& cache,double lambda,std::size_t protected_bytes) {
 (void)cache;
 if(!std::isfinite(lambda)||lambda<0||c.size()>200) throw std::invalid_argument("CELF requires <=200 candidates and finite nonnegative lambda");
 const auto n=c.size();BudgetSelection out;out.budget=budget;
 if(n==0||budget==0) return out;

 constexpr std::size_t kEmptyVec=std::numeric_limits<std::size_t>::max();
 std::vector<std::size_t> vec_id(n,kEmptyVec);
 std::vector<std::vector<double>> unique_vecs;
 unique_vecs.reserve(n);
 std::unordered_map<std::string_view,std::size_t> blob_to_id;
 blob_to_id.reserve(n);

 for(std::size_t i=0;i<n;++i) {
  const auto& candidate=c[i];
  if(!std::isfinite(candidate.relevance)||candidate.bytes==0||(candidate.vector_blob.size()%sizeof(float))!=0)
   throw std::invalid_argument("invalid CELF candidate");
  if(candidate.vector_blob.empty()) continue;
  const std::string_view blob_view(candidate.vector_blob.data(),candidate.vector_blob.size());
  if(const auto it=blob_to_id.find(blob_view);it!=blob_to_id.end()) {
   vec_id[i]=it->second;
   continue;
  }
  const std::size_t dim=candidate.vector_blob.size()/sizeof(float);
  std::vector<float> raw(dim);
  std::memcpy(raw.data(),candidate.vector_blob.data(),dim*sizeof(float));
  double norm_sq=0.0;
  for(float value:raw) {
   if(!std::isfinite(value)) throw std::invalid_argument("nonfinite CELF embedding");
   norm_sq+=static_cast<double>(value)*static_cast<double>(value);
  }
  if(norm_sq<=0.0) {
   blob_to_id.emplace(blob_view,kEmptyVec);
   continue;
  }
  const double inv_norm=1.0/std::sqrt(norm_sq);
  std::vector<double> unit(dim);
  for(std::size_t d=0;d<dim;++d) unit[d]=static_cast<double>(raw[d])*inv_norm;
  const std::size_t uid=unique_vecs.size();
  unique_vecs.push_back(std::move(unit));
  blob_to_id.emplace(blob_view,uid);
  vec_id[i]=uid;
 }

 const std::size_t u=unique_vecs.size();
 std::vector<double> unique_sim(u*u,0.0);
 for(std::size_t a=0;a<u;++a) {
  unique_sim[a*u+a]=1.0;
  const auto& va=unique_vecs[a];
  const std::size_t dim=va.size();
  for(std::size_t b=0;b<a;++b) {
   const auto& vb=unique_vecs[b];
   if(vb.size()!=dim) continue;
   double s0=0.0,s1=0.0,s2=0.0,s3=0.0;
   std::size_t d=0;
   for(;d+3<dim;d+=4) {
    s0+=va[d]*vb[d];
    s1+=va[d+1]*vb[d+1];
    s2+=va[d+2]*vb[d+2];
    s3+=va[d+3]*vb[d+3];
   }
   double dot=(s0+s1)+(s2+s3);
   for(;d<dim;++d) dot+=va[d]*vb[d];
   const double clamped=std::clamp(dot,0.0,1.0);
   const double val=clamped>=0.98?1.0:clamped;
   unique_sim[a*u+b]=val;
   unique_sim[b*u+a]=val;
  }
 }

 std::vector<double> sim(n*n,0.0),covered(n,0.0);
 for(std::size_t i=0;i<n;++i) {
  sim[i*n+i]=1.0;
  const std::size_t ui=vec_id[i];
  if(ui==kEmptyVec) continue;
  for(std::size_t j=0;j<i;++j) {
   const std::size_t uj=vec_id[j];
   if(uj==kEmptyVec) continue;
   const double s=unique_sim[ui*u+uj];
   sim[i*n+j]=s;
   sim[j*n+i]=s;
  }
 }
 std::set<std::string> sessions;
 auto gain=[&](std::size_t j) {
  double value=sessions.contains(c[j].session)?0:.05;
  for(std::size_t i=0;i<n;++i) value+=std::max(0.0,sim[i*n+j]-covered[i])*std::clamp(c[i].relevance,0.0,1.0);
  return value;
 };
 struct Node {double density;std::size_t i,round;};
 auto cmp=[&](const Node& a,const Node& b){if(a.density!=b.density) return a.density<b.density;if(c[a.i].id!=c[b.i].id) return c[a.i].id>c[b.i].id;return a.i>b.i;};
 std::priority_queue<Node,std::vector<Node>,decltype(cmp)> heap(cmp);
 for(std::size_t i=0;i<n;++i) heap.push({gain(i)/static_cast<double>(c[i].bytes),i,0});
 while(!heap.empty()) {
  auto node=heap.top();heap.pop();
  if(c[node.i].bytes>budget-out.used_bytes) continue;
  if(node.round!=out.selected.size()) {node.density=gain(node.i)/static_cast<double>(c[node.i].bytes);node.round=out.selected.size();heap.push(node);continue;}
  if(node.density<=1e-12||(out.used_bytes>=protected_bytes&&node.density<lambda)) break;
  out.selected.push_back(node.i);out.used_bytes+=c[node.i].bytes;sessions.insert(c[node.i].session);
  for(std::size_t i=0;i<n;++i) covered[i]=std::max(covered[i],sim[i*n+node.i]);
 }
 return out;
}

}
