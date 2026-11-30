#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
namespace starling::neocortex {
enum class StakesDomain {Preference,Safety,Norm};
struct PersonaObservation {
 double value=0;std::uint64_t context=0;double social_pressure=0,reliability=1;
 bool emotional=false,high_stakes=false;StakesDomain domain=StakesDomain::Preference;
};
struct PersonaUpdate {bool core_promoted=false,context_local=false,fast_track=false,change_point=false;double change_probability=0,core_value=0,core_cause_probability=0;};
// Bounded 32-run Gaussian BOCPD, context-specific latent causes; no heap or LLM.
class LatentPersonaTracker {
public:
 LatentPersonaTracker();
 PersonaUpdate observe(const PersonaObservation& observation);
 [[nodiscard]] double core_mean() const {return core_mean_;}
 [[nodiscard]] std::size_t core_samples() const {return samples_;}
 [[nodiscard]] std::size_t archived_segments() const {return archived_;}
private:
 static constexpr std::size_t runs=32;
 std::array<double,runs> probability_{},mean_{},count_{};
 std::array<std::uint64_t,16> contexts_{};
 std::array<double,16> local_mean_{};
 std::size_t context_count_=0,samples_=0,archived_=0;
 double core_mean_=0;
};
}
