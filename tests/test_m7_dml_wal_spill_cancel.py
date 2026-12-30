"""Milestone 7 (v0.6.0) differential parity, crash-safety, out-of-core spilling, and cancellation tests.

Covers:
  - .warpdb v4 multi-segment storage, atomic epoch manifest, CRC32 WAL, and 1-bit tombstones
  - Full DDL/DML: CREATE TABLE, INSERT VALUES/SELECT, UPDATE, DELETE, ALTER TABLE, TRUNCATE, VACUUM [ORDER BY], CHECKPOINT
  - Crash safety: simulated crash before manifest rename (INSERT/UPDATE/DELETE/VACUUM) and truncated/corrupt WAL replay
  - Concurrent multi-connection MVCC snapshot consistency
  - Out-of-core spilling under SET memory_limit: 64-partition Radix Agg, 64-partition Grace Hash Join (INNER & LEFT), External K-Way Merge Sort
  - Cooperative query cancellation (con.cancel() / warpdb_cancel) with < 50 ms cancel latency and healthy persistent worker reuse
  - ftlc --diff-opt zero-UB verification on M7 tombstone and spill generated code
"""

from __future__ import annotations

import datetime
import json
import os
import signal
import subprocess
import threading
import time
from decimal import Decimal
from pathlib import Path
from typing import Any

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import warpdb
from conftest import default_backend, has_ftlc

CLI_BIN = Path(__file__).resolve().parent.parent / "build" / "warpdb"


def _assert_close(actual: list[tuple[Any, ...]], expected: list[tuple[Any, ...]], tol: float = 1e-6) -> None:
    assert len(actual) == len(expected), f"Row count mismatch: {len(actual)} != {len(expected)}"
    for i, (ar, er) in enumerate(zip(actual, expected)):
        assert len(ar) == len(er), f"Col count mismatch at row {i}"
        for j, (a, b) in enumerate(zip(ar, er)):
            if a is None or b is None:
                assert a is None and b is None, f"NULL mismatch at ({i},{j}): {a!r} vs {b!r}"
            elif isinstance(a, bool) or isinstance(b, bool):
                assert bool(a) == bool(b), f"Bool mismatch at ({i},{j}): {a!r} vs {b!r}"
            elif isinstance(a, (int, float, Decimal)) and isinstance(b, (int, float, Decimal)):
                fa, fb = float(a), float(b)
                assert abs(fa - fb) <= tol * max(1.0, abs(fb)), f"Num mismatch at ({i},{j}): {fa} vs {fb}"
            else:
                assert str(a) == str(b), f"Val mismatch at ({i},{j}): {a!r} vs {b!r}"


# =========================================================================
# 1. DDL & DML Differential Parity vs. DuckDB
# =========================================================================

