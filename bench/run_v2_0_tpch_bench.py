"""WarpDB v2.0 Cold + Warm 22-Query TPC-H SF1 & SF10 Shootout.

Measures apples-to-apples cold ad-hoc latency (compile + load + exec, empty cache)
and warm latency (L1 in-process RAM cache, L2 disk WJIT reload, persistent worker)
across WarpDB v2.0 (warpcc-jit, ftlc subprocess, clang/gcc), DuckDB, and Polars.
"""

from __future__ import annotations

import argparse
import gc
import json
import math
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import duckdb
import polars as pl

import warpdb
from warpdb.compiler import resolve_compiler_binary
from warpdb.storage import open_table, write_arrow_table

REPO_ROOT = Path(__file__).resolve().parent.parent
CLI_BIN = REPO_ROOT / "build" / "warpdb"
TPCH_TABLES = ["region", "nation", "supplier", "part", "partsupp", "customer", "orders", "lineitem"]


def _time_fn(fn, *, warmups: int = 1, repeats: int = 5):
    res = None
    for _ in range(warmups):
        res = fn()
    ts: List[float] = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        res = fn()
        ts.append((time.perf_counter() - t0) * 1000.0)
    return res, float(statistics.median(ts))


def _max_rel_diff(expected: List[Tuple[Any, ...]], actual: List[Tuple[Any, ...]]) -> float:
    assert len(actual) == len(expected), f"Row count mismatch: {len(actual)} != {len(expected)}"
    max_rel = 0.0
    for i, (r1, r2) in enumerate(zip(expected, actual)):
        assert len(r2) == len(r1), f"Row {i} col count mismatch: {len(r2)} != {len(r1)}"
        for j, (a, b) in enumerate(zip(r1, r2)):
            if a is None or b is None:
                assert a is None and b is None, f"Row {i} col {j} NULL mismatch: {a!r} vs {b!r}"
            elif isinstance(a, bool):
                assert bool(b) == a
            elif isinstance(a, (int, float)) or hasattr(a, "__float__"):
                fa, fb = float(a), float(b)
                rel = abs(fa - fb) / max(1.0, abs(fa))
                if rel > max_rel:
                    max_rel = rel
                assert rel <= 1e-6, f"Row {i} col {j} numeric mismatch: {fa} vs {fb} (rel={rel:.3e})"
            else:
                assert str(a) == str(b), f"Row {i} col {j} str mismatch: {a!r} vs {b!r}"
    return max_rel


def _dir_size_bytes(p: Path) -> int:
    if not p.exists():
        return 0
    if p.is_file():
        return p.stat().st_size
    return sum(f.stat().st_size for f in p.rglob("*") if f.is_file())


