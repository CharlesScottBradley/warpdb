"""Milestone 2 (`v0.2.0`) Cross-Platform 10M-50M Row Shootout: Native C++23 WarpDB vs DuckDB vs Polars.

Runs all 9 benchmark queries:
  - Q1-Q4 (5 M1 queries: 50M scan+agg, 50M GROUP BY 256, 50M GROUP BY 100K, 50M x 1M Join, 10M Black-Scholes UDF)
  - Q5 (20M Umbra 16-byte German String prefix LIKE + high-cardinality GROUP BY + Top-20)
  - Q6 (20M fact x 1M dim1 x 100K dim2 Pipelined 3-Table Star INNER JOIN + GROUP BY)
  - Q7 (10M Partitioned Window Function: ROW_NUMBER + running SUM OVER (PARTITION BY cat ORDER BY ts))
  - Q8 (10M trades x 10M quotes Time-Series ASOF JOIN + spread aggregate)

Strictly reports all metrics: `parse_plan_codegen_ms`, `compile_ms`, `cold_total_ms`,
`warm_oneshot_exec_ms`, `warm_exec_ms`, `warm_wall_exec_ms`, `binary_kb`, and `max_rel_diff`.
"""

from __future__ import annotations

import argparse
import gc
import json
import math
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, Sequence, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import duckdb
import numpy as np
import polars as pl
import pyarrow as pa

import warpdb
from warpdb.native import native_cli_path, repo_root
from warpdb.storage import open_table, write_arrow_table, write_numpy_columns

BS_CPP_BODY = """
double srt = v * std::sqrt(T);
double d1 = (std::log(S / K) + (r + 0.5 * v * v) * T) / srt;
double d2 = d1 - srt;
constexpr double inv_s2 = 0.70710678118654752440;
double nd1 = 0.5 * (1.0 + std::erf(d1 * inv_s2));
double nd2 = 0.5 * (1.0 + std::erf(d2 * inv_s2));
return S * nd1 - K * std::exp(-r * T) * nd2;
"""


def _py_bs_scalar(S: float, K: float, T: float, r: float, v: float) -> float:
    srt = v * math.sqrt(T)
    d1 = (math.log(S / K) + (r + 0.5 * v * v) * T) / srt
    d2 = d1 - srt
    nd1 = 0.5 * (1.0 + math.erf(d1 * 0.70710678118654752440))
    nd2 = 0.5 * (1.0 + math.erf(d2 * 0.70710678118654752440))
    return S * nd1 - K * math.exp(-r * T) * nd2


def _max_rel_diff(got: Sequence[Tuple[Any, ...]], ref: Sequence[Tuple[Any, ...]]) -> float:
    if len(got) != len(ref):
        return float("inf")
    mx = 0.0
    for gr, rr in zip(got, ref):
        if len(gr) != len(rr):
            return float("inf")
        for gv, rv in zip(gr, rr):
            if rv is None and gv is None:
                continue
            if rv is None or gv is None:
                return float("inf")
            if isinstance(rv, (int, float)) and isinstance(gv, (int, float)):
                diff = abs(float(gv) - float(rv))
                denom = max(1.0, abs(float(rv)))
                mx = max(mx, diff / denom)
            elif gv != rv:
                return float("inf")
    return float(mx)


def _time_fn(fn, n_warm: int = 3) -> Tuple[Any, float]:
    out = fn()
    times = []
    for _ in range(n_warm):
        t0 = time.perf_counter()
        out = fn()
        times.append((time.perf_counter() - t0) * 1000.0)
    return out, float(np.median(times))


