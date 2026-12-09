"""M5 Task 5: Starling pybind11 bindings, _memory_core.py, DashboardEngine, and RegistryDb.source_units.

Offline deterministic suite (StubEmbeddingAdapter + FakeLLMAdapter, zero network calls).
"""
from __future__ import annotations

import dataclasses
import re
import sqlite3

import pytest

import starling
from starling import _core
from starling._memory_core import LLMNotConfigured
from starling.dashboard.config import DashboardConfig
from starling.dashboard.engine import DashboardEngine, WorldContext
from starling.dashboard.world_manager import WorldPool

_BELIEF_JSON = (
    '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
    '"subject":"launch","predicate":"status","object":"on track",'
    '"modality":"BELIEVES","polarity":"POS","nesting_depth":0}]'
)

_LIKE_JSON = (
    '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
    '"subject":"carol","predicate":"prefers","object":"espresso",'
    '"modality":"BELIEVES","polarity":"POS","nesting_depth":0}]'
)

_COMMIT_JSON = (
    '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
    '"subject":"self","predicate":"owes","object":"deliver launch report",'
    '"modality":"COMMITS","polarity":"POS","nesting_depth":0}]'
)

_SECRET_COMMIT_JSON = (
    '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
    '"subject":"self","predicate":"owes","object":"secret 100% plan",'
    '"modality":"COMMITS","polarity":"POS","nesting_depth":0}]'
)


def _ctx(tmp_path, *, name="w1", source_lane=None, settings_extra=None, read_only=False) -> WorldContext:
    settings_in = {"source_lane": source_lane or {"enabled": False}}
    if settings_extra:
        settings_in.update(settings_extra)
    return WorldContext(
        name=name,
        dir_id=name,
        db_path=str(tmp_path / f"{name}.db"),
        tenant=name,
        agent="self",
        settings=_core.world_effective_settings(settings_in),
        ingest_spool_dir=str(tmp_path / "spool" / name),
        is_default=False,
        read_only=read_only,
    )


def test_engine_shared_source_without_extraction(tmp_path, monkeypatch):
    lane = {
        "enabled": True,
        "tau_source": 0.4,
        "model": "stub",
        "dim": 8,
        "k_source": 10,
        "chunk_byte_budget": 16000,
    }
    eng = DashboardEngine(
        _ctx(tmp_path, name="w-src", source_lane=lane, settings_extra={"extraction": None}),
        {},
    )
    try:
        assert eng.llm is None
        assert eng.source_lane_status() == {
            "configured": True,
            "active": True,
            "inactive_reason": "",
        }
        commits = []
        eng.on_commit = lambda: commits.append(1)

        with pytest.raises(LLMNotConfigured):
            eng.remember_event("k-llm", "alice: owns auth", holder="alice", interlocutor="bob")
        assert eng.next_seq() == 0

        turns = [
            {
                "speaker": "alice",
                "text": "The deployment key rotates at midnight tonight.",
                "session_id": "s1",
                "turn_index": 0,
                "audience": ["alice", "bob"],
                "observed_at": "2026-06-01T00:00:01Z",
            },
            {
                "speaker": "carol",
                "text": "Secret vault passphrase is tangerine.",
                "session_id": "s1",
                "turn_index": 1,
                "audience": ["bob", "carol"],
                "observed_at": "",
            },
        ]
        r1 = eng.retain_source_turns("src-evt-1", turns, ["alice", "bob", "carol"])
        assert r1["outcome"] == "accepted"
        assert len(r1["engram_refs"]) == 2
        assert len(r1["unit_content_ids"]) == 2
        assert all(re.fullmatch(r"[0-9a-f]{64}", cid) for cid in r1["unit_content_ids"])
        assert r1["turns"] == 2
        assert len(commits) == 1

        # Exact replay -> idempotent, zero duplicate commit notification.
        r2 = eng.retain_source_turns("src-evt-1", turns, ["alice", "bob", "carol"])
        assert r2["outcome"] == "idempotent"
        assert r2["unit_content_ids"] == r1["unit_content_ids"]
        assert len(commits) == 1

        # Same key, altered payload -> EventConflict.
        with pytest.raises(_core.EventConflict):
            eng.retain_source_turns(
                "src-evt-1",
                [{**turns[0], "text": "Tampered text"}],
                ["alice", "bob"],
            )

        # v4 allow_observer_only support.
        obs_turns = [
            {
                "speaker": "moderator",
                "text": "System notice only for Alice.",
                "session_id": "s2",
                "turn_index": 0,
                "audience": ["alice"],
                "observed_at": "",
            }
        ]
        with pytest.raises(ValueError, match="allowed_holders"):
            eng.retain_source_turns("obs-scope", turns, ["alice"], allow_observer_only=False)
        with pytest.raises(ValueError, match="speaker must be listed in audience"):
            eng.retain_source_turns("obs-bad", obs_turns, ["alice"], allow_observer_only=False)
        obs_ok = eng.retain_source_turns("obs-ok", obs_turns, ["alice"], allow_observer_only=True)
        assert obs_ok["outcome"] == "accepted"
        assert len(commits) == 2

        # embed_pending runs without extraction LLM, returns source counts, and notifies on source_embedded > 0.
        stats = eng.embed_pending("2026-06-01T00:01:00Z")
        assert stats["embedded"] == 0 and stats["failed"] == 0
        assert stats["source_embedded"] == 3 and stats["source_failed"] == 0
        assert len(commits) == 3

        # tick also runs cleanly without extraction LLM when source_lane is active.
        tick_stats = eng.tick("2026-06-01T00:01:30Z")
        assert isinstance(tick_stats, dict) and "embedded" in tick_stats

        cid_pub, cid_priv = r1["unit_content_ids"][0], r1["unit_content_ids"][1]
        cid_obs = obs_ok["unit_content_ids"][0]

        res_alice = eng.resolve_source_units(
            [cid_pub, cid_pub[:12], cid_priv],
            holder="alice",
            as_of="2026-06-02T00:00:00Z",
        )
        assert res_alice["units"][cid_pub]["text"] == "The deployment key rotates at midnight tonight."
        assert res_alice["units"][cid_pub[:12]]["content_id"] == cid_pub
        assert res_alice["units"][cid_priv] == "missing"

        res_bob = eng.resolve_source_units(
            [cid_priv],
            holder="bob",
            as_of="2026-06-02T00:00:00Z",
        )
        assert res_bob["units"][cid_priv]["text"] == "Secret vault passphrase is tangerine."
        assert res_bob["units"][cid_priv]["provenance"] == "ingest_clock"

        # plan_query threads explicit querier=holder (not self.agent) and includes content_id on source_results.
        pq_alice = eng.plan_query(
            "The deployment key rotates at midnight tonight.",
            holder="alice",
            intent="FACT_LOOKUP",
            as_of="2026-06-02T00:00:00Z",
        )
        alice_cids = {item["content_id"] for item in pq_alice["source_results"]}
        assert cid_pub in alice_cids
        assert cid_priv not in alice_cids

        pq_alice_secret = eng.plan_query(
            "Secret vault passphrase is tangerine.",
            holder="alice",
            intent="FACT_LOOKUP",
            as_of="2026-06-02T00:00:00Z",
        )
        assert cid_priv not in {item["content_id"] for item in pq_alice_secret["source_results"]}

        pq_bob = eng.plan_query(
            "Secret vault passphrase is tangerine.",
            holder="bob",
            intent="FACT_LOOKUP",
            as_of="2026-06-02T00:00:00Z",
        )
        assert cid_priv in {item["content_id"] for item in pq_bob["source_results"]}

        # Ambiguous 12-hex prefix check: force cid_obs to share cid_pub[:12].
        with sqlite3.connect(eng._db_path) as conn:
            conn.execute("PRAGMA busy_timeout = 5000")
            conn.execute(
                "UPDATE source_unit_meta SET content_id = ? WHERE content_id = ?",
                (cid_pub[:12] + ("0" * 52), cid_obs),
            )
        with pytest.raises(ValueError, match="ambiguous_source_prefix"):
            eng.resolve_source_units([cid_pub[:12]], holder="alice", as_of="2026-06-02T00:00:00Z")

        # RecallDegradedError is unified across C++ _core and Python starling.
        assert starling.RecallDegradedError is _core.RecallDegradedError
        assert issubclass(_core.RecallDegradedError, RuntimeError)
        monkeypatch.setenv("OPENAI_API_KEY", "test-key")
        eng._core.set_embedder(
            starling.make_openai_embedder(
                model="stub",
                dim=8,
                timeout_ms=10,
                base_url="unsupported-starling-test://invalid",
            )
        )
        with pytest.raises(starling.RecallDegradedError):
            eng.plan_query("anything", holder="alice", strict=True, as_of="2026-06-02T00:00:00Z")
        non_strict = eng.plan_query(
            "anything", holder="alice", strict=False, as_of="2026-06-02T00:00:00Z"
        )
        assert non_strict["source_results"] == []
    finally:
        eng.close()


