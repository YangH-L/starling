import pytest
from fastapi.testclient import TestClient

from starling import _core
from starling.dashboard import DashboardConfig, create_app
from starling.dashboard.engine import DashboardEngine

_STUB_JSON = (
    '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
    '"subject":"Bob","predicate":"responsible_for","object":"auth",'
    '"modality":"BELIEVES","polarity":"POS","nesting_depth":0}]'
)

_COMMITS_JSON = (
    '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
    '"subject":"self","predicate":"owes","object":"send the report",'
    '"modality":"COMMITS","polarity":"POS","nesting_depth":0}]'
)


def test_commits_statement_auto_materializes_commitment(tmp_path):
    """REGRESSION: a remembered commits-modality statement (the pipeline stores the
    canonical lowercase 'commits') must auto-materialize an ACTIVE commitment when
    the PolicyEngine runs on tick. The engine compared modality == "COMMITS" (upper)
    while statements store 'commits' (lower), so auto-materialization silently never
    fired — and the existing C++ tests seeded uppercase 'COMMITS', masking it."""
    import sqlite3
    db = str(tmp_path / "commit.db")
    cfg = DashboardConfig(db_path=db, token="")
    eng = DashboardEngine(cfg)
    fake = _core.FakeLLMAdapter(); fake.set_default_response(_COMMITS_JSON, True, "")
    eng.llm = fake
    client = TestClient(create_app(cfg, engine=eng))

    assert client.post("/api/remember", json={"text": "I owe sending the report"}).status_code == 200
    for _ in range(10):
        if client.post("/api/tick", json={}).json()["dispatched"] == 0:
            break
    conn = sqlite3.connect(db)
    active = conn.execute("SELECT COUNT(*) FROM commitments WHERE state='ACTIVE'").fetchone()[0]
    conn.close()
    assert active >= 1, "commits statement did not auto-materialize a commitment"


def _engine_with_llm(db):
    cfg = DashboardConfig(db_path=db, token="")
    eng = DashboardEngine(cfg)
    fake = _core.FakeLLMAdapter(); fake.set_default_response(_STUB_JSON, True, "")
    eng.llm = fake
    return cfg, eng


@pytest.fixture
def client(tmp_path):
    cfg, eng = _engine_with_llm(str(tmp_path / "cmd.db"))
    return TestClient(create_app(cfg, engine=eng))


def test_remember_then_tick(client):
    r = client.post("/api/remember", json={"text": "Bob owns auth"})
    assert r.status_code == 200 and r.json()["outcome"] in ("accepted", "idempotent")
    t = client.post("/api/tick", json={})
    assert t.status_code == 200 and set(t.json()) == {
        "embedded", "fired", "broken", "auto_withdrawn",
        "replay_sampled", "consolidated", "ttl_archived",
        "projected", "dispatched", "stage_timings_ms", "stages_skipped"}


def test_recall_shape(client):
    client.post("/api/remember", json={"text": "Bob owns auth"})
    r = client.post("/api/recall", json={"query": "auth", "k": 5})
    assert r.status_code == 200 and isinstance(r.json()["results"], list)


def test_recall_with_intent_goes_through_planner(client):
    client.post("/api/remember", json={"text": "Bob owns auth"})
    client.post("/api/tick", json={})
    r = client.post("/api/recall", json={
        "query": "auth", "intent": "FACT_LOOKUP", "k": 5})
    assert r.status_code == 200
    body = r.json()
    assert {"results", "context_pack", "abstained", "plan_steps"} <= set(body)
    assert [s["step"] for s in body["plan_steps"]][:3] == ["parse", "mask", "plan"]


def test_recall_invalid_intent_is_422_not_500(client):
    """REGRESSION: an intent not in _core.QueryIntent used to reach plan_query's
    getattr and blow up as AttributeError → 500. The route must reject it as 422."""
    r = client.post("/api/recall", json={
        "query": "auth", "intent": "about", "k": 5})
    assert r.status_code == 422
    assert r.json()["detail"] == "invalid_intent"