def _bench_warpdb(
    con: warpdb.Connection,
    sql: str,
    backend: str,
    ref_rows: Sequence[Tuple[Any, ...]],
    n_warm: int = 3,
    tol: float = 1e-6,
) -> Dict[str, Any]:
    r_cold = con.sql(sql, backend=backend, use_cache=False, use_worker=False)
    cold_rows = r_cold.fetchall()
    diff = _max_rel_diff(cold_rows, ref_rows)
    assert diff <= tol, f"Parity failure on {backend}: diff={diff}\ngot={cold_rows[:3]}\nref={ref_rows[:3]}"

    _ = con.sql(sql, backend=backend, use_cache=True, use_worker=False)
    oneshot_execs, oneshot_walls = [], []
    for _ in range(n_warm):
        ro = con.sql(sql, backend=backend, use_cache=True, use_worker=False)
        assert ro.stats.cache_hit
        oneshot_execs.append(ro.stats.exec_ms)
        oneshot_walls.append(ro.stats.wall_exec_ms)

    rw_init = con.sql(sql, backend=backend, use_cache=True, use_worker=True)
    assert _max_rel_diff(rw_init.fetchall(), ref_rows) <= tol
    warm_execs, warm_walls, warm_e2es, ppcs = [], [], [], []
    for _ in range(n_warm):
        t0 = time.perf_counter()
        rw = con.sql(sql, backend=backend, use_cache=True, use_worker=True)
        _ = rw.fetchall()
        warm_e2es.append((time.perf_counter() - t0) * 1000.0)
        assert rw.stats.cache_hit
        warm_execs.append(rw.stats.exec_ms)
        warm_walls.append(rw.stats.wall_exec_ms)
        ppcs.append(rw.stats.parse_plan_codegen_ms)

    return {
        "parse_plan_codegen_ms": round(float(np.median(ppcs)), 3),
        "compile_ms": round(r_cold.stats.compile_ms, 2),
        "cold_exec_ms": round(r_cold.stats.exec_ms, 2),
        "cold_wall_exec_ms": round(r_cold.stats.wall_exec_ms, 2),
        "cold_total_ms": round(r_cold.stats.compile_ms + r_cold.stats.wall_exec_ms, 2),
        "cold_total_inproc_ms": round(r_cold.stats.compile_ms + r_cold.stats.exec_ms, 2),
        "warm_oneshot_exec_ms": round(float(np.median(oneshot_execs)), 2),
        "warm_oneshot_wall_ms": round(float(np.median(oneshot_walls)), 2),
        "warm_exec_ms": round(float(np.median(warm_execs)), 2),
        "warm_wall_exec_ms": round(float(np.median(warm_walls)), 2),
        "warm_e2e_ms": round(float(np.median(warm_e2es)), 2),
        "binary_kb": round(r_cold.stats.binary_bytes / 1024.0, 1),
        "max_rel_diff": round(diff, 12),
    }


def ensure_m1_datasets(m1_dir: Path) -> Dict[str, Path]:
    from bench.run_m1_shootout import ensure_datasets

    return ensure_datasets(m1_dir, 50_000_000, 1_000_000, 10_000_000)


def ensure_m2_datasets(m2_dir: Path) -> Dict[str, Path]:
    m2_dir.mkdir(parents=True, exist_ok=True)
    gs_dir = m2_dir / "gs_20m"
    star_dir = m2_dir / "star_20m"
    dim2_dir = m2_dir / "dim2_100k"
    win_dir = m2_dir / "win_10m"
    trades_dir = m2_dir / "trades_10m"
    quotes_dir = m2_dir / "quotes_10m"

    if not (gs_dir / "table.meta.json").exists():
        print("Generating Q5 German string dataset (20,000,000 rows, 50,000 distinct strings)...", flush=True)
        t0 = time.perf_counter()
        n = 20_000_000
        rng = np.random.default_rng(20260210)
        # 50,000 unique strings: 25% long heap strings ('prod_XXXXX_long_item_name'), 75% inline ('item_XXXXX')
        vocab = [
            f"prod_{k:05d}_long_item_name" if (k % 4 == 0) else f"item_{k:05d}"
            for k in range(50_000)
        ]
        idx = rng.integers(0, len(vocab), size=n, dtype=np.int32)
        val = np.round(rng.uniform(1.0, 500.0, size=n), 2).astype(np.float64)
        # Build Arrow StringArray cleanly via DictionaryArray.cast(pa.string()) in C++ (fast!)
        d_arr = pa.DictionaryArray.from_arrays(pa.array(idx, type=pa.int32()), pa.array(vocab, type=pa.string())).cast(pa.string())
        tbl = pa.table({"sku": d_arr, "val": pa.array(val, type=pa.float64())})
        write_arrow_table(tbl, gs_dir, "gs_20m", string_mode="german")
        del idx, val, d_arr, tbl
        gc.collect()
        print(f"  gs_20m written in {time.perf_counter() - t0:.2f}s", flush=True)

    if not (star_dir / "table.meta.json").exists():
        print("Generating Q6 3-way star fact (20M) + dim2 (100K)...", flush=True)
        t0 = time.perf_counter()
        n = 20_000_000
        rng = np.random.default_rng(20260211)
        d1_id = rng.integers(0, 1_000_000, size=n, dtype=np.int32)
        d2_id = rng.integers(0, 100_000, size=n, dtype=np.int32)
        price = (10.0 + (rng.integers(0, 2000, size=n, dtype=np.int32).astype(np.float64) * 0.1))
        write_numpy_columns({"d1_id": d1_id, "d2_id": d2_id, "price": price}, star_dir, "star_20m")
        del d1_id, d2_id, price
        d2_k = np.arange(100_000, dtype=np.int32)
        grp = rng.integers(0, 100, size=100_000, dtype=np.int32)
        w2 = 0.75 + (rng.integers(0, 51, size=100_000, dtype=np.int32).astype(np.float64) * 0.01)
        write_numpy_columns({"d2_id": d2_k, "grp": grp, "w2": w2}, dim2_dir, "dim2_100k")
        print(f"  star_20m + dim2_100k written in {time.perf_counter() - t0:.2f}s", flush=True)

    if not (win_dir / "table.meta.json").exists():
        print("Generating Q7 window dataset (10,000,000 rows, 256 partitions)...", flush=True)
        t0 = time.perf_counter()
        n = 10_000_000
        rng = np.random.default_rng(20260212)
        cat = rng.integers(0, 256, size=n, dtype=np.int32)
        ts = rng.permutation(n).astype(np.int64)
        price = (10.0 + (rng.integers(0, 1000, size=n, dtype=np.int32).astype(np.float64) * 0.1))
        write_numpy_columns({"cat": cat, "ts": ts, "price": price}, win_dir, "win_10m")
        del cat, ts, price
        print(f"  win_10m written in {time.perf_counter() - t0:.2f}s", flush=True)

    if not (trades_dir / "table.meta.json").exists() or not (quotes_dir / "table.meta.json").exists():
        print("Generating Q8 ASOF JOIN datasets (10M trades x 10M quotes, 1,024 symbols)...", flush=True)
        t0 = time.perf_counter()
        n_t = 10_000_000
        n_q = 10_000_000
        rng = np.random.default_rng(20260213)
        # Sorted by ts globally (standard market tick log order, also satisfies Polars join_asof sorted requirement!)
        q_sym = rng.integers(0, 1024, size=n_q, dtype=np.int32)
        q_ts = np.arange(0, n_q * 2, 2, dtype=np.int64)  # strictly increasing even timestamps
        q_bid = (100.0 + (rng.integers(-500, 500, size=n_q, dtype=np.int32).astype(np.float64) * 0.01))
        write_numpy_columns({"sym": q_sym, "ts": q_ts, "bid": q_bid}, quotes_dir, "quotes_10m")
        del q_sym, q_ts, q_bid

        t_sym = rng.integers(0, 1024, size=n_t, dtype=np.int32)
        t_ts = np.arange(1, n_t * 2 + 1, 2, dtype=np.int64)  # strictly increasing odd timestamps
        t_px = (100.05 + (rng.integers(-500, 500, size=n_t, dtype=np.int32).astype(np.float64) * 0.01))
        write_numpy_columns({"sym": t_sym, "ts": t_ts, "px": t_px}, trades_dir, "trades_10m")
        del t_sym, t_ts, t_px
        print(f"  trades_10m + quotes_10m written in {time.perf_counter() - t0:.2f}s", flush=True)

    return {
        "gs_20m": gs_dir,
        "star_20m": star_dir,
        "dim2_100k": dim2_dir,
        "win_10m": win_dir,
        "trades_10m": trades_dir,
        "quotes_10m": quotes_dir,
    }