def test_plan_query_filter_source_by_tau_and_statement_ids(tmp_path):
    # High tau_source (0.9999) verifies filter_source_by_tau drops sub-threshold hits.
    lane = {
        "enabled": True,
        "tau_source": 0.9999,
        "model": "stub",
        "dim": 8,
        "k_source": 10,
        "chunk_byte_budget": 16000,
    }
    eng = DashboardEngine(_ctx(tmp_path, name="w-tau", source_lane=lane), {})
    fake = _core.FakeLLMAdapter()
    fake.set_default_response(_BELIEF_JSON, True, "")
    eng.llm = fake
    try:
        eng.retain_source_turns(
            "tau-1",
            [{
                "speaker": "alice",
                "text": "Quarterly budget review happens Thursday.",
                "session_id": "s1",
                "turn_index": 0,
                "audience": ["alice"],
                "observed_at": "2026-06-01T00:00:01Z",
            }],
            ["alice"],
        )
        eng.remember_event("stmt-1", "launch status on track", holder="alice", interlocutor="bob")
        eng.embed_pending("2026-06-01T00:01:00Z")

        # Query matches the statement exactly (keeping the planner non-abstained across
        # std::hash implementations), while the unrelated source text has similarity < 0.9999
        # and is dropped when filter_source_by_tau=True but retained when False.
        filtered = eng.plan_query(
            "launch status on track",
            holder="alice",
            as_of="2026-06-02T00:00:00Z",
            include_volatile=True,
            filter_source_by_tau=True,
        )
        assert filtered["source_results"] == []

        unfiltered = eng.plan_query(
            "launch status on track",
            holder="alice",
            as_of="2026-06-02T00:00:00Z",
            include_volatile=True,
            filter_source_by_tau=False,
        )
        assert len(unfiltered["source_results"]) == 1

        # Statement entries include statement_id and 64-hex content_id.
        st_res = eng.plan_query(
            "launch status on track",
            holder="alice",
            as_of="2026-06-02T00:00:00Z",
            include_volatile=True,
        )
        assert st_res["results"]
        hit = st_res["results"][0]
        assert hit["kind"] == "statement"
        assert hit["statement_id"]
        assert re.fullmatch(r"[0-9a-f]{64}", hit["content_id"])
    finally:
        eng.close()


