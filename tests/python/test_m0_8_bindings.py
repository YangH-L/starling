"""M0.8 pybind binding smoke tests.

Verifies that every M0.8 class is importable from _core, constructable from a
SqliteAdapter, and that its connection-free Python methods are callable without
error on a freshly opened temporary database.
"""

import sqlite3

import pytest
from starling import _core

NOW = "2026-05-27T10:00:00Z"


@pytest.fixture
def adapter(tmp_path):
    return _core.SqliteAdapter.open(str(tmp_path / "m0_8.db"))


def _seed_statement(adapter, stmt_id, tenant="default",holder="alice",subject="bob"):
    with sqlite3.connect(str(adapter.db_path)) as conn:
        conn.execute(
            "INSERT INTO statements("
            "id,tenant_id,holder_id,holder_perspective,subject_kind,subject_id,"
            "predicate,object_kind,object_value,canonical_object_hash,modality,"
            "polarity,confidence,observed_at,salience,affect_json,activation,"
            "last_accessed,provenance,created_at,updated_at) "
            "VALUES(?,?,?,'first_person','cognizer',?,'knows','str','x',?,"
            "'believes','pos',0.9,?,0.5,'{}',0.0,?,'user_input',?,?)",
            (stmt_id, tenant, holder, subject, f"h-{tenant}-{stmt_id}", NOW, NOW, NOW, NOW),
        )


# ── ReplayScheduler ───────────────────────────────────────────────────────────

class TestReplayScheduler:
    def test_class_exists(self):
        assert hasattr(_core, "ReplayScheduler")

    def test_construct(self, adapter):
        rs = _core.ReplayScheduler(adapter)
        assert rs is not None

    def test_enforce_oscillation_guard(self, adapter):
        rs = _core.ReplayScheduler(adapter)
        result = rs.enforce_oscillation_guard()
        assert isinstance(result, int)

    def test_sweep_volatile_ttl(self, adapter):
        rs = _core.ReplayScheduler(adapter)
        result = rs.sweep_volatile_ttl(NOW)
        assert isinstance(result, int)

    def test_run_decay_empty(self, adapter):
        rs = _core.ReplayScheduler(adapter)
        result = rs.run_decay([], NOW)
        assert isinstance(result, int)

    def test_tick_online_returns_stats(self, adapter):
        rs = _core.ReplayScheduler(adapter)
        stats = rs.tick_online(NOW)
        assert hasattr(stats, "sampled")

    def test_run_idle(self, adapter):
        rs = _core.ReplayScheduler(adapter)
        stats = rs.run_idle(NOW)
        assert hasattr(stats, "sampled")

    def test_run_sleep(self, adapter):
        rs = _core.ReplayScheduler(adapter)
        stats = rs.run_sleep(NOW)
        assert hasattr(stats, "sampled")


# ── ReconsolidationEngine ─────────────────────────────────────────────────────

class TestReconsolidationEngine:
    def test_class_exists(self):
        assert hasattr(_core, "ReconsolidationEngine")

    def test_construct(self, adapter):
        re = _core.ReconsolidationEngine(adapter)
        assert re is not None

    def test_close_due_windows(self, adapter):
        re = _core.ReconsolidationEngine(adapter)
        result = re.close_due_windows(NOW)
        assert isinstance(result, int)

    def test_tick_one_batch(self, adapter):
        re = _core.ReconsolidationEngine(adapter)
        stats = re.tick_one_batch(NOW)
        assert hasattr(stats, "events_processed")

    def test_reconsolidate_no_op(self, adapter):
        re = _core.ReconsolidationEngine(adapter)
        # no-op: stmt_id doesn't exist — must not raise
        re.reconsolidate("nonexistent-stmt", "test.event", "abc123", 1.0, NOW)


# ── ProjectionMaintainer ──────────────────────────────────────────────────────

class TestProjectionMaintainer:
    def test_class_exists(self):
        assert hasattr(_core, "ProjectionMaintainer")

    def test_construct(self, adapter):
        pm = _core.ProjectionMaintainer(adapter)
        assert pm is not None

    def test_tick_one_batch(self, adapter):
        pm = _core.ProjectionMaintainer(adapter)
        stats = pm.tick_one_batch(NOW)
        assert hasattr(stats, "events_processed")

    def test_rebuild_projection_returns_report(self, adapter):
        pm = _core.ProjectionMaintainer(adapter)
        report = pm.rebuild_projection("proj_holder_state_time", NOW)
        assert hasattr(report, "truncation_suspected")
        assert isinstance(report.truncation_suspected, bool)

    def test_rebuild_report_class_exists(self):
        assert hasattr(_core, "RebuildReport")

    def test_rebuild_projection_with_injected_count(self, adapter):
        pm = _core.ProjectionMaintainer(adapter)
        report = pm.rebuild_projection_with_injected_count(
            "proj_holder_state_time", 0, NOW
        )
        assert hasattr(report, "truncation_suspected")


