"""Milestone 7 (v0.6.0) Stateful Storage, Crash Recovery, Out-of-Core Spill, and Cancellation Benchmark.

Measures and locks:
  - G7-1: .warpdb v4 DML throughput (WAL micro-batch INSERT, bulk INSERT SELECT,
          tombstone DELETE, UPDATE, VACUUM ORDER BY + sortedness restoration),
          simulated crash-before-manifest-rename recovery, and corrupt WAL tail recovery.
  - G7-2: Out-of-core spilling under SET memory_limit vs. unconstrained execution
          (64-partition Radix Agg, 64-partition Grace INNER & LEFT Join, External Merge Sort),
          exact DuckDB parity, spilled bytes/files, and 0 leaked .spill files.
  - G7-3: Cooperative SHM query cancellation latency on heavy scans (< 50 ms kill gate)
          and post-cancel persistent worker health.
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any

import duckdb
import numpy as np
import pyarrow as pa

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import warpdb


def _ftlc_version() -> str:
    ftlc_bin = warpdb.resolve_compiler_binary("ftlc")
    if not ftlc_bin:
        return "unknown"
    try:
        out = subprocess.check_output([ftlc_bin, "--version"], stderr=subprocess.STDOUT, text=True, timeout=5)
        return out.strip().splitlines()[0]
    except Exception:
        return "unknown"


def _assert_close(actual: list[tuple[Any, ...]], expected: list[tuple[Any, ...]], tol: float = 1e-6) -> None:
    assert len(actual) == len(expected), f"Row mismatch: {len(actual)} != {len(expected)}"
    for ar, er in zip(actual, expected):
        for a, b in zip(ar, er):
            if a is None or b is None:
                assert a is None and b is None
            elif isinstance(a, (int, float)) and isinstance(b, (int, float)):
                assert abs(float(a) - float(b)) <= tol * max(1.0, abs(float(b)))
            else:
                assert str(a) == str(b)


def bench_g7_1_stateful_dml_and_crash(tmp_root: Path) -> dict[str, Any]:
    db_dir = tmp_root / "g7_1_db"
    con = warpdb.connect(db_dir=db_dir, backend="ftlc")
    dcon = duckdb.connect()

    con.sql("CREATE TABLE events (id BIGINT NOT NULL, grp BIGINT, val DOUBLE, tag VARCHAR)")
    dcon.sql("CREATE TABLE events (id BIGINT NOT NULL, grp BIGINT, val DOUBLE, tag VARCHAR)")

    # 1. WAL micro-batch INSERT VALUES (100 batches x 10 rows = 1,000 rows; time WarpDB separately from DuckDB)
    batch_sqls = [
        "INSERT INTO events VALUES "
        + ", ".join(f"({b * 10 + i}, {(b * 10 + i) % 64}, {(b * 10 + i) * 0.5}, 't{i % 4}')" for i in range(10))
        for b in range(100)
    ]
    t0 = time.perf_counter()
    for stmt in batch_sqls:
        con.sql(stmt)
    wal_insert_ms = (time.perf_counter() - t0) * 1000.0
    for stmt in batch_sqls:
        dcon.sql(stmt)

    # 2. Bulk INSERT SELECT (1,000,000 rows -> compressed v3 segment)
    rng = np.random.default_rng(7)
    n_bulk = 1_000_000
    bulk_tbl = pa.table({
        "id": pa.array(rng.integers(10_000, 10_000_000, size=n_bulk, dtype=np.int64)),
        "grp": pa.array(rng.integers(0, 64, size=n_bulk, dtype=np.int64)),
        "val": pa.array(np.round(rng.uniform(1.0, 500.0, size=n_bulk), 2)),
        "tag": pa.array([f"t{i % 4}" for i in range(n_bulk)], type=pa.string()),
    })
    con.register_arrow("bulk_src", bulk_tbl)
    dcon.register("bulk_src", bulk_tbl)
    t0 = time.perf_counter()
    con.sql("INSERT INTO events SELECT id, grp, val, tag FROM bulk_src")
    bulk_insert_ms = (time.perf_counter() - t0) * 1000.0
    dcon.sql("INSERT INTO events SELECT id, grp, val, tag FROM bulk_src")

    # 3. CHECKPOINT (flush WAL -> segment)
    t0 = time.perf_counter()
    con.sql("CHECKPOINT")
    checkpoint_ms = (time.perf_counter() - t0) * 1000.0

    # 4. DELETE (~5% tombstoned)
    t0 = time.perf_counter()
    con.sql("DELETE FROM events WHERE grp IN (0, 1, 2)")
    delete_ms = (time.perf_counter() - t0) * 1000.0
    dcon.sql("DELETE FROM events WHERE grp IN (0, 1, 2)")

    # 5. UPDATE (~5% updated via tombstone + delta)
    t0 = time.perf_counter()
    con.sql("UPDATE events SET val = val * 1.05 WHERE grp IN (3, 4, 5)")
    update_ms = (time.perf_counter() - t0) * 1000.0
    dcon.sql("UPDATE events SET val = val * 1.05 WHERE grp IN (3, 4, 5)")

    q_check = "SELECT grp, COUNT(*), SUM(val) FROM events GROUP BY grp ORDER BY grp"
    _assert_close(con.sql(q_check).fetchall(), dcon.sql(q_check).fetchall(), tol=1e-6)

    # 6. VACUUM ORDER BY (compacts segments, clears tombstones, restores is_sorted)
    t0 = time.perf_counter()
    con.sql("VACUUM events ORDER BY id")
    vacuum_ms = (time.perf_counter() - t0) * 1000.0

    _assert_close(con.sql(q_check).fetchall(), dcon.sql(q_check).fetchall(), tol=1e-6)

    manifest = json.loads((db_dir / "events" / "manifest.json").read_text())
    seg_meta = json.loads((db_dir / "events" / manifest["segments"][0]["rel_dir"] / "table.meta.json").read_text())
    id_col = [c for c in seg_meta["columns"] if c["name"] == "id"][0]
    vacuum_restored_sorted = bool(id_col["is_sorted"])
    vacuum_single_segment = len(manifest["segments"]) == 1 and manifest["segments"][0]["deleted_count"] == 0

    # 7. Crash recovery test (crash before manifest rename + corrupt WAL tail)
    expected_before_crash = con.sql("SELECT COUNT(*), SUM(val) FROM events").fetchall()
    os.environ["WARPDB_TEST_CRASH_BEFORE_MANIFEST_RENAME"] = "1"
    crash_caught = False
    try:
        con.sql("DELETE FROM events WHERE grp = 10")
    except RuntimeError:
        crash_caught = True
    finally:
        os.environ.pop("WARPDB_TEST_CRASH_BEFORE_MANIFEST_RENAME", None)
    con.close()

    con2 = warpdb.connect(db_dir=db_dir, backend="ftlc")
    after_crash = con2.sql("SELECT COUNT(*), SUM(val) FROM events").fetchall()
    crash_recovered_exact = crash_caught and (after_crash == expected_before_crash)

    # Corrupt WAL tail recovery
    con2.sql("INSERT INTO events VALUES (99999999, 7, 42.0, 't0')")
    con2.close()
    wal_p = db_dir / "events" / "wal.bin"
    with wal_p.open("ab") as f:
        f.write(b"WAL1\x01\x00\x00\x00\xff\xff\xde\xad\xbe\xefpartial")
    con3 = warpdb.connect(db_dir=db_dir, backend="ftlc")
    wal_after = con3.sql("SELECT COUNT(*) FROM events").fetchall()[0][0]
    corrupt_wal_recovered_exact = (wal_after == expected_before_crash[0][0] + 1)
    con3.close()
    dcon.close()

    return {
        "rows_bulk": n_bulk,
        "wal_100_batches_ms": round(wal_insert_ms, 2),
        "wal_ms_per_commit": round(wal_insert_ms / 100.0, 3),
        "bulk_insert_1m_ms": round(bulk_insert_ms, 2),
        "checkpoint_ms": round(checkpoint_ms, 2),
        "delete_5pct_ms": round(delete_ms, 2),
        "update_5pct_ms": round(update_ms, 2),
        "vacuum_order_by_1m_ms": round(vacuum_ms, 2),
        "vacuum_single_segment_zero_tombstones": vacuum_single_segment,
        "vacuum_restored_is_sorted": vacuum_restored_sorted,
        "crash_before_rename_recovered_exact": crash_recovered_exact,
        "corrupt_wal_tail_recovered_exact": corrupt_wal_recovered_exact,
        "duckdb_parity_pass": True,
    }


def bench_g7_2_out_of_core_spilling(tmp_root: Path) -> dict[str, Any]:
    rng = np.random.default_rng(2026)
    spill_dir = tmp_root / "spill_tmp"
    spill_dir.mkdir(parents=True, exist_ok=True)
    db_dir = tmp_root / "g7_2_db"
    con = warpdb.connect(db_dir=db_dir, backend="ftlc")
    dcon = duckdb.connect()

    # Datasets
    n_agg = 2_000_000
    t_agg = pa.table({
        "k": pa.array(rng.integers(0, 120_000, size=n_agg, dtype=np.int64)),
        "v": pa.array(rng.uniform(-100.0, 200.0, size=n_agg).astype(np.float64)),
    })
    n_p = 1_500_000
    n_b = 60_000
    t_p = pa.table({
        "k": pa.array(rng.integers(0, 80_000, size=n_p, dtype=np.int64)),
        "x": pa.array(rng.uniform(1.0, 10.0, size=n_p).astype(np.float64)),
    })
    t_b = pa.table({
        "k": pa.array(np.arange(n_b, dtype=np.int64)),
        "y": pa.array(rng.uniform(0.5, 4.0, size=n_b).astype(np.float64)),
    })
    n_sort = 1_500_000
    t_sort = pa.table({
        "k": pa.array(np.arange(n_sort, dtype=np.int64)),
        "v": pa.array(rng.uniform(-1e6, 1e6, size=n_sort).astype(np.float64)),
    })

    for name, tbl in [("t_agg", t_agg), ("t_p", t_p), ("t_b", t_b), ("t_sort", t_sort)]:
        con.register_arrow(name, tbl)
        dcon.register(name, tbl)

    con.sql(f"SET temp_directory = '{spill_dir}'")

    cases = [
        ("radix_agg_2m", "SELECT k, COUNT(*) AS c, SUM(v) AS s, AVG(v) AS a FROM t_agg GROUP BY k ORDER BY k LIMIT 25", "4MB"),
        ("grace_inner_join_1p5m", "SELECT COUNT(*) AS c, SUM(t_p.x) AS sx, SUM(t_p.x * t_b.y) AS sxy FROM t_p INNER JOIN t_b ON t_p.k = t_b.k", "4MB"),
        ("grace_left_join_1p5m", "SELECT COUNT(*) AS c, SUM(t_p.x) AS sx, SUM(t_b.y) AS sy FROM t_p LEFT JOIN t_b ON t_p.k = t_b.k", "4MB"),
        ("external_merge_sort_1p5m", "SELECT k, v FROM t_sort ORDER BY v DESC, k ASC LIMIT 5000", "8MB"),
    ]

    out: dict[str, Any] = {}
    for name, sql, lim in cases:
        exp = dcon.sql(sql).fetchall()

        # Unconstrained
        con.sql("SET memory_limit = 'unlimited'")
        r_warm = con.sql(sql)
        _assert_close(r_warm.fetchall(), exp, tol=1e-6)
        uncon_ts = []
        for _ in range(3):
            r = con.sql(sql)
            uncon_ts.append(r.stats.exec_ms)
        uncon_ms = float(statistics.median(uncon_ts))
        assert r.stats.spilled_bytes == 0

        # Constrained (spilling)
        con.sql(f"SET memory_limit = '{lim}'")
        r_sp0 = con.sql(sql)
        _assert_close(r_sp0.fetchall(), exp, tol=1e-6)
        assert r_sp0.stats.spilled_bytes > 0, f"{name} did not spill!"
        sp_ts = []
        sp_bytes = 0
        sp_files = 0
        for _ in range(3):
            r = con.sql(sql)
            sp_ts.append(r.stats.exec_ms)
            sp_bytes = r.stats.spilled_bytes
            sp_files = r.stats.spill_files
        sp_ms = float(statistics.median(sp_ts))
        leaked = len(list(spill_dir.glob("*.spill")))
        assert leaked == 0

        out[name] = {
            "memory_limit": lim,
            "unconstrained_exec_ms": round(uncon_ms, 2),
            "spilling_exec_ms": round(sp_ms, 2),
            "spilled_bytes": int(sp_bytes),
            "spilled_mb": round(sp_bytes / (1024.0 * 1024.0), 2),
            "spill_files": int(sp_files),
            "leaked_spill_files": leaked,
            "duckdb_parity_pass": True,
        }

    con.close()
    dcon.close()
    return out


def bench_g7_3_cooperative_cancel(tmp_root: Path) -> dict[str, Any]:
    rng = np.random.default_rng(99)
    n = 12_000_000
    tbl = pa.table({
        "k": pa.array(rng.integers(0, 200_000, size=n, dtype=np.int64)),
        "v": pa.array(rng.uniform(0.5, 100.0, size=n).astype(np.float64)),
    })
    con = warpdb.connect(db_dir=tmp_root / "g7_3_db", backend="ftlc", persistent_workers=True)
    con.register_arrow("heavy", tbl)
    q = "SELECT k, COUNT(*) AS c, SUM(POW(v + 1.0, 1.3) + EXP(v * 0.005) + LOG(v + 1.0)) AS s FROM heavy GROUP BY k"

    # Warm compile & start persistent worker
    warm = con.sql(q)
    assert warm.num_rows > 0

    latencies_ms: list[float] = []
    worker_healthy_all = True
    for _ in range(5):
        err_box: list[str] = []

        def _run() -> None:
            try:
                con.sql(q, threads=1, use_worker=True)
            except Exception as exc:
                err_box.append(str(exc))

        th = threading.Thread(target=_run)
        th.start()
        time.sleep(0.05)
        t0 = time.perf_counter()
        con.cancel()
        th.join(timeout=5.0)
        lat_ms = (time.perf_counter() - t0) * 1000.0
        assert not th.is_alive()
        assert err_box and "cancelled" in err_box[0].lower()
        latencies_ms.append(lat_ms)

        # Verify persistent worker immediately answers next query cleanly
        chk = con.sql(q, use_worker=True)
        if chk.num_rows != warm.num_rows:
            worker_healthy_all = False

    con.close()
    return {
        "rows": n,
        "trials": len(latencies_ms),
        "cancel_latency_ms_median": round(float(statistics.median(latencies_ms)), 2),
        "cancel_latency_ms_max": round(float(max(latencies_ms)), 2),
        "kill_gate_under_50ms_pass": float(statistics.median(latencies_ms)) < 50.0,
        "persistent_worker_healthy_after_cancel": worker_healthy_all,
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True, help="Output JSON path")
    args = ap.parse_args()

    with tempfile.TemporaryDirectory(prefix="warpdb_m7_bench_") as td:
        tmp_root = Path(td)
        print("Running G7-1: Stateful v4 DML, VACUUM, & Crash Recovery...", flush=True)
        g7_1 = bench_g7_1_stateful_dml_and_crash(tmp_root)
        print("  G7-1:", json.dumps(g7_1), flush=True)

        print("Running G7-2: Out-of-Core Spilling under memory_limit...", flush=True)
        g7_2 = bench_g7_2_out_of_core_spilling(tmp_root)
        print("  G7-2:", json.dumps(g7_2), flush=True)

        print("Running G7-3: Cooperative SHM Query Cancellation...", flush=True)
        g7_3 = bench_g7_3_cooperative_cancel(tmp_root)
        print("  G7-3:", json.dumps(g7_3), flush=True)

    payload = {
        "milestone": "M7",
        "version": warpdb.__version__,
        "platform": {
            "system": platform.system(),
            "machine": platform.machine(),
            "cpu_count": os.cpu_count() or 1,
            "ftlc_version": _ftlc_version(),
            "duckdb_version": duckdb.__version__,
        },
        "g7_1_stateful_dml_crash": g7_1,
        "g7_2_out_of_core_spill": g7_2,
        "g7_3_cooperative_cancel": g7_3,
    }
    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(payload, indent=2) + "\n")
    print(f"Wrote {out_path}", flush=True)


if __name__ == "__main__":
    main()