def test_engine_working_set_nested_beliefs_and_commitments(tmp_path):
    eng = DashboardEngine(_ctx(tmp_path, name="w-social"), {})
    fake = _core.FakeLLMAdapter()
    eng.llm = fake
    try:
        # Absent kind='self' cognizer MUST NOT receive second-order beliefs.
        with sqlite3.connect(eng._db_path) as conn:
            conn.execute("PRAGMA busy_timeout = 5000")
            conn.execute(
                "INSERT INTO cognizers(id,tenant_id,kind,canonical_name,"
                "canonical_name_normalized,external_id,created_at,last_seen_at) "
                "VALUES('dave','w-social','self','Dave','dave','','2026-01-01T00:00:00Z','2026-01-01T00:00:00Z')"
            )

        # 3-party public vs 2-party private utterances -> nested_beliefs with include_volatile=True.
        fake.set_default_response(_BELIEF_JSON, True, "")
        r_pub = eng.remember_event(
            "k-pub",
            "alice: launch status is on track",
            holder="alice",
            interlocutor="bob",
            audience=["alice", "bob", "carol"],
        )
        r_priv = eng.remember_event(
            "k-priv",
            "alice: launch status is secret",
            holder="alice",
            interlocutor="bob",
            audience=["alice", "bob"],
        )
        assert r_pub["outcome"] == "accepted" and r_priv["outcome"] == "accepted"

        nb_carol = eng.nested_beliefs(
            "alice", holder="carol", as_of="2026-06-02T00:00:00Z", include_volatile=True
        )
        assert len(nb_carol) == 1
        assert nb_carol[0]["outer"]["holder_id"] == "carol"
        assert nb_carol[0]["outer"]["subject_id"] == "alice"
        assert nb_carol[0]["inner"]["id"] == r_pub["statement_ids"][0]
        assert len(nb_carol[0]["chain"]) >= 1
        assert re.fullmatch(r"[0-9a-f]{64}", nb_carol[0]["content_id"])

        nb_bob = eng.nested_beliefs(
            "alice", holder="bob", as_of="2026-06-02T00:00:00Z", include_volatile=True
        )
        assert len(nb_bob) == 2

        nb_dave = eng.nested_beliefs(
            "alice", holder="dave", as_of="2026-06-02T00:00:00Z", include_volatile=True
        )
        assert nb_dave == []
        assert (
            eng.nested_beliefs(
                "alice", holder="carol", as_of="2026-06-02T00:00:00Z", include_volatile=False
            )
            == []
        )

        # Working set: strict_holder_scope=True + include_volatile=True + ## About <interlocutor>, zero leak from dave.
        fake.set_default_response(_LIKE_JSON, True, "")
        eng.remember_event(
            "k-bob-like",
            "carol prefers espresso",
            holder="bob",
            interlocutor="carol",
            audience=["bob", "carol"],
        )
        fake.set_default_response(_SECRET_COMMIT_JSON, True, "")
        eng.remember_event(
            "k-dave-secret",
            "dave owes secret 100% plan",
            holder="dave",
            interlocutor="eve",
            audience=["dave", "eve"],
        )
        eng.embed_pending("2026-06-01T00:05:00Z")

        ws = eng.working_set(
            "carol",
            holder="bob",
            goal="espresso",
            include_volatile=True,
            strict_holder_scope=True,
        )
        assert "## About carol" in ws["render"]
        persona_blocks = [b for b in ws["blocks"] if b["label"] == "persona"]
        assert persona_blocks and persona_blocks[0]["title"] == "## About carol"
        assert "espresso" in ws["render"]
        assert "secret 100% plan" not in ws["render"]

        # Verify _core.WorkingSetParams + _core.build_working_set directly.
        wsp = _core.WorkingSetParams()
        wsp.tenant_id = "w-social"
        wsp.agent_id = "bob"
        wsp.interlocutor = "carol"
        wsp.goal = "espresso"
        wsp.include_volatile = True
        wsp.strict_holder_scope = True
        cb = _core.build_working_set(eng._rt.adapter, eng._core.semantic, wsp)
        assert any(b.label == "persona" and b.title == "## About carol" for b in cb.blocks)

        # Commitments via who_committed_visible: perspective isolation + LIKE escaping + include_volatile.
        # Use a dedicated engine so online replay (kOnlineTrigger=3, +2 per remember_event)
        # has not yet promoted the fresh volatile commitment before checking include_volatile=False.
        eng_cm = DashboardEngine(_ctx(tmp_path, name="w-commit"), {})
        fake_cm = _core.FakeLLMAdapter()
        eng_cm.llm = fake_cm
        try:
            fake_cm.set_default_response(_COMMIT_JSON, True, "")
            c_pub = eng_cm.remember_event(
                "k-cm-alice",
                "alice owes deliver launch report",
                holder="alice",
                interlocutor="bob",
                audience=["alice", "bob"],
            )
            _core.CommitmentEngine(eng_cm._rt.adapter).create_from_statement(
                c_pub["statement_ids"][0], "w-commit", "2026-06-02T00:00:00Z", "2026-06-01T00:00:00Z"
            )

            alice_cm = eng_cm.commitments(holder="alice", about="deliver", as_of="2026-06-01T12:00:00Z")
            assert len(alice_cm) == 1
            assert alice_cm[0]["stmt"]["consolidation_state"] == "volatile"
            assert alice_cm[0]["stmt"]["object_value"] == "deliver launch report"
            assert alice_cm[0]["state"] == "ACTIVE"
            assert re.fullmatch(r"[0-9a-f]{64}", alice_cm[0]["content_id"])
            assert (
                eng_cm.commitments(
                    holder="alice", about="deliver", as_of="2026-06-01T12:00:00Z", include_volatile=False
                )
                == []
            )

            bob_cm = eng_cm.commitments(holder="bob", about="deliver", as_of="2026-06-01T12:00:00Z")
            assert len(bob_cm) == 1

            carol_cm = eng_cm.commitments(holder="carol", about="", as_of="2026-06-01T12:00:00Z")
            assert carol_cm == []

            # LIKE wildcard '%' must be escaped so literal '%' doesn't match 'deliver launch report'.
            assert eng_cm.commitments(holder="alice", about="%", as_of="2026-06-01T12:00:00Z") == []

            # Private commitment containing literal '100%' visible only to dave/eve, never alice.
            fake_cm.set_default_response(_SECRET_COMMIT_JSON, True, "")
            c_dave = eng_cm.remember_event(
                "k-cm-dave",
                "dave owes secret 100% plan",
                holder="dave",
                interlocutor="eve",
                audience=["dave", "eve"],
            )
            _core.CommitmentEngine(eng_cm._rt.adapter).create_from_statement(
                c_dave["statement_ids"][0], "w-commit", "2026-06-02T00:00:00Z", "2026-06-01T00:00:00Z"
            )
            assert len(eng_cm.commitments(holder="dave", about="100%", as_of="2026-06-01T12:00:00Z")) == 1
            assert eng_cm.commitments(holder="alice", about="100%", as_of="2026-06-01T12:00:00Z") == []
        finally:
            eng_cm.close()
    finally:
        eng.close()


