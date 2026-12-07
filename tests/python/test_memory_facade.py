"""P2.e Memory facade — open / remember(stub llm) / close。

Drives the public application surface end-to-end offline:
  Memory.open (local-store sqlite runtime)
  → remember(text): BusFacade.append_evidence(EngramInput) creates the engram,
    then _core.Extractor(conn, FakeLLMAdapter, prompt).run(...) extracts ≥1
    statement from a deterministic canned JSON array (no network).
  → close.

The canned JSON is a single-element array carrying the semantic core
(holder/holder_perspective/subject/predicate/object/modality/polarity/
nesting_depth). The orchestrator unconditionally stamps holder_id with the
run() caller's holder (Memory's agent "alice"); the JSON "holder" is advisory.
"""
import starling
from starling import _core

# Single-element JSON array (semantic core only). UPPERCASE enums match the
# real eval prompt; the parser lowercases them. object is a plain string;
# the canonical hash is computed C++-side.
CANNED_JSON = (
    '[{"holder":"alice","holder_perspective":"FIRST_PERSON",'
    '"subject":"cog-bob","predicate":"responsible_for","object":"auth",'
    '"modality":"BELIEVES","polarity":"POS","nesting_depth":0}]'
)


def test_open_remember_close(tmp_path):
    llm = starling.make_stub_llm(default_response=CANNED_JSON)
    mem = starling.Memory.open(str(tmp_path / "m.db"), agent="alice", llm=llm)
    res = mem.remember("Bob owns the auth module")
    assert res.outcome in ("accepted", "idempotent")
    assert len(res.statement_ids) >= 1
    mem.close()


def test_remember_result_accepts_native_diagnostics():
    result = starling.RememberResult(
        engram_ref="engram-1",
        outcome="accepted",
        extraction_failed=False,
        failure_category="",
        failure_detail="",
        catalog_version="claim-predicate-v3",
        source_preserved=True,
        structured_claims_persisted=True,
        accepted_by_predicate={"prefers": 1},
        rejected_by_predicate={},
    )
    assert result.catalog_version == "claim-predicate-v3"
    assert result.accepted_by_predicate == {"prefers": 1}


def test_remember_without_llm_raises(tmp_path):
    mem = starling.Memory.open(str(tmp_path / "m2.db"), agent="alice")  # no llm
    try:
        mem.remember("anything")
        assert False, "should raise"
    except RuntimeError:
        pass
    finally:
        mem.close()


def test_openai_adapter_constructs_into_extractor(tmp_path):
    # The production llm (OpenAIAdapter) must be acceptable to the Extractor ctor.
    # We only test CONSTRUCTION (no .run — that needs a real API key); a TypeError
    # here means the binding rejects the production adapter.
    import os
    from starling import runtime as _runtime
    os.environ.setdefault("OPENAI_API_KEY", "test-key")
    rt = _runtime._build_local_store_sqlite_runtime(tmp_path / "oa.db")
    rt.start()
    llm = starling.make_openai_llm()                 # OpenAIAdapter, constructs offline
    ext = _core.Extractor(rt.adapter.connection(), llm)   # must NOT raise TypeError
    assert ext is not None


def test_remember_dedupes_across_processes(tmp_path):
    """Regression: source_item_id must be content-derived (sha256), not Python
    hash(). hash() is randomized per process (PYTHONHASHSEED), so the same text
    remembered from a second process would miss the idempotency inbox and create
    a duplicate engram. Two subprocesses with different hash seeds pin this.
    """
    import os
    import subprocess
    import sys

    db = str(tmp_path / "xproc.db")
    script = tmp_path / "remember_once.py"
    script.write_text(
        "import sys\n"
        "import starling\n"
        f"CANNED = '{CANNED_JSON}'\n"
        "llm = starling.make_stub_llm(default_response=CANNED)\n"
        "mem = starling.Memory.open(sys.argv[1], agent='alice', llm=llm)\n"
        "print(mem.remember('Bob owns the auth module').outcome)\n"
        "mem.close()\n"
    )
    outcomes = []
    for seed in ("1", "2"):   # force different hash() randomization per process
        env = {**os.environ, "PYTHONHASHSEED": seed}
        p = subprocess.run([sys.executable, str(script), db],
                           capture_output=True, text=True, env=env, check=True)
        outcomes.append(p.stdout.strip().splitlines()[-1])
    assert outcomes[0] == "accepted"
    assert outcomes[1] == "idempotent", (
        "same text from a second process must dedupe via the content-derived key")