def test_recall_intent_receipt_additive_regression(client):
    """REGRESSION (Phase 0): plan_query gained a `receipt` block. The original
    six keys the interact page depends on MUST stay; the new attribution fields
    are purely additive; runtime_health stays hidden (honesty: never populated)."""
    client.post("/api/remember", json={"text": "Bob owns auth"})
    client.post("/api/tick", json={})
    body = client.post("/api/recall", json={
        "query": "auth", "intent": "FACT_LOOKUP", "k": 5}).json()
    # 1) the six legacy keys remain (interact page contract)
    assert {"results", "context_pack", "abstained", "abstention_reason",
            "plan_steps", "scopes_searched"} <= set(body)
    # 2) the new receipt block is present with the previously-dropped fields
    rc = body["receipt"]
    assert {"filters_applied", "candidate_counts", "score_breakdown",
            "frontier_masked_count", "evidence_erased_count", "sufficiency_status",
            "degraded_paths", "trace_id", "query_id"} <= set(rc)
    assert isinstance(rc["filters_applied"], list)
    assert {"fetched", "returned", "dropped_by_review"} <= set(rc["candidate_counts"])
    # 3) runtime_health is deliberately NOT surfaced (live-vs-roadmap honesty)
    assert "runtime_health" not in rc and "runtime_health" not in body


def test_remember_409_when_llm_unconfigured(tmp_path):
    cfg = DashboardConfig(db_path=str(tmp_path / "nollm.db"), token="")
    eng = DashboardEngine(cfg)            # llm unset
    c = TestClient(create_app(cfg, engine=eng))
    r = c.post("/api/remember", json={"text": "x"})
    assert r.status_code == 409 and r.json()["detail"] == "llm_not_configured"


def test_working_set_renders(client):
    r = client.get("/api/working_set", params={"interlocutor": "Alice"})
    assert r.status_code == 200 and "render" in r.json()


def test_forget_removes_from_recall(client):
    rid = client.post("/api/remember", json={"text": "Bob owns auth"}).json()
    sid = rid["statement_ids"][0]
    client.post("/api/tick", json={})
    assert client.post("/api/recall", json={"query": "auth", "k": 5}).json()["results"]
    f = client.post("/api/forget", json={"ids": [sid]})
    assert f.status_code == 200 and f.json()["forgotten"] == 1
    hits = client.post("/api/recall", json={"query": "auth", "k": 5}).json()["results"]
    assert all(h["id"] != sid for h in hits)   # forgotten id 不再出现在 recall


def test_forget_idempotent(client):
    f = client.post("/api/forget", json={"ids": ["nope"]})
    assert f.status_code == 200 and f.json()["forgotten"] == 0


def test_recall_includes_statement_id(client):
    client.post("/api/remember", json={"text": "Bob owns auth"})
    client.post("/api/tick", json={})
    hits = client.post("/api/recall", json={"query": "auth", "k": 5}).json()["results"]
    assert hits and all("id" in h and h["id"] for h in hits)


def test_recall_holder_override(client):
    # Statement written under a non-default holder ("agent"); dashboard agent="self".
    client.post("/api/remember", json={"text": "Bob owns auth", "holder": "agent"})
    client.post("/api/tick", json={})
    # Default recall holder (dashboard agent "self") must NOT see the agent-held row.
    miss = client.post("/api/recall", json={"query": "auth", "k": 5}).json()["results"]
    assert not any(h["subject"] == "Bob" for h in miss)
    # Explicit holder="agent" round-trips and recalls it (P3.b2 plugin holder).
    hit = client.post(
        "/api/recall", json={"query": "auth", "k": 5, "holder": "agent"}).json()["results"]
    assert any(h["subject"] == "Bob" for h in hit)


def test_recall_perspective_case_insensitive(client):
    client.post("/api/remember", json={"text": "Bob owns auth"})
    client.post("/api/tick", json={})
    # Uppercase perspective must still match the lowercase-stored value.
    hits = client.post(
        "/api/recall", json={"query": "auth", "k": 5, "perspective": "FIRST_PERSON"}
    ).json()["results"]
    assert any(h["subject"] == "Bob" for h in hits)