def test_registry_source_units_persisted_for_open_and_closed_worlds(tmp_path, monkeypatch):
    cfg = DashboardConfig(
        db_path=str(tmp_path / "dashboard.db"),
        token="",
        tick_interval_s=0.0,
        source_lane_enabled=True,
        source_lane_tau_source=0.4,
        source_lane_model="stub",
        source_lane_dim=8,
        ingest_spool_path=str(tmp_path / "spool"),
    )
    reg = _core.WorldRegistry.open(str(tmp_path), cfg.db_path, cfg.tenant)
    pool = WorldPool(reg, cfg, clock=lambda: "2026-06-01T00:00:00Z")
    pool.sync_default_settings()
    try:
        pool.create_world("w-src", "")
        with pool.lease("w-src") as eng:
            eng.retain_source_turns(
                "evt-1",
                [
                    {
                        "speaker": "alice",
                        "text": "Turn one",
                        "session_id": "s1",
                        "turn_index": 0,
                        "audience": ["alice", "bob"],
                        "observed_at": "2026-06-01T00:00:01Z",
                    },
                    {
                        "speaker": "bob",
                        "text": "Turn two",
                        "session_id": "s1",
                        "turn_index": 1,
                        "audience": ["alice", "bob"],
                        "observed_at": "2026-06-01T00:00:02Z",
                    },
                ],
                ["alice", "bob"],
            )
            eng = None
        assert pool.live_stats("w-src")["source_units"] == 2
        assert reg.get("w-src")["source_units"] == 0  # not flushed until close/refresh

        pool.close_world("w-src")
        assert pool.live_stats("w-src") is None
        assert reg.get("w-src")["source_units"] == 2

        # list_worlds on closed world uses RegistryDb cache without opening closed DB files.
        opened = []
        real_world_stats = _core.world_stats

        def spy_stats(db_path, tenant, *, frozen=False):
            opened.append(tenant)
            return real_world_stats(db_path, tenant, frozen=frozen)

        monkeypatch.setattr(_core, "world_stats", spy_stats)
        listed = {w["name"]: w for w in pool.list_worlds()["worlds"]}
        assert opened == []
        assert listed["w-src"]["source_units"] == 2

        monkeypatch.setattr(_core, "world_stats", real_world_stats)
        forked = pool.fork_world("w-src", "w-fork")
        assert forked["world"]["source_units"] == 2
        assert reg.get("w-fork")["source_units"] == 2
    finally:
        pool.close_all()


def test_read_only_engine_guards(tmp_path):
    lane = {
        "enabled": True,
        "tau_source": 0.4,
        "model": "stub",
        "dim": 8,
        "k_source": 10,
        "chunk_byte_budget": 16000,
    }
    DashboardEngine(_ctx(tmp_path, name="w-ro", source_lane=lane), {}).close()
    eng = DashboardEngine(_ctx(tmp_path, name="w-ro", source_lane=lane, read_only=True), {})
    try:
        with pytest.raises(_core.WorldStoreError) as err:
            eng.retain_source_turns(
                "k1",
                [{
                    "speaker": "alice",
                    "text": "hello",
                    "session_id": "s1",
                    "turn_index": 0,
                    "audience": ["alice"],
                    "observed_at": "",
                }],
                ["alice"],
            )
        assert _core.world_store_error_code(err.value) == "world_read_only"

        assert eng.resolve_source_units(["a" * 64], holder="alice")["units"] == {"a" * 64: "missing"}
        assert eng.plan_query("hello", holder="alice")["source_results"] == []
        assert "render" in eng.working_set("bob", holder="alice")
        assert eng.nested_beliefs("bob", holder="alice") == []
        assert eng.commitments(holder="alice") == []
    finally:
        eng.close()