def ensure_tpch_dataset(sf: int, base_dir: Path, db_subdir: str = "warpdb_v3") -> Tuple[Path, Path, Dict[str, Any]]:
    sf_dir = base_dir / f"tpch_sf{sf}"
    duck_path = sf_dir / f"tpch_sf{sf}.duckdb"
    warp_v2_dir = sf_dir / "warpdb"
    warp_v3_dir = sf_dir / "warpdb_v3"
    ready_flag = warp_v3_dir / "_READY_V3"

    sf_dir.mkdir(parents=True, exist_ok=True)
    if not duck_path.exists():
        print(f"Generating TPC-H SF{sf} via DuckDB dbgen...", flush=True)
        dcon = duckdb.connect(str(duck_path))
        dcon.execute(f"INSTALL tpch; LOAD tpch; CALL dbgen(sf={sf});")
        dcon.close()

    if not ready_flag.exists():
        warp_v3_dir.mkdir(parents=True, exist_ok=True)
        dcon = duckdb.connect(str(duck_path), read_only=True)
        for t in TPCH_TABLES:
            tdir = warp_v3_dir / t
            if not (tdir / "table.meta.json").exists():
                tbl = dcon.sql(f"SELECT * FROM {t}").to_arrow_table()
                write_arrow_table(tbl, tdir, name=t, compress=True)
                del tbl
                gc.collect()
        dcon.close()
        ready_flag.write_text("ok\n")

    active_dir = warp_v3_dir
    if db_subdir != "warpdb_v3":
        active_dir = sf_dir / db_subdir
        sub_flag = active_dir / "_READY_V24"
        if not sub_flag.exists():
            if active_dir.exists():
                shutil.rmtree(active_dir)
            active_dir.mkdir(parents=True, exist_ok=True)
            for t in TPCH_TABLES:
                tbl = open_table(warp_v3_dir / t, name=t).to_arrow()
                write_arrow_table(tbl, active_dir / t, name=t, compress=True)
                del tbl
                gc.collect()
            sub_flag.write_text("ok\n")

    duck_bytes = _dir_size_bytes(duck_path)
    v3_bytes = _dir_size_bytes(warp_v3_dir)
    v2_bytes = _dir_size_bytes(warp_v2_dir)
    act_bytes = _dir_size_bytes(active_dir)
    storage_stats: Dict[str, Any] = {
        "duckdb_mb": round(duck_bytes / (1024.0 * 1024.0), 2),
        "warpdb_v3_mb": round(v3_bytes / (1024.0 * 1024.0), 2),
        "warpdb_v3_vs_duckdb_ratio": round(v3_bytes / max(1, duck_bytes), 3),
    }
    if db_subdir != "warpdb_v3":
        storage_stats["warpdb_v24_mb"] = round(act_bytes / (1024.0 * 1024.0), 2)
        storage_stats["warpdb_v24_vs_duckdb_ratio"] = round(act_bytes / max(1, duck_bytes), 3)
        storage_stats["v3_to_v24_saved_mb"] = round((v3_bytes - act_bytes) / (1024.0 * 1024.0), 2)
    if v2_bytes > 0:
        storage_stats["warpdb_v2_mb"] = round(v2_bytes / (1024.0 * 1024.0), 2)
        storage_stats["v2_to_v3_compression_ratio"] = round(v2_bytes / max(1, v3_bytes), 3)
        if db_subdir != "warpdb_v3":
            storage_stats["v2_to_v24_compression_ratio"] = round(v2_bytes / max(1, act_bytes), 3)
    return duck_path, active_dir, storage_stats


def _bench_warp_query(
    wcon: warpdb.Connection,
    sql: str,
    backend: str,
    expected: List[Tuple[Any, ...]],
    repeats: int = 5,
    l2_cache_dir: Path | None = None,
    warp_dir: Path | None = None,
) -> Dict[str, Any]:
    # 1. Cold ad-hoc compile + load + exec (cache bypassed -> guaranteed fresh compilation)
    t_c0 = time.perf_counter()
    r_cold = wcon.sql(sql, backend=backend, use_cache=False, use_worker=False)
    cold_rows = r_cold.fetchall()
    cold_e2e_ms = (time.perf_counter() - t_c0) * 1000.0
    diff = _max_rel_diff(expected, cold_rows)

    # 2. Populate cache (L1 RAM for warpcc-jit; L2 disk .wjit; persistent worker for subprocess)
    _ = wcon.sql(sql, backend=backend, use_cache=True, use_worker=True).fetchall()

    # 3. Optional L2 disk .wjit reload check in a fresh Session (0 compiles, 0 zygote spawn)
    l2_reload_e2e_ms = None
    l2_reload_compile_ms = None
    if backend == "warpcc-jit" and l2_cache_dir is not None and warp_dir is not None:
        fresh_db = l2_cache_dir.parent / "_l2_probe_db"
        fresh_con = warpdb.connect(fresh_db, backend="warpcc-jit", cache_dir=l2_cache_dir)
        for t in TPCH_TABLES:
            fresh_con.tables[t] = open_table(warp_dir / t, name=t)
        t_l2 = time.perf_counter()
        r_l2 = fresh_con.sql(sql, backend="warpcc-jit", use_cache=True, use_worker=True)
        l2_rows = r_l2.fetchall()
        l2_reload_e2e_ms = round((time.perf_counter() - t_l2) * 1000.0, 2)
        l2_reload_compile_ms = round(r_l2.stats.compile_ms, 2)
        assert r_l2.stats.cache_hit, f"Expected L2 .wjit disk cache hit on {sql[:40]}"
        _max_rel_diff(expected, l2_rows)
        fresh_con.close()

    # 4. Warm repeats (L1 RAM hit for warpcc-jit; persistent worker for subprocess)
    warm_execs: List[float] = []
    warm_walls: List[float] = []
    warm_e2e_fetchall: List[float] = []
    warm_e2e_arrow: List[float] = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        rw = wcon.sql(sql, backend=backend, use_cache=True, use_worker=True)
        _ = rw.fetchall()
        warm_e2e_fetchall.append((time.perf_counter() - t0) * 1000.0)
        warm_execs.append(rw.stats.exec_ms)
        warm_walls.append(rw.stats.wall_exec_ms)
    for _ in range(repeats):
        t0 = time.perf_counter()
        rw_a = wcon.sql(sql, backend=backend, use_cache=True, use_worker=True)
        _ = rw_a.arrow()
        warm_e2e_arrow.append((time.perf_counter() - t0) * 1000.0)

    out: Dict[str, Any] = {
        "parse_plan_codegen_ms": round(r_cold.stats.parse_plan_codegen_ms, 3),
        "compile_ms": round(r_cold.stats.compile_ms, 2),
        "cold_exec_ms": round(r_cold.stats.exec_ms, 2),
        "cold_wall_ms": round(r_cold.stats.wall_exec_ms, 2),
        "cold_e2e_ms": round(cold_e2e_ms, 2),
        "cold_overhead_ms": round(max(0.0, cold_e2e_ms - float(statistics.median(warm_e2e_fetchall))), 2),
        "warm_exec_ms": round(float(statistics.median(warm_execs)), 2),
        "warm_wall_ms": round(float(statistics.median(warm_walls)), 2),
        "warm_e2e_ms": round(float(statistics.median(warm_e2e_fetchall)), 2),
        "warm_e2e_arrow_ms": round(float(statistics.median(warm_e2e_arrow)), 2),
        "binary_kb": round(r_cold.stats.binary_bytes / 1024.0, 1),
        "rows": r_cold.stats.rows_returned,
        "num_stages": r_cold.stats.num_stages,
        "num_compiles": r_cold.stats.num_compiles,
        "max_rel_diff": float(f"{diff:.3e}"),
    }
    if l2_reload_e2e_ms is not None:
        out["l2_disk_wjit_e2e_ms"] = l2_reload_e2e_ms
        out["l2_disk_wjit_load_ms"] = l2_reload_compile_ms
    return out


