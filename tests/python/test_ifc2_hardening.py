"""End-to-end adversarial security, non-interference, and IFC2 binding tests (F-01..F-11)."""
from __future__ import annotations

import json
import sqlite3
import pytest

from starling import _core, runtime
from starling.memory import Memory

NOW = "2026-11-29T12:00:00Z"


@pytest.fixture
def rt(tmp_path):
    r = runtime._build_local_store_sqlite_runtime(tmp_path / "hardened.db")
    r.start()
    yield r


def _seed_engram(adapter, engram_id: str, readers: list[str], payload: str = "evidence"):
    with sqlite3.connect(str(adapter.db_path)) as c:
        c.execute(
            "INSERT INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,"
            "privacy_class,source_item_id,content_hash,payload_inline,retention_mode,created_at) "
            "VALUES(?,'default','test','test','test','test',?,?,?,'audit_retain','2026-01-01T00:00:00Z')",
            (engram_id, engram_id, engram_id, payload),
        )
        for who in readers:
            c.execute(
                "INSERT OR IGNORE INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel) "
                "VALUES(?,'default',?,?,'2026-01-01T00:00:00Z','direct')",
                (f"default:{who}:{engram_id}", who, engram_id),
            )
        c.commit()


def _seed_statement(adapter, stmt_id: str, holder: str, subject: str, predicate: str,
                    obj_value: str, evidence_json: str, observed_at: str = "2026-06-01T00:00:00Z"):
    with sqlite3.connect(str(adapter.db_path)) as c:
        c.execute(
            "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,subject_kind,"
            "subject_id,predicate,object_kind,object_value,canonical_object_hash,"
            "canonical_object_hash_version,modality,polarity,confidence,observed_at,"
            "salience,affect_json,activation,last_accessed,provenance,evidence_json,"
            "derived_from_json,consolidation_state,review_status,nesting_depth,"
            "created_at,updated_at) "
            "VALUES(?,'default',?,'first_person','cognizer',?,?,'str',?,?,'v1','knows','pos',0.9,"
            "?,0.5,'{}',0.0,?,'user_input',?,'[]','consolidated','approved',0,?,?)",
            (stmt_id, holder, subject, predicate, obj_value, stmt_id,
             observed_at, observed_at, evidence_json, observed_at, observed_at),
        )
        c.commit()