def test_planner_statement_polarity_and_strict_calibration_mismatch(tmp_path):
    """P1 #11 & P2 #1: planner DTO carries polarity/modality/confidence; calibrated mismatch raises RecallDegradedError on strict=True."""
    lane = {
        "enabled": True,
        "tau_source": 0.4,
        "model": "stub",
        "dim": 8,
        "k_source": 10,
        "chunk_byte_budget": 16000,
    }
    eng = DashboardEngine(_ctx(tmp_path, name="w-pol", source_lane=lane), {})
    fake = _core.FakeLLMAdapter()
    eng.llm = fake
    try:
        # P1 #11: negative statement DTO carries polarity, modality, confidence, subject_id, object_value
        fake.set_default_response(
            '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
            '"subject":"bob","predicate":"likes","object":"tea",'
            '"modality":"BELIEVES","polarity":"NEG","nesting_depth":0}]',
            True,
            "",
        )
        eng.remember_event(
            "neg-1", "bob does not like tea", holder="alice", interlocutor="bob", audience=["alice"]
        )
        eng.embed_pending("2026-06-01T00:05:00Z")
        res = eng.plan_query(
            "bob likes tea",
            holder="alice",
            intent="FACT_LOOKUP",
            as_of="2026-06-02T00:00:00Z",
            include_volatile=True,
        )
        assert res["results"]
        hit = res["results"][0]
        assert hit["polarity"] == "neg"
        assert hit["modality"] == "believes"
        assert isinstance(hit["confidence"], float)
        assert hit["subject_id"] == "bob"
        assert hit["object_value"] == "tea"
    finally:
        eng.close()

    # P2 #1: source_lane configured for different model/dim -> inactive -> strict=True raises on source intents.
    mismatch_lane = {
        "enabled": True,
        "tau_source": 0.4,
        "model": "other-calibrated-model",
        "dim": 8,
        "k_source": 10,
        "chunk_byte_budget": 16000,
    }
    eng_mm = DashboardEngine(_ctx(tmp_path, name="w-mm", source_lane=mismatch_lane), {})
    try:
        status = eng_mm.source_lane_status()
        assert status["configured"] is True
        assert status["active"] is False
        assert "other-calibrated-model" in status["inactive_reason"]

        with pytest.raises(starling.RecallDegradedError):
            eng_mm.plan_query("anything", holder="alice", intent="FACT_LOOKUP", strict=True)

        # strict=False degrades cleanly; non-source-lane intent (BELIEF_OF_OTHER) still works.
        assert eng_mm.plan_query("anything", holder="alice", intent="FACT_LOOKUP", strict=False)["source_results"] == []
        assert eng_mm.plan_query("anything", holder="alice", intent="BELIEF_OF_OTHER", target="bob", strict=True)["results"] == []
    finally:
        eng_mm.close()


def test_actio_fractional_offset_timestamps_and_schema40_read_only(tmp_path):
    """P2 #3 & P1 #8: Actio .250000+02:00 normalizes cleanly; schema-40 RO seed retains read functionality."""
    lane = {
        "enabled": True,
        "tau_source": 0.1,
        "model": "stub",
        "dim": 8,
        "k_source": 10,
        "chunk_byte_budget": 16000,
    }
    eng = DashboardEngine(_ctx(tmp_path, name="w-ts", source_lane=lane), {})
    try:
        turns = [{
            "speaker": "alice",
            "text": "Fractional harbor schedule update.",
            "session_id": "s-frac",
            "turn_index": 0,
            "audience": ["alice"],
            "provenance": "source_time",
            "turn_id": None,
            "observed_at": "2026-07-02T12:00:00.250000+02:00",
        }]
        ret = eng.retain_source_turns(
            "ts-1", turns, ["alice"], created_at="2026-07-02T12:00:00.250000+02:00"
        )
        assert ret["created_at"] == "2026-07-02T10:00:00.25Z"
        cid = ret["unit_content_ids"][0]
        got_eq = eng.resolve_source_units([cid], holder="alice", as_of="2026-07-02T12:00:00.250000+02:00")["units"]
        assert got_eq[cid]["observed_at"] == "2026-07-02T10:00:00.25Z"
        got_early = eng.resolve_source_units([cid], holder="alice", as_of="2026-07-02T10:00:00Z")["units"]
        assert got_early[cid] == "missing"

        eng.embed_pending("2026-07-02T10:01:00Z")
        db_path = eng._db_path
    finally:
        eng.close()

    # Strip migrations 0041+0042 from SQLite file to simulate authentic schema-40 read-only seed (P1 #8).
    with sqlite3.connect(db_path) as conn:
        conn.execute("DROP TABLE shared_source_events")
        conn.execute("DROP TABLE IF EXISTS holder_read_cutoffs")
        conn.execute("DROP TABLE IF EXISTS commitment_transitions")
        conn.execute("DROP TABLE IF EXISTS source_unit_backfill_unresolved")
        conn.execute("DROP TABLE IF EXISTS zvec_vectors")
        conn.execute("ALTER TABLE statements DROP COLUMN audience_authoritative")
        conn.execute("ALTER TABLE cognizer_presence_log DROP COLUMN witness_provenance")
        conn.execute("ALTER TABLE commitment_triggers DROP COLUMN fired_at")
        conn.execute("DROP INDEX IF EXISTS idx_source_unit_meta_content_id")
        conn.execute("ALTER TABLE source_unit_meta DROP COLUMN content_id")
        conn.execute("ALTER TABLE events DROP COLUMN audience_json")
        conn.execute("DELETE FROM schema_migrations WHERE version>=41")
        conn.commit()

    eng_s40 = DashboardEngine(_ctx(tmp_path, name="w-ts", source_lane=lane, read_only=True), {})
    try:
        assert eng_s40.schema_behind is True
        assert eng_s40.next_seq() == 0
        resolved = eng_s40.resolve_source_units(
            [cid, cid[:12]], holder="alice", as_of="2026-07-02T12:00:00.250000+02:00"
        )["units"]
        assert resolved[cid]["text"] == "Fractional harbor schedule update."
        assert resolved[cid[:12]]["content_id"] == cid

        pq = eng_s40.plan_query(
            "Fractional harbor schedule",
            holder="alice",
            as_of="2026-07-02T12:05:00Z",
            filter_source_by_tau=False,
        )
        assert pq["source_results"]
        assert pq["source_results"][0]["content_id"] == cid
    finally:
        eng_s40.close()


