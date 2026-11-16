#include "starling/retrieval/budget_router.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>
#include <string_view>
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
}
