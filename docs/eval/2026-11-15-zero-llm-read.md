# Query-local source payload cache: measured evaluation

Base: `3b2df83af1ac4c6e4fb1b37990e8a13abe3230d3` (origin/main at task start).
The candidate uses a query-local engram-to-payload/parsed-units cache, including misses.
It preserves the original per-clause validation and all vector, scoring, tie and rendering rules.
The cache expires at the end of each planner run; the regression test verifies erasure visibility between queries.

35 independently copied BEAM-1M libraries, 625 questions: all context bytes and ordered statement/source identities match main.
Maximum score/rrf difference: 0.0; strict content recall delta: zero.
Query vectors come from a copied read-only local embedding cache; a miss terminates before retrieval.
No HTTP/LLM adapter or upstream fallback is present in the benchmark.
The production prepare entry point is compared outside timing on RAM-only SQLite backups.

The preselected micro-cohort contains the first and middle question of each library (70 questions).
Cold means a new SQLite connection per question; shared OS page cache is not flushed.
Hot means one warm-up followed by three measured runs (210 samples).
Only Planner.run is timed. No outliers are removed; percentiles use linear interpolation.
Our build/test/profile processes were stopped before the sequential timed runs; other shared-WSL work can still cause scheduler noise.

| Mode | Samples main / candidate | p50 ms main / candidate | p95 ms main / candidate | mean ms main / candidate | p50 / p95 speedup |
|---|---:|---:|---:|---:|---:|
| cold | 70 / 70 | 355.492 / 94.487 | 522.734 / 135.897 | 372.867 / 93.976 | 3.762x / 3.847x |
| hot | 210 / 210 | 363.300 / 94.482 | 552.664 / 141.838 | 382.062 / 94.208 | 3.845x / 3.896x |

Build and run the cache-only harness as documented in `bench/zero_llm_read.md`.
Full raw measurements, 625-query byte comparisons, collection manifests, JUnit XML and RED/GREEN/build logs accompany the delivery report.
Full CTest, root pytest (exact full-node multiset across isolated local shards), and clients/python pytest passed before this documentation-only amendment.
