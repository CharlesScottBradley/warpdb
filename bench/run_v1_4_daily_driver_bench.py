"""WarpDB v1.4.0 Cold-Exploration Daily-Driver Microbenchmark & TPC-H SF1 Sanity Check.

Compares cold exploratory query latency across 10 representative queries on 5 to 4,096 rows:
  - WarpDB v1.4.0 eval tier (default jit_threshold = 8192, 0 compiles)
  - WarpDB compiled tier (jit_threshold = 0, fresh cache, cold FTLC compile + launch)
  - DuckDB cold (fresh query execution)

Plus a quick TPC-H SF1 compiled sanity & parity check (Q01, Q03, Q06, Q09, Q18) confirming
0% compiled regression on large tables (> 8,192 rows).
Writes strictly sanitized JSON (zero local paths or hostnames).
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import platform
import statistics
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Tuple

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

import warpdb


def _build_datasets(root: Path) -> Tuple[Dict[str, pa.Table], Path, Path]:
    rng = np.random.default_rng(1400)

    t5 = pa.table({
        "id": pa.array([1, 2, 3, 4, 5], type=pa.int64()),
        "name": pa.array(["alpha", "beta", "gamma", "delta", "epsilon"], type=pa.string()),
        "score": pa.array([10.5, 22.0, 15.5, 31.0, 18.0], type=pa.float64()),
    })

    n256 = 256
    t256 = pa.table({
        "id": pa.array(np.arange(n256, dtype=np.int64)),
        "dept": pa.array([f"d{i % 8}" for i in range(n256)], type=pa.string()),
        "salary": pa.array(np.round(rng.uniform(50000.0, 180000.0, size=n256), 2), type=pa.float64()),
        "active": pa.array((np.arange(n256) % 5) != 0, type=pa.bool_()),
        "hired": pa.array(
            [datetime.date(2020, 1, 1) + datetime.timedelta(days=int(i * 7)) for i in range(n256)],
            type=pa.date32(),
        ),
    })

    n4096 = 4096
    t4096 = pa.table({
        "id": pa.array(np.arange(n4096, dtype=np.int64)),
        "region": pa.array([f"reg_{i % 16:02d}" for i in range(n4096)], type=pa.string()),
        "tier": pa.array([f"tier_{i % 4}" for i in range(n4096)], type=pa.string()),
        "amount": pa.array(np.round(rng.uniform(5.0, 500.0, size=n4096), 2), type=pa.float64()),
        "qty": pa.array(rng.integers(1, 50, size=n4096, dtype=np.int64)),
        "flag": pa.array((np.arange(n4096) % 3) == 0, type=pa.bool_()),
    })

    csv_path = root / "small.csv"
    lines = ["id,cat,val"]
    for i in range(500):
        lines.append(f"{i},c{i % 10},{(i * 1.25) % 100.0:.2f}")
    csv_path.write_text("\n".join(lines) + "\n", encoding="utf-8")

    pq_path = root / "small.parquet"
    pq.write_table(t4096, pq_path, compression="snappy")

    return {"t5": t5, "t256": t256, "t4096": t4096}, csv_path, pq_path


def _assert_rows_close(actual: List[Tuple[Any, ...]], expected: List[Tuple[Any, ...]], label: str, tol: float = 1e-6) -> float:
    assert len(actual) == len(expected), f"{label}: row count mismatch {len(actual)} != {len(expected)}"
    max_rel = 0.0
    for i, (ra, re_) in enumerate(zip(actual, expected)):
        assert len(ra) == len(re_), f"{label} row {i}: col count mismatch {len(ra)} != {len(re_)}"
        for j, (a, b) in enumerate(zip(ra, re_)):
            if a is None or b is None:
                assert a is None and b is None, f"{label} row {i} col {j}: NULL mismatch {a!r} vs {b!r}"
            elif isinstance(a, bool):
                assert bool(b) == a, f"{label} row {i} col {j}: bool mismatch {a!r} vs {b!r}"
            elif isinstance(a, (int, float)) or hasattr(a, "__float__"):
                fa, fb = float(a), float(b)
                rel = abs(fa - fb) / max(1.0, abs(fb))
                if rel > max_rel:
                    max_rel = rel
                assert rel <= tol, f"{label} row {i} col {j}: numeric mismatch {fa} vs {fb} (rel={rel:.3e})"
            elif isinstance(a, datetime.datetime) and isinstance(b, datetime.date):
                assert a.date() == b, f"{label} row {i} col {j}: date mismatch {a!r} vs {b!r}"
            elif isinstance(b, datetime.datetime) and isinstance(a, datetime.date):
                assert b.date() == a, f"{label} row {i} col {j}: date mismatch {a!r} vs {b!r}"
            else:
                assert str(a) == str(b), f"{label} row {i} col {j}: value mismatch {a!r} vs {b!r}"
    return max_rel


def _bench_query(
    q_id: str,
    label: str,
    rows_in: int,
    sql_warp: str,
    sql_duck: str,
    tables: Dict[str, pa.Table],
    root: Path,
    reps_eval: int = 5,
    reps_compiled: int = 3,
) -> Dict[str, Any]:
    # 1. WarpDB eval cold (fresh connection + fresh cache dir each rep, symmetric .fetchall())
    eval_times: List[float] = []
    eval_rows = None
    eval_backend = ""
    for rep in range(reps_eval):
        db = root / f"ev_{q_id}_{rep}"
        with warpdb.connect(db_dir=db, cache_dir=db / "_c") as wcon:
            for k, v in tables.items():
                wcon.register(k, v)
            t0 = time.perf_counter()
            res = wcon.sql(sql_warp)
            rows_now = res.fetchall()
            dt_ms = (time.perf_counter() - t0) * 1000.0
            eval_times.append(dt_ms)
            eval_backend = res.stats.backend
            assert res.stats.num_compiles == 0, f"{q_id} unexpectedly compiled ({res.stats.backend})"
            if eval_rows is None:
                eval_rows = rows_now

    # 2. WarpDB compiled cold (jit_threshold = 0, fresh cache dir each rep, symmetric .fetchall())
    comp_times: List[float] = []
    comp_compile_ms: List[float] = []
    comp_rows = None
    comp_backend = ""
    for rep in range(reps_compiled):
        db = root / f"cmp_{q_id}_{rep}"
        with warpdb.connect(db_dir=db, cache_dir=db / "_c") as wcon:
            wcon.sql("SET jit_threshold = 0")
            for k, v in tables.items():
                wcon.register(k, v)
            t0 = time.perf_counter()
            res = wcon.sql(sql_warp, use_cache=False)
            rows_now = res.fetchall()
            dt_ms = (time.perf_counter() - t0) * 1000.0
            comp_times.append(dt_ms)
            comp_compile_ms.append(res.stats.compile_ms)
            comp_backend = res.stats.backend
            if comp_rows is None:
                comp_rows = rows_now

    # 3. DuckDB cold (fresh in-memory connection each rep, symmetric .fetchall())
    duck_times: List[float] = []
    duck_rows = None
    for _ in range(reps_eval):
        dcon = duckdb.connect(":memory:")
        for k, v in tables.items():
            dcon.register(k, v)
        t0 = time.perf_counter()
        dr = dcon.execute(sql_duck).fetchall()
        dt_ms = (time.perf_counter() - t0) * 1000.0
        duck_times.append(dt_ms)
        if duck_rows is None:
            duck_rows = dr
        dcon.close()

    diff_eval = _assert_rows_close(eval_rows or [], duck_rows or [], f"{q_id} eval")
    diff_comp = _assert_rows_close(comp_rows or [], duck_rows or [], f"{q_id} compiled")
    max_diff = max(diff_eval, diff_comp)

    ev_med = round(statistics.median(eval_times), 3)
    cmp_med = round(statistics.median(comp_times), 3)
    dk_med = round(statistics.median(duck_times), 3)
    speedup_vs_compiled = round(cmp_med / ev_med, 2) if ev_med > 0 else 0.0
    speedup_vs_duck = round(dk_med / ev_med, 2) if ev_med > 0 else 0.0

    return {
        "id": q_id,
        "label": label,
        "rows_in": rows_in,
        "rows_out": len(eval_rows or []),
        "eval_backend": eval_backend,
        "compiled_backend": comp_backend,
        "eval_cold_ms": ev_med,
        "compiled_cold_ms": cmp_med,
        "compiled_compile_ms": round(statistics.median(comp_compile_ms), 3),
        "duckdb_cold_ms": dk_med,
        "speedup_eval_vs_compiled": speedup_vs_compiled,
        "speedup_eval_vs_duckdb": speedup_vs_duck,
        "max_rel_diff": float(f"{max_diff:.3e}"),
        "parity_ok": True,
    }


def _tpch_sf1_sanity(root: Path) -> Dict[str, Any]:
    """Official TPC-H SF1 compiled sanity check on 5 official queries (Q01, Q03, Q06, Q09, Q18)."""
    dcon = duckdb.connect(":memory:")
    dcon.execute("INSTALL tpch; LOAD tpch; CALL dbgen(sf=1);")
    wdb_dir = root / "tpch_sf1_db"
    wcon = warpdb.connect(db_dir=wdb_dir)
    for tname in ("lineitem", "orders", "customer", "part", "supplier", "partsupp", "nation", "region"):
        rel = dcon.sql(f"SELECT * FROM {tname}")
        tbl = rel.to_arrow_table() if hasattr(rel, "to_arrow_table") else rel.arrow()
        wcon.register(tname, tbl, compress=True)

    official = dict(dcon.execute("SELECT query_nr, query FROM tpch_queries() ORDER BY query_nr").fetchall())
    queries = {f"Q{qnr:02d}": official[qnr] for qnr in (1, 3, 6, 9, 18)}

    out: Dict[str, Any] = {}
    for qid, sql in queries.items():
        # Warmup + measure 3 warm runs (symmetric end-to-end .fetchall())
        w0 = wcon.sql(sql)
        assert w0.stats.backend != "eval", f"SF1 {qid} should use compiled tier, got {w0.stats.backend}"
        d_rows = dcon.execute(sql).fetchall()
        w_rows = w0.fetchall()
        diff = _assert_rows_close(w_rows, d_rows, f"SF1 {qid}")
        warm_ms = []
        for _ in range(3):
            t0 = time.perf_counter()
            wcon.sql(sql).fetchall()
            warm_ms.append((time.perf_counter() - t0) * 1000.0)
        d_warm = []
        for _ in range(3):
            t0 = time.perf_counter()
            dcon.execute(sql).fetchall()
            d_warm.append((time.perf_counter() - t0) * 1000.0)
        out[qid] = {
            "backend": w0.stats.backend,
            "rows": len(w_rows),
            "warpdb_warm_ms": round(statistics.median(warm_ms), 2),
            "duckdb_warm_ms": round(statistics.median(d_warm), 2),
            "max_rel_diff": float(f"{diff:.3e}"),
            "parity_ok": True,
        }
    wcon.close()
    dcon.close()
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    sys_os = "macos" if platform.system() == "Darwin" else "linux"
    arch = platform.machine().lower()
    if arch in ("arm64", "aarch64"):
        arch = "aarch64"

    with tempfile.TemporaryDirectory(prefix="warpdb_v14_bench_") as td:
        root = Path(td)
        tables, csv_path, pq_path = _build_datasets(root)

        specs = [
            ("E01", "5-row filter + sort", 5,
             "SELECT id, name, score FROM t5 WHERE score > 15.0 ORDER BY score DESC",
             "SELECT id, name, score FROM t5 WHERE score > 15.0 ORDER BY score DESC"),
            ("E02", "5-row inline VALUES + ORDER BY", 5,
             "SELECT k, v FROM (VALUES (5, 'e'), (1, 'a'), (4, 'd'), (2, 'b'), (3, 'c')) AS t(k, v) WHERE k >= 2 ORDER BY k",
             "SELECT k, v FROM (VALUES (5, 'e'), (1, 'a'), (4, 'd'), (2, 'b'), (3, 'c')) AS t(k, v) WHERE k >= 2 ORDER BY k"),
            ("E03", "100-row GENERATE_SERIES filter + agg", 100,
             "SELECT COUNT(*), SUM(x), AVG(x) FROM generate_series(1, 100) AS s(x) WHERE x % 3 = 0",
             "SELECT COUNT(*), SUM(x), AVG(x) FROM generate_series(1, 100) AS s(x) WHERE x % 3 = 0"),
            ("E04", "256-row GROUP BY + HAVING + ORDER BY", 256,
             "SELECT dept, COUNT(*), AVG(salary), MAX(salary) FROM t256 WHERE active = TRUE GROUP BY dept HAVING COUNT(*) >= 5 ORDER BY dept",
             "SELECT dept, COUNT(*), AVG(salary), MAX(salary) FROM t256 WHERE active = TRUE GROUP BY dept HAVING COUNT(*) >= 5 ORDER BY dept"),
            ("E05", "256-row DATE + INTERVAL + EXTRACT", 256,
             "SELECT EXTRACT(YEAR FROM hired + INTERVAL '30 days') AS yr, COUNT(*), SUM(salary) FROM t256 GROUP BY 1 ORDER BY 1",
             "SELECT EXTRACT(YEAR FROM hired + INTERVAL '30 days') AS yr, COUNT(*), SUM(salary) FROM t256 GROUP BY 1 ORDER BY 1"),
            ("E06", "500-row direct CSV exploratory GROUP BY", 500,
             f"SELECT cat, COUNT(*), AVG(val) FROM read_csv('{csv_path}') WHERE val > 25.0 GROUP BY cat ORDER BY cat",
             f"SELECT cat, COUNT(*), AVG(val) FROM read_csv('{csv_path}') WHERE val > 25.0 GROUP BY cat ORDER BY cat"),
            ("E07", "4,096-row global agg + FILTER", 4096,
             "SELECT COUNT(*), SUM(amount * qty), AVG(amount), COUNT(*) FILTER (WHERE flag = TRUE) FROM t4096 WHERE amount > 50.0",
             "SELECT COUNT(*), SUM(amount * qty), AVG(amount), COUNT(*) FILTER (WHERE flag = TRUE) FROM t4096 WHERE amount > 50.0"),
            ("E08", "4,096-row 16-group GROUP BY + ORDER BY", 4096,
             "SELECT region, COUNT(*), SUM(amount), AVG(qty) FROM t4096 WHERE amount BETWEEN 20.0 AND 400.0 GROUP BY region ORDER BY region",
             "SELECT region, COUNT(*), SUM(amount), AVG(qty) FROM t4096 WHERE amount BETWEEN 20.0 AND 400.0 GROUP BY region ORDER BY region"),
            ("E09", "4,096-row string LIKE + CASE + LIMIT", 4096,
             "SELECT id, region, CASE WHEN amount > 250 THEN 'hi' ELSE 'lo' END AS bkt FROM t4096 WHERE region LIKE 'reg_0%' ORDER BY amount DESC LIMIT 20",
             "SELECT id, region, CASE WHEN amount > 250 THEN 'hi' ELSE 'lo' END AS bkt FROM t4096 WHERE region LIKE 'reg_0%' ORDER BY amount DESC LIMIT 20"),
            ("E10", "4,096-row direct Parquet exploratory GROUP BY", 4096,
             f"SELECT tier, COUNT(*), SUM(amount) FROM read_parquet('{pq_path}') WHERE flag = TRUE GROUP BY tier ORDER BY tier",
             f"SELECT tier, COUNT(*), SUM(amount) FROM read_parquet('{pq_path}') WHERE flag = TRUE GROUP BY tier ORDER BY tier"),
        ]

        results = []
        for q_id, lbl, r_in, sw, sd in specs:
            r = _bench_query(q_id, lbl, r_in, sw, sd, tables, root)
            results.append(r)
            print(
                f"{q_id} ({lbl:42s}): eval={r['eval_cold_ms']:6.3f} ms  "
                f"compiled={r['compiled_cold_ms']:7.2f} ms  duckdb={r['duckdb_cold_ms']:6.3f} ms  "
                f"({r['speedup_eval_vs_compiled']:6.1f}x vs compiled, {r['speedup_eval_vs_duckdb']:4.2f}x vs duckdb)"
            )

        sf1 = _tpch_sf1_sanity(root)
        print("TPC-H SF1 sanity:", json.dumps(sf1))

        ev_total = round(sum(r["eval_cold_ms"] for r in results), 3)
        cmp_total = round(sum(r["compiled_cold_ms"] for r in results), 3)
        dk_total = round(sum(r["duckdb_cold_ms"] for r in results), 3)

        payload = {
            "version": warpdb.__version__,
            "timing_methodology": "symmetric_e2e_fetchall",
            "platform": f"{sys_os}_{arch}",
            "cpu_cores": os.cpu_count() or 0,
            "jit_threshold_default": 8192,
            "duckdb_version": duckdb.__version__,
            "summary": {
                "num_queries": len(results),
                "eval_total_cold_ms": ev_total,
                "compiled_total_cold_ms": cmp_total,
                "duckdb_total_cold_ms": dk_total,
                "eval_median_cold_ms": round(statistics.median(r["eval_cold_ms"] for r in results), 3),
                "compiled_median_cold_ms": round(statistics.median(r["compiled_cold_ms"] for r in results), 3),
                "duckdb_median_cold_ms": round(statistics.median(r["duckdb_cold_ms"] for r in results), 3),
                "total_speedup_eval_vs_compiled": round(cmp_total / ev_total, 2) if ev_total > 0 else 0.0,
                "total_speedup_eval_vs_duckdb": round(dk_total / ev_total, 2) if ev_total > 0 else 0.0,
            },
            "queries": results,
            "tpch_sf1_sanity": sf1,
        }

        out_path = Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        print(f"Wrote {out_path} (eval total={ev_total} ms vs compiled={cmp_total} ms vs duckdb={dk_total} ms)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
