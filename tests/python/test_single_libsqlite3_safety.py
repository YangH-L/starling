"""Regression tests guaranteeing Starling never opens C++-owned WAL world DBs
through Python's `sqlite3` module in the same process as `_core` (single-libsqlite3
invariant).

When Python bundles its own SQLite (e.g., uv / python-build-standalone on macOS, or
Ubuntu system Python vs `/usr/local/lib/libsqlite3.so`), opening a C++-owned WAL DB
through Python's `sqlite3` concurrently with `_core` (`world_stats` /
`world_take_auto_snapshot` / writes) triggers POSIX WAL `-shm` corruption / `SIGBUS`
(`cluster_pagein past EOF`). Routing `queries.open_ro`, `sample_embed_depth`, and
`_reembed` through C++ `_core` ensures every access to a world DB uses one single
`libsqlite3` instance.
"""
from __future__ import annotations

import os
import sqlite3
import threading
from pathlib import Path

import pytest

from starling import _core
from starling.dashboard import DashboardConfig, queries
from starling.dashboard.engine import DashboardEngine

_STUB = (
    '[{"holder":"self","holder_perspective":"FIRST_PERSON","subject":"Bob",'
    '"predicate":"responsible_for","object":"auth","modality":"BELIEVES",'
    '"polarity":"POS","nesting_depth":0}]'
)


def _ban_python_sqlite_on_world_db(monkeypatch, db_path: str) -> None:
    """Fail immediately if Python's stdlib `sqlite3.connect` touches `db_path`."""
    target = os.path.realpath(db_path)
    real_connect = sqlite3.connect

    def _guarded(database, *args, **kwargs):
        raw = str(database)
        if raw.startswith("file:"):
            raw = raw[len("file:") :].split("?", 1)[0]
        if raw != ":memory:" and os.path.realpath(raw) == target:
            raise AssertionError(
                f"Python stdlib sqlite3.connect opened C++-owned world DB {db_path!r}"
            )
        return real_connect(database, *args, **kwargs)

    monkeypatch.setattr(sqlite3, "connect", _guarded)


def test_open_ro_and_sample_embed_depth_never_use_python_sqlite3(tmp_path, monkeypatch):
    cfg = DashboardConfig(db_path=str(tmp_path / "dashboard.db"), token="")
    eng = DashboardEngine(cfg)
    try:
        fake = _core.FakeLLMAdapter()
        fake.set_default_response(_STUB, True, "")
        eng.llm = fake
        eng.remember("Bob owns auth", holder="self")

        _ban_python_sqlite_on_world_db(monkeypatch, cfg.db_path)

        # 1. queries.open_ro must run entirely through C++ _core.
        with queries.open_ro(cfg.db_path) as conn:
            row = conn.execute(
                "SELECT COUNT(*) AS n FROM statements WHERE tenant_id = ?",
                ("default",),
            ).fetchone()
            assert row is not None
            assert row[0] >= 1
            assert row["n"] == row[0]
            assert dict(row) == {"n": row[0]}

        # 2. sample_embed_depth must read world DB through C++ _core (and still
        #    write host-only metrics.db via Python sqlite3).
        eng.sample_embed_depth()
        series = queries.metrics_embed_depth(cfg.db_path, "2020-01-01T00:00:00Z", 60)["series"]
        assert len(series) == 1
        assert series[0]["backlog_max"] >= 1
    finally:
        eng.close()


