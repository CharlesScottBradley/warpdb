"""Milestone 1 (`v0.1.0`) Honest 10M-50M Row Head-to-Head Shootout: WarpDB vs DuckDB vs Polars.

Saves locked results to `results/m1_shootout_macos.json` or `results/m1_shootout_linux_a64.json`.
Strictly reports:
  - `compile_ms` (cold compile time, cache off)
  - `exec_ms` (in-binary native execution time after mmap)
  - `wall_exec_ms` (full subprocess + mmap + result materialization time)
  - `cold_total_ms` (`compile_ms + wall_exec_ms`, strictest end-to-end wall clock)
  - `warm_exec_ms` (median of 3 warm runs, both in-binary and wall)
  - `max_abs_diff` vs DuckDB reference and standalone binary size (`binary_kb`)
"""

from __future__ import annotations

import argparse
import json
import math
import os
import platform
import shutil
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Sequence, Tuple

import duckdb
import numpy as np
import polars as pl
import pyarrow as pa

import warpdb
from warpdb.storage import open_table, write_numpy_columns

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


def _max_abs_diff(got: Sequence[Tuple[Any, ...]], ref: Sequence[Tuple[Any, ...]]) -> float:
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


def ensure_datasets(data_dir: Path, n_fact: int = 50_000_000, n_dim: int = 1_000_000, n_opts: int = 10_000_000) -> Dict[str, Path]:
    data_dir.mkdir(parents=True, exist_ok=True)
    f_dir = data_dir / f"fact_{n_fact}"
    d_dir = data_dir / f"dim_{n_dim}"
    o_dir = data_dir / f"opts_{n_opts}"

    if not (f_dir / "table.meta.json").exists():
        print(f"Generating fact table ({n_fact:,} rows)...", flush=True)
        t0 = time.perf_counter()
        rng = np.random.default_rng(20261225)
        dim_id = rng.integers(0, n_dim, size=n_fact, dtype=np.int32)
        cat = rng.integers(0, 256, size=n_fact, dtype=np.int32)
        hi_key = rng.integers(0, 100_000, size=n_fact, dtype=np.int32)
        qty = rng.integers(1, 51, size=n_fact, dtype=np.int32)
        price = (10.0 + (rng.integers(0, 2000, size=n_fact, dtype=np.int32).astype(np.float64) * 0.1))
        disc = (0.01 + (rng.integers(0, 10, size=n_fact, dtype=np.int32).astype(np.float64) * 0.01))
        write_numpy_columns(
            {"dim_id": dim_id, "cat": cat, "hi_key": hi_key, "qty": qty, "price": price, "disc": disc},
            f_dir,
            "fact_50m",
        )
        del dim_id, cat, hi_key, qty, price, disc
        print(f"  fact_50m written in {time.perf_counter() - t0:.2f}s", flush=True)

    if not (d_dir / "table.meta.json").exists():
        print(f"Generating dim table ({n_dim:,} rows)...", flush=True)
        rng = np.random.default_rng(20261226)
        dim_id = np.arange(n_dim, dtype=np.int32)
        tier = rng.integers(0, 100, size=n_dim, dtype=np.int32)
        mult = 0.8 + (rng.integers(0, 71, size=n_dim, dtype=np.int32).astype(np.float64) * 0.01)
        write_numpy_columns({"dim_id": dim_id, "tier": tier, "mult": mult}, d_dir, "dim_1m")

    if not (o_dir / "table.meta.json").exists():
        print(f"Generating options table ({n_opts:,} rows)...", flush=True)
        rng = np.random.default_rng(20261227)
        S = rng.uniform(80.0, 125.0, size=n_opts).astype(np.float64)
        K = rng.uniform(85.0, 120.0, size=n_opts).astype(np.float64)
        T = rng.uniform(0.1, 2.0, size=n_opts).astype(np.float64)
        r = np.full(n_opts, 0.04, dtype=np.float64)
        v = rng.uniform(0.15, 0.50, size=n_opts).astype(np.float64)
        write_numpy_columns({"S": S, "K": K, "T": T, "r": r, "v": v}, o_dir, "opts_10m")

    return {"fact_50m": f_dir, "dim_1m": d_dir, "opts_10m": o_dir}


