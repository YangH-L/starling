
#include "starling/retrieval/budget_router.hpp"
#include "starling/retrieval/episode_gist.hpp"
int main() {
 using namespace starling::retrieval;
 auto r=BudgetRouter().route_all({},0,64000);
 auto g=rank_episode_gists({},"query",10);
 validate_episode_gist_status("[COMPLETED] task","not completed");
 return static_cast<int>(r.size()+g.size());
}
