#pragma once
#include <cstddef>
#include <string>
#include <vector>
#include "starling/vector/vector_math.hpp"
namespace starling::retrieval {
struct BudgetCandidate { double cosine=0; std::string session; std::size_t bytes=0; };
struct BudgetRequest {
    std::string question;
    std::size_t fixed_bytes=0;
    std::vector<BudgetCandidate> candidates; // Authorized, ranked Top-200; no labels.
};
struct BudgetFeatures {
    double s1_minus_s30=0, h_sess_50=0, h_score_50=0;
    bool summary=false, ordering=false;
    double weight=0;
};
struct BudgetSelection {
    std::size_t budget=0, used_bytes=0;
    std::vector<std::size_t> selected;
    BudgetFeatures features;
};
struct BudgetRouterConfig { std::size_t b_min=26000, b_max=128000; };
struct SubmodularCandidate {
    std::string id,session;
    std::size_t bytes=0;
    double relevance=0;
    std::string vector_blob;
};
class BudgetRouter {
public:
    // Monotone facility-location + capped (concave) session coverage, byte cost.
    // Fixed signed 32D projection for larger embeddings (packing geometry only).
    // Lazy density greedy; no unsupported 1-1/e claim for this knapsack variant.
    static BudgetSelection celf(const std::vector<SubmodularCandidate>& candidates,
        std::size_t budget,vector::NormalizedVectorCache& cache,double lambda=0,
        std::size_t protected_bytes=0);
    explicit BudgetRouter(BudgetRouterConfig config={});
    static BudgetFeatures features(const BudgetRequest& request);
    static BudgetSelection first_fit(const BudgetRequest& request, std::size_t budget);
    [[nodiscard]] BudgetSelection route(const BudgetRequest& request, double alpha,
                                        std::size_t hard_cap) const;
    // Convenience map of independent online decisions with caller-frozen parameters.
    [[nodiscard]] std::vector<BudgetSelection> route_all(const std::vector<BudgetRequest>& requests,
                                                         double alpha, std::size_t hard_cap) const;

   private:
    BudgetRouterConfig config_;
};
}