def _geomean(vals: List[float]) -> float:
    return math.exp(sum(math.log(max(1e-6, v)) for v in vals) / len(vals))


def run_scale_factor(
    sf: int,
    data_dir: Path,
    fallback: str,
    run_fallback: bool,
    run_polars: bool,
    repeats: int = 5,
    db_subdir: str = "warpdb_v3",
) -> Dict[str, Any]:
    duck_path, warp_dir, storage_stats = ensure_tpch_dataset(sf, data_dir, db_subdir=db_subdir)
    print(f"\n=== v2.0 TPC-H SF{sf}: Storage {json.dumps(storage_stats)} ===", flush=True)

    # Phase 1: Time DuckDB in-memory cleanly, capture ground-truth results, then free DuckDB RAM.
    dcon = duckdb.connect(":memory:")
    dcon.execute("INSTALL tpch; LOAD tpch;")
    dcon.execute(f"ATTACH '{duck_path}' AS diskdb (READ_ONLY);")
    for t in TPCH_TABLES:
        dcon.execute(f"CREATE TABLE {t} AS SELECT * FROM diskdb.{t};")
    dcon.execute("DETACH diskdb;")
    queries = dict(dcon.execute("SELECT query_nr, query FROM tpch_queries() ORDER BY query_nr").fetchall())

    duck_rows: Dict[int, List[Tuple[Any, ...]]] = {}
    duck_ms_map: Dict[int, float] = {}
    duck_arrow_ms_map: Dict[int, float] = {}
    for qnr in range(1, 23):
        sql = queries[qnr]
        dr, d_ms = _time_fn(lambda: dcon.execute(sql).fetchall(), warmups=1, repeats=repeats)
        def _duck_arrow() -> Any:
            rel = dcon.sql(sql)
            return rel.to_arrow_table() if hasattr(rel, "to_arrow_table") else rel.arrow()
        _, d_arrow_ms = _time_fn(_duck_arrow, warmups=1, repeats=repeats)
        duck_rows[qnr] = dr
        duck_ms_map[qnr] = d_ms
        duck_arrow_ms_map[qnr] = d_arrow_ms

    # Phase 2: Time Polars in-memory cleanly (if requested), verify parity vs DuckDB, then free Polars + DuckDB RAM.
    polars_ms_map: Dict[int, float] = {}
    if run_polars:
        pl_ctx = pl.SQLContext()
        for t in TPCH_TABLES:
            pl_ctx.register(t, pl.from_arrow(dcon.sql(f"SELECT * FROM {t}").to_arrow_table()))
        dcon.close()
        gc.collect()
        for qnr in range(1, 23):
            sql = queries[qnr]
            pr_df, p_ms = _time_fn(lambda: pl_ctx.execute(sql).collect(), warmups=1, repeats=repeats)
            _max_rel_diff(duck_rows[qnr], pr_df.rows())
            polars_ms_map[qnr] = p_ms
        del pl_ctx
        gc.collect()
    else:
        dcon.close()
        gc.collect()

    # Phase 3: Time WarpDB (warpcc-jit, ftlc subprocess, clang/gcc) with clean VA space & memory.
    cache_dir = Path(tempfile.mkdtemp(prefix=f"warpdb_v2_tpch_sf{sf}_"))
    bin_cache = cache_dir / "bin"
    wcon = warpdb.connect(cache_dir / "db", backend="warpcc-jit", cache_dir=bin_cache)
    for t in TPCH_TABLES:
        wcon.tables[t] = open_table(warp_dir / t, name=t)

    # Pre-warm zygote & compilers on a 1-row table, recording zygote bootstrap latency
    t_z0 = time.perf_counter()
    r_z = wcon.sql("SELECT COUNT(*) FROM region WHERE r_regionkey >= 0", backend="warpcc-jit", use_cache=False)
    _ = r_z.fetchall()
    zygote_bootstrap_ms = round((time.perf_counter() - t_z0) * 1000.0, 2)
    _ = wcon.sql("SELECT COUNT(*) FROM region WHERE r_regionkey >= 0", backend="ftlc", use_cache=False, use_worker=False).fetchall()
    if run_fallback:
        _ = wcon.sql("SELECT COUNT(*) FROM region WHERE r_regionkey >= 0", backend=fallback, use_cache=False, use_worker=False).fetchall()

    # Pre-warm OS page cache for all 8 WarpDB tables so warm and cold-compile comparisons
    # match in-memory DuckDB and Polars (instead of measuring SSD page-faults on first mmap).
    for t in TPCH_TABLES:
        tdir = warp_dir / t
        for fpath in sorted(tdir.glob("*.bin")):
            with open(fpath, "rb") as f:
                while f.read(4 * 1024 * 1024):
                    pass
        _ = wcon.sql(f"SELECT COUNT(*) FROM {t}", backend="warpcc-jit").fetchall()

    per_query: Dict[str, Any] = {}
    sp_jit_duck: List[float] = []
    sp_jit_exec_duck: List[float] = []
    sp_ftlc_duck: List[float] = []
    sp_fb_duck: List[float] = []
    sp_jit_polars: List[float] = []
    sp_ftlc_polars: List[float] = []
    cold_ratio_jit_vs_ftlc: List[float] = []

    jit_compiles: List[float] = []
    jit_cold_e2es: List[float] = []
    jit_cold_overheads: List[float] = []
    jit_l2_loads: List[float] = []
    ftlc_compiles: List[float] = []
    ftlc_cold_e2es: List[float] = []
    ftlc_cold_overheads: List[float] = []
    fb_compiles: List[float] = []

    tot_duck = 0.0
    tot_duck_arrow = 0.0
    tot_polars = 0.0
    tot_jit_warm_e2e = 0.0
    tot_jit_warm_exec = 0.0
    tot_jit_cold_e2e = 0.0
    tot_jit_cold_compile = 0.0
    tot_jit_cold_overhead = 0.0
    tot_ftlc_warm_e2e = 0.0
    tot_ftlc_warm_exec = 0.0
    tot_ftlc_cold_e2e = 0.0
    tot_ftlc_cold_compile = 0.0
    tot_ftlc_cold_overhead = 0.0
    tot_fb_warm_e2e = 0.0
    tot_fb_cold_e2e = 0.0

    for qnr in range(1, 23):
        sql = queries[qnr]
        dr = duck_rows[qnr]
        d_ms = duck_ms_map[qnr]
        d_arrow_ms = duck_arrow_ms_map[qnr]

        jit_res = _bench_warp_query(
            wcon, sql, "warpcc-jit", dr, repeats=repeats,
            l2_cache_dir=bin_cache if sf == 1 else None,
            warp_dir=warp_dir if sf == 1 else None,
        )
        ftlc_res = _bench_warp_query(wcon, sql, "ftlc", dr, repeats=repeats)

        sp_jit = d_ms / max(0.01, jit_res["warm_e2e_ms"])
        sp_jit_ex = d_ms / max(0.01, jit_res["warm_exec_ms"])
        sp_ftlc = d_ms / max(0.01, ftlc_res["warm_e2e_ms"])
        sp_jit_duck.append(sp_jit)
        sp_jit_exec_duck.append(sp_jit_ex)
        sp_ftlc_duck.append(sp_ftlc)

        jit_compiles.append(jit_res["compile_ms"])
        jit_cold_e2es.append(jit_res["cold_e2e_ms"])
        jit_cold_overheads.append(jit_res["cold_overhead_ms"])
        if "l2_disk_wjit_load_ms" in jit_res:
            jit_l2_loads.append(jit_res["l2_disk_wjit_load_ms"])
        ftlc_compiles.append(ftlc_res["compile_ms"])
        ftlc_cold_e2es.append(ftlc_res["cold_e2e_ms"])
        ftlc_cold_overheads.append(ftlc_res["cold_overhead_ms"])
        cold_ratio_jit_vs_ftlc.append(ftlc_res["cold_e2e_ms"] / max(0.01, jit_res["cold_e2e_ms"]))

        tot_duck += d_ms
        tot_duck_arrow += d_arrow_ms
        tot_jit_warm_e2e += jit_res["warm_e2e_ms"]
        tot_jit_warm_exec += jit_res["warm_exec_ms"]
        tot_jit_cold_e2e += jit_res["cold_e2e_ms"]
        tot_jit_cold_compile += jit_res["compile_ms"]
        tot_jit_cold_overhead += jit_res["cold_overhead_ms"]
        tot_ftlc_warm_e2e += ftlc_res["warm_e2e_ms"]
        tot_ftlc_warm_exec += ftlc_res["warm_exec_ms"]
        tot_ftlc_cold_e2e += ftlc_res["cold_e2e_ms"]
        tot_ftlc_cold_compile += ftlc_res["compile_ms"]
        tot_ftlc_cold_overhead += ftlc_res["cold_overhead_ms"]

        entry: Dict[str, Any] = {
            "duckdb_ms": round(d_ms, 2),
            "duckdb_arrow_ms": round(d_arrow_ms, 2),
            "warpdb_jit": jit_res,
            "warpdb_ftlc": ftlc_res,
            "speedup_jit_vs_duckdb": round(sp_jit, 2),
            "speedup_jit_exec_vs_duckdb": round(sp_jit_ex, 2),
            "speedup_ftlc_vs_duckdb": round(sp_ftlc, 2),
            "cold_speedup_jit_vs_ftlc": round(ftlc_res["cold_e2e_ms"] / max(0.01, jit_res["cold_e2e_ms"]), 2),
        }

        if run_fallback:
            fb_res = _bench_warp_query(wcon, sql, fallback, dr, repeats=repeats)
            sp_fb = d_ms / max(0.01, fb_res["warm_e2e_ms"])
            sp_fb_duck.append(sp_fb)
            fb_compiles.append(fb_res["compile_ms"])
            tot_fb_warm_e2e += fb_res["warm_e2e_ms"]
            tot_fb_cold_e2e += fb_res["cold_e2e_ms"]
            entry[f"warpdb_{fallback}"] = fb_res
            entry[f"speedup_{fallback}_vs_duckdb"] = round(sp_fb, 2)

        if run_polars:
            p_ms = polars_ms_map[qnr]
            tot_polars += p_ms
            entry["polars_ms"] = round(p_ms, 2)
            sp_jp = p_ms / max(0.01, jit_res["warm_e2e_arrow_ms"])
            sp_fp = p_ms / max(0.01, ftlc_res["warm_e2e_arrow_ms"])
            sp_jit_polars.append(sp_jp)
            sp_ftlc_polars.append(sp_fp)
            entry["speedup_jit_vs_polars"] = round(sp_jp, 2)
            entry["speedup_ftlc_vs_polars"] = round(sp_fp, 2)

        per_query[f"Q{qnr:02d}"] = entry
        pl_s = f" | Polars={entry['polars_ms']:.2f}ms" if run_polars else ""
        fb_s = f" | {fallback}={entry[f'warpdb_{fallback}']['warm_e2e_ms']:.2f}ms" if run_fallback else ""
        print(
            f"SF{sf} Q{qnr:02d}: JIT warm={jit_res['warm_e2e_ms']:.2f}ms (exec={jit_res['warm_exec_ms']:.2f}ms, "
            f"cold={jit_res['cold_e2e_ms']:.1f}ms, c={jit_res['compile_ms']:.1f}ms) | "
            f"FTLC warm={ftlc_res['warm_e2e_ms']:.2f}ms (cold={ftlc_res['cold_e2e_ms']:.1f}ms) | "
            f"DuckDB={d_ms:.2f}ms -> {sp_jit:.2f}x{fb_s}{pl_s}",
            flush=True,
        )

    summary: Dict[str, Any] = {
        "scale_factor": sf,
        "timing_methodology": "symmetric_e2e_fetchall_and_arrow_cold_and_warm",
        "repeats": repeats,
        "queries_passed": len(per_query),
        "zygote_bootstrap_ms": zygote_bootstrap_ms,
        "duckdb_total_ms": round(tot_duck, 2),
        "duckdb_arrow_total_ms": round(tot_duck_arrow, 2),
        "warpdb_jit_total_warm_e2e_ms": round(tot_jit_warm_e2e, 2),
        "warpdb_jit_total_warm_exec_ms": round(tot_jit_warm_exec, 2),
        "warpdb_jit_total_cold_e2e_ms": round(tot_jit_cold_e2e, 2),
        "warpdb_jit_total_cold_compile_ms": round(tot_jit_cold_compile, 2),
        "warpdb_jit_total_cold_overhead_ms": round(tot_jit_cold_overhead, 2),
        "warpdb_jit_median_compile_ms": round(float(statistics.median(jit_compiles)), 2),
        "warpdb_jit_median_cold_e2e_ms": round(float(statistics.median(jit_cold_e2es)), 2),
        "warpdb_jit_median_cold_overhead_ms": round(float(statistics.median(jit_cold_overheads)), 2),
        "warpdb_jit_geomean_speedup_vs_duckdb": round(_geomean(sp_jit_duck), 3),
        "warpdb_jit_exec_geomean_speedup_vs_duckdb": round(_geomean(sp_jit_exec_duck), 3),
        "warpdb_jit_wins_vs_duckdb": sum(1 for s in sp_jit_duck if s >= 1.0),
        "warpdb_ftlc_total_warm_e2e_ms": round(tot_ftlc_warm_e2e, 2),
        "warpdb_ftlc_total_warm_exec_ms": round(tot_ftlc_warm_exec, 2),
        "warpdb_ftlc_total_cold_e2e_ms": round(tot_ftlc_cold_e2e, 2),
        "warpdb_ftlc_total_cold_compile_ms": round(tot_ftlc_cold_compile, 2),
        "warpdb_ftlc_total_cold_overhead_ms": round(tot_ftlc_cold_overhead, 2),
        "warpdb_ftlc_median_compile_ms": round(float(statistics.median(ftlc_compiles)), 2),
        "warpdb_ftlc_median_cold_e2e_ms": round(float(statistics.median(ftlc_cold_e2es)), 2),
        "warpdb_ftlc_median_cold_overhead_ms": round(float(statistics.median(ftlc_cold_overheads)), 2),
        "warpdb_ftlc_geomean_speedup_vs_duckdb": round(_geomean(sp_ftlc_duck), 3),
        "warpdb_ftlc_wins_vs_duckdb": sum(1 for s in sp_ftlc_duck if s >= 1.0),
        "cold_geomean_speedup_jit_vs_ftlc": round(_geomean(cold_ratio_jit_vs_ftlc), 2),
        "cold_overhead_ratio_ftlc_vs_jit": round(tot_ftlc_cold_overhead / max(0.01, tot_jit_cold_overhead), 2),
        "storage": storage_stats,
    }
    if jit_l2_loads:
        summary["warpdb_jit_median_l2_disk_load_ms"] = round(float(statistics.median(jit_l2_loads)), 2)
    if run_fallback:
        summary[f"warpdb_{fallback}_total_warm_e2e_ms"] = round(tot_fb_warm_e2e, 2)
        summary[f"warpdb_{fallback}_total_cold_e2e_ms"] = round(tot_fb_cold_e2e, 2)
        summary[f"warpdb_{fallback}_median_compile_ms"] = round(float(statistics.median(fb_compiles)), 2)
        summary[f"warpdb_{fallback}_geomean_speedup_vs_duckdb"] = round(_geomean(sp_fb_duck), 3)
        summary[f"warpdb_{fallback}_wins_vs_duckdb"] = sum(1 for s in sp_fb_duck if s >= 1.0)
    if run_polars:
        summary["polars_total_ms"] = round(tot_polars, 2)
        summary["warpdb_jit_geomean_vs_polars"] = round(_geomean(sp_jit_polars), 3)
        summary["warpdb_jit_wins_vs_polars"] = sum(1 for s in sp_jit_polars if s >= 1.0)
        summary["warpdb_ftlc_geomean_vs_polars"] = round(_geomean(sp_ftlc_polars), 3)
        summary["warpdb_ftlc_wins_vs_polars"] = sum(1 for s in sp_ftlc_polars if s >= 1.0)

    wcon.close()
    shutil.rmtree(cache_dir, ignore_errors=True)
    gc.collect()
    return {"summary": summary, "queries": per_query}


