"""M5 Task 6: /api/v1/client route & starling-client protocol tests (C-M5-01, P2-2)."""
from __future__ import annotations

import dataclasses
import json
import re
import sqlite3
import time

import httpx
import pytest
from fastapi.testclient import TestClient

import starling
import starling_client
from starling import _core
from starling.dashboard import create_app
from starling.dashboard.config import DashboardConfig
from starling.dashboard.engine import DashboardEngine
from starling_client._transport import Transport
from starling_client.client import _open_session
from starling_client.errors import EventConflict, RecallDegradedError, WorldError
from starling_client.types import (
    CommitmentResult,
    EmbedStats,
    NestedBeliefChainLevel,
    NestedBeliefResult,
    PlannerRecallResult,
    SharedSourceResult,
    SourceRecallHit,
    SourceUnit,
    StatementRow,
    WorkingSetBlock,
    WorkingSetResult,
    from_fields,
)

API = "/api/v1/client"

_BELIEF_JSON = (
    '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
    '"subject":"launch","predicate":"status","object":"on track",'
    '"modality":"BELIEVES","polarity":"POS","nesting_depth":0}]'
)
_LIKE_JSON = (
    '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
    '"subject":"bob","predicate":"prefers","object":"oolong tea",'
    '"modality":"BELIEVES","polarity":"POS","nesting_depth":0}]'
)
_COMMIT_JSON = (
    '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
    '"subject":"self","predicate":"owes","object":"publish release notes",'
    '"modality":"COMMITS","polarity":"POS","nesting_depth":0}]'
)
_SECRET_COMMIT_JSON = (
    '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
    '"subject":"self","predicate":"owes","object":"carol private vault task",'
    '"modality":"COMMITS","polarity":"POS","nesting_depth":0}]'
)


class _Clock:
    def __init__(self) -> None:
        self.now = int(time.monotonic() * 1000)

    def __call__(self) -> int:
        return self.now


class _ASGIBridge(httpx.BaseTransport):
    """Route httpx Transport calls through FastAPI TestClient in-process."""

    def __init__(self, tc: TestClient) -> None:
        self._tc = tc

    def handle_request(self, request: httpx.Request) -> httpx.Response:
        resp = self._tc.request(
            request.method,
            request.url.raw_path.decode("ascii"),
            content=request.content,
            headers=dict(request.headers),
        )
        headers = (
            resp.headers.multi_items()
            if hasattr(resp.headers, "multi_items")
            else list(resp.headers.items())
        )
        return httpx.Response(
            status_code=resp.status_code,
            headers=headers,
            content=resp.content,
            request=request,
        )


def _cfg(tmp_path, *, source_lane_enabled: bool = True) -> DashboardConfig:
    return DashboardConfig(
        db_path=str(tmp_path / "dashboard.db"),
        token="",
        tick_interval_s=0.0,
        source_lane_enabled=source_lane_enabled,
        source_lane_tau_source=0.4,
        source_lane_model="stub",
        source_lane_dim=8,
        ingest_spool_path=str(tmp_path / "spool"),
    )


def _connect_tc(tc: TestClient, *, token: str = "") -> starling_client.Client:
    transport = Transport("http://testserver", token, 30.0, _httpx_transport=_ASGIBridge(tc))
    return _open_session(transport)


def _make_app(tmp_path, *, source_lane_enabled: bool = True, llm_response: str = _BELIEF_JSON):
    fakes: list[_core.FakeLLMAdapter] = []

    def factory(ctx, providers):
        eng = DashboardEngine(ctx, providers)
        fake = _core.FakeLLMAdapter()
        fake.set_default_response(llm_response, True, "")
        fakes.append(fake)
        eng.llm = fake
        return eng

    app = create_app(
        _cfg(tmp_path, source_lane_enabled=source_lane_enabled),
        engine_factory=factory,
        idle_close_interval_s=0,
    )
    return app, fakes


