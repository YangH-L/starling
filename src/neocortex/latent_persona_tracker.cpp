#include "starling/neocortex/latent_persona_tracker.hpp"
#include <algorithm>
#include <cmath>
#include <stdexcept>
namespace starling::neocortex {
LatentPersonaTracker::LatentPersonaTracker() {probability_[0]=1;}
PersonaUpdate LatentPersonaTracker::observe(const PersonaObservation& o) {
 if(!std::isfinite(o.value)||std::abs(o.value)>1||!std::isfinite(o.social_pressure)||o.social_pressure<0||o.social_pressure>1
    ||!std::isfinite(o.reliability)||o.reliability<0||o.reliability>1) throw std::invalid_argument("invalid persona observation");
 PersonaUpdate out;out.core_value=core_mean_;
 // Posterior over a global identity cause and a context-specific social cause.
 // Include a new-segment component in the global predictive, so an autonomous
 // real preference reversal can reach BOCPD instead of being trapped locally.
 auto gaussian=[](double value,double mean,double var) {const double d=value-mean;return std::exp(-.5*d*d/var)/std::sqrt(var);};
 const auto local_slot=static_cast<std::size_t>(o.context%local_mean_.size());
 const double autonomy=1-o.social_pressure;
 const double prior=std::clamp(.98*autonomy*autonomy*autonomy*autonomy*(o.emotional?.05:1),1e-9,1-1e-9);
 const double global_like=(samples_==0)?gaussian(o.value,0,1):.97*gaussian(o.value,core_mean_,.08)+.03*gaussian(o.value,0,1);
 const double local_like=gaussian(o.value,local_mean_[local_slot],.3);
 out.core_cause_probability=prior*global_like/(prior*global_like+(1-prior)*local_like);
 if(o.social_pressure>.25||o.emotional||o.reliability<.8||out.core_cause_probability<.5) {
  // Separate conditional latent cause. Repetition never increments core evidence.
  const auto slot=static_cast<std::size_t>(o.context%local_mean_.size());
  local_mean_[slot]+=.2*(o.value-local_mean_[slot]);out.context_local=true;return out;
 }
 out.fast_track=o.high_stakes&&(o.domain==StakesDomain::Safety||o.domain==StakesDomain::Norm)&&o.social_pressure<.1&&o.reliability>=.95;
 bool seen=false;for(std::size_t i=0;i<context_count_;++i) seen=seen||contexts_[i]==o.context;
 if(!seen&&context_count_<contexts_.size()) contexts_[context_count_++]=o.context;
 // Gaussian predictive likelihoods and an independent new-cause prior.
 constexpr double hazard=.03,variance=.04;
 auto likelihood=[](double value,double mean,double var) {const double d=value-mean;return std::exp(-.5*d*d/var)/std::sqrt(var);};
 std::array<double,runs> next{},means{},counts{};
 next[0]=hazard*likelihood(o.value,0,1);means[0]=o.value;counts[0]=1;
 for(std::size_t r=0;r+1<runs;++r) {
  next[r+1]=probability_[r]*(1-hazard)*likelihood(o.value,mean_[r],variance*(1+1/(count_[r]+1)));
  counts[r+1]=std::min(1000.0,count_[r]+o.reliability);
  means[r+1]=mean_[r]+o.reliability*(o.value-mean_[r])/counts[r+1];
 }
 // Last bin retains long stationary runs instead of dropping probability mass.
 next[runs-1]+=probability_[runs-1]*(1-hazard)*likelihood(o.value,mean_[runs-1],variance);
 double z=0;for(double p:next) z+=p;
 if(!(z>0)) {next.fill(0);next[0]=1;z=1;}
 for(auto& p:next) p/=z;
 out.change_probability=next[0];out.change_point=samples_>=3&&next[0]>.55;
 if(out.change_point) {++archived_;samples_=0;core_mean_=0;context_count_=1;contexts_[0]=o.context;}
 probability_=next;mean_=means;count_=counts;
 ++samples_;core_mean_+=(o.value-core_mean_)/static_cast<double>(samples_);
 out.core_promoted=out.fast_track||(samples_>=3&&context_count_>=2);
 out.core_value=core_mean_;return out;
}
}