def test_registry_lazy_backfill_source_units_for_upgraded_closed_worlds(tmp_path, monkeypatch):
    """P2 #9: legacy registries without source_units start at -1 and lazily backfill once on list."""
    cfg = DashboardConfig(
        db_path=str(tmp_path / "dashboard.db"),
        token="",
        tick_interval_s=0.0,
        source_lane_enabled=True,
        source_lane_tau_source=0.4,
        source_lane_model="stub",
        source_lane_dim=8,
        ingest_spool_path=str(tmp_path / "spool"),
    )
    reg = _core.WorldRegistry.open(str(tmp_path), cfg.db_path, cfg.tenant)
    pool = WorldPool(reg, cfg, clock=lambda: "2026-06-01T00:00:00Z")
    pool.sync_default_settings()
    try:
        pool.create_world("w-legacy", "")
        with pool.lease("w-legacy") as eng:
            eng.retain_source_turns(
                "evt-1",
                [
                    {
                        "speaker": "alice",
                        "text": "Turn one",
                        "session_id": "s1",
                        "turn_index": 0,
                        "audience": ["alice"],
                        "observed_at": "2026-06-01T00:00:01Z",
                    },
                    {
                        "speaker": "alice",
                        "text": "Turn two",
                        "session_id": "s1",
                        "turn_index": 1,
                        "audience": ["alice"],
                        "observed_at": "2026-06-01T00:00:02Z",
                    },
                ],
                ["alice"],
            )
            eng = None
        pool.close_world("w-legacy")
    finally:
        pool.close_all()

    # Simulate legacy registry.db before source_units column existed.
    with sqlite3.connect(str(tmp_path / "registry.db")) as conn:
        conn.execute("ALTER TABLE worlds DROP COLUMN source_units")
        conn.commit()

    reg2 = _core.WorldRegistry.open(str(tmp_path), cfg.db_path, cfg.tenant)
    assert reg2.get("w-legacy")["source_units"] == -1
    pool2 = WorldPool(reg2, cfg, clock=lambda: "2026-06-01T00:00:00Z")
    try:
        opened: list[str] = []
        real_stats = _core.world_stats

        def spy_stats(db_path, tenant, *, frozen=False):
            opened.append(tenant)
            return real_stats(db_path, tenant, frozen=frozen)

        monkeypatch.setattr(_core, "world_stats", spy_stats)
        first = {w["name"]: w for w in pool2.list_worlds()["worlds"]}
        assert first["w-legacy"]["source_units"] == 2
        assert reg2.get("w-legacy")["source_units"] == 2
        assert "w-legacy" in opened

        # Second list uses populated cache without reopening closed world DBs.
        opened.clear()
        second = {w["name"]: w for w in pool2.list_worlds()["worlds"]}
        assert second["w-legacy"]["source_units"] == 2
        assert "w-legacy" not in opened
    finally:
        pool2.close_all()


def test_strict_working_set_renders_negative_polarity_and_historical_as_of(tmp_path):
    """P1 #11 & P2 #3: strict working_set preserves NOT/UNKNOWN polarity and excludes future rows at as_of."""
    eng = DashboardEngine(_ctx(tmp_path, name="w-pol"), {})
    try:
        conn = sqlite3.connect(eng._db_path)
        try:
            def ins(sid, holder, obj, pol, obs, pb):
                conn.execute(
                    "INSERT INTO statements(id,tenant_id,holder_id,holder_perspective,"
                    "subject_kind,subject_id,predicate,object_kind,object_value,"
                    "canonical_object_hash,canonical_object_hash_version,modality,polarity,"
                    "confidence,observed_at,salience,affect_json,activation,last_accessed,"
                    "provenance,evidence_json,perceived_by_json,consolidation_state,"
                    "review_status,nesting_depth,created_at,updated_at) VALUES("
                    "?,?,?,?, 'cognizer','bob','likes','str', ?, ?,'v1','BELIEVES',?,"
                    "0.9,?,0.8,'{}',0.0,?,'user_input','[]',?,'consolidated','approved',0,?,?)",
                    (sid, "w-pol", holder, "first_person", obj, f"h-{sid}", pol, obs, obs, pb, obs, obs),
                )

            ins("s-neg", "alice", "tea", "neg", "2026-06-01T00:00:00Z", '["alice","bob"]')
            ins("s-fut", "alice", "future_coffee", "pos", "2026-06-20T00:00:00Z", '["alice","bob"]')
            conn.commit()
        finally:
            conn.close()

        eng.embed_pending("2026-06-01T01:00:00Z")
        ws_hist = eng.working_set(
            "bob",
            goal="tea coffee",
            holder="alice",
            as_of="2026-06-05T00:00:00Z",
            strict_holder_scope=True,
        )
        assert "NOT (bob likes tea)" in ws_hist["render"]
        assert "future_coffee" not in ws_hist["render"]
    finally:
        eng.close()