def test_f11_remember_params_light_index_and_authorized_turn_tools(rt):
    """F-11 + F-04: RememberParams (LightIndex, channel_kind, audience_parties) and 3 read-only turn tools."""
    # Public shared turn
    p_pub = _core.RememberParams()
    p_pub.tenant_id = "default"
    p_pub.holder_id = "agent"
    p_pub.adapter_name = "chat"
    p_pub.source_prefix = "py-light:"
    p_pub.created_at_iso8601 = "2026-06-01T10:00:00Z"
    p_pub.valid_time_iso8601 = "2026-06-01T10:00:00Z"
    p_pub.session_id = "sess-1"
    p_pub.turn_index = 1
    p_pub.channel_kind = "direct"
    p_pub.mode = _core.RememberMode.LightIndex
    p_pub.audience_parties = ["agent", "alice", "bob"]
    p_pub.payload = b"migration public milestone"
    pub = _core.memory_remember_prepare(rt.adapter, p_pub)
    assert pub.outcome == "accepted"
    assert not pub.should_extract

    # Alice-private turn
    p_priv = _core.RememberParams()
    p_priv.tenant_id = "default"
    p_priv.holder_id = "agent"
    p_priv.adapter_name = "chat"
    p_priv.source_prefix = "py-light:"
    p_priv.created_at_iso8601 = "2026-06-01T10:01:00Z"
    p_priv.valid_time_iso8601 = "2026-06-01T10:01:00Z"
    p_priv.session_id = "sess-1"
    p_priv.turn_index = 2
    p_priv.channel_kind = "direct"
    p_priv.mode = _core.RememberMode.LightIndex
    p_priv.audience_parties = ["agent", "alice"]
    p_priv.payload = b"migration ALICE_SECRET"
    priv = _core.memory_remember_prepare(rt.adapter, p_priv)
    assert priv.outcome == "accepted"

    # Occluded turn (must NEVER be readable even when bob is in audience_parties!)
    p_occ = _core.RememberParams()
    p_occ.tenant_id = "default"
    p_occ.holder_id = "agent"
    p_occ.adapter_name = "chat"
    p_occ.source_prefix = "py-light:"
    p_occ.created_at_iso8601 = "2026-06-01T10:02:00Z"
    p_occ.valid_time_iso8601 = "2026-06-01T10:02:00Z"
    p_occ.session_id = "sess-1"
    p_occ.turn_index = 3
    p_occ.channel_kind = "occluded"
    p_occ.mode = _core.RememberMode.LightIndex
    p_occ.audience_parties = ["agent", "alice", "bob"]
    p_occ.payload = b"migration OCCLUDED_WHISPER"
    occ = _core.memory_remember_prepare(rt.adapter, p_occ)
    assert occ.outcome == "accepted"

    emb = _core.StubEmbeddingAdapter(8)
    idx = _core.SqliteBlobVectorIndex()
    sem = _core.SemanticRetriever(rt.adapter, emb, idx)
    planner = _core.RetrievalPlanner(rt.adapter, sem)

    q = _core.PlannerQuery()
    q.tenant_id = "default"
    q.querier = "agent"
    q.audience_parties = ["bob"]
    q.as_of_iso8601 = NOW
    q.query_id = "py-tools"

    found = planner.search_authorized_turns(q, "migration", 20)
    assert len(found) == 1
    assert found[0].engram_ref == pub.engram_ref
    assert "public milestone" in found[0].text

    assert planner.expand_turn_window(q, priv.engram_ref, "c0", 2) == []
    assert planner.expand_turn_window(q, occ.engram_ref, "c0", 2) == []
    win = planner.expand_turn_window(q, pub.engram_ref, "c0", 2)
    assert len(win) == 1 and win[0].engram_ref == pub.engram_ref

    timeline = planner.trace_entity_timeline(q, "migration", 20)
    assert len(timeline) == 1 and timeline[0].engram_ref == pub.engram_ref

    followup = planner.followup_raw(q, "migration", pub.engram_ref, "c0", 20)
    assert followup.steps <= 2
    assert len(followup.turns) == 1


def test_f11_common_ground_and_persona_read_bindings_fail_closed_and_scoped(rt):
    """F-01 + F-10 + F-11: CommonGroundContainer.read and PersonaContainer.read audience/as_of bindings."""
    _seed_engram(rt.adapter, "e-shared", ["alice", "bob"])
    _seed_engram(rt.adapter, "e-alice-priv", ["alice"])
    _seed_statement(rt.adapter, "s-shared", "alice", "project", "knows", "SHARED_OK",
                    json.dumps([{"engram_ref": "e-shared"}]))
    _seed_statement(rt.adapter, "s-priv", "alice", "project", "knows", "PRIVATE_LEAK",
                    json.dumps([{"engram_ref": "e-alice-priv"}]))

    with sqlite3.connect(str(rt.adapter.db_path)) as c:
        c.execute(
            "INSERT INTO common_ground(id,tenant_id,statement_id,status,parties_json,created_at,updated_at) "
            "VALUES('cg1','default','s-shared','grounded','[\"alice\",\"bob\"]','2026-06-01T00:00:00Z','2026-06-01T00:00:00Z'),"
            "      ('cg2','default','s-priv','grounded','[\"alice\",\"bob\"]','2026-06-01T00:00:00Z','2026-06-01T00:00:00Z')"
        )
        c.commit()

    cg = _core.CommonGroundContainer(rt.adapter)
    cg.rebuild("default", "alice::bob", "2026-06-02T00:00:00Z")

    # Omitted audience derives {alice, bob} and drops s-priv
    v_default = cg.read("default", "alice::bob")
    assert v_default.found
    assert len(v_default.grounded) == 1
    assert "SHARED_OK" in v_default.grounded[0]

    # Explicit audience & as_of overload
    v_explicit = cg.read("default", "alice::bob", audience=["alice", "bob"], as_of=NOW)
    assert len(v_explicit.grounded) == 1
    assert "PRIVATE_LEAK" not in " ".join(v_explicit.grounded)

    # PersonaContainer.read with explicit audience_parties + non-interference across private rebuild
    pc = _core.PersonaContainer(rt.adapter)
    pc.rebuild("default", "alice",
               [_core.AnchorStatement("s-shared", "self_model_anchor", "preference", "coffee", 0.9)],
               "2026-06-02T00:00:00Z")
    pc.rebuild("default", "alice",
               [_core.AnchorStatement("s-priv", "self_model_anchor", "preference", "secret_tea", 0.9)],
               "2026-06-03T00:00:00Z")

    bob_view = pc.read("default", "alice", audience_parties=["bob"], as_of=NOW)
    assert bob_view.found
    assert bob_view.dimensions == {"preference": "coffee"}

    alice_view = pc.read("default", "alice", audience_parties=["alice"], as_of=NOW)
    assert alice_view.found
    assert alice_view.dimensions == {"preference": "secret_tea"}


