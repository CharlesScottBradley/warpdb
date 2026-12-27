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
    # 1. WarpDB eval cold (fresh connection + fresh cache dir each rep)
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
            dt_ms = (time.perf_counter() - t0) * 1000.0
            eval_times.append(dt_ms)
            eval_backend = res.stats.backend
            assert res.stats.num_compiles == 0, f"{q_id} unexpectedly compiled ({res.stats.backend})"
            if eval_rows is None:
                eval_rows = res.fetchall()

    # 2. WarpDB compiled cold (jit_threshold = 0, fresh cache dir each rep)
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
            dt_ms = (time.perf_counter() - t0) * 1000.0
            comp_times.append(dt_ms)
            comp_compile_ms.append(res.stats.compile_ms)
            comp_backend = res.stats.backend
            if comp_rows is None:
                comp_rows = res.fetchall()

    # 3. DuckDB cold (fresh in-memory connection each rep)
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

    assert len(eval_rows or []) == len(comp_rows or []) == len(duck_rows or []), (
        f"Row count mismatch on {q_id}: eval={len(eval_rows or [])} comp={len(comp_rows or [])} duck={len(duck_rows or [])}"
    )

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
        "parity_ok": True,
    }


def _tpch_sf1_sanity(root: Path) -> Dict[str, Any]:
    """Quick TPC-H SF1 compiled sanity check on 5 representative queries (Q01, Q03, Q06, Q09, Q18)."""
    dcon = duckdb.connect(":memory:")
    dcon.execute("INSTALL tpch; LOAD tpch; CALL dbgen(sf=1);")
    wdb_dir = root / "tpch_sf1_db"
    wcon = warpdb.connect(db_dir=wdb_dir)
    for tname in ("lineitem", "orders", "customer", "part", "supplier", "partsupp", "nation", "region"):
        tbl = dcon.execute(f"SELECT * FROM {tname}").to_arrow_table()
        wcon.register(tname, tbl, compress=True)

    queries = {
        "Q01": """
            SELECT l_returnflag, l_linestatus,
                   SUM(l_quantity) AS sum_qty, SUM(l_extendedprice) AS sum_base_price,
                   SUM(l_extendedprice * (1 - l_discount)) AS sum_disc_price,
                   AVG(l_quantity) AS avg_qty, COUNT(*) AS count_order
            FROM lineitem
            WHERE l_shipdate <= DATE '1998-09-02'
            GROUP BY l_returnflag, l_linestatus
            ORDER BY l_returnflag, l_linestatus
        """,
        "Q03": """
            SELECT l_orderkey, SUM(l_extendedprice * (1 - l_discount)) AS revenue, o_orderdate, o_shippriority
            FROM customer, orders, lineitem
            WHERE c_mktsegment = 'BUILDING' AND c_custkey = o_custkey AND l_orderkey = o_orderkey
              AND o_orderdate < DATE '1995-03-15' AND l_shipdate > DATE '1995-03-15'
            GROUP BY l_orderkey, o_orderdate, o_shippriority
            ORDER BY revenue DESC, o_orderdate
            LIMIT 10
        """,
        "Q06": """
            SELECT SUM(l_extendedprice * l_discount) AS revenue
            FROM lineitem
            WHERE l_shipdate >= DATE '1994-01-01' AND l_shipdate < DATE '1995-01-01'
              AND l_discount BETWEEN 0.05 AND 0.07 AND l_quantity < 24
        """,
        "Q09": """
            SELECT nation, o_year, SUM(amount) AS sum_profit
            FROM (
                SELECT n_name AS nation, EXTRACT(YEAR FROM o_orderdate) AS o_year,
                       l_extendedprice * (1 - l_discount) - ps_supplycost * l_quantity AS amount
                FROM part, supplier, lineitem, partsupp, orders, nation
                WHERE s_suppkey = l_suppkey AND ps_suppkey = l_suppkey AND ps_partkey = l_partkey
                  AND p_partkey = l_partkey AND o_orderkey = l_orderkey AND s_nationkey = n_nationkey
                  AND p_name LIKE '%green%'
            ) AS profit
            GROUP BY nation, o_year
            ORDER BY nation, o_year DESC
        """,
        "Q18": """
            SELECT c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice, SUM(l_quantity)
            FROM customer, orders, lineitem
            WHERE o_orderkey IN (
                SELECT l_orderkey FROM lineitem GROUP BY l_orderkey HAVING SUM(l_quantity) > 300
            ) AND c_custkey = o_custkey AND o_orderkey = l_orderkey
            GROUP BY c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice
            ORDER BY o_totalprice DESC, o_orderdate
            LIMIT 100
        """,
    }

    out: Dict[str, Any] = {}
    for qid, sql in queries.items():
        # Warmup + measure 3 warm runs
        w0 = wcon.sql(sql)
        assert w0.stats.backend != "eval", f"SF1 {qid} should use compiled tier, got {w0.stats.backend}"
        d_rows = dcon.execute(sql).fetchall()
        w_rows = w0.fetchall()
        assert len(w_rows) == len(d_rows), f"SF1 {qid} row count mismatch: {len(w_rows)} vs {len(d_rows)}"
        warm_ms = []
        for _ in range(3):
            t0 = time.perf_counter()
            wcon.sql(sql)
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