def test_recall_and_tick(tmp_path):
    llm = starling.make_stub_llm(default_response=CANNED_JSON)
    mem = starling.Memory.open(str(tmp_path / "m3.db"), agent="alice", llm=llm)
    mem.remember("Bob owns the auth module")
    stats = mem.tick()                       # embed + commitment tick
    assert stats.embedded >= 0
    hits = mem.recall("bob owns auth", mode="semantic", k=5)
    assert isinstance(hits, list)
    mem.close()


def test_observed_at_follows_now_not_wall_clock(tmp_path):
    import sqlite3
    llm = starling.make_stub_llm(default_response=CANNED_JSON)
    mem = starling.Memory.open(str(tmp_path / "m.db"), agent="alice", llm=llm)
    mem.remember("Bob owns the auth module", now="2026-01-01T00:00:07Z")
    with sqlite3.connect(str(tmp_path / "m.db")) as c:
        assert {r[0] for r in c.execute("SELECT observed_at FROM statements")} == {"2026-01-01T00:00:07Z"}
    mem.close()


def test_remember_control_bytes_fail_before_writing_and_cutoff_requires_bool(tmp_path):
    """P2 #1 & P3 #3: Memory.remember and DashboardEngine.remember reject interior control bytes before
    writing any engram or bus_events row, and use_holder_cutoff rejects string 'false'."""
    import sqlite3
    import pytest
    from starling.dashboard import DashboardConfig
    from starling.dashboard.engine import DashboardEngine

    llm = starling.make_stub_llm(default_response=CANNED_JSON)
    mem_db = str(tmp_path / "ctrl_mem.db")
    mem = starling.Memory.open(mem_db, agent="alice", llm=llm)
    try:
        for kwargs in (
            {"holder": "ali\x01ce"},
            {"interlocutor": "bo\x01b"},
            {"audience": ["alice", "bo\x01b"]},
        ):
            with pytest.raises((ValueError, RuntimeError)):
                mem.remember("secret payload", **kwargs)
        with sqlite3.connect(mem_db) as c:
            assert c.execute("SELECT COUNT(*) FROM engrams").fetchone()[0] == 0
            assert c.execute("SELECT COUNT(*) FROM bus_events").fetchone()[0] == 0

        for fn in (
            lambda: mem.query("Bob", use_holder_cutoff="false"),
            lambda: mem._core.resolve_source_units(["a" * 64], use_holder_cutoff="false"),
            lambda: mem._core.build_working_set("bob", use_holder_cutoff="false"),
            lambda: mem._core.nested_beliefs("bob", use_holder_cutoff="false"),
            lambda: mem._core.commitments(use_holder_cutoff="false"),
            lambda: mem._core.retain_source_turns("k", [], ["alice"], advance_holder_cutoff="false"),
            lambda: mem._core.retain_source_turns("k", [], ["alice"], legacy_v1_replay_only="false"),
        ):
            with pytest.raises(TypeError):
                fn()
    finally:
        mem.close()

    eng_db = tmp_path / "ctrl_eng.db"
    cfg = DashboardConfig(db_path=str(eng_db), agent="alice", token="")
    eng = DashboardEngine(cfg)
    eng.llm = llm
    try:
        for kwargs in (
            {"holder": "ali\x01ce"},
            {"interlocutor": "bo\x01b"},
            {"audience": ["alice", "bo\x01b"]},
        ):
            with pytest.raises((ValueError, RuntimeError)):
                eng.remember("secret payload", **kwargs)
        with sqlite3.connect(str(eng_db)) as c:
            assert c.execute("SELECT COUNT(*) FROM engrams").fetchone()[0] == 0
            assert c.execute("SELECT COUNT(*) FROM bus_events").fetchone()[0] == 0
    finally:
        eng.close()