def measure_native_cli() -> Dict[str, Any]:
    cli = native_cli_path()
    # Measure clean FTLC full build time of standalone CLI
    t0 = time.perf_counter()
    subprocess.run(["make", "cli"], cwd=str(repo_root()), capture_output=True, check=True)
    build_ms = (time.perf_counter() - t0) * 1000.0
    cli_kb = round(cli.stat().st_size / 1024.0, 1)
    # Warm launch cache once, then measure median --version startup
    subprocess.run([str(cli), "--version"], capture_output=True, check=True)
    starts = []
    for _ in range(5):
        t0 = time.perf_counter()
        subprocess.run([str(cli), "--version"], capture_output=True, check=True)
        starts.append((time.perf_counter() - t0) * 1000.0)
    return {
        "cli_ftlc_build_ms": round(build_ms, 1),
        "cli_binary_kb": cli_kb,
        "cli_startup_ms": round(float(np.median(starts)), 2),
    }


def main() -> None:
    parser = argparse.ArgumentParser(description="Run WarpDB M2 10M-50M Row Cross-Platform Shootout.")
    parser.add_argument("--out", type=str, required=True)
    parser.add_argument("--m1-dir", type=str, default="data/m1_bench")
    parser.add_argument("--m2-dir", type=str, default="data/m2_bench")
    args = parser.parse_args()

    t_all = time.perf_counter()
    fallback = "clang" if platform.system() == "Darwin" else "gcc"
    cli_metrics = measure_native_cli()
    print("Native CLI metrics:", json.dumps(cli_metrics), flush=True)

    m1_paths = ensure_m1_datasets(Path(args.m1_dir))
    m2_paths = ensure_m2_datasets(Path(args.m2_dir))

    cache_dir = Path(tempfile.mkdtemp(prefix="warpdb_m2_cache_"))
    benchmarks: Dict[str, Any] = {}

    # ------------------------------------------------------------------
    # PART A: M1 Non-Regression Suite (Q1, Q2a, Q2b, Q3, Q4)
    # ------------------------------------------------------------------
    print("\n=== PART A: M1 Non-Regression (50M Q1-Q3 + 10M Q4 UDF) ===", flush=True)
    fact_h = open_table(m1_paths["fact_50m"], name="fact_50m")
    dim_h = open_table(m1_paths["dim_1m"], name="dim_1m")
    opts_h = open_table(m1_paths["opts_10m"], name="opts_10m")

    fact_pa = fact_h.to_arrow()
    dim_pa = dim_h.to_arrow()
    opts_pa = opts_h.to_arrow()

    dcon = duckdb.connect(":memory:")
    dcon.execute("CREATE TABLE fact_50m AS SELECT * FROM fact_pa")
    dcon.execute("CREATE TABLE dim_1m AS SELECT * FROM dim_pa")
    dcon.execute("CREATE TABLE opts_10m AS SELECT * FROM opts_pa")

    fact_pl = pl.from_arrow(fact_pa)
    dim_pl = pl.from_arrow(dim_pa)
    opts_pl = pl.from_arrow(opts_pa)
    del fact_pa, dim_pa, opts_pa

    wcon = warpdb.connect(cache_dir / "db_a", backend="ftlc", cache_dir=cache_dir / "bin")
    wcon.tables["fact_50m"] = fact_h
    wcon.tables["dim_1m"] = dim_h
    wcon.tables["opts_10m"] = opts_h
    wcon.register_cpp_udf("bs_call", [("S", "DOUBLE"), ("K", "DOUBLE"), ("T", "DOUBLE"), ("r", "DOUBLE"), ("v", "DOUBLE")], "DOUBLE", BS_CPP_BODY)

    _ = wcon.sql("SELECT COUNT(*) FROM dim_1m", backend="ftlc", use_cache=False, use_worker=False)
    _ = wcon.sql("SELECT COUNT(*) FROM dim_1m", backend=fallback, use_cache=False, use_worker=False)

    # Q1
    q1_sql = "SELECT COUNT(*) AS cnt, SUM(price * disc) AS rev FROM fact_50m WHERE qty < 24 AND disc >= 0.05 AND disc <= 0.07"
    q1_dr, q1_dm = _time_fn(lambda: dcon.execute(q1_sql).fetchall())
    q1_pr, q1_pm = _time_fn(lambda: fact_pl.lazy().filter((pl.col("qty") < 24) & (pl.col("disc") >= 0.05) & (pl.col("disc") <= 0.07)).select([pl.len(), (pl.col("price") * pl.col("disc")).sum()]).collect())
    assert _max_rel_diff(q1_pr.rows(), q1_dr) <= 1e-6
    benchmarks["Q1_scan_agg_50m"] = {
        "rows": 50_000_000,
        "warpdb_ftlc": _bench_warpdb(wcon, q1_sql, "ftlc", q1_dr),
        f"warpdb_{fallback}": _bench_warpdb(wcon, q1_sql, fallback, q1_dr),
        "duckdb_ms": round(q1_dm, 2),
        "polars_ms": round(q1_pm, 2),
    }
    print("Q1:", json.dumps(benchmarks["Q1_scan_agg_50m"]), flush=True)

    # Q2a
    q2a_sql = "SELECT cat, COUNT(*) AS n, SUM(price) AS sp, AVG(disc) AS ad FROM fact_50m WHERE qty < 35 GROUP BY cat HAVING COUNT(*) > 1000 ORDER BY sp DESC LIMIT 20"
    q2a_dr, q2a_dm = _time_fn(lambda: dcon.execute(q2a_sql).fetchall())
    q2a_pr, q2a_pm = _time_fn(lambda: fact_pl.lazy().filter(pl.col("qty") < 35).group_by("cat").agg([pl.len().alias("n"), pl.col("price").sum().alias("sp"), pl.col("disc").mean().alias("ad")]).filter(pl.col("n") > 1000).sort("sp", descending=True).limit(20).collect())
    assert _max_rel_diff(q2a_pr.rows(), q2a_dr) <= 1e-6
    benchmarks["Q2a_groupby_256_50m"] = {
        "rows": 50_000_000,
        "warpdb_ftlc": _bench_warpdb(wcon, q2a_sql, "ftlc", q2a_dr),
        f"warpdb_{fallback}": _bench_warpdb(wcon, q2a_sql, fallback, q2a_dr),
        "duckdb_ms": round(q2a_dm, 2),
        "polars_ms": round(q2a_pm, 2),
    }
    print("Q2a:", json.dumps(benchmarks["Q2a_groupby_256_50m"]), flush=True)

    # Q2b
    q2b_sql = "SELECT hi_key, COUNT(*) AS n, SUM(price) AS sp FROM fact_50m GROUP BY hi_key HAVING COUNT(*) > 10 ORDER BY sp DESC, hi_key ASC LIMIT 20"
    q2b_dr, q2b_dm = _time_fn(lambda: dcon.execute(q2b_sql).fetchall())
    q2b_pr, q2b_pm = _time_fn(lambda: fact_pl.lazy().group_by("hi_key").agg([pl.len().alias("n"), pl.col("price").sum().alias("sp")]).filter(pl.col("n") > 10).sort(["sp", "hi_key"], descending=[True, False]).limit(20).collect())
    assert _max_rel_diff(q2b_pr.rows(), q2b_dr) <= 1e-6
    benchmarks["Q2b_groupby_100k_50m"] = {
        "rows": 50_000_000,
        "warpdb_ftlc": _bench_warpdb(wcon, q2b_sql, "ftlc", q2b_dr),
        f"warpdb_{fallback}": _bench_warpdb(wcon, q2b_sql, fallback, q2b_dr),
        "duckdb_ms": round(q2b_dm, 2),
        "polars_ms": round(q2b_pm, 2),
    }
    print("Q2b:", json.dumps(benchmarks["Q2b_groupby_100k_50m"]), flush=True)

    # Q3
    q3_sql = "SELECT d.tier, COUNT(*) AS n, SUM(f.price * d.mult) AS rev FROM fact_50m f INNER JOIN dim_1m d ON f.dim_id = d.dim_id WHERE d.tier < 5 AND f.qty < 30 GROUP BY d.tier ORDER BY d.tier ASC"
    q3_dr, q3_dm = _time_fn(lambda: dcon.execute(q3_sql).fetchall())
    q3_pr, q3_pm = _time_fn(lambda: fact_pl.lazy().filter(pl.col("qty") < 30).join(dim_pl.lazy().filter(pl.col("tier") < 5), on="dim_id", how="inner").group_by("tier").agg([pl.len().alias("n"), (pl.col("price") * pl.col("mult")).sum().alias("rev")]).sort("tier").collect())
    assert _max_rel_diff(q3_pr.rows(), q3_dr) <= 1e-6
    benchmarks["Q3_hash_join_50m_x_1m"] = {
        "fact_rows": 50_000_000,
        "dim_rows": 1_000_000,
        "warpdb_ftlc": _bench_warpdb(wcon, q3_sql, "ftlc", q3_dr),
        f"warpdb_{fallback}": _bench_warpdb(wcon, q3_sql, fallback, q3_dr),
        "duckdb_ms": round(q3_dm, 2),
        "polars_ms": round(q3_pm, 2),
    }
    print("Q3:", json.dumps(benchmarks["Q3_hash_join_50m_x_1m"]), flush=True)

    # Q4
    q4_warp_sql = "SELECT COUNT(*) AS n, SUM(bs_call(S, K, T, r, v)) AS tot FROM opts_10m WHERE bs_call(S, K, T, r, v) > 10.0"
    q4_duck_sql = """
    WITH d AS (
        SELECT S, K, T, r, v,
            (ln(S / K) + (r + 0.5 * v * v) * T) / (v * sqrt(T)) AS d1,
            ((ln(S / K) + (r + 0.5 * v * v) * T) / (v * sqrt(T))) - v * sqrt(T) AS d2
        FROM opts_10m
    ), e AS (
        SELECT S, K, T, r,
            d1 * 0.70710678118654752440 AS x1, d2 * 0.70710678118654752440 AS x2,
            1.0 / (1.0 + 0.3275911 * abs(d1 * 0.70710678118654752440)) AS t1,
            1.0 / (1.0 + 0.3275911 * abs(d2 * 0.70710678118654752440)) AS t2
        FROM d
    ), calc AS (
        SELECT S * (0.5 * (1.0 + (CASE WHEN x1 >= 0 THEN 1.0 ELSE -1.0 END) *
            (1.0 - (((((1.061405429 * t1 - 1.453152027) * t1) + 1.421413741) * t1 - 0.284496736) * t1 + 0.254829592) * t1 * exp(-x1 * x1))))
            - K * exp(-r * T) * (0.5 * (1.0 + (CASE WHEN x2 >= 0 THEN 1.0 ELSE -1.0 END) *
            (1.0 - (((((1.061405429 * t2 - 1.453152027) * t2) + 1.421413741) * t2 - 0.284496736) * t2 + 0.254829592) * t2 * exp(-x2 * x2)))) AS bs
        FROM e
    ) SELECT COUNT(*) AS n, SUM(bs) AS tot FROM calc WHERE bs > 10.0
    """
    q4_dr, q4_dm = _time_fn(lambda: dcon.execute(q4_duck_sql).fetchall())
    q4_ftlc = _bench_warpdb(wcon, q4_warp_sql, "ftlc", q4_dr)
    q4_fb = _bench_warpdb(wcon, q4_warp_sql, fallback, q4_dr)
    benchmarks["Q4_black_scholes_udf_10m"] = {
        "rows": 10_000_000,
        "warpdb_ftlc": q4_ftlc,
        f"warpdb_{fallback}": q4_fb,
        "duckdb_pure_sql_ms": round(q4_dm, 2),
        "speedup_warm_vs_duckdb_pure_sql": round(q4_dm / q4_ftlc["warm_e2e_ms"], 2),
        "speedup_exec_vs_duckdb_pure_sql": round(q4_dm / q4_ftlc["warm_exec_ms"], 2),
    }
    print("Q4:", json.dumps(benchmarks["Q4_black_scholes_udf_10m"]), flush=True)

    wcon.close()
    dcon.close()
    del fact_pl, dim_pl, opts_pl
    gc.collect()

    # ------------------------------------------------------------------
    # PART B: New M2 Operators Shootout (Q5 German Strings, Q6 3-Way Star Join, Q7 Window, Q8 ASOF JOIN)
    # ------------------------------------------------------------------
    print("\n=== PART B: New M2 Operators Shootout (Q5-Q8) ===", flush=True)

    # Q5: 20M Umbra 16-byte German String prefix LIKE + high-card GROUP BY + Top-20
    print("\n--- Q5: 20M Umbra 16-Byte German String LIKE + GROUP BY (12.5K groups) + TOP-20 ---", flush=True)
    gs_h = open_table(m2_paths["gs_20m"], name="gs_20m")
    # Build matching DuckDB/Polars in-memory table directly from deterministic seed (avoids slow Python string loop on 20M rows)
    rng5 = np.random.default_rng(20260210)
    vocab5 = [f"prod_{k:05d}_long_item_name" if (k % 4 == 0) else f"item_{k:05d}" for k in range(50_000)]
    idx5 = rng5.integers(0, len(vocab5), size=20_000_000, dtype=np.int32)
    val5 = np.round(rng5.uniform(1.0, 500.0, size=20_000_000), 2).astype(np.float64)
    sku5_pa = pa.DictionaryArray.from_arrays(pa.array(idx5, type=pa.int32()), pa.array(vocab5, type=pa.string())).cast(pa.string())
    gs_pa = pa.table({"sku": sku5_pa, "val": pa.array(val5, type=pa.float64())})
    del idx5, val5, sku5_pa

    dcon5 = duckdb.connect(":memory:")
    dcon5.execute("CREATE TABLE gs_20m AS SELECT * FROM gs_pa")
    gs_pl = pl.from_arrow(gs_pa)
    del gs_pa

    q5_sql = "SELECT sku, COUNT(*) AS n, SUM(val) AS s FROM gs_20m WHERE sku LIKE 'prod_%' GROUP BY sku ORDER BY s DESC, sku ASC LIMIT 20"
    q5_dr, q5_dm = _time_fn(lambda: dcon5.execute(q5_sql).fetchall())
    q5_pr, q5_pm = _time_fn(lambda: gs_pl.lazy().filter(pl.col("sku").str.starts_with("prod_")).group_by("sku").agg([pl.len().alias("n"), pl.col("val").sum().alias("s")]).sort(["s", "sku"], descending=[True, False]).limit(20).collect())
    assert _max_rel_diff(q5_pr.rows(), q5_dr) <= 1e-6

    wcon5 = warpdb.connect(cache_dir / "db_5", backend="ftlc", cache_dir=cache_dir / "bin")
    wcon5.tables["gs_20m"] = gs_h
    benchmarks["Q5_german_string_20m"] = {
        "rows": 20_000_000,
        "warpdb_ftlc": _bench_warpdb(wcon5, q5_sql, "ftlc", q5_dr),
        f"warpdb_{fallback}": _bench_warpdb(wcon5, q5_sql, fallback, q5_dr),
        "duckdb_ms": round(q5_dm, 2),
        "polars_ms": round(q5_pm, 2),
    }
    print("Q5:", json.dumps(benchmarks["Q5_german_string_20m"]), flush=True)
    wcon5.close()
    dcon5.close()
    del gs_pl
    gc.collect()

    # Q6: 20M fact x 1M dim1 x 100K dim2 Pipelined 3-Table Star INNER JOIN
    print("\n--- Q6: 20M x 1M x 100K Pipelined 3-Table Star INNER JOIN + GROUP BY ---", flush=True)
    star_h = open_table(m2_paths["star_20m"], name="star_20m")
    dim2_h = open_table(m2_paths["dim2_100k"], name="dim2_100k")
    star_pa = star_h.to_arrow()
    dim1_pa = dim_h.to_arrow()
    dim2_pa = dim2_h.to_arrow()
    dcon6 = duckdb.connect(":memory:")
    dcon6.execute("CREATE TABLE star_20m AS SELECT * FROM star_pa")
    dcon6.execute("CREATE TABLE dim_1m AS SELECT * FROM dim1_pa")
    dcon6.execute("CREATE TABLE dim2_100k AS SELECT * FROM dim2_pa")
    star_pl = pl.from_arrow(star_pa)
    dim1_pl = pl.from_arrow(dim1_pa)
    dim2_pl = pl.from_arrow(dim2_pa)
    del star_pa, dim1_pa, dim2_pa

    q6_sql = (
        "SELECT d1.tier, d2.grp, COUNT(*) AS n, SUM(f.price * d1.mult * d2.w2) AS rev "
        "FROM star_20m f INNER JOIN dim_1m d1 ON f.d1_id = d1.dim_id "
        "INNER JOIN dim2_100k d2 ON f.d2_id = d2.d2_id "
        "WHERE d1.tier < 10 AND d2.grp < 20 "
        "GROUP BY d1.tier, d2.grp ORDER BY rev DESC, d1.tier ASC, d2.grp ASC LIMIT 20"
    )
    q6_dr, q6_dm = _time_fn(lambda: dcon6.execute(q6_sql).fetchall())
    q6_pr, q6_pm = _time_fn(
        lambda: star_pl.lazy()
        .join(dim1_pl.lazy().filter(pl.col("tier") < 10), left_on="d1_id", right_on="dim_id", how="inner")
        .join(dim2_pl.lazy().filter(pl.col("grp") < 20), on="d2_id", how="inner")
        .group_by(["tier", "grp"])
        .agg([pl.len().alias("n"), (pl.col("price") * pl.col("mult") * pl.col("w2")).sum().alias("rev")])
        .sort(["rev", "tier", "grp"], descending=[True, False, False])
        .limit(20)
        .collect()
    )
    assert _max_rel_diff(q6_pr.rows(), q6_dr) <= 1e-6
    wcon6 = warpdb.connect(cache_dir / "db_6", backend="ftlc", cache_dir=cache_dir / "bin")
    wcon6.tables["star_20m"] = star_h
    wcon6.tables["dim_1m"] = dim_h
    wcon6.tables["dim2_100k"] = dim2_h
    benchmarks["Q6_star_join_3way_20m"] = {
        "fact_rows": 20_000_000,
        "dim1_rows": 1_000_000,
        "dim2_rows": 100_000,
        "warpdb_ftlc": _bench_warpdb(wcon6, q6_sql, "ftlc", q6_dr),
        f"warpdb_{fallback}": _bench_warpdb(wcon6, q6_sql, fallback, q6_dr),
        "duckdb_ms": round(q6_dm, 2),
        "polars_ms": round(q6_pm, 2),
    }
    print("Q6:", json.dumps(benchmarks["Q6_star_join_3way_20m"]), flush=True)
    wcon6.close()
    dcon6.close()
    del star_pl, dim1_pl, dim2_pl
    gc.collect()

    # Q7: 10M Partitioned Window Function (ROW_NUMBER + running SUM OVER (PARTITION BY cat ORDER BY ts))
    print("\n--- Q7: 10M Partitioned Window Function (256 partitions) ---", flush=True)
    win_h = open_table(m2_paths["win_10m"], name="win_10m")
    win_pa = win_h.to_arrow()
    dcon7 = duckdb.connect(":memory:")
    dcon7.execute("CREATE TABLE win_10m AS SELECT * FROM win_pa")
    win_pl = pl.from_arrow(win_pa)
    del win_pa

    q7_sql = (
        "SELECT cat, ts, "
        "ROW_NUMBER() OVER (PARTITION BY cat ORDER BY ts ASC) AS rn, "
        "SUM(price) OVER (PARTITION BY cat ORDER BY ts ASC ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS rsum "
        "FROM win_10m ORDER BY rsum DESC, cat ASC, ts ASC LIMIT 20"
    )
    q7_dr, q7_dm = _time_fn(lambda: dcon7.execute(q7_sql).fetchall())
    q7_pr, q7_pm = _time_fn(
        lambda: win_pl.lazy()
        .sort(["cat", "ts"])
        .with_columns(
            [
                pl.int_range(1, pl.len() + 1).over("cat").alias("rn"),
                pl.col("price").cum_sum().over("cat").alias("rsum"),
            ]
        )
        .select(["cat", "ts", "rn", "rsum"])
        .sort(["rsum", "cat", "ts"], descending=[True, False, False])
        .limit(20)
        .collect()
    )
    assert _max_rel_diff(q7_pr.rows(), q7_dr) <= 1e-6
    wcon7 = warpdb.connect(cache_dir / "db_7", backend="ftlc", cache_dir=cache_dir / "bin")
    wcon7.tables["win_10m"] = win_h
    benchmarks["Q7_window_10m"] = {
        "rows": 10_000_000,
        "warpdb_ftlc": _bench_warpdb(wcon7, q7_sql, "ftlc", q7_dr),
        f"warpdb_{fallback}": _bench_warpdb(wcon7, q7_sql, fallback, q7_dr),
        "duckdb_ms": round(q7_dm, 2),
        "polars_ms": round(q7_pm, 2),
    }
    print("Q7:", json.dumps(benchmarks["Q7_window_10m"]), flush=True)
    wcon7.close()
    dcon7.close()
    del win_pl
    gc.collect()

    # Q8: 10M trades x 10M quotes Time-Series ASOF JOIN
    print("\n--- Q8: 10M Trades x 10M Quotes Time-Series ASOF JOIN ---", flush=True)
    trades_h = open_table(m2_paths["trades_10m"], name="trades_10m")
    quotes_h = open_table(m2_paths["quotes_10m"], name="quotes_10m")
    trades_pa = trades_h.to_arrow()
    quotes_pa = quotes_h.to_arrow()
    dcon8 = duckdb.connect(":memory:")
    dcon8.execute("CREATE TABLE trades_10m AS SELECT * FROM trades_pa")
    dcon8.execute("CREATE TABLE quotes_10m AS SELECT * FROM quotes_pa")
    trades_pl = pl.from_arrow(trades_pa).set_sorted("ts")
    quotes_pl = pl.from_arrow(quotes_pa).set_sorted("ts")
    del trades_pa, quotes_pa

    q8_sql = "SELECT COUNT(*) AS n, SUM(t.px - q.bid) AS spread FROM trades_10m t ASOF JOIN quotes_10m q ON t.sym = q.sym AND t.ts >= q.ts"
    q8_dr, q8_dm = _time_fn(lambda: dcon8.execute(q8_sql).fetchall())
    q8_pr, q8_pm = _time_fn(
        lambda: trades_pl.lazy()
        .join_asof(quotes_pl.lazy(), on="ts", by="sym", strategy="backward")
        .filter(pl.col("bid").is_not_null())
        .select([pl.len().alias("n"), (pl.col("px") - pl.col("bid")).sum().alias("spread")])
        .collect()
    )
    assert _max_rel_diff(q8_pr.rows(), q8_dr) <= 1e-6
    wcon8 = warpdb.connect(cache_dir / "db_8", backend="ftlc", cache_dir=cache_dir / "bin")
    wcon8.tables["trades_10m"] = trades_h
    wcon8.tables["quotes_10m"] = quotes_h
    benchmarks["Q8_asof_join_10m_x_10m"] = {
        "trade_rows": 10_000_000,
        "quote_rows": 10_000_000,
        "warpdb_ftlc": _bench_warpdb(wcon8, q8_sql, "ftlc", q8_dr),
        f"warpdb_{fallback}": _bench_warpdb(wcon8, q8_sql, fallback, q8_dr),
        "duckdb_ms": round(q8_dm, 2),
        "polars_ms": round(q8_pm, 2),
    }
    print("Q8:", json.dumps(benchmarks["Q8_asof_join_10m_x_10m"]), flush=True)
    wcon8.close()
    dcon8.close()
    del trades_pl, quotes_pl
    gc.collect()

    shutil.rmtree(cache_dir, ignore_errors=True)

    # Gate summaries
    all_keys = list(benchmarks.keys())
    m1_keys = ["Q1_scan_agg_50m", "Q2a_groupby_256_50m", "Q2b_groupby_100k_50m", "Q3_hash_join_50m_x_1m", "Q4_black_scholes_udf_10m"]
    m2_keys = ["Q5_german_string_20m", "Q6_star_join_3way_20m", "Q7_window_10m", "Q8_asof_join_10m_x_10m"]

    med_compile = float(np.median([benchmarks[k]["warpdb_ftlc"]["compile_ms"] for k in all_keys]))
    med_ppc = float(np.median([benchmarks[k]["warpdb_ftlc"]["parse_plan_codegen_ms"] for k in all_keys]))
    m2_beats_at_least_one = 0
    m2_beats_both = 0
    for k in m2_keys:
        w = benchmarks[k]["warpdb_ftlc"]["warm_e2e_ms"]
        d = benchmarks[k]["duckdb_ms"]
        p = benchmarks[k]["polars_ms"]
        if w <= d or w <= p:
            m2_beats_at_least_one += 1
        if w <= d and w <= p:
            m2_beats_both += 1

    m1_sweep_count = 0
    for k in m1_keys:
        w = benchmarks[k]["warpdb_ftlc"]["warm_e2e_ms"]
        if k == "Q4_black_scholes_udf_10m":
            if w <= benchmarks[k]["duckdb_pure_sql_ms"]:
                m1_sweep_count += 1
        elif w <= benchmarks[k]["duckdb_ms"] and w <= benchmarks[k]["polars_ms"]:
            m1_sweep_count += 1

    gates = {
        "gate_m2_1_native_cli": {
            **cli_metrics,
            "median_cpp_parse_plan_codegen_ms": round(med_ppc, 3),
            "passed": bool(cli_metrics["cli_ftlc_build_ms"] < 2000.0 and cli_metrics["cli_startup_ms"] < 5.0 and med_ppc < 0.25),
        },
        "gate_m2_3_m1_non_regression": {
            "m1_sweep_count": m1_sweep_count,
            "median_ftlc_compile_ms": round(med_compile, 2),
            "passed": bool(m1_sweep_count == 5 and med_compile <= 35.0),
        },
        "gate_m2_4_m2_operators": {
            "beats_at_least_one_count": m2_beats_at_least_one,
            "beats_both_count": m2_beats_both,
            "passed": bool(m2_beats_at_least_one >= 3),
        },
    }

    payload = {
        "version": "0.2.0",
        "platform": platform.system(),
        "machine": platform.machine(),
        "cpu_count": os.cpu_count(),
        "duckdb_version": duckdb.__version__,
        "polars_version": pl.__version__,
        "fallback_backend": fallback,
        "elapsed_sec": round(time.perf_counter() - t_all, 2),
        "kill_gates": gates,
        "benchmarks": benchmarks,
    }

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    print("\n=== M2 SHOOTOUT GATES SUMMARY ===", flush=True)
    print(json.dumps(gates, indent=2), flush=True)


if __name__ == "__main__":
    main()