def test_nanosecond_and_year9999_as_of_and_retain_conflict_across_routes(tmp_path):
    """P1 #7 & cross-repo coordination: 9-digit ns + year-9999 as_of across all M5 routes."""
    from starling.dashboard.routes.client import _validate_iso_ts

    nano = "2026-06-01T02:00:00.123456789Z"
    nano_early = "2026-06-01T02:00:00.123456781Z"
    y9999 = "9999-12-31T23:59:59.5Z"
    assert _validate_iso_ts(nano, "as_of") == nano
    assert _validate_iso_ts(y9999, "as_of") == y9999

    lane = {
        "enabled": True,
        "tau_source": 0.1,
        "model": "stub",
        "dim": 8,
        "k_source": 10,
        "chunk_byte_budget": 16000,
    }
    eng = DashboardEngine(_ctx(tmp_path, name="w-nano", source_lane=lane), {})
    try:
        ret = eng.retain_source_turns(
            "k-nano",
            [
                {
                    "speaker": "alice",
                    "text": "nano turn",
                    "session_id": "s-nano",
                    "turn_index": 0,
                    "audience": ["alice"],
                    "provenance": "source_time",
                    "turn_id": None,
                    "observed_at": nano_early,
                }
            ],
            ["alice"],
            created_at=nano_early,
        )
        cid = ret["unit_content_ids"][0]
        with pytest.raises(_core.EventConflict):
            eng.retain_source_turns(
                "k-nano",
                [
                    {
                        "speaker": "alice",
                        "text": "nano turn",
                        "session_id": "s-nano",
                        "turn_index": 0,
                        "audience": ["alice"],
                        "provenance": "source_time",
                        "turn_id": None,
                        "observed_at": nano,
                    }
                ],
                ["alice"],
                created_at=nano,
            )

        eng.embed_pending("2026-06-01T02:01:00Z")
        for ts in (nano, y9999):
            assert eng.resolve_source_units([cid], holder="alice", as_of=ts)["units"][cid]["text"] == "nano turn"
            pq = eng.plan_query("nano turn", holder="alice", as_of=ts, filter_source_by_tau=False)
            assert pq["source_results"]
            eng.working_set("alice", goal="nano", holder="alice", as_of=ts)
            assert eng.nested_beliefs("bob", holder="alice", as_of=ts) == []
            assert eng.commitments(holder="alice", as_of=ts) == []
    finally:
        eng.close()


def test_registry_preserves_minus_one_when_backfill_stats_fail(tmp_path, monkeypatch):
    """P2 #7: pre-sentinel registry resets 0 -> -1 once on open and keeps -1 on failed refresh."""
    cfg = DashboardConfig(
        db_path=str(tmp_path / "dashboard.db"),
        token="",
        tick_interval_s=0.0,
        ingest_spool_path=str(tmp_path / "spool"),
    )
    reg = _core.WorldRegistry.open(str(tmp_path), cfg.db_path, cfg.tenant)
    pool = WorldPool(reg, cfg, clock=lambda: "2026-06-01T00:00:00Z")
    pool.sync_default_settings()
    try:
        pool.create_world("w-pre60d", "")
        pool.close_world("w-pre60d")
    finally:
        pool.close_all()

    with sqlite3.connect(str(tmp_path / "registry.db")) as conn:
        conn.execute("UPDATE worlds SET source_units = 0 WHERE name = 'w-pre60d'")
        conn.execute("DELETE FROM meta WHERE key = 'source_units_sentinel_v1'")
        conn.commit()

    reg2 = _core.WorldRegistry.open(str(tmp_path), cfg.db_path, cfg.tenant)
    assert reg2.get("w-pre60d")["source_units"] == -1
    pool2 = WorldPool(reg2, cfg, clock=lambda: "2026-06-01T00:00:00Z")
    try:
        def fail_stats(db_path, tenant, *, frozen=False):
            raise RuntimeError("transient sqlite busy")

        monkeypatch.setattr(_core, "world_stats", fail_stats)
        listed = {w["name"]: w for w in pool2.list_worlds()["worlds"]}
        assert listed["w-pre60d"]["source_units"] == -1
        assert reg2.get("w-pre60d")["source_units"] == -1
    finally:
        pool2.close_all()


def test_source_vector_model_mismatch_raises_recall_degraded(tmp_path):
    """P2 #4: restored model-A source vectors under same-dim model-B calibration surface mismatch and fail strict."""
    lane_a = {
        "enabled": True,
        "tau_source": 0.1,
        "model": "stub",
        "dim": 8,
        "k_source": 10,
        "chunk_byte_budget": 16000,
    }
    eng = DashboardEngine(_ctx(tmp_path, name="w-svmod", source_lane=lane_a), {})
    try:
        eng.retain_source_turns(
            "svmod-1",
            [
                {
                    "speaker": "alice",
                    "text": "vector model A turn",
                    "session_id": "s-sv",
                    "turn_index": 0,
                    "audience": ["alice"],
                    "provenance": "source_time",
                    "turn_id": None,
                    "observed_at": "2026-06-01T00:00:00Z",
                }
            ],
            ["alice"],
            created_at="2026-06-01T00:00:00Z",
        )
        eng.embed_pending("2026-06-01T00:01:00Z")
        with sqlite3.connect(eng._db_path) as conn:
            conn.execute("UPDATE source_unit_vectors SET model = 'model-A'")
            conn.commit()

        relaxed = eng.plan_query(
            "vector model", holder="alice", strict=False, filter_source_by_tau=True
        )
        assert relaxed["source_results"] == []
        assert relaxed["receipt"]["source_degraded_reason"] == "source_vector_model_mismatch"

        with pytest.raises(starling.RecallDegradedError):
            eng.plan_query("vector model", holder="alice", strict=True, filter_source_by_tau=True)
    finally:
        eng.close()