# ── CommonGroundWriter ────────────────────────────────────────────────────────

class TestCommonGroundWriter:
    def test_class_exists(self):
        assert hasattr(_core, "CommonGroundWriter")

    def test_construct(self, adapter):
        cgw = _core.CommonGroundWriter(adapter)
        assert cgw is not None

    def test_sweep_timeout_downgrade(self, adapter):
        cgw = _core.CommonGroundWriter(adapter)
        result = cgw.sweep_timeout_downgrade(NOW)
        assert isinstance(result, int)

    def test_assert_and_acknowledge(self, adapter):
        _seed_statement(adapter, "stmt-001")
        cgw = _core.CommonGroundWriter(adapter)
        cg_id = cgw.assert_(
            "default", "stmt-001", ["alice", "bob"], NOW
        )
        assert isinstance(cg_id, str)
        cgw.acknowledge(cg_id, "alice", NOW)

    def test_assert_and_repair(self, adapter):
        _seed_statement(adapter, "stmt-002")
        cgw = _core.CommonGroundWriter(adapter)
        cg_id = cgw.assert_("default", "stmt-002", ["alice"], NOW)
        cgw.repair(cg_id, "alice", NOW)

    def test_assert_and_withdraw(self, adapter):
        _seed_statement(adapter, "stmt-003")
        cgw = _core.CommonGroundWriter(adapter)
        cg_id = cgw.assert_("default", "stmt-003", ["alice"], NOW)
        cgw.withdraw(cg_id, "alice", NOW)


# ── PersonaContainer + AnchorStatement ───────────────────────────────────────

class TestPersonaContainer:
    def test_class_exists(self):
        assert hasattr(_core, "PersonaContainer")

    def test_anchor_statement_class_exists(self):
        assert hasattr(_core, "AnchorStatement")

    def test_construct(self, adapter):
        pc = _core.PersonaContainer(adapter)
        assert pc is not None

    def test_rebuild_empty_sources(self, adapter):
        pc = _core.PersonaContainer(adapter)
        pc.rebuild("default", "holder-001", [], "2026-05-30T10:00:00Z")

    def test_rebuild_with_anchors(self, adapter):
        pc = _core.PersonaContainer(adapter)
        a = _core.AnchorStatement(
            stmt_id="s1",
            anchor_type="self_model_anchor",
            dimension="traits",
            value="curious",
            confidence=0.9,
        )
        _seed_statement(adapter,"s1",holder="holder-001",subject="holder-001")
        with sqlite3.connect(str(adapter.db_path)) as conn:
            conn.execute("UPDATE statements SET predicate='traits',object_value='curious',consolidation_state='consolidated' WHERE id='s1'")
            from ifc2_fixture import authorize
            authorize(conn,"s1","default",["holder-001"])
        pc.rebuild("default", "holder-001", [a], "2026-05-30T10:00:00Z")
        view = pc.read("default", "holder-001")
        assert view.dimensions == {"traits": "curious"}
        assert view.source_statement_ids == {"traits": ["s1"]}

    def test_concurrent_rebuild_error_exists(self):
        assert hasattr(_core, "ConcurrentRebuildError")


# ── CommonGroundContainer ─────────────────────────────────────────────────────

class TestCommonGroundContainer:
    def test_class_exists(self):
        assert hasattr(_core, "CommonGroundContainer")

    def test_construct(self, adapter):
        cgc = _core.CommonGroundContainer(adapter)
        assert cgc is not None

    def test_rebuild_no_op(self, adapter):
        cgc = _core.CommonGroundContainer(adapter)
        cgc.rebuild("default", "cg-ref-001", "2026-05-30T10:00:00Z")


# ── Python subpackage re-exports ──────────────────────────────────────────────

class TestSubpackageImports:
    def test_replay_subpackage(self):
        from starling.replay import ReplayScheduler, ReplayStats
        assert ReplayScheduler is _core.ReplayScheduler
        assert ReplayStats is _core.ReplayStats

    def test_reconsolidation_subpackage(self):
        from starling.reconsolidation import ReconsolidationEngine, EngineStats
        assert ReconsolidationEngine is _core.ReconsolidationEngine
        assert EngineStats is _core.EngineStats

    def test_neocortex_subpackage(self):
        from starling.neocortex import (
            PersonaContainer, CommonGroundContainer,
            AnchorStatement, ConcurrentRebuildError,
        )
        assert PersonaContainer is _core.PersonaContainer

    def test_projection_subpackage(self):
        from starling.projection import ProjectionMaintainer, RebuildReport, MaintainerStats
        assert ProjectionMaintainer is _core.ProjectionMaintainer
        assert RebuildReport is _core.RebuildReport