def test_protocol_v1_capabilities_and_legacy_compat(tmp_path):
    app, _fakes = _make_app(tmp_path)
    with TestClient(app) as tc:
        tc.app.state.pool._monotonic_ms = _Clock()
        client = _connect_tc(tc)
        try:
            info = client.info()
            assert info["protocol"] == 1
            assert info["capabilities"] == [
                "shared_perception_v1",
                "planner_query_v1",
                "working_set_v1",
                "social_memory_v1",
            ]
            assert client.capabilities == frozenset({
                "shared_perception_v1",
                "planner_query_v1",
                "working_set_v1",
                "social_memory_v1",
            })

            client.create_world("w1")
            mem = client.open("w1", holder="alice")
            try:
                mem.retain_source_turns(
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
            finally:
                mem.close()

            open_items = {w["name"]: w for w in client.list_worlds()["worlds"]}
            assert open_items["w1"]["status"] == "open"
            assert open_items["w1"]["source_units"] == 2

            client.close_world("w1")
            closed_items = {w["name"]: w for w in client.list_worlds()["worlds"]}
            assert closed_items["w1"]["status"] == "closed"
            assert closed_items["w1"]["source_units"] == 2
        finally:
            client.close()

    # Legacy server without capabilities in handshake returns frozenset().
    def legacy_service(request: httpx.Request) -> httpx.Response:
        path = request.url.path.split(API, 1)[1]
        if path == "/connect":
            return httpx.Response(200, json={
                "session_id": "legacy-sess",
                "lease_ms": 30000,
                "heartbeat_ms": 10000,
                "info": {"protocol": 1},
            })
        return httpx.Response(200, json={})

    legacy_client = _open_session(
        Transport("http://legacy.invalid", "tok", 5.0, _httpx_transport=httpx.MockTransport(legacy_service))
    )
    try:
        assert legacy_client.capabilities == frozenset()
    finally:
        legacy_client.close()

    # Legacy from_fields drops unknown keys safely and all 9 new types are frozen & exported.
    emb = from_fields(EmbedStats, {"embedded": 3, "failed": 1, "future_field": "drop"})
    assert emb == EmbedStats(embedded=3, failed=1, source_embedded=0, source_failed=0)
    unit = from_fields(SourceUnit, {
        "content_id": "a" * 64,
        "engram_ref": "e1",
        "clause_id": "c0",
        "speaker": "alice",
        "text": "hi",
        "observed_at": "2026-06-01T00:00:00Z",
        "provenance": "source_time",
        "future_field": 123,
    })
    assert unit.content_id == "a" * 64
    with pytest.raises(dataclasses.FrozenInstanceError):
        unit.text = "mutated"  # type: ignore[misc]

    for cls in (
        SharedSourceResult,
        SourceUnit,
        SourceRecallHit,
        PlannerRecallResult,
        WorkingSetBlock,
        WorkingSetResult,
        NestedBeliefChainLevel,
        NestedBeliefResult,
        CommitmentResult,
    ):
        assert dataclasses.is_dataclass(cls)
        assert cls.__name__ in starling_client.__all__


def test_retain_source_turns_identity_binding_and_conflict(tmp_path):
    app, _fakes = _make_app(tmp_path)
    with TestClient(app) as tc:
        tc.app.state.pool._monotonic_ms = _Clock()
        client = _connect_tc(tc)
        ro_client = _connect_tc(tc)
        try:
            client.create_world("w1")
            mem = client.open("w1", holder="alice")

            # Reject handle.holder not in turn audience.
            with pytest.raises(WorldError) as err:
                mem.retain_source_turns(
                    "bad-aud",
                    [{
                        "speaker": "bob",
                        "text": "Bob only",
                        "session_id": "s1",
                        "turn_index": 0,
                        "audience": ["bob"],
                        "observed_at": "2026-06-01T00:00:01Z",
                    }],
                    ["alice", "bob"],
                )
            assert err.value.code == "invalid_request"

            # Reject handle.holder not in allowed_holders.
            with pytest.raises(WorldError) as err:
                mem.retain_source_turns(
                    "bad-allowed",
                    [{
                        "speaker": "alice",
                        "text": "Alice turn",
                        "session_id": "s1",
                        "turn_index": 0,
                        "audience": ["alice"],
                        "observed_at": "2026-06-01T00:00:01Z",
                    }],
                    ["bob"],
                )
            assert err.value.code == "invalid_request"

            # Reject audience member outside allowed_holders.
            with pytest.raises(WorldError) as err:
                mem.retain_source_turns(
                    "bad-member-scope",
                    [{
                        "speaker": "alice",
                        "text": "Alice and Bob",
                        "session_id": "s1",
                        "turn_index": 0,
                        "audience": ["alice", "bob"],
                        "observed_at": "2026-06-01T00:00:01Z",
                    }],
                    ["alice"],
                )
            assert err.value.code == "invalid_request"

            # Reject empty audience and remember_event audience missing holder.
            with pytest.raises(WorldError) as err:
                mem.retain_source_turns(
                    "empty-aud",
                    [{
                        "speaker": "alice",
                        "text": "No listeners",
                        "session_id": "s1",
                        "turn_index": 0,
                        "audience": [],
                        "observed_at": "2026-06-01T00:00:01Z",
                    }],
                    ["alice"],
                )
            assert err.value.code == "invalid_request"

            with pytest.raises(WorldError) as err:
                mem.remember_event("rem-bad-aud", "hello", interlocutor="bob", audience=["bob"])
            assert err.value.code == "invalid_request"

            with pytest.raises(WorldError) as err:
                mem.remember_event("rem-empty-aud", "hello", interlocutor="bob", audience=[])
            assert err.value.code == "invalid_request"

            # Group expansion boundary: group:room-no-alice must be rejected, group:room-with-alice succeeds.
            with tc.app.state.pool.lease("w1") as eng:
                eng._core.frontier.record_group_membership(
                    eng.tenant, "bob", "room-no-alice", "2026-01-01T00:00:00Z", eng._core.conn
                )
                eng._core.frontier.record_group_membership(
                    eng.tenant, "alice", "room-with-alice", "2026-01-01T00:00:00Z", eng._core.conn
                )
                eng._core.frontier.record_group_membership(
                    eng.tenant, "bob", "room-with-alice", "2026-01-01T00:00:00Z", eng._core.conn
                )
                eng = None

            with pytest.raises(WorldError) as err:
                mem.retain_source_turns(
                    "grp-no-alice",
                    [{
                        "speaker": "bob",
                        "text": "Only bob in group",
                        "session_id": "s1",
                        "turn_index": 0,
                        "audience": ["group:room-no-alice"],
                        "observed_at": "2026-06-01T00:00:01Z",
                    }],
                    ["alice", "bob"],
                )
            assert err.value.code == "invalid_request"

            grp_ok = mem.retain_source_turns(
                "grp-ok",
                [{
                    "speaker": "alice",
                    "text": "Group includes alice",
                    "session_id": "s1",
                    "turn_index": 0,
                    "audience": ["group:room-with-alice"],
                    "observed_at": "2026-06-01T00:00:01Z",
                }],
                ["alice", "bob"],
            )
            assert grp_ok.outcome == "accepted"

            # v3 strict contract rejection (empty speaker with allow_observer_only=False) maps to 400 invalid_request.
            with pytest.raises(WorldError) as err:
                mem.retain_source_turns(
                    "v3-empty-speaker",
                    [{
                        "speaker": "",
                        "text": "System bell rings.",
                        "session_id": "s1",
                        "turn_index": 1,
                        "audience": ["alice"],
                        "observed_at": "2026-06-01T00:00:02Z",
                    }],
                    ["alice"],
                    allow_observer_only=False,
                )
            assert err.value.code == "invalid_request"

            # Valid retain_source_turns -> accepted, repeat -> idempotent, changed payload -> EventConflict.
            valid_turns = [
                {
                    "speaker": "alice",
                    "text": "Launch key is under the pine.",
                    "session_id": "s1",
                    "turn_index": 2,
                    "audience": ["alice", "bob"],
                    "observed_at": "2026-06-01T00:00:03Z",
                }
            ]
            r1 = mem.retain_source_turns("evt-valid", valid_turns, ["alice", "bob"])
            assert isinstance(r1, SharedSourceResult)
            assert r1.outcome == "accepted"
            assert r1.turns == 1
            assert r1.documents == 1
            assert r1.audience_rows == 2
            assert len(r1.engram_refs) == 1
            assert len(r1.unit_content_ids) == 1
            assert re.fullmatch(r"[0-9a-f]{64}", r1.unit_content_ids[0])

            r2 = mem.retain_source_turns("evt-valid", valid_turns, ["alice", "bob"])
            assert r2.outcome == "idempotent"
            assert r2.engram_refs == r1.engram_refs
            assert r2.unit_content_ids == r1.unit_content_ids

            with pytest.raises(EventConflict) as conflict_err:
                mem.retain_source_turns(
                    "evt-valid",
                    [{**valid_turns[0], "text": "Tampered launch key."}],
                    ["alice", "bob"],
                )
            assert conflict_err.value.code == "event_conflict"
            mem.close()

            # Read-only handle rejects retain_source_turns with world_read_only.
            ro_mem = ro_client.open("w1", holder="alice", read_only=True)
            with pytest.raises(WorldError) as ro_err:
                ro_mem.retain_source_turns("evt-ro", valid_turns, ["alice", "bob"])
            assert ro_err.value.code == "world_read_only"
            ro_mem.close()
        finally:
            ro_client.close()
            client.close()


def test_plan_query_rejects_spoofed_perspective(tmp_path, monkeypatch):
    app, _fakes = _make_app(tmp_path)
    with TestClient(app) as tc:
        tc.app.state.pool._monotonic_ms = _Clock()
        client = _connect_tc(tc)
        try:
            client.create_world("w1")
            mem = client.open("w1", holder="alice")

            with pytest.raises(WorldError) as err:
                mem.plan_query("anything", perspective="other")
            assert err.value.code == "invalid_request"

            # Empty/invalid as_of rejected cleanly as 400 invalid_request (never 500).
            for method_call in (
                lambda: mem.plan_query("anything", as_of=""),
                lambda: mem.plan_query("anything", as_of="not-a-timestamp"),
                lambda: mem.resolve_source_units(["a" * 64], as_of=""),
                lambda: mem.nested_beliefs("bob", as_of=""),
                lambda: mem.commitments(as_of=""),
                lambda: mem.plan_query("anything", intent="UNKNOWN_INTENT"),
            ):
                with pytest.raises(WorldError) as err:
                    method_call()
                assert err.value.code == "invalid_request"

            for persp in (None, "", "alice"):
                res = mem.plan_query("anything", perspective=persp, as_of="2026-06-02T00:00:00Z")
                assert isinstance(res, PlannerRecallResult)

            # Strict embedder failure maps to RecallDegradedError (503 recall_degraded, transient=True).
            monkeypatch.setenv("OPENAI_API_KEY", "test-key")
            with tc.app.state.pool.lease("w1") as eng:
                eng._core.set_embedder(
                    starling.make_openai_embedder(
                        model="stub",
                        dim=8,
                        timeout_ms=10,
                        base_url="unsupported-starling-test://invalid",
                    )
                )
                eng = None
            with pytest.raises(RecallDegradedError) as deg_err:
                mem.plan_query("anything", strict=True, as_of="2026-06-02T00:00:00Z")
            assert deg_err.value.code == "recall_degraded"
            assert deg_err.value.transient is True
            mem.close()
        finally:
            client.close()


def test_all_six_remote_memory_methods_roundtrip(tmp_path):
    app, fakes = _make_app(tmp_path)
    with TestClient(app) as tc:
        tc.app.state.pool._monotonic_ms = _Clock()
        client = _connect_tc(tc)
        ro_client = _connect_tc(tc)
        try:
            client.create_world("w1")

            # 1) Alice retains shared turn (alice+bob) and private turn (alice only);
            #    Bob retains private turn (bob only).
            alice_mem = client.open("w1", holder="alice")
            shared_res = alice_mem.retain_source_turns(
                "src-shared",
                [{
                    "speaker": "alice",
                    "text": "The observatory dome opens at sunset.",
                    "session_id": "scene-1",
                    "turn_index": 0,
                    "audience": ["alice", "bob"],
                    "observed_at": "2026-06-01T00:00:01Z",
                }],
                ["alice", "bob"],
            )
            alice_priv_res = alice_mem.retain_source_turns(
                "src-alice-priv",
                [{
                    "speaker": "alice",
                    "text": "Alice private vault code is indigo.",
                    "session_id": "scene-1",
                    "turn_index": 1,
                    "audience": ["alice"],
                    "observed_at": "2026-06-01T00:00:02Z",
                }],
                ["alice"],
            )
            # Social memory writes:
            # - Public belief by alice visible to alice, bob, carol (symmetric second_order for bob & carol)
            fakes[-1].set_default_response(_BELIEF_JSON, True, "")
            pub_rem = alice_mem.remember_event(
                "rem-pub",
                "alice: launch status is on track",
                interlocutor="bob",
                audience=["alice", "bob", "carol"],
            )
            # - Alice's observation about Bob's preference (for Alice's working_set ## About bob)
            fakes[-1].set_default_response(_LIKE_JSON, True, "")
            alice_mem.remember_event(
                "rem-like",
                "bob prefers oolong tea",
                interlocutor="bob",
                audience=["alice", "bob"],
            )
            # - Commitment visible to alice & bob
            fakes[-1].set_default_response(_COMMIT_JSON, True, "")
            cm_pub = alice_mem.remember_event(
                "rem-cm-pub",
                "alice owes publish release notes",
                interlocutor="bob",
                audience=["alice", "bob"],
            )
            with tc.app.state.pool.lease("w1") as eng:
                _core.CommitmentEngine(eng._rt.adapter).create_from_statement(
                    cm_pub.statement_ids[0],
                    eng.tenant,
                    "2026-06-05T00:00:00Z",
                    "2026-06-01T00:00:00Z",
                )
                eng = None
            alice_mem.close()

            # Carol writes a private commitment (invisible to alice/bob)
            carol_mem = client.open("w1", holder="carol")
            fakes[-1].set_default_response(_SECRET_COMMIT_JSON, True, "")
            cm_carol = carol_mem.remember_event(
                "rem-cm-carol",
                "carol owes carol private vault task",
                interlocutor="dave",
                audience=["carol", "dave"],
            )
            with tc.app.state.pool.lease("w1") as eng:
                _core.CommitmentEngine(eng._rt.adapter).create_from_statement(
                    cm_carol.statement_ids[0],
                    eng.tenant,
                    "2026-06-05T00:00:00Z",
                    "2026-06-01T00:00:00Z",
                )
                eng = None
            carol_mem.close()

            # Bob writes a shared preference (visible to alice) and a private preference (masked from alice).
            bob_mem = client.open("w1", holder="bob")
            fakes[-1].set_default_response(
                '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
                '"subject":"bob","predicate":"prefers","object":"jasmine tea",'
                '"modality":"BELIEVES","polarity":"POS","nesting_depth":0}]',
                True,
                "",
            )
            bob_mem.remember_event(
                "rem-bob-pub-pref",
                "bob prefers jasmine tea",
                interlocutor="alice",
                audience=["alice", "bob"],
            )
            fakes[-1].set_default_response(
                '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
                '"subject":"bob","predicate":"prefers","object":"secret midnight espresso",'
                '"modality":"BELIEVES","polarity":"POS","nesting_depth":0}]',
                True,
                "",
            )
            bob_mem.remember_event(
                "rem-bob-priv-pref",
                "bob prefers secret midnight espresso",
                interlocutor="carol",
                audience=["bob", "carol"],
            )

            # 2) embed_pending populates source_embedded & source_failed.
            emb = bob_mem.embed_pending("2026-06-01T00:05:00Z")
            assert isinstance(emb, EmbedStats)
            assert emb.source_embedded == 2
            assert emb.source_failed == 0
            assert emb.embedded >= 1
            bob_mem.close()

            # Read-only handles for alice & bob verify all read RPCs.
            cid_shared = shared_res.unit_content_ids[0]
            cid_alice_priv = alice_priv_res.unit_content_ids[0]

            alice_ro = client.open("w1", holder="alice", read_only=True)
            bob_ro = ro_client.open("w1", holder="bob", read_only=True)

            # 3) resolve_source_units: 64-hex, 12-hex, and perspective isolation ("missing").
            res_alice = alice_ro.resolve_source_units(
                [cid_shared, cid_alice_priv[:12]],
                as_of="2026-06-02T00:00:00Z",
            )
            assert isinstance(res_alice[cid_shared], SourceUnit)
            assert res_alice[cid_shared].text == "The observatory dome opens at sunset."
            assert isinstance(res_alice[cid_alice_priv[:12]], SourceUnit)
            assert res_alice[cid_alice_priv[:12]].content_id == cid_alice_priv

            res_bob = bob_ro.resolve_source_units(
                [cid_shared, cid_alice_priv],
                as_of="2026-06-02T00:00:00Z",
            )
            assert isinstance(res_bob[cid_shared], SourceUnit)
            assert res_bob[cid_alice_priv] == "missing"

            # 4) plan_query: returns PlannerRecallResult with source_results & statement results, isolated by holder.
            pq_alice = alice_ro.plan_query(
                "Alice private vault code is indigo.",
                intent="FACT_LOOKUP",
                as_of="2026-06-02T00:00:00Z",
            )
            assert isinstance(pq_alice, PlannerRecallResult)
            assert cid_alice_priv in {s.content_id for s in pq_alice.source_results}
            assert all(isinstance(s, SourceRecallHit) for s in pq_alice.source_results)

            pq_bob = bob_ro.plan_query(
                "Alice private vault code is indigo.",
                intent="FACT_LOOKUP",
                as_of="2026-06-02T00:00:00Z",
            )
            assert cid_alice_priv not in {s.content_id for s in pq_bob.source_results}

            pq_stmt = alice_ro.plan_query(
                "bob prefers oolong tea",
                intent="FACT_LOOKUP",
                as_of="2026-06-02T00:00:00Z",
            )
            assert pq_stmt.results and pq_stmt.results[0]["statement_id"]
            assert re.fullmatch(r"[0-9a-f]{64}", pq_stmt.results[0]["content_id"])

            pq_pref = alice_ro.plan_query(
                "bob prefers",
                intent="PREFERENCE",
                target="bob",
                as_of="2026-06-02T00:00:00Z",
            )
            pref_objects = {hit["object"] for hit in pq_pref.results}
            assert "jasmine tea" in pref_objects
            assert "secret midnight espresso" not in pref_objects

            # 5) working_set: strict_holder_scope=True -> ## About bob, no leak of carol's private task.
            ws = alice_ro.working_set("bob", goal="oolong tea", token_budget=2000, recall_k=5)
            assert isinstance(ws, WorkingSetResult)
            assert "## About bob" in ws.render
            assert "oolong tea" in ws.render
            assert "carol private vault task" not in ws.render
            assert any(isinstance(b, WorkingSetBlock) and b.title == "## About bob" for b in ws.blocks)

            # 6) nested_beliefs: carol sees only the 3-party public event; bob sees all 3; dave sees none.
            carol_ro = client.open("w1", holder="carol", read_only=True)
            dave_ro = client.open("w1", holder="dave", read_only=True)
            nb_carol = carol_ro.nested_beliefs("alice", as_of="2026-06-02T00:00:00Z")
            assert len(nb_carol) == 1
            assert isinstance(nb_carol[0], NestedBeliefResult)
            assert isinstance(nb_carol[0].outer, StatementRow)
            assert isinstance(nb_carol[0].inner, StatementRow)
            assert nb_carol[0].outer.holder_id == "carol"
            assert nb_carol[0].inner.id == pub_rem.statement_ids[0]
            assert len(nb_carol[0].chain) >= 1
            assert isinstance(nb_carol[0].chain[0], NestedBeliefChainLevel)
            assert re.fullmatch(r"[0-9a-f]{64}", nb_carol[0].content_id)

            nb_bob = bob_ro.nested_beliefs("alice", as_of="2026-06-02T00:00:00Z")
            assert len(nb_bob) == 3
            assert pub_rem.statement_ids[0] in {item.inner.id for item in nb_bob}
            assert dave_ro.nested_beliefs("alice", as_of="2026-06-02T00:00:00Z") == []
            carol_ro.close()
            dave_ro.close()

            # 7) commitments: alice sees public commitment, never carol's private commitment.
            cms_alice = alice_ro.commitments(about="publish", as_of="2026-06-02T00:00:00Z")
            assert len(cms_alice) == 1
            assert isinstance(cms_alice[0], CommitmentResult)
            assert isinstance(cms_alice[0].stmt, StatementRow)
            assert cms_alice[0].stmt.object_value.startswith("publish release note")
            assert cms_alice[0].state == "ACTIVE"
            assert re.fullmatch(r"[0-9a-f]{64}", cms_alice[0].content_id)

            assert alice_ro.commitments(about="carol private", as_of="2026-06-02T00:00:00Z") == []

            # Negative bounds checks on working_set & nested_beliefs return 400 invalid_request.
            for bad_call in (
                lambda: alice_ro.working_set("bob", token_budget=-1),
                lambda: alice_ro.working_set("bob", recall_k=-1),
                lambda: alice_ro.nested_beliefs("alice", max_unwrap=0),
            ):
                with pytest.raises(WorldError) as bad_err:
                    bad_call()
                assert bad_err.value.code == "invalid_request"

            # Ambiguous 12-hex prefix maps cleanly to 400 invalid_request.
            db_path = tc.app.state.pool.record("w1")["db_path"]
            with sqlite3.connect(db_path) as conn:
                conn.execute("PRAGMA busy_timeout = 5000")
                conn.execute(
                    "UPDATE source_unit_meta SET content_id = ? WHERE content_id = ?",
                    (cid_shared[:12] + ("0" * 52), cid_alice_priv),
                )
            with pytest.raises(WorldError) as amb_err:
                alice_ro.resolve_source_units([cid_shared[:12]], as_of="2026-06-02T00:00:00Z")
            assert amb_err.value.code == "invalid_request"

            alice_ro.close()
            bob_ro.close()
        finally:
            ro_client.close()
            client.close()


def test_group_prefix_holder_cannot_spoof_membership(tmp_path):
    app, _fakes = _make_app(tmp_path)
    with TestClient(app) as tc:
        tc.app.state.pool._monotonic_ms = _Clock()
        client = _connect_tc(tc)
        try:
            client.create_world("w1")
            mem_group = client.open("w1", holder="group:vip")
            try:
                with pytest.raises(WorldError) as turn_err:
                    mem_group.retain_source_turns(
                        "spoof-turn",
                        [{
                            "speaker": "alice",
                            "text": "VIP secret",
                            "session_id": "s1",
                            "turn_index": 0,
                            "audience": ["group:vip"],
                            "observed_at": "2026-06-01T00:00:01Z",
                        }],
                        ["group:vip", "alice"],
                    )
                assert turn_err.value.code == "invalid_request"

                # Confirm raw HTTP status is 400 invalid_request as well.
                resp = tc.post(
                    f"{API}/call",
                    json={
                        "handle_id": mem_group._handle_id,
                        "method": "retain_source_turns",
                        "args": {
                            "key": "spoof-turn-http",
                            "turns": [{
                                "speaker": "alice",
                                "text": "VIP secret",
                                "session_id": "s1",
                                "turn_index": 0,
                                "audience": ["group:vip"],
                                "observed_at": "2026-06-01T00:00:01Z",
                            }],
                            "allowed_holders": ["group:vip", "alice"],
                        },
                    },
                )
                assert resp.status_code == 400
                assert resp.json()["code"] == "invalid_request"

                with pytest.raises(WorldError) as rem_err:
                    mem_group.remember_event(
                        "spoof-rem",
                        "VIP secret",
                        interlocutor="alice",
                        audience=["group:vip"],
                    )
                assert rem_err.value.code == "invalid_request"
            finally:
                mem_group.close()
        finally:
            client.close()


def test_retain_source_turns_group_uri_escaping_and_single_connection(tmp_path, monkeypatch):
    import sqlite3 as _sqlite3
    from starling.dashboard.routes import client as client_routes

    assert not hasattr(client_routes, "_group_contains_holder")
    special_dir = tmp_path / "dir #1 %20 test"
    special_dir.mkdir()
    monkeypatch.setenv("STARLING_DATA_DIR", str(special_dir))
    app, _fakes = _make_app(special_dir)
    with TestClient(app) as tc:
        tc.app.state.pool._monotonic_ms = _Clock()
        client = _connect_tc(tc)
        try:
            client.create_world("w1")
            with tc.app.state.pool.lease("w1") as eng:
                eng._core.frontier.record_group_membership(
                    eng.tenant, "alice", "team", "2026-01-01T00:00:00Z", eng._core.conn
                )
                eng._core.frontier.record_group_membership(
                    eng.tenant, "bob", "team", "2026-01-01T00:00:00Z", eng._core.conn
                )
                eng = None

            real_connect = _sqlite3.connect
            ro_uris: list[str] = []

            def spy_connect(database, *args, **kwargs):
                if kwargs.get("uri") and isinstance(database, str) and "mode=ro" in database:
                    ro_uris.append(database)
                return real_connect(database, *args, **kwargs)

            monkeypatch.setattr(_sqlite3, "connect", spy_connect)

            alice_mem = client.open("w1", holder="alice")
            try:
                res = alice_mem.retain_source_turns(
                    "grp-special-dir",
                    [
                        {
                            "speaker": "alice",
                            "text": "Turn 1 for team",
                            "session_id": "s1",
                            "turn_index": 0,
                            "audience": ["group:team"],
                            "observed_at": "2026-06-01T00:00:01Z",
                        },
                        {
                            "speaker": "bob",
                            "text": "Turn 2 for team",
                            "session_id": "s1",
                            "turn_index": 1,
                            "audience": ["group:team"],
                            "observed_at": "",
                        },
                    ],
                    ["alice", "bob"],
                )
                assert res.outcome == "accepted"
                assert res.turns == 2
                # Group authorization runs inside C++ write transaction — zero Python RO connections opened.
                assert ro_uris == []
            finally:
                alice_mem.close()

            carol_mem = client.open("w1", holder="carol")
            try:
                with pytest.raises(WorldError) as err:
                    carol_mem.retain_source_turns(
                        "grp-nonmember",
                        [{
                            "speaker": "alice",
                            "text": "Carol not in team",
                            "session_id": "s1",
                            "turn_index": 0,
                            "audience": ["group:team"],
                            "observed_at": "2026-06-01T00:00:01Z",
                        }],
                        ["alice", "bob", "carol"],
                    )
                assert err.value.code == "invalid_request"
            finally:
                carol_mem.close()
        finally:
            client.close()


def test_holder_matching_tenant_id_reserved_prefix_and_group_departure_race(tmp_path):
    """P1 #1 & P1 #3: holder == tenant never inherits private evidence; reserved namespace blocked; departure rolls back."""
    app, fakes = _make_app(tmp_path)
    with TestClient(app) as tc:
        tc.app.state.pool._monotonic_ms = _Clock()
        client = _connect_tc(tc)
        try:
            client.create_world("w-sec")
            # P1 #1: reserved internal namespace rejected on open.
            with pytest.raises(WorldError) as bad_open:
                client.open("w-sec", holder="__system_tenant__:w-sec")
            assert bad_open.value.code == "invalid_request"

            with tc.app.state.pool.lease("w-sec") as eng:
                eng._core.frontier.record_group_membership(
                    eng.tenant, "alice", "grp", "2026-01-01T00:00:00Z", eng._core.conn
                )
                eng._core.frontier.record_group_membership(
                    eng.tenant, "bob", "grp", "2026-01-01T00:00:00Z", eng._core.conn
                )
                db_p = eng._db_path
                tnt = eng.tenant
                eng = None
            tc.app.state.pool.close_world("w-sec")
            with sqlite3.connect(db_p) as _c:
                _c.execute(
                    "UPDATE cognizer_group_membership SET left_at=? "
                    "WHERE tenant_id=? AND cognizer_id='alice' AND group_id='grp'",
                    ("2026-01-01T00:00:02Z", tnt),
                )
                _c.commit()

            alice = client.open("w-sec", holder="alice")
            try:
                fakes[-1].set_default_response(_SECRET_COMMIT_JSON, True, "")
                cm = alice.remember_event(
                    "rem-alice-priv",
                    "alice owes secret report",
                    interlocutor="bob",
                    audience=["alice"],
                )
                with tc.app.state.pool.lease("w-sec") as eng:
                    _core.CommitmentEngine(eng._rt.adapter).create_from_statement(
                        cm.statement_ids[0], eng.tenant, "2026-06-05T00:00:00Z", "2026-06-01T00:00:00Z"
                    )
                    eng.tick("2026-06-01T00:10:00Z")
                    eng = None

                priv_src = alice.retain_source_turns(
                    "src-alice-priv",
                    [{
                        "speaker": "alice",
                        "text": "Private vault note for alice alone",
                        "session_id": "s-sec",
                        "turn_index": 0,
                        "audience": ["alice"],
                        "observed_at": "2026-06-01T00:00:01Z",
                    }],
                    ["alice"],
                )
            finally:
                alice.close()

            # Holder named identical to tenant ("w-sec") must NEVER inherit Alice's private source/commitment.
            tenant_holder = client.open("w-sec", holder="w-sec", read_only=True)
            try:
                cid = priv_src.unit_content_ids[0]
                assert tenant_holder.resolve_source_units([cid], as_of="2026-06-02T00:00:00Z")[cid] == "missing"
                assert tenant_holder.commitments(about="secret", as_of="2026-06-02T00:00:00Z") == []
                assert tenant_holder.plan_query(
                    "Private vault note", as_of="2026-06-02T00:00:00Z"
                ).source_results == ()
            finally:
                tenant_holder.close()

            # P1 #3: Alice departed grp at 00:00:02Z; seq is already >= 2, so C++ atomic write refuses alice.
            alice_grp = client.open("w-sec", holder="alice")
            try:
                with pytest.raises(WorldError) as dep_err:
                    alice_grp.retain_source_turns(
                        "grp-after-depart",
                        [{
                            "speaker": "bob",
                            "text": "Post departure group secret",
                            "session_id": "s-grp",
                            "turn_index": 0,
                            "audience": ["group:grp"],
                        }],
                        ["alice", "bob"],
                    )
                assert dep_err.value.code == "invalid_request"
            finally:
                alice_grp.close()
        finally:
            client.close()


def test_http_client_nanosecond_and_year9999_as_of_roundtrip(tmp_path):
    """Cross-repo coordination: HTTP ClientApp -> routes/client.py -> _memory_core -> C++ accept
    full 1-9 digit nanosecond UTC and year-9999 as_of without rounding or OverflowError."""
    app, _fakes = _make_app(tmp_path)
    with TestClient(app) as tc:
        tc.app.state.pool._monotonic_ms = _Clock()
        client = _connect_tc(tc)
        try:
            client.create_world("w-ns")
            alice = client.open("w-ns", holder="alice")
            try:
                nano = "2026-06-01T02:00:00.123456789Z"
                nano_early = "2026-06-01T02:00:00.123456781Z"
                y9999 = "9999-12-31T23:59:59.5Z"
                ret = alice.retain_source_turns(
                    "ns-key",
                    [{
                        "speaker": "alice",
                        "text": "Nano precision line",
                        "session_id": "s-ns",
                        "turn_index": 0,
                        "audience": ["alice"],
                        "observed_at": nano_early,
                    }],
                    ["alice"],
                    created_at=nano_early,
                )
                with pytest.raises(EventConflict) as conflict:
                    alice.retain_source_turns(
                        "ns-key",
                        [{
                            "speaker": "alice",
                            "text": "Nano precision line",
                            "session_id": "s-ns",
                            "turn_index": 0,
                            "audience": ["alice"],
                            "observed_at": nano,
                        }],
                        ["alice"],
                        created_at=nano,
                    )
                assert conflict.value.code == "event_conflict"

                alice.embed_pending("2026-06-01T02:01:00Z")
                cid = ret.unit_content_ids[0]
                for ts in (nano, y9999):
                    assert alice.resolve_source_units([cid], as_of=ts)[cid].text == "Nano precision line"
                    assert alice.plan_query("Nano precision line", as_of=ts).source_results
                    alice.working_set("alice", goal="Nano", as_of=ts)
                    assert alice.nested_beliefs("bob", as_of=ts) == []
                    assert alice.commitments(as_of=ts) == []
            finally:
                alice.close()
        finally:
            client.close()


def test_http_client_0042_advance_and_use_holder_cutoff_roundtrip(tmp_path):
    """Contract 0042 HTTP/SDK E2E: resolved_audience, advance_holder_cutoff, control-byte rejection, and use_holder_cutoff across all 5 reads."""
    app, _fakes = _make_app(tmp_path)
    with TestClient(app) as tc:
        tc.app.state.pool._monotonic_ms = _Clock()
        client = _connect_tc(tc)
        try:
            client.create_world("w-cut")
            with tc.app.state.pool.lease("w-cut") as eng:
                eng._core.frontier.record_group_membership(
                    eng.tenant, "alice", "crew", "2026-06-01T00:00:00Z", eng._core.conn
                )
                eng._core.frontier.record_group_membership(
                    eng.tenant, "bob", "crew", "2026-06-01T00:00:00Z", eng._core.conn
                )
                eng = None

            alice = client.open("w-cut", holder="alice")
            try:
                # Reject control byte in holder_id / audience cleanly as invalid_request (400).
                with pytest.raises(WorldError) as ctrl_err:
                    alice.remember_event("k-bad-ctrl", "hi", interlocutor="bob\n")
                assert ctrl_err.value.code == "invalid_request"

                ret = alice.retain_source_turns(
                    "k-cut-http",
                    [{
                        "speaker": "alice",
                        "text": "Orbital docking at 2026-06-20",
                        "session_id": "s-http-cut",
                        "turn_index": 0,
                        "audience": ["group:crew"],
                        "observed_at": "2026-06-20T00:00:00Z",
                    }],
                    ["alice", "bob"],
                    advance_holder_cutoff=True,
                )
                assert ret.outcome == "accepted"
                assert ret.resolved_audience == ("alice", "bob")
                ret_replay = alice.retain_source_turns(
                    "k-cut-http",
                    [{
                        "speaker": "alice",
                        "text": "Orbital docking at 2026-06-20",
                        "session_id": "s-http-cut",
                        "turn_index": 0,
                        "audience": ["group:crew"],
                        "observed_at": "2026-06-20T00:00:00Z",
                    }],
                    ["alice", "bob"],
                    advance_holder_cutoff=True,
                )
                assert ret_replay.outcome == "idempotent"
                assert ret_replay.resolved_audience == ("alice", "bob")

                with tc.app.state.pool.lease("w-cut") as eng:
                    with sqlite3.connect(eng._db_path) as conn:
                        conn.execute(
                            "INSERT INTO statements("
                            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,predicate,"
                            "object_kind,object_value,canonical_object_hash,canonical_object_hash_version,"
                            "modality,polarity,confidence,observed_at,salience,affect_json,activation,"
                            "last_accessed,provenance,evidence_json,perceived_by_json,audience_authoritative,"
                            "consolidation_state,review_status,nesting_depth,created_at,updated_at) VALUES "
                            "('s-h-leaf','w-cut','bob','first_person','cognizer','alice','knows','str','orbital code',"
                            "'h-hl','v1','believes','pos',0.9,'2026-06-18T00:00:00Z',0.8,'{}',0.0,"
                            "'2026-06-18T00:00:00Z','user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,"
                            "'2026-06-18T00:00:00Z','2026-06-18T00:00:00Z'),"
                            "('s-h-nest','w-cut','alice','first_person','cognizer','bob','believes','statement','s-h-leaf',"
                            "'h-hn','v1','believes','pos',0.85,'2026-06-18T00:00:00Z',0.7,'{}',0.0,"
                            "'2026-06-18T00:00:00Z','tom_inferred','[]','[\"alice\"]',1,'consolidated','approved',1,"
                            "'2026-06-18T00:00:00Z','2026-06-18T00:00:00Z'),"
                            "('s-h-cm','w-cut','alice','first_person','cognizer','bob','promises','str','deliver docking log',"
                            "'h-hc','v1','COMMITS','pos',0.9,'2026-06-18T00:00:00Z',0.9,'{}',0.0,"
                            "'2026-06-18T00:00:00Z','user_input','[]','[\"alice\",\"bob\"]',1,'consolidated','approved',0,"
                            "'2026-06-18T00:00:00Z','2026-06-18T00:00:00Z')"
                        )
                        conn.execute(
                            "INSERT INTO commitments(tenant_id,stmt_id,state,broken_count,deadline,created_at,updated_at) VALUES "
                            "('w-cut','s-h-cm','ACTIVE',0,'2026-07-01T00:00:00Z','2026-06-18T00:00:00Z','2026-06-18T00:00:00Z')"
                        )
                        conn.commit()
                    eng = None

                alice.embed_pending("2026-06-21T00:00:00Z")
                cid = ret.unit_content_ids[0]
                early = "2026-06-05T00:00:00Z"

                assert alice.resolve_source_units([cid], as_of=early)[cid] == "missing"
                assert alice.plan_query("Orbital docking at 2026-06-20", as_of=early).source_results == ()
                assert "deliver docking log" not in alice.working_set("bob", goal="Orbital", as_of=early).render
                assert alice.nested_beliefs("bob", as_of=early) == []
                assert alice.commitments(about="docking", as_of=early) == []

                assert alice.resolve_source_units([cid], as_of=early, use_holder_cutoff=True)[cid].text == "Orbital docking at 2026-06-20"
                assert alice.plan_query("Orbital docking at 2026-06-20", as_of=early, use_holder_cutoff=True).source_results
                assert "deliver docking log" in alice.working_set("bob", goal="Orbital", as_of=early, use_holder_cutoff=True).render
                assert len(alice.nested_beliefs("bob", as_of=early, use_holder_cutoff=True)) == 1
                assert len(alice.commitments(about="docking", as_of=early, use_holder_cutoff=True)) == 1
            finally:
                alice.close()
        finally:
            client.close()


def test_admin_list_snapshots_returns_digest_and_note(tmp_path):
    app, _fakes = _make_app(tmp_path)
    with TestClient(app) as tc:
        tc.app.state.pool._monotonic_ms = _Clock()
        client = _connect_tc(tc)
        try:
            client.create_world("w-snaps")
            snap = client.snapshot("w-snaps", note="checkpoint | actio.legacy_as_of={\"alice\":\"2026-06-01T00:00:00Z\"}")
            snaps = client.list_snapshots("w-snaps")
            assert len(snaps) == 1
            assert snaps[0]["snapshot_id"] == snap["snapshot_id"]
            assert snaps[0]["digest"] == snap["digest"]
            assert "actio.legacy_as_of=" in snaps[0]["note"]
            assert "path" not in snaps[0]
        finally:
            client.close()