def measure_cli() -> Dict[str, Any]:
    t0 = time.perf_counter()
    subprocess.run(["make", "-B", "cli"], cwd=str(REPO_ROOT), check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    build_ms = (time.perf_counter() - t0) * 1000.0
    ts = []
    for _ in range(5):
        s0 = time.perf_counter()
        subprocess.run([str(CLI_BIN), "--version"], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        ts.append((time.perf_counter() - s0) * 1000.0)
    return {
        "cli_ftlc_build_ms": round(build_ms, 1),
        "cli_binary_kb": round(CLI_BIN.stat().st_size / 1024.0, 1),
        "cli_startup_ms": round(float(statistics.median(ts)), 2),
    }


def main() -> None:
    ap = argparse.ArgumentParser(description="Run WarpDB v2.0 Cold + Warm TPC-H Shootout.")
    ap.add_argument("--out", type=str, required=True)
    ap.add_argument("--data-dir", type=str, default="data")
    ap.add_argument("--db-subdir", type=str, default="warpdb_v3")
    ap.add_argument("--scales", nargs="+", default=["1,10"])
    ap.add_argument("--repeats", type=int, default=5)
    ap.add_argument("--include-polars", action="store_true")
    ap.add_argument("--include-fallback", action="store_true")
    args = ap.parse_args()

    t_all = time.perf_counter()
    fallback = "clang" if platform.system() == "Darwin" else "gcc"
    cli_info = measure_cli()
    print("CLI metrics:", json.dumps(cli_info), flush=True)

    scales: List[int] = []
    for tok in args.scales:
        for x in tok.split(","):
            if x.strip():
                scales.append(int(x.strip()))

    results: Dict[str, Any] = {}
    for sf in scales:
        results[f"sf{sf}"] = run_scale_factor(
            sf,
            Path(args.data_dir),
            fallback,
            run_fallback=args.include_fallback,
            run_polars=args.include_polars,
            repeats=args.repeats,
            db_subdir=args.db_subdir,
        )
        print(f"SF{sf} SUMMARY:", json.dumps(results[f"sf{sf}"]["summary"]), flush=True)

    payload = {
        "version": warpdb.__version__,
        "timing_methodology": "symmetric_e2e_fetchall_and_arrow_cold_and_warm",
        "platform": platform.system(),
        "machine": platform.machine(),
        "cpu_count": os.cpu_count(),
        "duckdb_version": duckdb.__version__,
        "polars_version": pl.__version__ if args.include_polars else None,
        "fallback_backend": fallback,
        "cli": cli_info,
        "elapsed_sec": round(time.perf_counter() - t_all, 2),
        "results": results,
    }
    out_p = Path(args.out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(json.dumps(payload, indent=2) + "\n")
    print(f"\nSaved locked v2.0 TPC-H shootout to {out_p}", flush=True)


if __name__ == "__main__":
    main()
