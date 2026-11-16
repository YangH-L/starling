# Cache-only planner microbenchmark

Build the configured repository with `cmake --build <build> --target starling_zero_llm_bench`.
Run `<build>/starling_zero_llm_bench questions.json embeddings.sqlite3 output.jsonl cold|hot|profile`.

The questions input is an array containing `key`, `question`, and `db` (an absolute path to an independently copied database).
The embedding cache is opened read-only and must contain `cache(k,response)`; keys are SHA-256 of compact UTF-8 JSON `["text-embedding-v4",1024,question]`.
There is no HTTP/LLM adapter or cache-miss fallback. All disk libraries are opened read-only.
Production converse_prepare equivalence is verified outside the timed region using RAM-only SQLite backup snapshots.

`cold` reopens SQLite for each query; OS page cache is not flushed. `hot` warms the same query once and reports three measured repetitions.
`profile` records one planner sample with SQLite PROFILE counters (coarse timing, not CPU-exclusive phase attribution).
Rendering and parsing outside active SQL statements remain in planner wall time; profile categories must not be interpreted as a complete CPU breakdown.
Each row contains full context bytes, identities, scores, and timings. Compare context bytes and ordered identities exactly; do not update reference output to make a mismatch pass.