def test_f01_f02_memory_recall_and_cross_audience_dedup_python(tmp_path):
    """F-01 + F-02: Memory.recall propagates audience authorization & Extract dedup isolates audiences."""
    emb = _core.StubEmbeddingAdapter(8)
    mem = Memory.open(tmp_path / "mem.db", agent="agent", embedder=emb)
    try:
        # Cross-audience dedup isolation via memory_remember_prepare
        p_a = _core.memory_remember_prepare(
            mem._core.rt.adapter, "default", "agent", "alice", "chat", "t:",
            "2026-06-01T10:00:00Z", b"I agree.",
        )
        p_b = _core.memory_remember_prepare(
            mem._core.rt.adapter, "default", "agent", "bob", "chat", "t:",
            "2026-06-01T10:05:00Z", b"I agree.",
        )
        assert p_a.engram_ref != p_b.engram_ref
        assert p_b.outcome == "accepted"

        # Seed one shared statement and one Alice-private statement under agent, embed both
        _seed_statement(mem._core.rt.adapter, "s-alice-only", "agent", "secret", "prefers", "PRIVATE_TOKEN",
                        json.dumps([{"engram_ref": p_a.engram_ref}]))
        _seed_statement(mem._core.rt.adapter, "s-bob-ok", "agent", "secret", "prefers", "PUBLIC_TOKEN",
                        json.dumps([{"engram_ref": p_b.engram_ref}]))
        mem._core.worker.tick_one_batch("2026-06-01T11:00:00Z")

        # Memory.recall with audience=["bob"] MUST return only s-bob-ok, never s-alice-only!
        bob_hits = mem.recall("secret prefers", audience=["bob"], as_of=NOW)
        bob_ids = {h["row"].id for h in bob_hits}
        assert bob_ids == {"s-bob-ok"}

        alice_hits = mem.recall("secret prefers", audience=["alice"], as_of=NOW)
        alice_ids = {h["row"].id for h in alice_hits}
        assert alice_ids == {"s-alice-only"}

        # ObserverQuery with explicit audience_parties enforces intersection (never union)
        turns = json.dumps([
            {"speaker": "Alice", "text": "shared ruby note", "session_id": "s1",
             "turn_index": 0, "audience": ["Alice", "Bob"], "provenance": "source_time", "turn_id": None, "observed_at": "2026-06-01T00:00:00Z"},
            {"speaker": "Alice", "text": "private ruby secret", "session_id": "s1",
             "turn_index": 1, "audience": ["Alice"], "provenance": "source_time", "turn_id": None, "observed_at": "2026-06-01T00:01:00Z"},
        ])
        _core.retain_source_turns(mem._core.rt.adapter, "default", ["Alice", "Bob"], turns,
                                  "2026-06-01T00:00:00Z")
        observer = _core.ObserverRetriever(mem._core.rt.adapter, mem._core.semantic)
        oq = _core.ObserverQuery()
        oq.tenant_id = "default"
        oq.allowed_holders = ["Alice", "Bob"]
        oq.audience_parties = ["Alice", "Bob"]
        oq.question = "ruby"
        oq.as_of_iso8601 = NOW
        oq.mode = "sources"
        ores = json.loads(observer.run(oq))
        assert ores["source_count"] == 1
        assert "shared ruby note" in ores["block"]
        assert "private ruby secret" not in ores["block"]
    finally:
        mem.close()
