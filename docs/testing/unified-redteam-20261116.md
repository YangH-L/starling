# Unified kernel red-team verification — 2026-11-16

The requested baseline is `3b2df83af1ac4c6e4fb1b37990e8a13abe3230d3`.
Journeys and acceptance criteria came from the user request and the read-only
20261115 global audit (§2 P0-4/P0-1, §3 P1-1/P1-4).

## Guarantees and evidence

| Guarantee | RED evidence | GREEN evidence |
|---|---|---|
| Distinct subject modifiers cannot merge unrelated state slots | Standalone native reproducer: `modifier_guard=0` | Same reproducer: `modifier_guard=1`; `UnifiedState.SubjectModifiersCannotSilentlyChangeEntity` |
| State tags use the specified valid_to wire format | Same executable: `valid_to_tag=0` | `valid_to_tag=1`; `UnifiedState.StandardValidToTag` |
| Routing uses only one question and frozen caller parameters | Intended compile RED: missing route_all API | `UnifiedBudget.QueryIsIndependentOfFutureBatchAndHardCapIsHonored` |
| Planner releases both 30-source and 32000-byte truncation when opted in | New parameter contract | `PlannerSourceLane.OnlineRouterReleasesCandidateAndByteLimits` exercises real authorized source units and returns more than 30 |
| Gists are relevance-ranked and bounded by Top-K and a quarter budget | Intended compile RED: missing ranking/status API | `UnifiedGist.RelevanceTopKAndCompletionContract`; `RetrievalPlanner.GistTopKAndQuarterBudgetAreHardLimits` |
| Completion tags require non-negated original-source completion | Same intended status API RED | Positive, negated, merely planned and conflicting-status cases |
| Prepared vector cache preserves cosine and handles changed content | Intended compile RED: missing NormalizedVectorCache API | `VectorMath.PreparedCacheMatchesLegacyCosineAndBlobChangesInvalidateByContent` |
| Migration 0041 coexists with events migrations 0039/0040 | Whole-suite RED in outdated version fixtures | Updated fixtures undo 0041 physically before simulating older libraries |

Runtime RED was compiled with `g++-13 -std=c++20 -O1 -DSTARLING_M123_PURE_ONLY`
against the actual state_chain.cpp. Its two false values were observed before
editing the implementation. Compile RED checks reference the absent production
APIs; a missing include encountered during the first standalone setup was fixed
and is not counted as a valid RED.

Checkpoints are reachable on the task branch: state RED, state GREEN, causal/gist
contract RED, vector contract RED, and the kernel GREEN implementation commit.
No unrelated historical commit is counted as task TDD evidence.

## Coverage and whole-suite validation

The gcov-13 run instruments state_chain.cpp, budget_router.cpp, episode_gist.cpp
and vector_math.cpp; 66 native unit/integration cases pass. It covers 566/600
executable lines (94.33%): state 93.41%, budget 96.55%, gist 97.35%, vector math
89.47%. This is coverage of these four mechanism files, not a whole-repository
coverage claim. Planner integration is additionally exercised by CTest.

The final whole-suite results and exact commands, offline environment allowlist,
failure/recovery logs, JUnit reports, 625-query identity/score comparison, frozen
100-group exploratory audit and source-time derivation receipts are packaged in
`PR_统一合入与红队止血_20261116`. Test networking permits only loopback and Unix
sockets for mock servers. No paid-model evaluation is part of this change.

The 100-group state reference is a single source-grounded Codex annotation,
frozen before native predictions. It is not independently human-adjudicated.
Observed group precision is 2/2 and recall is 2/14. Mixed-group edge correctness
must not be inferred from that group metric. These observations did not drive
post-test rule changes.

Pre-normalized vectors live in a content-addressed bounded per-index cache.
Authorization, tenant/time/erasure filtering and payload validation still execute
for every query. Existing database embedding blobs are not rewritten. The read
control uses the same final kernel/query payload cache/compiler, replacing only
prepared cosine with legacy cosine and partial_sort with full sorting.