def test_reembed_clears_vectors_through_core_without_python_sqlite3(tmp_path, monkeypatch):
    cfg = DashboardConfig(db_path=str(tmp_path / "reembed.db"), token="")
    eng = DashboardEngine(cfg)
    try:
        fake = _core.FakeLLMAdapter()
        fake.set_default_response(_STUB, True, "")
        eng.llm = fake
        eng.remember("Bob owns auth", holder="self")

        # Seed a vector row via the C++ worker.
        eng.tick("2026-12-01T00:00:00Z")
        with queries.open_ro(cfg.db_path) as conn:
            before_vecs = conn.execute(
                "SELECT COUNT(*) FROM statement_vectors WHERE tenant_id = ?",
                ("default",),
            ).fetchone()[0]
        assert before_vecs >= 1

        _ban_python_sqlite_on_world_db(monkeypatch, cfg.db_path)

        # Direct C++ adapter clear must delete vectors through the single writer connection.
        deleted = eng._rt.adapter.clear_statement_vectors("default")
        assert deleted == before_vecs
        with queries.open_ro(cfg.db_path) as conn:
            mid_vecs = conn.execute(
                "SELECT COUNT(*) FROM statement_vectors WHERE tenant_id = ?",
                ("default",),
            ).fetchone()[0]
        assert mid_vecs == 0

        # Calling _reembed() with Python sqlite3 banned on db_path must never touch Python sqlite3.
        eng._reembed()
    finally:
        eng.close()


def test_open_ro_db_api_compatibility_and_read_only_enforcement(tmp_path):
    db = str(tmp_path / "compat.db")
    adapter = _core.SqliteAdapter.open(db)
    adapter.close()

    # Frozen read-only open after clean writer close must not create -wal/-shm sidecars.
    assert not Path(f"{db}-wal").exists()
    assert not Path(f"{db}-shm").exists()
    with queries.open_ro(db, frozen=True) as conn:
        rows = conn.execute(
            "SELECT ? AS s, ? AS i, ? AS f, ? AS b, ? AS n",
            ("hello", 42, 3.25, b"\x00\x01\xff", None),
        ).fetchall()
        assert len(rows) == 1
        r = rows[0]
        assert list(r.keys()) == ["s", "i", "f", "b", "n"]
        assert r[0] == "hello" and r["s"] == "hello"
        assert r[1] == 42 and r["i"] == 42
        assert r[2] == pytest.approx(3.25) and r["f"] == pytest.approx(3.25)
        assert r[3] == b"\x00\x01\xff" and r["b"] == b"\x00\x01\xff"
        assert r[4] is None and r["n"] is None
        assert dict(r) == {"s": "hello", "i": 42, "f": 3.25, "b": b"\x00\x01\xff", "n": None}

        # Physical read-only enforcement surfaces as sqlite3.OperationalError for callers.
        with pytest.raises(sqlite3.OperationalError):
            conn.execute(
                "INSERT INTO schema_migrations(version, applied_at) VALUES (999999, 'now')"
            )
        with pytest.raises(sqlite3.OperationalError):
            conn.execute("SELECT * FROM nonexistent_table_xyz")

    assert not Path(f"{db}-wal").exists()
    assert not Path(f"{db}-shm").exists()


def test_concurrent_open_ro_and_auto_snapshot_never_sigbus(tmp_path):
    """Direct concurrency stress matching the macOS dual-libsqlite3 SIGBUS crash."""
    root = tmp_path
    db = str(root / "dashboard.db")
    reg = _core.WorldRegistry.open(str(root), db, "default")
    adapter = _core.SqliteAdapter.open(db)
    stop = threading.Event()
    errors: list[BaseException] = []

    def _reader() -> None:
        try:
            while not stop.is_set():
                with queries.open_ro(db, frozen=False) as conn:
                    conn.execute("SELECT COUNT(*) FROM statements").fetchone()
        except BaseException as exc:  # noqa: BLE001
            errors.append(exc)

    t = threading.Thread(target=_reader, daemon=True)
    t.start()
    try:
        for _ in range(60):
            _core.world_stats(db, "default", frozen=False)
            _core.world_take_auto_snapshot(
                reg, "default", "interval", "2026-12-09T00:00:00Z"
            )
    finally:
        stop.set()
        t.join(timeout=5.0)
        adapter.close()
    assert errors == []