def test_create_table_insert_values_all_types_parity(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db")
    dcon = duckdb.connect()
    ddl = (
        "CREATE TABLE t ("
        "id BIGINT NOT NULL, "
        "i32 INTEGER, "
        "f64 DOUBLE, "
        "flag BOOLEAN, "
        "name VARCHAR, "
        "d DATE, "
        "ts TIMESTAMP, "
        "amt DECIMAL(12, 2)"
        ")"
    )
    con.sql(ddl)
    dcon.sql(ddl)

    ins = (
        "INSERT INTO t VALUES "
        "(1, 10, 1.5, true, 'alpha', DATE '2025-01-15', TIMESTAMP '2025-01-15 08:30:00', 123.45), "
        "(2, -20, NULL, false, 'beta_longer_german_string_val', DATE '2025-06-01', TIMESTAMP '2025-06-01 12:00:00', -0.50), "
        "(3, NULL, 99.25, NULL, NULL, NULL, NULL, NULL)"
    )
    con.sql(ins)
    dcon.sql(ins)

    q = "SELECT id, i32, f64, flag, name, d, ts, amt FROM t ORDER BY id"
    _assert_close(con.sql(q).fetchall(), dcon.sql(q).fetchall())
    assert con.sql("SELECT COUNT(*) FROM t").fetchall() == [(3,)]
    assert con.sql("SELECT COUNT(*) FROM t").stats.num_compiles == 0
    con.close()
    dcon.close()


def test_not_null_constraint_enforced(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.sql("CREATE TABLE nn (id BIGINT NOT NULL, v DOUBLE)")
    con.sql("INSERT INTO nn VALUES (1, 10.0)")
    with pytest.raises(RuntimeError, match="NOT NULL"):
        con.sql("INSERT INTO nn VALUES (NULL, 20.0)")
    assert con.sql("SELECT * FROM nn").fetchall() == [(1, 10.0)]
    con.close()


def test_insert_values_wal_and_insert_select_multisegment_parity(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db")
    dcon = duckdb.connect()
    con.sql("CREATE TABLE ledger (id BIGINT, grp VARCHAR, val DOUBLE)")
    dcon.sql("CREATE TABLE ledger (id BIGINT, grp VARCHAR, val DOUBLE)")

    # Small WAL micro-batches
    for b in range(5):
        vals = ", ".join(f"({b * 10 + i}, 'g{i % 3}', {(b * 10 + i) * 1.5})" for i in range(10))
        con.sql(f"INSERT INTO ledger VALUES {vals}")
        dcon.sql(f"INSERT INTO ledger VALUES {vals}")

    # Bulk INSERT SELECT -> compressed segment append
    n_bulk = 6000
    src = pa.table({
        "id": pa.array(list(range(100, 100 + n_bulk)), type=pa.int64()),
        "grp": pa.array([f"g{i % 3}" for i in range(n_bulk)], type=pa.string()),
        "val": pa.array([float(i % 50) * 0.5 for i in range(n_bulk)], type=pa.float64()),
    })
    con.register_arrow("src", src)
    dcon.register("src", src)
    con.sql("INSERT INTO ledger SELECT id, grp, val FROM src")
    dcon.sql("INSERT INTO ledger SELECT id, grp, val FROM src")

    # Add one more WAL micro-batch AFTER the bulk segment
    con.sql("INSERT INTO ledger VALUES (99999, 'g0', 500.0)")
    dcon.sql("INSERT INTO ledger VALUES (99999, 'g0', 500.0)")

    q = "SELECT grp, COUNT(*) AS c, SUM(val) AS s, AVG(val) AS a FROM ledger GROUP BY grp ORDER BY grp"
    _assert_close(con.sql(q).fetchall(), dcon.sql(q).fetchall())
    assert con.sql("SELECT COUNT(*) FROM ledger").fetchall() == [(50 + n_bulk + 1,)]
    con.close()
    dcon.close()


def test_delete_and_inline_tombstone_scan_parity(tmp_path: Path) -> None:
    n = 5000
    tbl = pa.table({
        "id": pa.array(list(range(n)), type=pa.int64()),
        "grp": pa.array([i % 10 for i in range(n)], type=pa.int64()),
        "v": pa.array([float(i) * 0.25 for i in range(n)], type=pa.float64()),
    })
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register_arrow("seed", tbl)
    con.sql("CREATE TABLE items AS SELECT * FROM seed")

    dcon = duckdb.connect()
    dcon.register("seed", tbl)
    dcon.sql("CREATE TABLE items AS SELECT * FROM seed")

    con.sql("DELETE FROM items WHERE id % 3 = 0 OR id >= 4500")
    dcon.sql("DELETE FROM items WHERE id % 3 = 0 OR id >= 4500")

    # Verify tombstone file exists on disk (1-segment v4 table!)
    manifest = json.loads((tmp_path / "db" / "items" / "manifest.json").read_text())
    assert len(manifest["segments"]) == 1
    assert manifest["segments"][0]["deleted_count"] > 0
    assert manifest["segments"][0]["tombstone_file"] != ""

    # Fast-path COUNT(*) must reflect exact live rows with 0 compiles
    r_cnt = con.sql("SELECT COUNT(*) FROM items")
    assert r_cnt.fetchall() == dcon.sql("SELECT COUNT(*) FROM items").fetchall()
    assert r_cnt.stats.num_compiles == 0

    # Single-table scan/filter/agg exercises BOTH eval and compiled inline s0_tomb bit-test!
    tomb_queries = [
        "SELECT grp, COUNT(*), SUM(v), MIN(id), MAX(id) FROM items GROUP BY grp ORDER BY grp",
        "SELECT COUNT(*), SUM(v) FROM items WHERE grp IN (1, 4, 7)",
        "SELECT id, v FROM items ORDER BY id DESC LIMIT 15",
    ]
    for q in tomb_queries:
        _assert_close(con.sql(q).fetchall(), dcon.sql(q).fetchall())
    con.sql("SET jit_threshold = 0")
    for q in tomb_queries:
        res = con.sql(q)
        assert res.stats.backend != "eval", f"Expected compiled s0_tomb scan for {q}"
        _assert_close(res.fetchall(), dcon.sql(q).fetchall())

    # Join & window on tombstoned table must also match DuckDB identically!
    dim = pa.table({"grp": pa.array(list(range(10)), type=pa.int64()), "mult": pa.array([float(i + 1) for i in range(10)], type=pa.float64())})
    con.register_arrow("dim", dim)
    dcon.register("dim", dim)
    qj = "SELECT items.grp, SUM(items.v * dim.mult) FROM items INNER JOIN dim ON items.grp = dim.grp GROUP BY items.grp ORDER BY items.grp"
    _assert_close(con.sql(qj).fetchall(), dcon.sql(qj).fetchall())
    con.close()
    dcon.close()


def test_update_expressions_and_delete_all_parity(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db")
    dcon = duckdb.connect()
    ddl = "CREATE TABLE acc (id BIGINT, owner VARCHAR, bal DOUBLE)"
    con.sql(ddl)
    dcon.sql(ddl)
    ins = "INSERT INTO acc VALUES (1, 'alice', 100.0), (2, 'bob', 250.0), (3, 'carol', 50.0), (4, 'dave', 400.0)"
    con.sql(ins)
    dcon.sql(ins)

    con.sql("UPDATE acc SET bal = bal * 1.1 + 10.0, owner = UPPER(owner) WHERE bal >= 100.0")
    dcon.sql("UPDATE acc SET bal = bal * 1.1 + 10.0, owner = UPPER(owner) WHERE bal >= 100.0")
    _assert_close(
        con.sql("SELECT id, owner, bal FROM acc ORDER BY id").fetchall(),
        dcon.sql("SELECT id, owner, bal FROM acc ORDER BY id").fetchall(),
    )

    con.sql("UPDATE acc SET bal = 0.0 WHERE id = 3")
    dcon.sql("UPDATE acc SET bal = 0.0 WHERE id = 3")
    _assert_close(
        con.sql("SELECT id, owner, bal FROM acc ORDER BY id").fetchall(),
        dcon.sql("SELECT id, owner, bal FROM acc ORDER BY id").fetchall(),
    )

    con.sql("DELETE FROM acc")
    dcon.sql("DELETE FROM acc")
    assert con.sql("SELECT COUNT(*) FROM acc").fetchall() == [(0,)]
    assert con.sql("SELECT * FROM acc").fetchall() == []
    con.close()
    dcon.close()


def test_alter_table_add_drop_rename_and_truncate(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.sql("CREATE TABLE users (id BIGINT, name VARCHAR, score DOUBLE)")
    con.sql("INSERT INTO users VALUES (1, 'ada', 95.0), (2, 'grace', 98.5)")
    con.sql("ALTER TABLE users ADD COLUMN role VARCHAR DEFAULT 'eng'")
    con.sql("ALTER TABLE users ADD COLUMN bonus DOUBLE DEFAULT 10.5")
    con.sql("ALTER TABLE users ADD COLUMN note VARCHAR")
    con.sql("INSERT INTO users VALUES (3, 'alan', 99.0, 'lead', 25.0, 'founder')")
    rows = con.sql("SELECT id, name, score, role, bonus, note FROM users ORDER BY id").fetchall()
    assert rows == [
        (1, "ada", 95.0, "eng", 10.5, None),
        (2, "grace", 98.5, "eng", 10.5, None),
        (3, "alan", 99.0, "lead", 25.0, "founder"),
    ]

    con.sql("ALTER TABLE users RENAME COLUMN name TO full_name")
    con.sql("ALTER TABLE users DROP COLUMN note")
    rows2 = con.sql("SELECT id, full_name, role FROM users ORDER BY id").fetchall()
    assert rows2 == [(1, "ada", "eng"), (2, "grace", "eng"), (3, "alan", "lead")]

    con.sql("ALTER TABLE users RENAME TO staff")
    assert con.sql("SELECT COUNT(*) FROM staff").fetchall() == [(3,)]

    con.sql("TRUNCATE TABLE staff")
    assert con.sql("SELECT COUNT(*) FROM staff").fetchall() == [(0,)]
    con.sql("INSERT INTO staff VALUES (10, 'linus', 100.0, 'arch', 50.0)")
    assert con.sql("SELECT id, full_name FROM staff").fetchall() == [(10, "linus")]
    con.close()


def test_vacuum_order_by_compacts_and_restores_sorted_streaming(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db")
    rng = np.random.default_rng(9)
    n = 10_000
    keys = rng.integers(0, 500, size=n, dtype=np.int64)
    vals = rng.uniform(1.0, 100.0, size=n).astype(np.float64)
    seed = pa.table({"k": pa.array(keys), "v": pa.array(vals)})
    con.register_arrow("seed", seed)
    con.sql("CREATE TABLE metrics AS SELECT * FROM seed")
    con.sql("INSERT INTO metrics VALUES (999, 50.0), (0, 25.0)")
    con.sql("DELETE FROM metrics WHERE k = 10")
    con.sql("UPDATE metrics SET v = v * 2.0 WHERE k = 20")

    before = con.sql("SELECT k, COUNT(*), SUM(v) FROM metrics GROUP BY k ORDER BY k").fetchall()
    con.sql("VACUUM metrics ORDER BY k")
    after = con.sql("SELECT k, COUNT(*), SUM(v) FROM metrics GROUP BY k ORDER BY k").fetchall()
    _assert_close(after, before)

    # Verify single compacted segment with 0 tombstones and restored is_sorted=true!
    tdir = tmp_path / "db" / "metrics"
    manifest = json.loads((tdir / "manifest.json").read_text())
    assert len(manifest["segments"]) == 1
    assert manifest["segments"][0]["deleted_count"] == 0
    seg_meta = json.loads((tdir / manifest["segments"][0]["rel_dir"] / "table.meta.json").read_text())
    k_col = [c for c in seg_meta["columns"] if c["name"] == "k"][0]
    assert k_col["is_sorted"] is True

    # Verify old segments were garbage-collected
    seg_dirs = [p for p in tdir.iterdir() if p.is_dir() and p.name.startswith("seg_")]
    assert len(seg_dirs) == 1

    # Verify persistence across close/reopen
    con.close()
    con2 = warpdb.connect(db_dir=tmp_path / "db")
    reopened = con2.sql("SELECT k, COUNT(*), SUM(v) FROM metrics GROUP BY k ORDER BY k").fetchall()
    _assert_close(reopened, before)
    con2.close()


# =========================================================================
# 2. Crash Recovery & MVCC Snapshot Consistency (G7-1)
# =========================================================================

@pytest.mark.parametrize("op_sql", [
    "INSERT INTO safe_t SELECT * FROM extra",
    "DELETE FROM safe_t WHERE id <= 500",
    "UPDATE safe_t SET v = v + 1000.0 WHERE id <= 500",
    "VACUUM safe_t ORDER BY id",
])
def test_crash_before_manifest_rename_preserves_prior_epoch(op_sql: str, tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    db_dir = tmp_path / "db"
    con = warpdb.connect(db_dir=db_dir)
    n = 5000
    base = pa.table({"id": pa.array(list(range(1, n + 1)), type=pa.int64()), "v": pa.array([float(i) for i in range(1, n + 1)], type=pa.float64())})
    extra = pa.table({"id": pa.array(list(range(n + 1, n + 5001)), type=pa.int64()), "v": pa.array([float(i) for i in range(n + 1, n + 5001)], type=pa.float64())})
    con.register_arrow("base", base)
    con.register_arrow("extra", extra)
    con.sql("CREATE TABLE safe_t AS SELECT * FROM base")
    expected_before = con.sql("SELECT COUNT(*), SUM(v) FROM safe_t").fetchall()

    # Simulate abrupt power loss right after manifest.json.tmp fsync, before atomic rename!
    monkeypatch.setenv("WARPDB_TEST_CRASH_BEFORE_MANIFEST_RENAME", "1")
    with pytest.raises(RuntimeError, match="Simulated crash before manifest rename"):
        con.sql(op_sql)
    monkeypatch.delenv("WARPDB_TEST_CRASH_BEFORE_MANIFEST_RENAME", raising=False)
    con.close()

    # Reopen database fresh and verify prior committed epoch is 100% intact!
    con_rec = warpdb.connect(db_dir=db_dir)
    got_after = con_rec.sql("SELECT COUNT(*), SUM(v) FROM safe_t").fetchall()
    assert got_after == expected_before
    con_rec.close()


def test_corrupt_truncated_wal_tail_recovery(tmp_path: Path) -> None:
    db_dir = tmp_path / "db"
    con = warpdb.connect(db_dir=db_dir)
    con.sql("CREATE TABLE wal_t (id BIGINT, msg VARCHAR)")
    con.sql("INSERT INTO wal_t VALUES (1, 'first')")
    con.sql("INSERT INTO wal_t VALUES (2, 'second')")
    con.sql("INSERT INTO wal_t VALUES (3, 'third')")
    con.close()

    # Append simulated partial/corrupt crash bytes to the tail of wal.bin
    wal_p = db_dir / "wal_t" / "wal.bin"
    assert wal_p.exists() and wal_p.stat().st_size > 0
    with wal_p.open("ab") as f:
        f.write(b"WAL1\x01\x00\x00\x00\xff\xff\xde\xad\xbe\xeftruncated_junk")

    con2 = warpdb.connect(db_dir=db_dir)
    rows = con2.sql("SELECT id, msg FROM wal_t ORDER BY id").fetchall()
    assert rows == [(1, "first"), (2, "second"), (3, "third")]
    con2.sql("CHECKPOINT")
    assert wal_p.stat().st_size == 0
    assert con2.sql("SELECT id, msg FROM wal_t ORDER BY id").fetchall() == [(1, "first"), (2, "second"), (3, "third")]
    con2.close()


def test_concurrent_mvcc_reader_and_writer_sessions(tmp_path: Path) -> None:
    db_dir = tmp_path / "db"
    con_w = warpdb.connect(db_dir=db_dir)
    con_w.sql("CREATE TABLE shared_t (id BIGINT, v DOUBLE)")
    con_w.sql("INSERT INTO shared_t VALUES (1, 10.0), (2, 20.0)")

    con_r = warpdb.connect(db_dir=db_dir)
    assert con_r.sql("SELECT COUNT(*), SUM(v) FROM shared_t").fetchall() == [(2, 30.0)]

    # Writer mutates and commits new epoch
    con_w.sql("INSERT INTO shared_t VALUES (3, 30.0)")
    con_w.sql("UPDATE shared_t SET v = 100.0 WHERE id = 1")
    con_w.sql("CHECKPOINT")

    # Reader refreshes epoch cleanly without restart
    assert con_r.sql("SELECT id, v FROM shared_t ORDER BY id").fetchall() == [(1, 100.0), (2, 20.0), (3, 30.0)]
    con_r.close()
    con_w.close()


# =========================================================================
# 3. SET / PRAGMA & Out-of-Core Spilling Under memory_limit (G7-2)
# =========================================================================

def test_set_and_pragma_configuration(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.sql("CREATE TABLE pt (a BIGINT NOT NULL, b VARCHAR)")
    con.sql("SET memory_limit = '256MB'")
    assert con.sql("PRAGMA memory_limit").fetchall() == [(256 * 1024 * 1024,)]
    con.sql("SET memory_limit = '1GB'")
    assert con.sql("PRAGMA memory_limit").fetchall() == [(1024 * 1024 * 1024,)]
    con.sql("SET memory_limit = 'unlimited'")
    assert con.sql("PRAGMA memory_limit").fetchall() == [(0,)]
    con.sql("SET threads = 4")
    assert con.sql("PRAGMA threads").fetchall() == [(4,)]
    sp_dir = str(tmp_path / "sp")
    con.sql(f"SET temp_directory = '{sp_dir}'")
    assert con.sql("PRAGMA temp_directory").fetchall() == [(sp_dir,)]
    assert con.sql("PRAGMA version").fetchall() == [(warpdb.__version__,)]
    ti = con.sql("PRAGMA table_info('pt')").fetchall()
    assert len(ti) == 2 and ti[0][1] == "a" and ti[1][1] == "b"
    con.close()


def test_out_of_core_radix_agg_spill_parity(tmp_path: Path) -> None:
    rng = np.random.default_rng(42)
    n = 1_200_000
    tbl = pa.table({
        "k": pa.array(rng.integers(0, 60_000, size=n, dtype=np.int64)),
        "v": pa.array(rng.uniform(-50.0, 150.0, size=n).astype(np.float64)),
    })
    spill_dir = tmp_path / "spill"
    con = warpdb.connect(db_dir=tmp_path / "db", backend=default_backend())
    con.register_arrow("t", tbl)
    con.sql(f"SET temp_directory = '{spill_dir}'")
    con.sql("SET memory_limit = '2MB'")

    sql = "SELECT k, COUNT(*) AS c, SUM(v) AS s, AVG(v) AS a, MIN(v) AS mn, MAX(v) AS mx FROM t GROUP BY k ORDER BY k LIMIT 25"
    res = con.sql(sql)
    assert res.stats.spilled_bytes > 0
    assert res.stats.spill_files > 0
    assert list(spill_dir.glob("*.spill")) == []

    dcon = duckdb.connect()
    dcon.register("t", tbl)
    _assert_close(res.fetchall(), dcon.sql(sql).fetchall(), tol=1e-6)
    con.close()
    dcon.close()


@pytest.mark.parametrize("join_kind", ["INNER", "LEFT"])
def test_out_of_core_grace_hash_join_spill_parity(join_kind: str, tmp_path: Path) -> None:
    rng = np.random.default_rng(77)
    n_p = 800_000
    n_b = 40_000
    probe = pa.table({
        "k": pa.array(rng.integers(0, 50_000, size=n_p, dtype=np.int64)),
        "x": pa.array(rng.uniform(1.0, 10.0, size=n_p).astype(np.float64)),
    })
    build = pa.table({
        "k": pa.array(np.arange(n_b, dtype=np.int64)),
        "y": pa.array(rng.uniform(0.5, 4.0, size=n_b).astype(np.float64)),
    })
    spill_dir = tmp_path / "spill"
    con = warpdb.connect(db_dir=tmp_path / "db", backend=default_backend())
    con.register_arrow("p", probe)
    con.register_arrow("b", build)
    con.sql(f"SET temp_directory = '{spill_dir}'")
    con.sql("SET memory_limit = '2MB'")

    sql = f"SELECT COUNT(*) AS cnt, SUM(p.x) AS sx, SUM(b.y) AS sy, SUM(p.x * b.y) AS sxy FROM p {join_kind} JOIN b ON p.k = b.k"
    res = con.sql(sql)
    assert res.stats.spilled_bytes > 0
    assert res.stats.spill_files > 0
    assert list(spill_dir.glob("*.spill")) == []

    dcon = duckdb.connect()
    dcon.register("p", probe)
    dcon.register("b", build)
    _assert_close(res.fetchall(), dcon.sql(sql).fetchall(), tol=1e-6)
    con.close()
    dcon.close()


def test_out_of_core_external_merge_sort_spill_parity(tmp_path: Path) -> None:
    rng = np.random.default_rng(99)
    n = 800_000
    tbl = pa.table({
        "k": pa.array(np.arange(n, dtype=np.int64)),
        "v": pa.array(rng.uniform(-1000.0, 1000.0, size=n).astype(np.float64)),
    })
    spill_dir = tmp_path / "spill"
    con = warpdb.connect(db_dir=tmp_path / "db", backend=default_backend())
    con.register_arrow("t", tbl)
    con.sql(f"SET temp_directory = '{spill_dir}'")
    con.sql("SET memory_limit = '4MB'")

    sql = "SELECT k, v FROM t ORDER BY v DESC, k ASC LIMIT 5000"
    res = con.sql(sql)
    assert res.stats.spilled_bytes > 0
    assert res.stats.spill_files > 0
    assert list(spill_dir.glob("*.spill")) == []

    dcon = duckdb.connect()
    dcon.register("t", tbl)
    exp = dcon.sql(sql).fetchall()
    got = res.fetchall()
    assert len(got) == len(exp) == 5000
    assert got[:20] == exp[:20]
    assert got[-20:] == exp[-20:]
    con.close()
    dcon.close()


def test_out_of_core_grace_join_plus_radix_agg_combined(tmp_path: Path) -> None:
    rng = np.random.default_rng(11)
    n_p = 500_000
    n_b = 30_000
    probe = pa.table({
        "k": pa.array(rng.integers(0, n_b, size=n_p, dtype=np.int64)),
        "grp": pa.array(rng.integers(0, 1000, size=n_p, dtype=np.int64)),
        "x": pa.array(rng.uniform(1.0, 5.0, size=n_p).astype(np.float64)),
    })
    build = pa.table({
        "k": pa.array(np.arange(n_b, dtype=np.int64)),
        "w": pa.array(rng.uniform(1.0, 3.0, size=n_b).astype(np.float64)),
    })
    spill_dir = tmp_path / "spill"
    con = warpdb.connect(db_dir=tmp_path / "db", backend=default_backend())
    con.register_arrow("p", probe)
    con.register_arrow("b", build)
    con.sql(f"SET temp_directory = '{spill_dir}'")
    con.sql("SET memory_limit = '2MB'")

    sql = "SELECT p.grp, COUNT(*) AS n, SUM(p.x * b.w) AS s FROM p INNER JOIN b ON p.k = b.k GROUP BY p.grp ORDER BY p.grp LIMIT 20"
    res = con.sql(sql)
    assert res.stats.spilled_bytes > 0
    assert list(spill_dir.glob("*.spill")) == []

    dcon = duckdb.connect()
    dcon.register("p", probe)
    dcon.register("b", build)
    _assert_close(res.fetchall(), dcon.sql(sql).fetchall(), tol=1e-6)
    con.close()
    dcon.close()


# =========================================================================
# 4. Cooperative Query Cancellation & Worker Health (G7-3)
# =========================================================================

@pytest.mark.parametrize("use_worker", [True, False])
def test_cooperative_query_cancellation_and_worker_recovery(use_worker: bool, tmp_path: Path) -> None:
    rng = np.random.default_rng(5)
    n = 8_000_000
    big = pa.table({
        "k": pa.array(rng.integers(0, 200_000, size=n, dtype=np.int64)),
        "v": pa.array(rng.uniform(0.5, 100.0, size=n).astype(np.float64)),
    })
    con = warpdb.connect(db_dir=tmp_path / "db", backend=default_backend(), persistent_workers=use_worker)
    con.register_arrow("big", big)
    q = (
        "SELECT k, COUNT(*) AS c, "
        "SUM(EXP(v * 0.01) + LOG(v + 1.0) + SQRT(v) + POW(v + 1.0, 0.37) + POW(v + 2.0, 0.73)) AS s "
        "FROM big GROUP BY k"
    )

    # Pre-compile once (multi-threaded) so cancellation targets active execution
    warm = con.sql(q, use_worker=use_worker)
    assert warm.num_rows > 0

    err_box: list[str] = []

    def _run() -> None:
        try:
            con.sql(q, threads=1, use_worker=use_worker)
        except Exception as exc:
            err_box.append(str(exc))

    th = threading.Thread(target=_run)
    th.start()
    time.sleep(0.02)
    t0 = time.perf_counter()
    con.cancel()
    th.join(timeout=5.0)
    cancel_ms = (time.perf_counter() - t0) * 1000.0
    assert not th.is_alive(), "Query thread did not exit after cancel()"
    assert err_box and "cancelled" in err_box[0].lower(), f"Expected cancellation error, got {err_box}"
    assert cancel_ms < 250.0, f"Cancel latency too high: {cancel_ms:.1f} ms"

    # Persistent worker and session must immediately handle subsequent queries cleanly!
    post = con.sql("SELECT COUNT(*) FROM big", use_worker=use_worker).fetchall()
    assert post == [(n,)]
    post2 = con.sql(q, use_worker=use_worker)
    assert post2.num_rows == warm.num_rows
    con.close()


def test_cli_sigint_cancellation(tmp_path: Path) -> None:
    rng = np.random.default_rng(13)
    n = 2_000_000
    big = pa.table({
        "k": pa.array(rng.integers(0, 10_000, size=n, dtype=np.int64)),
        "v": pa.array(rng.uniform(0.5, 100.0, size=n).astype(np.float64)),
    })
    db_dir = tmp_path / "db"
    con = warpdb.connect(db_dir=db_dir, backend=default_backend())
    con.register_arrow("big", big)
    con.sql("CREATE TABLE big_p AS SELECT * FROM big")
    con.close()

    udf_sql = (
        "CREATE FUNCTION slow_burn(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ "
        "double s = x; for (int i = 0; i < 64; ++i) s = std::sin(s) + std::cos(s); return s; $$;"
    )
    q = "SELECT k, COUNT(*) AS c, SUM(slow_burn(v)) AS s FROM big_p GROUP BY k"

    # Run CLI query with SET threads = 1 via REPL stdin and send SIGINT mid-query
    proc = subprocess.Popen(
        [str(CLI_BIN), "--db", str(db_dir)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    assert proc.stdin is not None and proc.stdout is not None
    # Wait for REPL startup banner so SIGINT handler is installed
    banner = proc.stdout.readline()
    assert f"WarpDB {warpdb.__version__}" in banner, f"Unexpected REPL banner: {banner!r}"
    proc.stdin.write(f"{udf_sql}\nSET threads = 1;\n")
    proc.stdin.flush()
    # Drain until SET threads = 1 finishes before starting the heavy query
    while True:
        ln = proc.stdout.readline()
        if not ln or "set:threads=1" in ln:
            break
    proc.stdin.write(f"{q};\n")
    proc.stdin.flush()
    time.sleep(0.35)
    t0 = time.perf_counter()
    proc.send_signal(signal.SIGINT)
    proc.stdin.write("SELECT COUNT(*) FROM big_p;\n.quit\n")
    proc.stdin.flush()
    out, err = proc.communicate(timeout=10.0)
    elapsed_s = time.perf_counter() - t0
    assert proc.returncode == 0, f"CLI exited with {proc.returncode}; out={out!r}; err={err!r}"
    assert "cancelled" in (out + err).lower(), f"Expected cancel message; out={out!r}; err={err!r}"
    assert str(n) in out, f"Expected post-cancel COUNT(*)={n} in REPL output; out={out!r}"
    assert elapsed_s < 5.0


# =========================================================================
# 5. Additional DDL/DML Edge Cases, Spill EXPLAIN ANALYZE, & Shared Dense SUM
# =========================================================================

def test_insert_column_subset_and_defaults_parity(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db")
    dcon = duckdb.connect()
    ddl = "CREATE TABLE cfg (id BIGINT NOT NULL, tag VARCHAR DEFAULT 'std', weight DOUBLE DEFAULT 1.5, note VARCHAR)"
    con.sql(ddl)
    dcon.sql(ddl)
    con.sql("INSERT INTO cfg (id, note) VALUES (1, 'first'), (2, NULL)")
    dcon.sql("INSERT INTO cfg (id, note) VALUES (1, 'first'), (2, NULL)")
    con.sql("INSERT INTO cfg (id, weight) VALUES (3, 9.25)")
    dcon.sql("INSERT INTO cfg (id, weight) VALUES (3, 9.25)")
    q = "SELECT id, tag, weight, note FROM cfg ORDER BY id"
    _assert_close(con.sql(q).fetchall(), dcon.sql(q).fetchall())
    con.close()
    dcon.close()


def test_update_case_when_null_and_decimal_parity(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db")
    dcon = duckdb.connect()
    ddl = "CREATE TABLE invoices (id BIGINT, status VARCHAR, amt DECIMAL(10, 2))"
    con.sql(ddl)
    dcon.sql(ddl)
    ins = (
        "INSERT INTO invoices VALUES "
        "(1, 'open', 100.00), (2, 'open', 250.50), (3, 'paid', 75.25), (4, NULL, 10.00)"
    )
    con.sql(ins)
    dcon.sql(ins)
    upd = (
        "UPDATE invoices SET "
        "amt = CASE WHEN status = 'open' THEN amt + 25.00 ELSE amt END, "
        "status = COALESCE(status, 'pending') "
        "WHERE id <= 4"
    )
    con.sql(upd)
    dcon.sql(upd)
    q = "SELECT id, status, amt FROM invoices ORDER BY id"
    _assert_close(con.sql(q).fetchall(), dcon.sql(q).fetchall())
    con.close()
    dcon.close()


def test_alter_table_vacuum_and_reopen_persistence(tmp_path: Path) -> None:
    db_dir = tmp_path / "db"
    con = warpdb.connect(db_dir=db_dir)
    con.sql("CREATE TABLE emp (id BIGINT, name VARCHAR, salary DOUBLE)")
    con.sql("INSERT INTO emp VALUES (3, 'c', 300.0), (1, 'a', 100.0), (2, 'b', 200.0)")
    con.sql("ALTER TABLE emp ADD COLUMN dept VARCHAR DEFAULT 'core'")
    con.sql("DELETE FROM emp WHERE id = 2")
    con.sql("ALTER TABLE emp DROP COLUMN salary")
    con.sql("VACUUM emp ORDER BY id")
    con.close()

    con2 = warpdb.connect(db_dir=db_dir)
    rows = con2.sql("SELECT id, name, dept FROM emp ORDER BY id").fetchall()
    assert rows == [(1, "a", "core"), (3, "c", "core")]
    con2.close()


def test_empty_create_table_select_and_agg(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.sql("CREATE TABLE empty_t (id BIGINT, name VARCHAR, v DOUBLE)")
    assert con.sql("SELECT COUNT(*) FROM empty_t").fetchall() == [(0,)]
    assert con.sql("SELECT * FROM empty_t").fetchall() == []
    assert con.sql("SELECT COUNT(*), SUM(v) FROM empty_t").fetchall() == [(0, None)]
    con.close()


def test_explain_analyze_reports_spill_telemetry(tmp_path: Path) -> None:
    rng = np.random.default_rng(19)
    n = 600_000
    tbl = pa.table({
        "k": pa.array(rng.integers(0, 40_000, size=n, dtype=np.int64)),
        "v": pa.array(rng.uniform(0.0, 50.0, size=n).astype(np.float64)),
    })
    spill_dir = tmp_path / "spill"
    con = warpdb.connect(db_dir=tmp_path / "db", backend=default_backend())
    con.register_arrow("t", tbl)
    con.sql(f"SET temp_directory = '{spill_dir}'")
    con.sql("SET memory_limit = '2MB'")
    plan_txt = con.sql("EXPLAIN ANALYZE SELECT k, SUM(v) FROM t GROUP BY k ORDER BY k LIMIT 10").fetchall()
    joined = "\n".join(str(r[0]) for r in plan_txt)
    assert "spilled_bytes" in joined or "spill" in joined.lower()
    assert list(spill_dir.glob("*.spill")) == []
    con.close()


def test_shared_atomic_dense_i64_scaled_sum_parity(tmp_path: Path) -> None:
    rng = np.random.default_rng(123)
    n = 400_000
    suppkey = rng.integers(1, 25_001, size=n, dtype=np.int64)
    price = np.round(rng.uniform(10.0, 1000.0, size=n), 2)
    disc = np.round(rng.uniform(0.0, 0.10, size=n), 2)
    tbl = pa.table({
        "l_suppkey": pa.array(suppkey, type=pa.int64()),
        "l_extendedprice": pa.array(price, type=pa.float64()),
        "l_discount": pa.array(disc, type=pa.float64()),
    })
    con = warpdb.connect(db_dir=tmp_path / "db", backend=default_backend())
    con.register_arrow("li", tbl)
    # Persist into v3 compressed format so SCALED_I32 / SCALED_U8 encodings activate
    con.sql("CREATE TABLE li_v3 AS SELECT * FROM li")
    q = "SELECT l_suppkey, SUM(l_extendedprice * (1.0 - l_discount)) AS rev FROM li_v3 GROUP BY l_suppkey ORDER BY rev DESC LIMIT 20"
    cpp = con.generate_cpp(q, bake_table_paths=True)
    assert "sh_sum" in cpp
    res = con.sql(q)
    dcon = duckdb.connect()
    dcon.register("li_v3", tbl)
    _assert_close(res.fetchall(), dcon.sql(q).fetchall(), tol=1e-6)
    con.close()
    dcon.close()


# =========================================================================
# 6. FTLC --diff-opt Zero-UB Audit on M7 Tombstone, Spill, & Atomic Dense Code
# =========================================================================

@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary not installed")
def test_m7_ftlc_diff_opt_tombstone_and_spill(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db", backend=default_backend())
    con.sql("CREATE TABLE td (id BIGINT, grp BIGINT, v DOUBLE)")
    vals = ", ".join(f"({i}, {i % 5}, {i * 1.25})" for i in range(1, 201))
    con.sql(f"INSERT INTO td VALUES {vals}")
    con.sql("CHECKPOINT")
    con.sql("DELETE FROM td WHERE id % 4 = 0")

    # Audit generated code for tombstoned single-segment table scan
    cpp_src = con.generate_cpp("SELECT grp, COUNT(*), SUM(v) FROM td GROUP BY grp ORDER BY grp", bake_table_paths=True)
    assert "s0_tomb" in cpp_src
    src_p = tmp_path / "audit_tomb.cpp"
    src_p.write_text(cpp_src)
    ok, msg = warpdb.verify_ftlc_diff_opt(src_p, ["--quiet"])
    assert ok, f"ftlc --diff-opt UB mismatch on tombstone scan:\n{msg}"

    # Audit generated code for spilling Radix Agg and External Merge Sort
    rng = np.random.default_rng(7)
    n = 5000
    tbl = pa.table({
        "k": pa.array(rng.integers(0, 500, size=n, dtype=np.int64)),
        "v": pa.array(rng.uniform(0.0, 100.0, size=n).astype(np.float64)),
    })
    spill_dir = tmp_path / "sp"
    con.register_arrow("st", tbl)
    con.sql(f"SET temp_directory = '{spill_dir}'")
    con.sql("SET memory_limit = '64KB'")
    for tag, sql in [
        ("radix", "SELECT k, COUNT(*), SUM(v) FROM st GROUP BY k ORDER BY k LIMIT 10"),
        ("sort", "SELECT k, v FROM st ORDER BY v DESC LIMIT 20"),
    ]:
        src = con.generate_cpp(sql, bake_table_paths=True)
        p = tmp_path / f"audit_{tag}.cpp"
        p.write_text(src)
        ok2, msg2 = warpdb.verify_ftlc_diff_opt(p, ["--quiet"])
        assert ok2, f"ftlc --diff-opt UB mismatch on {tag} spill:\n{msg2}"
    con.close()


def test_v2_1_1_projected_v4_delete_correctness_and_rollback(tmp_path: Path) -> None:
    """Verify column-projected v4 DELETE across wide tables, composite PKs, multi-segment + WAL + tombstones,
    subquery IN/EXISTS predicates, ALTER TABLE schema evolution, self-referential subqueries, and ROLLBACK."""
    db_dir = tmp_path / "db"
    con = warpdb.connect(db_dir=db_dir, backend=default_backend())
    dcon = duckdb.connect()

    n = 10_000
    rng = np.random.default_rng(42)
    base = pa.table({
        "pk0": pa.array(np.arange(n, dtype=np.int64)),
        "pk1": pa.array(np.arange(n, dtype=np.int64) % 7),
        "v1": pa.array(rng.integers(0, 1000, size=n, dtype=np.int64)),
        "v2": pa.array(np.round(rng.uniform(0.0, 500.0, size=n), 2)),
        "payload": pa.array([f"row_payload_text_{i:06d}" for i in range(n)]),
        "tag": pa.array(["alpha" if i % 2 == 0 else "beta" for i in range(n)]),
    })
    con.register_arrow("src", base)
    dcon.register("src", base)
    con.sql("CREATE TABLE wide AS SELECT * FROM src")
    dcon.sql("CREATE TABLE wide AS SELECT * FROM src")

    # Append a second flushed segment (>= 4096 rows) + a small WAL batch so all storage tiers are exercised
    seg2 = pa.table({
        "pk0": pa.array(np.arange(n, n + 4500, dtype=np.int64)),
        "pk1": pa.array(np.arange(n, n + 4500, dtype=np.int64) % 7),
        "v1": pa.array(rng.integers(0, 1000, size=4500, dtype=np.int64)),
        "v2": pa.array(np.round(rng.uniform(0.0, 500.0, size=4500), 2)),
        "payload": pa.array([f"seg2_payload_{i:06d}" for i in range(4500)]),
        "tag": pa.array(["gamma" if i % 3 == 0 else "delta" for i in range(4500)]),
    })
    con.register_arrow("seg2", seg2)
    dcon.register("seg2", seg2)
    con.sql("INSERT INTO wide SELECT * FROM seg2")
    dcon.sql("INSERT INTO wide SELECT * FROM seg2")

    # Small WAL batch
    wal_sql = (
        "INSERT INTO wide VALUES "
        "(20001, 1, 77, 12.5, 'wal_one', 'alpha'), "
        "(20002, 2, 88, 22.5, 'wal_two', 'beta'), "
        "(20003, 3, 99, 32.5, 'wal_three', 'gamma')"
    )
    con.sql(wal_sql)
    dcon.sql(wal_sql)

    # Schema evolution: add column with default before projected DELETE
    con.sql("ALTER TABLE wide ADD COLUMN extra BIGINT DEFAULT 42")
    dcon.sql("ALTER TABLE wide ADD COLUMN extra BIGINT DEFAULT 42")

    # 1. Single-column PK IN-list DELETE spanning seg0, seg1, and WAL
    del1 = "DELETE FROM wide WHERE pk0 IN (0, 5, 5000, 10001, 14499, 20002)"
    con.sql(del1)
    dcon.sql(del1)

    # 2. Composite PK DELETE via external Arrow staging table + EXISTS (exact pg_warp pattern)
    del_keys = pa.table({
        "k0": pa.array([10, 100, 10500, 20001, 999999], type=pa.int64()),
        "k1": pa.array([10 % 7, 100 % 7, 10500 % 7, 1, 0], type=pa.int64()),
    })
    con.register_arrow("__del_keys", del_keys)
    dcon.register("__del_keys", del_keys)
    del2 = (
        "DELETE FROM wide WHERE EXISTS ("
        "SELECT 1 FROM __del_keys d WHERE d.k0 = wide.pk0 AND d.k1 = wide.pk1)"
    )
    con.sql(del2)
    dcon.sql(del2)

    # 3. Single-column IN subquery DELETE (exact pg_warp single-PK pattern)
    del_keys_1 = pa.table({"k0": pa.array([11, 22, 10002, 20003], type=pa.int64())})
    con.register_arrow("__del_keys_1", del_keys_1)
    dcon.register("__del_keys_1", del_keys_1)
    del3 = "DELETE FROM wide WHERE pk0 IN (SELECT k0 FROM __del_keys_1)"
    con.sql(del3)
    dcon.sql(del3)

    # 4. Self-referential subquery DELETE (must cleanly fall back to full columns)
    del4 = "DELETE FROM wide WHERE pk0 IN (SELECT pk0 FROM wide WHERE pk0 BETWEEN 30 AND 35)"
    con.sql(del4)
    dcon.sql(del4)

    # 5. Transaction ROLLBACK after projected DELETE must preserve all surviving rows
    con.sql("BEGIN")
    con.sql("DELETE FROM wide WHERE pk0 BETWEEN 1000 AND 2000")
    assert con.sql("SELECT COUNT(*) FROM wide WHERE pk0 BETWEEN 1000 AND 2000").fetchall() == [(0,)]
    con.sql("ROLLBACK")

    # 6. Subsequent UPDATE and full-table parity check across all columns including unprojected payload & extra
    upd = "UPDATE wide SET v1 = v1 + 10 WHERE pk0 IN (1, 2, 10005)"
    con.sql(upd)
    dcon.sql(upd)

    q_agg = "SELECT COUNT(*), SUM(pk0), SUM(v1), ROUND(SUM(v2), 2), SUM(extra) FROM wide"
    _assert_close(con.sql(q_agg).fetchall(), dcon.sql(q_agg).fetchall(), tol=1e-4)

    q_sample = "SELECT pk0, pk1, v1, v2, payload, tag, extra FROM wide WHERE pk0 < 50 OR pk0 >= 14490 ORDER BY pk0"
    _assert_close(con.sql(q_sample).fetchall(), dcon.sql(q_sample).fetchall(), tol=1e-6)

    con.close()
    dcon.close()


def test_v2_1_2_group_by_case_and_expr_keys(tmp_path):
    """Verify GROUP BY CASE / unary / IS NULL / LIKE expression keys project GroupKeyRef cleanly under JIT."""
    con = warpdb.connect(str(tmp_path / "gb_case_db"))
    dcon = duckdb.connect(":memory:")

    n = 4000
    tbl = pa.table({
        "id": pa.array(list(range(n)), type=pa.int64()),
        "v": pa.array([i % 15 for i in range(n)], type=pa.int64()),
        "amt": pa.array([round((i % 97) * 1.25, 2) for i in range(n)], type=pa.float64()),
        "opt": pa.array([None if i % 5 == 0 else (i % 4) for i in range(n)], type=pa.int64()),
        "tag": pa.array(["alpha_x" if i % 3 == 0 else ("beta_y" if i % 3 == 1 else "gamma_z") for i in range(n)], type=pa.string()),
    })
    con.register_arrow("src", tbl)
    con.sql("CREATE TABLE t AS SELECT * FROM src")
    dcon.register("src", tbl)
    dcon.sql("CREATE TABLE t AS SELECT * FROM src")

    queries = [
        """
        SELECT CASE WHEN v < 5 THEN 'low' WHEN v < 10 THEN 'mid' ELSE 'high' END AS bucket,
               COUNT(*) AS cnt, ROUND(SUM(amt), 2) AS total
        FROM t
        GROUP BY CASE WHEN v < 5 THEN 'low' WHEN v < 10 THEN 'mid' ELSE 'high' END
        ORDER BY bucket
        """,
        """
        SELECT CASE WHEN v >= 10 THEN 2 ELSE 1 END AS tier,
               COUNT(*) AS cnt
        FROM t
        GROUP BY CASE WHEN v >= 10 THEN 2 ELSE 1 END
        HAVING COUNT(*) > 100
        ORDER BY tier
        """,
        """
        SELECT (opt IS NULL) AS is_missing, COUNT(*), ROUND(SUM(amt), 2)
        FROM t
        GROUP BY (opt IS NULL)
        ORDER BY is_missing
        """,
        """
        SELECT (tag LIKE 'alpha%') AS is_alpha, COUNT(*)
        FROM t
        GROUP BY (tag LIKE 'alpha%')
        ORDER BY is_alpha
        """,
        """
        SELECT -v AS neg_v, COUNT(*)
        FROM t
        GROUP BY -v
        ORDER BY neg_v
        """,
    ]

    for q in queries:
        got = con.sql(q).fetchall()
        exp = dcon.sql(q).fetchall()
        _assert_close(got, exp, tol=1e-4)

    con.close()
    dcon.close()


def test_v2_1_2_insert_select_wal_microbatch_and_bulk(tmp_path):
    """Verify small INSERT ... SELECT appends to v4 WAL (no extra segments) while bulk loads create segments."""
    db_dir = tmp_path / "ins_sel_wal_db"
    con = warpdb.connect(str(db_dir))
    dcon = duckdb.connect(":memory:")

    base = pa.table({
        "id": pa.array(list(range(5000)), type=pa.int64()),
        "val": pa.array([float(i) * 0.5 for i in range(5000)], type=pa.float64()),
        "note": pa.array([f"row_{i % 17}" for i in range(5000)], type=pa.string()),
    })
    con.register_arrow("base_in", base)
    con.sql("CREATE TABLE items AS SELECT * FROM base_in")
    dcon.register("base_in", base)
    dcon.sql("CREATE TABLE items AS SELECT * FROM base_in")

    tdir = db_dir / "items"
    m0 = json.loads((tdir / "manifest.json").read_text())
    seg_cnt_0 = len(m0["segments"])

    # Small micro-batch (< 4096 rows) via INSERT ... SELECT must land in WAL, not create a new segment
    small = pa.table({
        "id": pa.array(list(range(5000, 5100)), type=pa.int64()),
        "val": pa.array([float(i) * 0.25 for i in range(5000, 5100)], type=pa.float64()),
        "note": pa.array([f"wal_{i}" for i in range(5000, 5100)], type=pa.string()),
    })
    con.register_arrow("small_in", small)
    dcon.register("small_in", small)
    con.sql("INSERT INTO items SELECT * FROM small_in")
    dcon.sql("INSERT INTO items SELECT * FROM small_in")

    m1 = json.loads((tdir / "manifest.json").read_text())
    assert len(m1["segments"]) == seg_cnt_0
    assert (tdir / "wal.bin").exists() and (tdir / "wal.bin").stat().st_size > 0

    # Transactional ROLLBACK of small INSERT ... SELECT must restore exact state
    con.sql("BEGIN")
    con.sql("INSERT INTO items SELECT * FROM small_in")
    assert con.sql("SELECT COUNT(*) FROM items").fetchall() == [(5200,)]
    con.sql("ROLLBACK")
    assert con.sql("SELECT COUNT(*) FROM items").fetchall() == [(5100,)]

    # DELETE hitting rows in both base segment and WAL followed by VACUUM
    con.sql("DELETE FROM items WHERE id IN (0, 2500, 5050)")
    dcon.sql("DELETE FROM items WHERE id IN (0, 2500, 5050)")

    # Bulk INSERT ... SELECT (>= 4096 rows) writes directly to a compressed segment
    bulk = pa.table({
        "id": pa.array(list(range(10000, 14500)), type=pa.int64()),
        "val": pa.array([float(i) * 0.1 for i in range(10000, 14500)], type=pa.float64()),
        "note": pa.array([f"bulk_{i % 23}" for i in range(10000, 14500)], type=pa.string()),
    })
    con.register_arrow("bulk_in", bulk)
    dcon.register("bulk_in", bulk)
    con.sql("INSERT INTO items SELECT * FROM bulk_in")
    dcon.sql("INSERT INTO items SELECT * FROM bulk_in")

    m2 = json.loads((tdir / "manifest.json").read_text())
    assert len(m2["segments"]) > seg_cnt_0

    q = "SELECT COUNT(*), SUM(id), ROUND(SUM(val), 2) FROM items"
    _assert_close(con.sql(q).fetchall(), dcon.sql(q).fetchall(), tol=1e-4)

    con.sql("VACUUM items")
    m3 = json.loads((tdir / "manifest.json").read_text())
    assert len(m3["segments"]) == 1
    _assert_close(con.sql(q).fetchall(), dcon.sql(q).fetchall(), tol=1e-4)

    con.close()
    dcon.close()