def test_recall_with_intent_degrades_gracefully_without_500(tmp_path, monkeypatch):
    """R77: dashboard POST /api/recall (intent path) uses strict=False, include_volatile=False
    so an unavailable query embedder degrades in the receipt instead of raising HTTP 500."""
    import starling
    monkeypatch.setenv("OPENAI_API_KEY", "test-key")
    cfg, eng = _engine_with_llm(str(tmp_path / "degraded.db"))
    eng._core.set_embedder(starling.make_openai_embedder(
        model="stub", dim=8, timeout_ms=10, base_url="unsupported-starling-test://invalid"))
    c = TestClient(create_app(cfg, engine=eng))
    r = c.post("/api/recall", json={"query": "auth", "intent": "FACT_LOOKUP", "k": 5})
    assert r.status_code == 200
    body = r.json()
    assert body["results"] == []
    assert any(d["path"] == "semantic_index" for d in body["receipt"]["degraded_paths"])


def test_working_set_preserves_pre_m5_dashboard_route_defaults(tmp_path):
    """R77: dashboard GET /api/working_set passes include_volatile=False,
    strict_holder_scope=False rather than M5 strict/volatile defaults."""
    cfg = DashboardConfig(db_path=str(tmp_path / "ws_r77.db"), token="")
    eng = DashboardEngine(cfg)
    fake = _core.FakeLLMAdapter()
    fake.set_default_response(
        '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
        '"subject":"Alice","predicate":"prefers","object":"espresso",'
        '"modality":"BELIEVES","polarity":"POS","nesting_depth":0}]',
        True, "")
    eng.llm = fake
    eng.remember("Alice prefers espresso", interlocutor="Alice")
    eng.embed_pending("2026-06-01T00:01:00Z")  # stays volatile (no tick consolidation)

    # Engine direct defaults surface volatile + strict interlocutor block (## About Alice).
    direct = eng.working_set("Alice", holder="self", goal="Alice prefers espresso")
    assert "## About Alice" in direct["render"]
    assert "espresso" in direct["render"]

    # Dashboard route preserves pre-M5 behavior (include_volatile=False, strict_holder_scope=False).
    c = TestClient(create_app(cfg, engine=eng))
    r = c.get("/api/working_set", params={"interlocutor": "Alice", "goal": "Alice prefers espresso"})
    assert r.status_code == 200
    route_render = r.json()["render"]
    assert "## About Alice" not in route_render
    assert "espresso" not in route_render


def test_recall_route_preserves_filter_source_by_tau_false(tmp_path):
    """P2 #10: legacy POST /api/recall keeps filter_source_by_tau=False unlike M5 client route."""
    cfg = DashboardConfig(
        db_path=str(tmp_path / "tau_route.db"),
        token="",
        source_lane_enabled=True,
        source_lane_tau_source=0.9999,
        source_lane_model="stub",
        source_lane_dim=8,
    )
    eng = DashboardEngine(cfg)
    fake = _core.FakeLLMAdapter()
    fake.set_default_response(
        '[{"holder":"self","holder_perspective":"FIRST_PERSON",'
        '"subject":"Alice","predicate":"owns","object":"roadmap",'
        '"modality":"BELIEVES","polarity":"POS","nesting_depth":0}]',
        True,
        "",
    )
    eng.llm = fake
    try:
        import sqlite3
        eng.remember("Alice owns roadmap", interlocutor="Alice")
        # Consolidate statement so planner does not abstain cleanly, and add a sub-tau source turn.
        with sqlite3.connect(cfg.db_path) as _c:
            _c.execute("PRAGMA busy_timeout = 5000")
            _c.execute(
                "UPDATE statements SET consolidation_state='consolidated' WHERE subject_id='Alice'"
            )
            _c.commit()
        eng.retain_source_turns(
            "tau-route-1",
            [{
                "speaker": "alice",
                "text": "Quarterly review Thursday.",
                "session_id": "s1",
                "turn_index": 0,
                "audience": ["self", "alice"],
                "observed_at": "2026-06-01T00:00:01Z",
            }],
            ["self", "alice"],
        )
        eng.embed_pending("2026-06-01T00:02:00Z")
        c = TestClient(create_app(cfg, engine=eng))
        r = c.post("/api/recall", json={"query": "Alice owns roadmap", "intent": "FACT_LOOKUP", "k": 5})
        assert r.status_code == 200
        body = r.json()
        assert body["abstained"] is False
        assert len(body["source_results"]) == 1

        # By contrast, default M5 plan_query filters sub-tau source hits before RRF.
        m5 = eng.plan_query("Alice owns roadmap", holder="self", intent="FACT_LOOKUP", k=5)
        assert m5["abstained"] is False
        assert m5["source_results"] == []
    finally:
        eng.close()