def test_0042_holder_cutoff_and_resolved_audience_across_all_engine_reads(tmp_path):
    """Contract 0042: DashboardEngine supports advance_holder_cutoff, resolved_audience, and use_holder_cutoff across all 5 M5 reads."""
    lane = {
        "enabled": True,
        "tau_source": 0.1,
        "model": "stub",
        "dim": 8,
        "k_source": 10,
        "chunk_byte_budget": 16000,
    }
    eng = DashboardEngine(_ctx(tmp_path, name="w-cut-eng", source_lane=lane), {})
    fake = _core.FakeLLMAdapter()
    eng.llm = fake
    try:
        eng._core.frontier.record_group_membership(
            eng.tenant, "alice", "squad", "2026-06-01T00:00:00Z", eng._core.conn
        )
        eng._core.frontier.record_group_membership(
            eng.tenant, "bob", "squad", "2026-06-01T00:00:00Z", eng._core.conn
        )
        ret = eng.retain_source_turns(
            "cut-key",
            [{
                "speaker": "alice",
                "text": "Cutoff group lighthouse signal",
                "session_id": "s-cut",
                "turn_index": 0,
                "audience": ["group:squad"],
                "provenance": "source_time",
                "turn_id": None,
                "observed_at": "2026-06-20T00:00:00Z",
            }],
            ["alice", "bob"],
            required_holder="alice",
            advance_holder_cutoff=True,
        )
        assert ret["outcome"] == "accepted"
        assert ret["resolved_audience"] == ["alice", "bob"]

        # Seed future statement + nested belief + commitment at 2026-06-18 (earlier than cutoff 06-20, later than query 06-05).
        fake.set_default_response(_COMMIT_JSON, True, "")
        with sqlite3.connect(eng._db_path) as conn:
            conn.execute(
                "INSERT INTO statements("
                "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,"
                "object_kind,object_value,canonical_object_hash,canonical_object_hash_version,"
                "modality,polarity,confidence,observed_at,salience,affect_json,activation,"
                "last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES "
                "('s-cut-leaf','w-cut-eng','alice','first_person','cognizer','bob','likes','str',"
                "'cutoff espresso','h-cl','v1','BELIEVES','pos',0.9,'2026-06-18T00:00:00Z',0.8,'{}',0.0,"
                "'2026-06-18T00:00:00Z','user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,"
                "'2026-06-18T00:00:00Z','2026-06-18T00:00:00Z'),"
                "('s-cut-nest','w-cut-eng','bob','first_person','cognizer','alice','believes','statement',"
                "'s-cut-leaf','h-cn','v1','believes','pos',0.85,'2026-06-18T00:00:00Z',0.7,'{}',0.0,"
                "'2026-06-18T00:00:00Z','tom_inferred','[]','[\"bob\"]',1,'consolidated','approved',1,"
                "'2026-06-18T00:00:00Z','2026-06-18T00:00:00Z'),"
                "('s-cut-cm','w-cut-eng','alice','first_person','cognizer','bob','promises','str',"
                "'deliver cutoff milestone','h-cc','v1','COMMITS','pos',0.9,'2026-06-18T00:00:00Z',0.9,'{}',0.0,"
                "'2026-06-18T00:00:00Z','user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,"
                "'2026-06-18T00:00:00Z','2026-06-18T00:00:00Z')"
            )
            conn.execute(
                "INSERT INTO commitments(tenant_id,stmt_id,state,broken_count,deadline,created_at,updated_at) VALUES "
                "('w-cut-eng','s-cut-cm','ACTIVE',0,'2026-07-01T00:00:00Z','2026-06-18T00:00:00Z','2026-06-18T00:00:00Z')"
            )
            conn.commit()
        eng.embed_pending("2026-06-21T00:00:00Z")

        cid = ret["unit_content_ids"][0]
        early = "2026-06-05T00:00:00Z"

        # Default use_holder_cutoff=False hides future 06-18 / 06-20 entries at as_of=06-05.
        assert eng.resolve_source_units([cid], holder="bob", as_of=early)["units"][cid] == "missing"
        pq_early = eng.plan_query("lighthouse espresso", holder="bob", as_of=early, filter_source_by_tau=False)
        assert pq_early["source_results"] == []
        assert pq_early["receipt"]["has_future_visible_sources"] is True
        assert "cutoff espresso" not in eng.working_set("alice", goal="espresso", holder="bob", as_of=early)["render"]
        assert eng.nested_beliefs("alice", holder="bob", as_of=early) == []
        assert eng.commitments(holder="alice", about="cutoff", as_of=early) == []

        # With use_holder_cutoff=True, holder_read_cutoffs (06-20) overrides early as_of across all 5 reads!
        assert eng.resolve_source_units([cid], holder="bob", as_of=early, use_holder_cutoff=True)["units"][cid]["text"] == "Cutoff group lighthouse signal"
        pq_on = eng.plan_query("lighthouse signal", holder="bob", as_of=early, filter_source_by_tau=False, use_holder_cutoff=True)
        assert pq_on["source_results"]
        assert pq_on["receipt"]["has_future_visible_sources"] is False
        assert "deliver cutoff milestone" in eng.working_set("bob", goal="espresso", holder="alice", as_of=early, strict_holder_scope=True, use_holder_cutoff=True)["render"]

        # legacy_v1_replay_only rejects missing key & fresh v2 receipt, and accepts downgraded v1 receipt.
        v1_turns = [{
            "speaker": "alice",
            "text": "Cutoff group lighthouse signal",
            "session_id": "s-cut",
            "turn_index": 0,
            "audience": ["group:squad"],
            "provenance": "source_time",
            "turn_id": None,
            "observed_at": "2026-06-20T00:00:00Z",
        }]
        with pytest.raises(_core.EventConflict):
            eng.retain_source_turns(
                "missing-v1-key", v1_turns, ["alice", "bob"],
                required_holder="alice", legacy_v1_replay_only=True,
            )
        with pytest.raises(_core.EventConflict):
            eng.retain_source_turns(
                "cut-key", v1_turns, ["alice", "bob"],
                required_holder="alice", legacy_v1_replay_only=True,
            )
        with sqlite3.connect(eng._db_path) as conn:
            conn.execute(
                "UPDATE shared_source_events SET receipt_version=1, request_sha256='' "
                "WHERE event_key='cut-key'"
            )
            conn.commit()
        v1_ok = eng.retain_source_turns(
            "cut-key", v1_turns, ["alice", "bob"],
            required_holder="alice", legacy_v1_replay_only=True,
        )
        assert v1_ok["outcome"] == "idempotent"
        assert v1_ok["resolved_audience"] == ["alice", "bob"]
        assert len(eng.nested_beliefs("alice", holder="bob", as_of=early, use_holder_cutoff=True)) == 1
        assert len(eng.commitments(holder="alice", about="cutoff", as_of=early, use_holder_cutoff=True)) == 1
    finally:
        eng.close()
