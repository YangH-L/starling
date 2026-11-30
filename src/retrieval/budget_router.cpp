#include "starling/retrieval/budget_router.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>
#include <string_view>
namespace starling::retrieval {
BudgetRouter::BudgetRouter(BudgetRouterConfig config): config_(config) {
    if (config.b_min < 26000 || config.b_max < config.b_min) {
        throw std::invalid_argument("BudgetRouter requires 26000B protected floor");
    }
}
BudgetFeatures BudgetRouter::features(const BudgetRequest& request) {
    BudgetFeatures budget_features;
    const auto candidate_count = std::min<std::size_t>(50, request.candidates.size());
    if (candidate_count != 0U) {
        std::map<std::string,std::size_t> sessions;
        double normalizer = 0;
        const double top = request.candidates.front().cosine;
        for (std::size_t i = 0; i < candidate_count; ++i) {
            if (!std::isfinite(request.candidates[i].cosine)) {
                throw std::invalid_argument("nonfinite cosine");
            }
            ++sessions[request.candidates[i].session];
            normalizer += std::exp((request.candidates[i].cosine - top) / 0.05);
        }
        budget_features.s1_minus_s30 =
            top - request.candidates[std::min<std::size_t>(29, candidate_count - 1)].cosine;
        for(const auto& [session,count]:sessions) {
            (void)session;
            const double probability =
                static_cast<double>(count) / static_cast<double>(candidate_count);
            budget_features.h_sess_50 -= probability * std::log(probability);
        }
        for (std::size_t i = 0; i < candidate_count; ++i) {
            const double probability =
                std::exp((request.candidates[i].cosine - top) / 0.05) / normalizer;
            if (probability > 0) {
                budget_features.h_score_50 -= probability * std::log(probability);
            }
        }
    }
    auto question = request.question;
    for (char& character : question) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character + ('a' - 'A'));
        }
    }
    for (const std::string_view marker : {"summarize", "summarise", "summary", "recap", "overview",
                                          "sum up", "总结", "概括", "汇总", "梳理"}) {
        budget_features.summary =
            budget_features.summary || question.find(marker) != std::string::npos;
    }
    for (const std::string_view marker :
         {"order", "chronolog", "timeline", "sequence", "排序", "先后", "时间线"}) {
        budget_features.ordering =
            budget_features.ordering || question.find(marker) != std::string::npos;
    }
    // Fixed before evaluation; no gold labels, ability names or fitted parameters.
    budget_features.weight = 0.01 + 10 * std::max(0.0, 0.15 - budget_features.s1_minus_s30) +
                             0.5 * budget_features.h_score_50 / std::log(50.0) +
                             0.1 * budget_features.h_sess_50 / std::log(50.0) +
                             0.1 * static_cast<double>(budget_features.summary) +
                             0.1 * static_cast<double>(budget_features.ordering);
    return budget_features;
}
BudgetSelection BudgetRouter::first_fit(const BudgetRequest& request, std::size_t budget) {
    if (request.fixed_bytes > budget) {
        throw std::invalid_argument("fixed context exceeds cap");
    }
    BudgetSelection out;
    out.budget = budget;
    out.used_bytes = request.fixed_bytes;
    for (std::size_t i = 0; i < request.candidates.size(); ++i) {
        const auto cost = request.candidates[i].bytes;
        if (cost > budget - out.used_bytes) {
            continue;
        }
        out.used_bytes+=cost; out.selected.push_back(i);
    }
    return out;
}
BudgetSelection BudgetRouter::route(const BudgetRequest& request, double alpha,
                                    std::size_t hard_cap) const {
    if (!std::isfinite(alpha) || alpha < 0 ||
        hard_cap < std::max(config_.b_min, request.fixed_bytes)) {
        throw std::invalid_argument("infeasible protected per-query budget");
    }
    auto budget_features = features(request);
    const auto cap = static_cast<std::size_t>(
        std::min(static_cast<double>(std::min(config_.b_max, hard_cap)),
                 static_cast<double>(std::max(config_.b_min, request.fixed_bytes)) +
                     alpha * budget_features.weight));
    auto result = first_fit(request, cap);
    result.features = budget_features;
    return result;
}
std::vector<BudgetSelection> BudgetRouter::route_all(
    const std::vector<BudgetRequest>& requests,double alpha,std::size_t hard_cap) const {
    std::vector<BudgetSelection> out;
    out.reserve(requests.size());
    for (const auto& request : requests) {
        out.push_back(route(request, alpha, hard_cap));
    }
    return out;
}
}