def _time_fn(fn, n_warm: int = 3) -> Tuple[Any, float]:
    # 1 warmup + n_warm timed runs -> median ms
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
) -> Dict[str, Any]:
    # Cold compile + one-shot execute (use_cache=False, fresh posix_spawn process)
    r_cold = con.sql(sql, backend=backend, use_cache=False, use_worker=False)
    cold_rows = r_cold.fetchall()
    diff = _max_abs_diff(cold_rows, ref_rows)
    assert diff <= 1e-6, f"Parity failure on {backend}: diff={diff}\ngot={cold_rows[:3]}\nref={ref_rows[:3]}"

    # Populate binary cache + warm one-shot runs (fresh posix_spawn process per query, no daemon)
    _ = con.sql(sql, backend=backend, use_cache=True, use_worker=False)
    oneshot_execs = []
    oneshot_walls = []
    for _ in range(n_warm):
        ro = con.sql(sql, backend=backend, use_cache=True, use_worker=False)
        assert ro.stats.cache_hit
        oneshot_execs.append(ro.stats.exec_ms)
        oneshot_walls.append(ro.stats.wall_exec_ms)

    # Warm persistent session worker runs (matching DuckDB/Polars persistent in-memory sessions)
    rw_init = con.sql(sql, backend=backend, use_cache=True, use_worker=True)
    assert _max_abs_diff(rw_init.fetchall(), ref_rows) <= 1e-6
    warm_execs = []
    warm_walls = []
    warm_e2es = []
    for _ in range(n_warm):
        t0 = time.perf_counter()
        rw = con.sql(sql, backend=backend, use_cache=True, use_worker=True)
        _ = rw.fetchall()
        warm_e2es.append((time.perf_counter() - t0) * 1000.0)
        assert rw.stats.cache_hit
        warm_execs.append(rw.stats.exec_ms)
        warm_walls.append(rw.stats.wall_exec_ms)

    return {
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


def main() -> None:
    parser = argparse.ArgumentParser(description="Run WarpDB M1 10M-50M Row Shootout.")
    parser.add_argument("--out", type=str, required=True)
    parser.add_argument("--data-dir", type=str, default="data/m1_bench")
    parser.add_argument("--n-fact", type=int, default=50_000_000)
    parser.add_argument("--n-dim", type=int, default=1_000_000)
    parser.add_argument("--n-opts", type=int, default=10_000_000)
    args = parser.parse_args()

    t_all = time.perf_counter()
    fallback = "clang" if platform.system() == "Darwin" else "gcc"
    paths = ensure_datasets(Path(args.data_dir), args.n_fact, args.n_dim, args.n_opts)

    fact_h = open_table(paths["fact_50m"], name="fact_50m")
    dim_h = open_table(paths["dim_1m"], name="dim_1m")
    opts_h = open_table(paths["opts_10m"], name="opts_10m")

    # Load Arrow tables in memory for DuckDB & Polars (best-case warm in-memory baseline)
    print("Loading in-memory tables for DuckDB & Polars...", flush=True)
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

    cache_dir = Path(tempfile.mkdtemp(prefix="warpdb_m1_cache_"))
    wcon = warpdb.connect(cache_dir / "db", backend="ftlc", cache_dir=cache_dir / "bin")
    wcon.tables["fact_50m"] = fact_h
    wcon.tables["dim_1m"] = dim_h
    wcon.tables["opts_10m"] = opts_h
    wcon.register_cpp_udf(
        "bs_call",
        [("S", "DOUBLE"), ("K", "DOUBLE"), ("T", "DOUBLE"), ("r", "DOUBLE"), ("v", "DOUBLE")],
        "DOUBLE",
        BS_CPP_BODY,
    )

    # One-time compiler binary warmup so OS code-signature cache does not skew Q1 cold compile_ms
    _ = wcon.sql("SELECT COUNT(*) FROM dim_1m", backend="ftlc", use_cache=False)
    _ = wcon.sql("SELECT COUNT(*) FROM dim_1m", backend=fallback, use_cache=False)

    benchmarks: Dict[str, Any] = {}

    # ------------------------------------------------------------------
    # Q1: 50M-row TPC-H Q6-style multi-predicate scan + aggregate
    # ------------------------------------------------------------------
    q1_sql = (
        "SELECT COUNT(*) AS cnt, SUM(price * disc) AS rev "
        "FROM fact_50m WHERE qty < 24 AND disc >= 0.05 AND disc <= 0.07"
    )
    print("\n=== Q1: 50M-Row Multi-Predicate Scan + Aggregate (TPC-H Q6 style) ===", flush=True)
    q1_duck_rows, q1_duck_ms = _time_fn(lambda: dcon.execute(q1_sql).fetchall())
    q1_pl_df, q1_pl_ms = _time_fn(
        lambda: fact_pl.lazy()
        .filter((pl.col("qty") < 24) & (pl.col("disc") >= 0.05) & (pl.col("disc") <= 0.07))
        .select([pl.len().alias("cnt"), (pl.col("price") * pl.col("disc")).sum().alias("rev")])
        .collect()
    )
    assert _max_abs_diff(q1_pl_df.rows(), q1_duck_rows) <= 1e-6
    q1_ftlc = _bench_warpdb(wcon, q1_sql, "ftlc", q1_duck_rows)
    q1_fb = _bench_warpdb(wcon, q1_sql, fallback, q1_duck_rows)
    benchmarks["Q1_scan_agg_50m"] = {
        "rows": args.n_fact,
        "warpdb_ftlc": q1_ftlc,
        f"warpdb_{fallback}": q1_fb,
        "duckdb_ms": round(q1_duck_ms, 2),
        "polars_ms": round(q1_pl_ms, 2),
    }
    print(json.dumps(benchmarks["Q1_scan_agg_50m"], indent=2), flush=True)

    # ------------------------------------------------------------------
    # Q2a: 50M-row GROUP BY (256 groups) + HAVING + ORDER BY LIMIT 20
    # ------------------------------------------------------------------
    q2a_sql = (
        "SELECT cat, COUNT(*) AS n, SUM(price) AS sp, AVG(disc) AS ad "
        "FROM fact_50m WHERE qty < 35 GROUP BY cat HAVING COUNT(*) > 1000 "
        "ORDER BY sp DESC LIMIT 20"
    )
    print("\n=== Q2a: 50M-Row GROUP BY (256 groups) + HAVING + TOP-20 ===", flush=True)
    q2a_duck_rows, q2a_duck_ms = _time_fn(lambda: dcon.execute(q2a_sql).fetchall())
    q2a_pl_df, q2a_pl_ms = _time_fn(
        lambda: fact_pl.lazy()
        .filter(pl.col("qty") < 35)
        .group_by("cat")
        .agg([pl.len().alias("n"), pl.col("price").sum().alias("sp"), pl.col("disc").mean().alias("ad")])
        .filter(pl.col("n") > 1000)
        .sort("sp", descending=True)
        .limit(20)
        .collect()
    )
    assert _max_abs_diff(q2a_pl_df.rows(), q2a_duck_rows) <= 1e-6
    q2a_ftlc = _bench_warpdb(wcon, q2a_sql, "ftlc", q2a_duck_rows)
    q2a_fb = _bench_warpdb(wcon, q2a_sql, fallback, q2a_duck_rows)
    benchmarks["Q2a_groupby_256_50m"] = {
        "rows": args.n_fact,
        "warpdb_ftlc": q2a_ftlc,
        f"warpdb_{fallback}": q2a_fb,
        "duckdb_ms": round(q2a_duck_ms, 2),
        "polars_ms": round(q2a_pl_ms, 2),
    }
    print(json.dumps(benchmarks["Q2a_groupby_256_50m"], indent=2), flush=True)

    # ------------------------------------------------------------------
    # Q2b: 50M-row High-Cardinality GROUP BY (100,000 groups, Radix Agg)
    # ------------------------------------------------------------------
    q2b_sql = (
        "SELECT hi_key, COUNT(*) AS n, SUM(price) AS sp "
        "FROM fact_50m GROUP BY hi_key HAVING COUNT(*) > 10 "
        "ORDER BY sp DESC, hi_key ASC LIMIT 20"
    )
    print("\n=== Q2b: 50M-Row High-Cardinality GROUP BY (100K groups, 2-Pass Radix) ===", flush=True)
    q2b_duck_rows, q2b_duck_ms = _time_fn(lambda: dcon.execute(q2b_sql).fetchall())
    q2b_pl_df, q2b_pl_ms = _time_fn(
        lambda: fact_pl.lazy()
        .group_by("hi_key")
        .agg([pl.len().alias("n"), pl.col("price").sum().alias("sp")])
        .filter(pl.col("n") > 10)
        .sort(["sp", "hi_key"], descending=[True, False])
        .limit(20)
        .collect()
    )
    assert _max_abs_diff(q2b_pl_df.rows(), q2b_duck_rows) <= 1e-6
    q2b_ftlc = _bench_warpdb(wcon, q2b_sql, "ftlc", q2b_duck_rows)
    q2b_fb = _bench_warpdb(wcon, q2b_sql, fallback, q2b_duck_rows)
    benchmarks["Q2b_groupby_100k_50m"] = {
        "rows": args.n_fact,
        "warpdb_ftlc": q2b_ftlc,
        f"warpdb_{fallback}": q2b_fb,
        "duckdb_ms": round(q2b_duck_ms, 2),
        "polars_ms": round(q2b_pl_ms, 2),
    }
    print(json.dumps(benchmarks["Q2b_groupby_100k_50m"], indent=2), flush=True)

    # ------------------------------------------------------------------
    # Q3: 50M fact x 1M dim Selective INNER HASH JOIN + Bloom Pushdown + GROUP BY
    # ------------------------------------------------------------------
    q3_sql = (
        "SELECT d.tier, COUNT(*) AS n, SUM(f.price * d.mult) AS rev "
        "FROM fact_50m f INNER JOIN dim_1m d ON f.dim_id = d.dim_id "
        "WHERE d.tier < 5 AND f.qty < 30 GROUP BY d.tier ORDER BY d.tier ASC"
    )
    print("\n=== Q3: 50M Fact x 1M Dim Selective INNER HASH JOIN + GROUP BY ===", flush=True)
    q3_duck_rows, q3_duck_ms = _time_fn(lambda: dcon.execute(q3_sql).fetchall())
    q3_pl_df, q3_pl_ms = _time_fn(
        lambda: fact_pl.lazy()
        .filter(pl.col("qty") < 30)
        .join(dim_pl.lazy().filter(pl.col("tier") < 5), on="dim_id", how="inner")
        .group_by("tier")
        .agg([pl.len().alias("n"), (pl.col("price") * pl.col("mult")).sum().alias("rev")])
        .sort("tier")
        .collect()
    )
    assert _max_abs_diff(q3_pl_df.rows(), q3_duck_rows) <= 1e-6
    q3_ftlc = _bench_warpdb(wcon, q3_sql, "ftlc", q3_duck_rows)
    q3_fb = _bench_warpdb(wcon, q3_sql, fallback, q3_duck_rows)
    benchmarks["Q3_hash_join_50m_x_1m"] = {
        "fact_rows": args.n_fact,
        "dim_rows": args.n_dim,
        "warpdb_ftlc": q3_ftlc,
        f"warpdb_{fallback}": q3_fb,
        "duckdb_ms": round(q3_duck_ms, 2),
        "polars_ms": round(q3_pl_ms, 2),
    }
    print(json.dumps(benchmarks["Q3_hash_join_50m_x_1m"], indent=2), flush=True)

    # ------------------------------------------------------------------
    # Q4: 10M-row Black-Scholes Risk UDF (WarpDB C++23 UDF vs DuckDB SQL / Py UDF vs Polars Py UDF)
    # ------------------------------------------------------------------
    q4_warp_sql = (
        "SELECT COUNT(*) AS n, SUM(bs_call(S, K, T, r, v)) AS tot "
        "FROM opts_10m WHERE bs_call(S, K, T, r, v) > 10.0"
    )
    # Abramowitz & Stegun 7.1.26 polynomial erf approximation (max err < 1.5e-7; DuckDB has no built-in erf)
    q4_duck_pure_sql = """
    WITH d AS (
        SELECT
            S, K, T, r, v,
            (ln(S / K) + (r + 0.5 * v * v) * T) / (v * sqrt(T)) AS d1,
            ((ln(S / K) + (r + 0.5 * v * v) * T) / (v * sqrt(T))) - v * sqrt(T) AS d2
        FROM opts_10m
    ),
    e AS (
        SELECT
            S, K, T, r,
            d1 * 0.70710678118654752440 AS x1,
            d2 * 0.70710678118654752440 AS x2,
            1.0 / (1.0 + 0.3275911 * abs(d1 * 0.70710678118654752440)) AS t1,
            1.0 / (1.0 + 0.3275911 * abs(d2 * 0.70710678118654752440)) AS t2
        FROM d
    ),
    calc AS (
        SELECT
            S * (0.5 * (1.0 + (CASE WHEN x1 >= 0 THEN 1.0 ELSE -1.0 END) *
                (1.0 - (((((1.061405429 * t1 - 1.453152027) * t1) + 1.421413741) * t1 - 0.284496736) * t1 + 0.254829592) * t1 * exp(-x1 * x1))))
            - K * exp(-r * T) * (0.5 * (1.0 + (CASE WHEN x2 >= 0 THEN 1.0 ELSE -1.0 END) *
                (1.0 - (((((1.061405429 * t2 - 1.453152027) * t2) + 1.421413741) * t2 - 0.284496736) * t2 + 0.254829592) * t2 * exp(-x2 * x2))))
            AS bs
        FROM e
    )
    SELECT COUNT(*) AS n, SUM(bs) AS tot FROM calc WHERE bs > 10.0
    """
    print("\n=== Q4: 10M-Row Black-Scholes Option Pricing UDF Shootout ===", flush=True)
    q4_duck_rows, q4_duck_sql_ms = _time_fn(lambda: dcon.execute(q4_duck_pure_sql).fetchall())
    q4_ftlc = _bench_warpdb(wcon, q4_warp_sql, "ftlc", q4_duck_rows)
    q4_fb = _bench_warpdb(wcon, q4_warp_sql, fallback, q4_duck_rows)

    # DuckDB Python scalar UDF on exact 10M rows (1 timed run so benchmark stays snappy)
    dcon.create_function(
        "bs_py",
        _py_bs_scalar,
        ["DOUBLE"] * 5,
        "DOUBLE",
        type="native",
    )
    t0 = time.perf_counter()
    q4_dpy_rows = dcon.execute(
        "WITH c AS (SELECT bs_py(S, K, T, r, v) AS bs FROM opts_10m) SELECT COUNT(*), SUM(bs) FROM c WHERE bs > 10.0"
    ).fetchall()
    q4_duck_py_ms = (time.perf_counter() - t0) * 1000.0
    assert _max_abs_diff(q4_dpy_rows, q4_duck_rows) <= 1e-6

    # Polars Python UDF (`map_elements`) on exact 10M rows (1 timed run)
    t0 = time.perf_counter()
    _pl_udf_res = (
        opts_pl.select(
            pl.struct(["S", "K", "T", "r", "v"])
            .map_elements(
                lambda row: _py_bs_scalar(row["S"], row["K"], row["T"], row["r"], row["v"]),
                return_dtype=pl.Float64,
            )
            .alias("bs")
        )
        .filter(pl.col("bs") > 10.0)
        .select([pl.len().alias("n"), pl.col("bs").sum().alias("tot")])
    )
    q4_pl_py_ms = (time.perf_counter() - t0) * 1000.0
    assert _max_abs_diff([(_pl_udf_res["n"][0], _pl_udf_res["tot"][0])], q4_duck_rows) <= 1e-6

    benchmarks["Q4_black_scholes_udf_10m"] = {
        "rows": args.n_opts,
        "warpdb_ftlc": q4_ftlc,
        f"warpdb_{fallback}": q4_fb,
        "duckdb_pure_sql_ms": round(q4_duck_sql_ms, 2),
        "duckdb_python_udf_ms": round(q4_duck_py_ms, 2),
        "polars_python_udf_ms": round(q4_pl_py_ms, 2),
        "speedup_cold_vs_duckdb_py_udf": round(q4_duck_py_ms / q4_ftlc["cold_total_ms"], 1),
        "speedup_cold_vs_polars_py_udf": round(q4_pl_py_ms / q4_ftlc["cold_total_ms"], 1),
        "speedup_warm_vs_duckdb_pure_sql": round(q4_duck_sql_ms / q4_ftlc["warm_e2e_ms"], 2),
        "speedup_exec_vs_duckdb_pure_sql": round(q4_duck_sql_ms / q4_ftlc["warm_exec_ms"], 2),
    }
    print(json.dumps(benchmarks["Q4_black_scholes_udf_10m"], indent=2), flush=True)

    # Standalone binary size check on Q1
    standalone_bin = cache_dir / "q1_standalone"
    art_sa, _ = wcon.compile_standalone(q1_sql, standalone_bin, backend="ftlc", bake_table_paths=True)
    standalone_kb = round(art_sa.binary_bytes / 1024.0, 1)

    # Kill-gate summary
    ftlc_compiles = [
        benchmarks[k]["warpdb_ftlc"]["compile_ms"]
        for k in ("Q1_scan_agg_50m", "Q2a_groupby_256_50m", "Q2b_groupby_100k_50m", "Q3_hash_join_50m_x_1m", "Q4_black_scholes_udf_10m")
    ]
    fb_compiles = [
        benchmarks[k][f"warpdb_{fallback}"]["compile_ms"]
        for k in ("Q1_scan_agg_50m", "Q2a_groupby_256_50m", "Q2b_groupby_100k_50m", "Q3_hash_join_50m_x_1m", "Q4_black_scholes_udf_10m")
    ]
    med_ftlc_c = float(np.median(ftlc_compiles))
    med_fb_c = float(np.median(fb_compiles))

    gates = {
        "gate_m1_2_cold_compile": {
            "passed": bool(med_ftlc_c <= 50.0 and (med_fb_c / max(0.1, med_ftlc_c)) >= 10.0),
            "median_ftlc_compile_ms": round(med_ftlc_c, 2),
            f"median_{fallback}_compile_ms": round(med_fb_c, 2),
            "compile_speedup_vs_fallback": round(med_fb_c / max(0.1, med_ftlc_c), 1),
        },
        "gate_m1_4_udf_knockout": {
            "passed": bool(
                benchmarks["Q4_black_scholes_udf_10m"]["speedup_cold_vs_duckdb_py_udf"] >= 20.0
                and benchmarks["Q4_black_scholes_udf_10m"]["speedup_cold_vs_polars_py_udf"] >= 20.0
                and q4_ftlc["warm_exec_ms"] <= q4_duck_sql_ms * 1.1
            ),
            "speedup_cold_vs_duckdb_py_udf": benchmarks["Q4_black_scholes_udf_10m"]["speedup_cold_vs_duckdb_py_udf"],
            "speedup_cold_vs_polars_py_udf": benchmarks["Q4_black_scholes_udf_10m"]["speedup_cold_vs_polars_py_udf"],
            "warpdb_warm_exec_ms": q4_ftlc["warm_exec_ms"],
            "duckdb_pure_sql_ms": round(q4_duck_sql_ms, 2),
        },
        "gate_m1_5_standalone_binary": {
            "standalone_binary_kb": standalone_kb,
            "under_200kb": bool(standalone_kb < 200.0),
        },
    }

    payload = {
        "version": "0.1.1",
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
    wcon.close()
    shutil.rmtree(cache_dir, ignore_errors=True)
    dcon.close()

    print("\n=== M1 SHOOTOUT GATES SUMMARY ===", flush=True)
    print(json.dumps(gates, indent=2), flush=True)


if __name__ == "__main__":
    main()
