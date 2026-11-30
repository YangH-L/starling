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
BudgetSelection BudgetRouter::celf(const std::vector<SubmodularCandidate>& candidates,
                                   std::size_t budget, vector::NormalizedVectorCache& cache,
                                   double lambda, std::size_t protected_bytes) {
    (void)cache;
    if (!std::isfinite(lambda) || lambda < 0 || candidates.size() > 200) {
        throw std::invalid_argument("CELF requires <=200 candidates and finite nonnegative lambda");
    }
    const auto candidate_count = candidates.size();
    BudgetSelection out;
    out.budget = budget;
    if (candidate_count == 0 || budget == 0) {
        return out;
    }

    constexpr std::size_t kEmptyVec = std::numeric_limits<std::size_t>::max();
    std::vector<std::size_t> vec_id(candidate_count, kEmptyVec);
    std::vector<std::vector<double>> unique_vecs;
    unique_vecs.reserve(candidate_count);
    std::unordered_map<std::string_view, std::size_t> blob_to_id;
    blob_to_id.reserve(candidate_count);

    for (std::size_t i = 0; i < candidate_count; ++i) {
        const auto& candidate = candidates[i];
        if (!std::isfinite(candidate.relevance) || candidate.bytes == 0 ||
            (candidate.vector_blob.size() % sizeof(float)) != 0) {
            throw std::invalid_argument("invalid CELF candidate");
        }
        if (candidate.vector_blob.empty()) {
            continue;
        }
        const std::string_view blob_view(candidate.vector_blob.data(),
                                         candidate.vector_blob.size());
        if (const auto existing = blob_to_id.find(blob_view); existing != blob_to_id.end()) {
            vec_id[i] = existing->second;
            continue;
        }
        const std::size_t dim = candidate.vector_blob.size() / sizeof(float);
        std::vector<float> raw(dim);
        std::memcpy(raw.data(), candidate.vector_blob.data(), dim * sizeof(float));
        double norm_sq = 0.0;
        for (float value : raw) {
            if (!std::isfinite(value)) {
                throw std::invalid_argument("nonfinite CELF embedding");
            }
            norm_sq += static_cast<double>(value) * static_cast<double>(value);
        }
        if (norm_sq <= 0.0) {
            blob_to_id.emplace(blob_view, kEmptyVec);
            continue;
        }
        const double inv_norm = 1.0 / std::sqrt(norm_sq);
        std::vector<double> unit(dim);
        for (std::size_t dimension_index = 0; dimension_index < dim; ++dimension_index) {
            unit[dimension_index] = static_cast<double>(raw[dimension_index]) * inv_norm;
        }
        const std::size_t uid = unique_vecs.size();
        unique_vecs.push_back(std::move(unit));
        blob_to_id.emplace(blob_view, uid);
        vec_id[i] = uid;
    }

    const std::size_t unique_count = unique_vecs.size();
    std::vector<double> unique_sim(unique_count * unique_count, 0.0);
    for (std::size_t left_index = 0; left_index < unique_count; ++left_index) {
        unique_sim[left_index * unique_count + left_index] = 1.0;
        const auto& left_vector = unique_vecs[left_index];
        const std::size_t dim = left_vector.size();
        for (std::size_t right_index = 0; right_index < left_index; ++right_index) {
            const auto& right_vector = unique_vecs[right_index];
            if (right_vector.size() != dim) {
                continue;
            }
            double sum0 = 0.0;
            double sum1 = 0.0;
            double sum2 = 0.0;
            double sum3 = 0.0;
            std::size_t dimension_index = 0;
            for (; dimension_index + 3 < dim; dimension_index += 4) {
                sum0 += left_vector[dimension_index] * right_vector[dimension_index];
                sum1 += left_vector[dimension_index + 1] * right_vector[dimension_index + 1];
                sum2 += left_vector[dimension_index + 2] * right_vector[dimension_index + 2];
                sum3 += left_vector[dimension_index + 3] * right_vector[dimension_index + 3];
            }
            double dot = (sum0 + sum1) + (sum2 + sum3);
            for (; dimension_index < dim; ++dimension_index) {
                dot += left_vector[dimension_index] * right_vector[dimension_index];
            }
            const double clamped = std::clamp(dot, 0.0, 1.0);
            const double val = clamped >= 0.98 ? 1.0 : clamped;
            unique_sim[left_index * unique_count + right_index] = val;
            unique_sim[right_index * unique_count + left_index] = val;
        }
    }

    std::vector<double> sim(candidate_count * candidate_count, 0.0);
    std::vector<double> covered(candidate_count, 0.0);
    for (std::size_t i = 0; i < candidate_count; ++i) {
        sim[i * candidate_count + i] = 1.0;
        const std::size_t left_id = vec_id[i];
        if (left_id == kEmptyVec) {
            continue;
        }
        for (std::size_t j = 0; j < i; ++j) {
            const std::size_t right_id = vec_id[j];
            if (right_id == kEmptyVec) {
                continue;
            }
            const double similarity = unique_sim[left_id * unique_count + right_id];
            sim[i * candidate_count + j] = similarity;
            sim[j * candidate_count + i] = similarity;
        }
    }
    std::set<std::string> sessions;
    auto gain = [&](std::size_t candidate_index) {
        double value = sessions.contains(candidates[candidate_index].session) ? 0 : .05;
        for (std::size_t i = 0; i < candidate_count; ++i) {
            value += std::max(0.0, sim[i * candidate_count + candidate_index] - covered[i]) *
                     std::clamp(candidates[i].relevance, 0.0, 1.0);
        }
        return value;
    };
    struct Node {
        double density;
        std::size_t i, round;
    };
    auto cmp = [&](const Node& left, const Node& right) {
        if (left.density != right.density) {
            return left.density < right.density;
        }
        if (candidates[left.i].id != candidates[right.i].id) {
            return candidates[left.i].id > candidates[right.i].id;
        }
        return left.i > right.i;
    };
    std::priority_queue<Node, std::vector<Node>, decltype(cmp)> heap(cmp);
    for (std::size_t i = 0; i < candidate_count; ++i) {
        heap.push({gain(i) / static_cast<double>(candidates[i].bytes), i, 0});
    }
    while (!heap.empty()) {
        auto node = heap.top();
        heap.pop();
        if (candidates[node.i].bytes > budget - out.used_bytes) {
            continue;
        }
        if (node.round != out.selected.size()) {
            node.density = gain(node.i) / static_cast<double>(candidates[node.i].bytes);
            node.round = out.selected.size();
            heap.push(node);
            continue;
        }
        if (node.density <= 1e-12 || (out.used_bytes >= protected_bytes && node.density < lambda)) {
            break;
        }
        out.selected.push_back(node.i);
        out.used_bytes += candidates[node.i].bytes;
        sessions.insert(candidates[node.i].session);
        for (std::size_t i = 0; i < candidate_count; ++i) {
            covered[i] = std::max(covered[i], sim[i * candidate_count + node.i]);
        }
    }
    return out;
}
}
