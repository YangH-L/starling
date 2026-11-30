#include "starling/neocortex/latent_persona_tracker.hpp"
#include <algorithm>
#include <cmath>
#include <stdexcept>
namespace starling::neocortex {
LatentPersonaTracker::LatentPersonaTracker() {
    probability_[0] = 1;
}
PersonaUpdate LatentPersonaTracker::observe(const PersonaObservation& observation) {
    if (!std::isfinite(observation.value) || std::abs(observation.value) > 1 ||
        !std::isfinite(observation.social_pressure) || observation.social_pressure < 0 ||
        observation.social_pressure > 1 || !std::isfinite(observation.reliability) ||
        observation.reliability < 0 || observation.reliability > 1) {
        throw std::invalid_argument("invalid persona observation");
    }
    PersonaUpdate out;
    out.core_value = core_mean_;
    // Posterior over a global identity cause and a context-specific social cause.
    // Include a new-segment component in the global predictive, so an autonomous
    // real preference reversal can reach BOCPD instead of being trapped locally.
    auto gaussian = [](double value, double mean, double var) {
        const double delta = value - mean;
        return std::exp(-.5 * delta * delta / var) / std::sqrt(var);
    };
    const auto local_slot = static_cast<std::size_t>(observation.context % local_mean_.size());
    const double autonomy = 1 - observation.social_pressure;
    const double prior = std::clamp(
        .98 * autonomy * autonomy * autonomy * autonomy * (observation.emotional ? .05 : 1), 1e-9,
        1 - 1e-9);
    const double global_like = (samples_ == 0)
                                   ? gaussian(observation.value, 0, 1)
                                   : .97 * gaussian(observation.value, core_mean_, .08) +
                                         .03 * gaussian(observation.value, 0, 1);
    const double local_like = gaussian(observation.value, local_mean_.at(local_slot), .3);
    out.core_cause_probability =
        prior * global_like / (prior * global_like + (1 - prior) * local_like);
    if (observation.social_pressure > .25 || observation.emotional ||
        observation.reliability < .8 || out.core_cause_probability < .5) {
        // Separate conditional latent cause. Repetition never increments core evidence.
        const auto slot = static_cast<std::size_t>(observation.context % local_mean_.size());
        local_mean_.at(slot) += .2 * (observation.value - local_mean_.at(slot));
        out.context_local = true;
        return out;
    }
    out.fast_track =
        observation.high_stakes &&
        (observation.domain == StakesDomain::Safety || observation.domain == StakesDomain::Norm) &&
        observation.social_pressure < .1 && observation.reliability >= .95;
    bool seen = false;
    for (std::size_t i = 0; i < context_count_; ++i) {
        seen = seen || contexts_.at(i) == observation.context;
    }
    if (!seen && context_count_ < contexts_.size()) {
        contexts_.at(context_count_++) = observation.context;
    }
    // Gaussian predictive likelihoods and an independent new-cause prior.
    constexpr double hazard = .03;
    constexpr double variance = .04;
    auto likelihood = [](double value, double mean, double var) {
        const double delta = value - mean;
        return std::exp(-.5 * delta * delta / var) / std::sqrt(var);
    };
    std::array<double, runs> next{};
    std::array<double, runs> means{};
    std::array<double, runs> counts{};
    next[0] = hazard * likelihood(observation.value, 0, 1);
    means[0] = observation.value;
    counts[0] = 1;
    for (std::size_t run_length = 0; run_length + 1 < runs; ++run_length) {
        next.at(run_length + 1) = probability_.at(run_length) * (1 - hazard) *
                                  likelihood(observation.value, mean_.at(run_length),
                                             variance * (1 + 1 / (count_.at(run_length) + 1)));
        counts.at(run_length + 1) =
            std::min(1000.0, count_.at(run_length) + observation.reliability);
        means.at(run_length + 1) =
            mean_.at(run_length) + observation.reliability *
                                       (observation.value - mean_.at(run_length)) /
                                       counts.at(run_length + 1);
    }
    // Last bin retains long stationary runs instead of dropping probability mass.
    next[runs - 1] += probability_[runs - 1] * (1 - hazard) *
                      likelihood(observation.value, mean_[runs - 1], variance);
    double normalizer = 0;
    for (double probability : next) {
        normalizer += probability;
    }
    if (!(normalizer > 0)) {
        next.fill(0);
        next[0] = 1;
        normalizer = 1;
    }
    for (auto& probability : next) {
        probability /= normalizer;
    }
    out.change_probability = next[0];
    out.change_point = samples_ >= 3 && next[0] > .55;
    if (out.change_point) {
        ++archived_;
        samples_ = 0;
        core_mean_ = 0;
        context_count_ = 1;
        contexts_[0] = observation.context;
    }
    probability_ = next;
    mean_ = means;
    count_ = counts;
    ++samples_;
    core_mean_ += (observation.value - core_mean_) / static_cast<double>(samples_);
    out.core_promoted = out.fast_track || (samples_ >= 3 && context_count_ >= 2);
    out.core_value = core_mean_;
    return out;
}
}  // namespace starling::neocortex
