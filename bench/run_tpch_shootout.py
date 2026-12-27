"""Official TPC-H 22-Query SF1 & SF10 Cross-Platform Shootout: WarpDB (FTLC / warpcc / Clang / GCC) vs. DuckDB & Polars."""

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


def _time_fn(fn, *, warmups: int = 1, repeats: int = 3):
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
    total = 0
    for f in p.rglob("*"):
        if f.is_file():
            total += f.stat().st_size
    return total


def ensure_tpch_dataset(sf: int, base_dir: Path) -> Tuple[Path, Path, Dict[str, Any]]:
    """Generate official TPC-H SF dataset via local DuckDB dbgen -> persistent DuckDB file + .warpdb v3 dirs."""
    sf_dir = base_dir / f"tpch_sf{sf}"
    duck_path = sf_dir / f"tpch_sf{sf}.duckdb"
    warp_v2_dir = sf_dir / "warpdb"
    warp_v3_dir = sf_dir / "warpdb_v3"
    ready_flag = warp_v3_dir / "_READY_V3"

    sf_dir.mkdir(parents=True, exist_ok=True)
    if not duck_path.exists():
        print(f"Generating official TPC-H SF{sf} via local DuckDB dbgen...", flush=True)
        dcon = duckdb.connect(str(duck_path))
        dcon.execute(f"INSTALL tpch; LOAD tpch; CALL dbgen(sf={sf});")
        dcon.close()

    if not ready_flag.exists():
        warp_v3_dir.mkdir(parents=True, exist_ok=True)
        dcon = duckdb.connect(str(duck_path), read_only=True)
        for t in TPCH_TABLES:
            tdir = warp_v3_dir / t
            if not (tdir / "table.meta.json").exists():
                print(f"  Exporting SF{sf} table '{t}' to .warpdb v3 (compressed)...", flush=True)
                tbl = dcon.sql(f"SELECT * FROM {t}").to_arrow_table()
                write_arrow_table(tbl, tdir, name=t, compress=True)
                del tbl
                gc.collect()
        dcon.close()
        ready_flag.write_text("ok\n")

    duck_bytes = _dir_size_bytes(duck_path)
    v3_bytes = _dir_size_bytes(warp_v3_dir)
    v2_bytes = _dir_size_bytes(warp_v2_dir)
    enc_counts: Dict[str, int] = {}
    per_table_mb: Dict[str, float] = {}
    for t in TPCH_TABLES:
        tdir = warp_v3_dir / t
        per_table_mb[t] = round(_dir_size_bytes(tdir) / (1024.0 * 1024.0), 2)
        meta = json.loads((tdir / "table.meta.json").read_text())
        for c in meta.get("columns", []):
            pe = str(c.get("phys_encoding", "RAW"))
            enc_counts[pe] = enc_counts.get(pe, 0) + 1

    storage_stats: Dict[str, Any] = {
        "duckdb_mb": round(duck_bytes / (1024.0 * 1024.0), 2),
        "warpdb_v3_mb": round(v3_bytes / (1024.0 * 1024.0), 2),
        "warpdb_v3_vs_duckdb_ratio": round(v3_bytes / max(1, duck_bytes), 3),
        "per_table_v3_mb": per_table_mb,
        "encoding_counts": enc_counts,
    }
    if v2_bytes > 0:
        storage_stats["warpdb_v2_mb"] = round(v2_bytes / (1024.0 * 1024.0), 2)
        storage_stats["v2_to_v3_compression_ratio"] = round(v2_bytes / max(1, v3_bytes), 3)
    return duck_path, warp_v3_dir, storage_stats


def _bench_warp_query(
    wcon: warpdb.Connection,
    sql: str,
    backend: str,
    expected: List[Tuple[Any, ...]],
    repeats: int = 3,
) -> Dict[str, Any]:
    # Cold compile + exec (full end-to-end .fetchall())
    t_c0 = time.perf_counter()
    r_cold = wcon.sql(sql, backend=backend, use_cache=False, use_worker=False)
    cold_rows = r_cold.fetchall()
    cold_e2e_ms = (time.perf_counter() - t_c0) * 1000.0
    diff = _max_rel_diff(expected, cold_rows)
    # Warm persistent worker
    _ = wcon.sql(sql, backend=backend, use_cache=True, use_worker=True).fetchall()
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
    return {
        "parse_plan_codegen_ms": round(r_cold.stats.parse_plan_codegen_ms, 3),
        "compile_ms": round(r_cold.stats.compile_ms, 2),
        "cold_exec_ms": round(r_cold.stats.exec_ms, 2),
        "cold_total_ms": round(r_cold.stats.compile_ms + r_cold.stats.wall_exec_ms, 2),
        "cold_e2e_ms": round(cold_e2e_ms, 2),
        "cold_total_inproc_ms": round(r_cold.stats.compile_ms + r_cold.stats.exec_ms, 2),
        "warm_exec_ms": round(float(statistics.median(warm_execs)), 2),
        "warm_wall_ms": round(float(statistics.median(warm_walls)), 2),
        "warm_e2e_ms": round(float(statistics.median(warm_e2e_fetchall)), 2),
        "warm_e2e_arrow_ms": round(float(statistics.median(warm_e2e_arrow)), 2),
        "warm_py_total_ms": round(float(statistics.median(warm_e2e_fetchall)), 2),
        "binary_kb": round(r_cold.stats.binary_bytes / 1024.0, 1),
        "rows": r_cold.stats.rows_returned,
        "num_stages": r_cold.stats.num_stages,
        "num_compiles": r_cold.stats.num_compiles,
        "temp_dirs_used": r_cold.stats.temp_dirs_used,
        "max_rel_diff": float(f"{diff:.3e}"),
    }


def run_scale_factor(
    sf: int,
    data_dir: Path,
    fallback: str,
    run_fallback: bool,
    run_warpcc: bool = False,
    run_polars: bool = False,
) -> Dict[str, Any]:
    duck_path, warp_dir, storage_stats = ensure_tpch_dataset(sf, data_dir)
    print(f"\n=== TPC-H SF{sf}: Storage {json.dumps(storage_stats)} ===", flush=True)
    # Load DuckDB into pure RAM for fair warm in-memory comparison!
    print(f"=== TPC-H SF{sf}: Loading DuckDB in-memory & opening WarpDB v3 mmap tables ===", flush=True)
    dcon = duckdb.connect(":memory:")
    dcon.execute("INSTALL tpch; LOAD tpch;")
    dcon.execute(f"ATTACH '{duck_path}' AS diskdb (READ_ONLY);")
    for t in TPCH_TABLES:
        dcon.execute(f"CREATE TABLE {t} AS SELECT * FROM diskdb.{t};")
    dcon.execute("DETACH diskdb;")
    queries = dict(dcon.execute("SELECT query_nr, query FROM tpch_queries() ORDER BY query_nr").fetchall())

    pl_ctx = None
    if run_polars:
        print(f"=== TPC-H SF{sf}: Loading Polars {pl.__version__} in-memory DataFrames ===", flush=True)
        pl_ctx = pl.SQLContext()
        for t in TPCH_TABLES:
            pl_ctx.register(t, pl.from_arrow(dcon.sql(f"SELECT * FROM {t}").to_arrow_table()))

    cache_dir = Path(tempfile.mkdtemp(prefix=f"warpdb_tpch_sf{sf}_cache_"))
    wcon = warpdb.connect(cache_dir / "db", backend="ftlc", cache_dir=cache_dir / "bin")
    for t in TPCH_TABLES:
        wcon.tables[t] = open_table(warp_dir / t, name=t)

    # Warm up compilers
    _ = wcon.sql("SELECT COUNT(*) FROM region", backend="ftlc", use_cache=False, use_worker=False)
    if run_warpcc:
        _ = wcon.sql("SELECT COUNT(*) FROM region", backend="warpcc", use_cache=False, use_worker=False)
    if run_fallback:
        _ = wcon.sql("SELECT COUNT(*) FROM region", backend=fallback, use_cache=False, use_worker=False)

    per_query: Dict[str, Any] = {}
    speedups_ftlc: List[float] = []
    speedups_ftlc_exec: List[float] = []
    speedups_warpcc: List[float] = []
    speedups_warpcc_exec: List[float] = []
    speedups_fb: List[float] = []
    speedups_fb_exec: List[float] = []
    speedups_ftlc_vs_pl: List[float] = []
    speedups_warpcc_vs_pl: List[float] = []
    warpcc_vs_ftlc: List[float] = []
    warpcc_vs_fb: List[float] = []
    ftlc_compiles: List[float] = []
    warpcc_compiles: List[float] = []
    fb_compiles: List[float] = []
    total_duck_ms = 0.0
    total_duck_arrow_ms = 0.0
    total_polars_ms = 0.0
    total_ftlc_e2e_ms = 0.0
    total_ftlc_exec_ms = 0.0
    total_warpcc_e2e_ms = 0.0
    total_warpcc_exec_ms = 0.0
    total_fb_e2e_ms = 0.0
    total_fb_exec_ms = 0.0
    repeats = 3

    for qnr in range(1, 23):
        sql = queries[qnr]
        dr, d_ms = _time_fn(lambda: dcon.execute(sql).fetchall(), warmups=1, repeats=repeats)
        def _duck_arrow() -> Any:
            rel = dcon.sql(sql)
            return rel.to_arrow_table() if hasattr(rel, "to_arrow_table") else rel.arrow()

        _, d_arrow_ms = _time_fn(_duck_arrow, warmups=1, repeats=repeats)
        ftlc_res = _bench_warp_query(wcon, sql, "ftlc", dr, repeats=repeats)
        sp_ftlc = d_ms / max(0.01, ftlc_res["warm_e2e_ms"])
        sp_ftlc_exec = d_ms / max(0.01, ftlc_res["warm_exec_ms"])
        speedups_ftlc.append(sp_ftlc)
        speedups_ftlc_exec.append(sp_ftlc_exec)
        ftlc_compiles.append(ftlc_res["compile_ms"])
        total_duck_ms += d_ms
        total_duck_arrow_ms += d_arrow_ms
        total_ftlc_e2e_ms += ftlc_res["warm_e2e_ms"]
        total_ftlc_exec_ms += ftlc_res["warm_exec_ms"]

        entry: Dict[str, Any] = {
            "duckdb_ms": round(d_ms, 2),
            "duckdb_arrow_ms": round(d_arrow_ms, 2),
            "warpdb_ftlc": ftlc_res,
            "speedup_ftlc_vs_duckdb": round(sp_ftlc, 2),
            "speedup_ftlc_exec_vs_duckdb": round(sp_ftlc_exec, 2),
        }
        if run_warpcc:
            wc_res = _bench_warp_query(wcon, sql, "warpcc", dr, repeats=repeats)
            sp_wc = d_ms / max(0.01, wc_res["warm_e2e_ms"])
            sp_wc_exec = d_ms / max(0.01, wc_res["warm_exec_ms"])
            speedups_warpcc.append(sp_wc)
            speedups_warpcc_exec.append(sp_wc_exec)
            warpcc_compiles.append(wc_res["compile_ms"])
            total_warpcc_e2e_ms += wc_res["warm_e2e_ms"]
            total_warpcc_exec_ms += wc_res["warm_exec_ms"]
            warpcc_vs_ftlc.append(ftlc_res["warm_e2e_ms"] / max(0.01, wc_res["warm_e2e_ms"]))
            entry["warpdb_warpcc"] = wc_res
            entry["speedup_warpcc_vs_duckdb"] = round(sp_wc, 2)
            entry["speedup_warpcc_exec_vs_duckdb"] = round(sp_wc_exec, 2)
        if run_fallback:
            fb_res = _bench_warp_query(wcon, sql, fallback, dr, repeats=repeats)
            sp_fb = d_ms / max(0.01, fb_res["warm_e2e_ms"])
            sp_fb_exec = d_ms / max(0.01, fb_res["warm_exec_ms"])
            speedups_fb.append(sp_fb)
            speedups_fb_exec.append(sp_fb_exec)
            fb_compiles.append(fb_res["compile_ms"])
            total_fb_e2e_ms += fb_res["warm_e2e_ms"]
            total_fb_exec_ms += fb_res["warm_exec_ms"]
            entry[f"warpdb_{fallback}"] = fb_res
            entry[f"speedup_{fallback}_vs_duckdb"] = round(sp_fb, 2)
            entry[f"speedup_{fallback}_exec_vs_duckdb"] = round(sp_fb_exec, 2)
            if run_warpcc:
                warpcc_vs_fb.append(fb_res["warm_e2e_ms"] / max(0.01, entry["warpdb_warpcc"]["warm_e2e_ms"]))
        if run_polars and pl_ctx is not None:
            pr_df, p_ms = _time_fn(lambda: pl_ctx.execute(sql).collect(), warmups=1, repeats=repeats)
            _max_rel_diff(dr, pr_df.rows())
            total_polars_ms += p_ms
            entry["polars_ms"] = round(p_ms, 2)
            sp_f_pl = p_ms / max(0.01, ftlc_res["warm_e2e_arrow_ms"])
            speedups_ftlc_vs_pl.append(sp_f_pl)
            entry["speedup_ftlc_vs_polars"] = round(sp_f_pl, 2)
            if run_warpcc:
                sp_w_pl = p_ms / max(0.01, entry["warpdb_warpcc"]["warm_e2e_arrow_ms"])
                speedups_warpcc_vs_pl.append(sp_w_pl)
                entry["speedup_warpcc_vs_polars"] = round(sp_w_pl, 2)

        per_query[f"Q{qnr:02d}"] = entry
        wc_str = f" | warpcc={entry['warpdb_warpcc']['warm_e2e_ms']:.2f}ms (exec={entry['warpdb_warpcc']['warm_exec_ms']:.2f}ms, {entry['speedup_warpcc_vs_duckdb']:.2f}x, c={entry['warpdb_warpcc']['compile_ms']:.1f}ms)" if run_warpcc else ""
        fb_str = f" | {fallback}={entry[f'warpdb_{fallback}']['warm_e2e_ms']:.2f}ms ({entry[f'speedup_{fallback}_vs_duckdb']:.2f}x)" if run_fallback else ""
        pl_str = f" | Polars={entry['polars_ms']:.2f}ms" if run_polars else ""
        print(
            f"SF{sf} Q{qnr:02d}: FTLC={ftlc_res['warm_e2e_ms']:.2f}ms (exec={ftlc_res['warm_exec_ms']:.2f}ms, "
            f"compile={ftlc_res['compile_ms']:.1f}ms) vs DuckDB={d_ms:.2f}ms -> {sp_ftlc:.2f}x{wc_str}{fb_str}{pl_str} [diff={ftlc_res['max_rel_diff']:.1e}]",
            flush=True,
        )

    geomean_ftlc = math.exp(sum(math.log(s) for s in speedups_ftlc) / len(speedups_ftlc))
    geomean_ftlc_exec = math.exp(sum(math.log(s) for s in speedups_ftlc_exec) / len(speedups_ftlc_exec))
    wins_ftlc = sum(1 for s in speedups_ftlc if s >= 1.0)
    all_single_compile = all(q["warpdb_ftlc"]["num_compiles"] == 1 and q["warpdb_ftlc"]["temp_dirs_used"] == 0 for q in per_query.values())
    total_ftlc_wall_ms = sum(q["warpdb_ftlc"]["warm_wall_ms"] for q in per_query.values())
    summary: Dict[str, Any] = {
        "scale_factor": sf,
        "timing_methodology": "symmetric_e2e_fetchall_and_arrow",
        "queries_passed": len(per_query),
        "all_single_binary_fused": all_single_compile,
        "duckdb_total_ms": round(total_duck_ms, 2),
        "duckdb_arrow_total_ms": round(total_duck_arrow_ms, 2),
        "warpdb_ftlc_total_warm_ms": round(total_ftlc_e2e_ms, 2),
        "warpdb_ftlc_total_e2e_ms": round(total_ftlc_e2e_ms, 2),
        "warpdb_ftlc_total_exec_ms": round(total_ftlc_exec_ms, 2),
        "warpdb_ftlc_total_wall_ms": round(total_ftlc_wall_ms, 2),
        "warpdb_ftlc_geomean_speedup": round(geomean_ftlc, 3),
        "warpdb_ftlc_exec_geomean_speedup": round(geomean_ftlc_exec, 3),
        "warpdb_ftlc_wins_count": wins_ftlc,
        "warpdb_ftlc_exec_wins_count": sum(1 for s in speedups_ftlc_exec if s >= 1.0),
        "warpdb_ftlc_median_compile_ms": round(float(statistics.median(ftlc_compiles)), 2),
        "storage": storage_stats,
    }
    if run_warpcc:
        geomean_wc = math.exp(sum(math.log(s) for s in speedups_warpcc) / len(speedups_warpcc))
        geomean_wc_exec = math.exp(sum(math.log(s) for s in speedups_warpcc_exec) / len(speedups_warpcc_exec))
        total_wc_wall_ms = sum(q["warpdb_warpcc"]["warm_wall_ms"] for q in per_query.values())
        summary["warpdb_warpcc_total_warm_ms"] = round(total_warpcc_e2e_ms, 2)
        summary["warpdb_warpcc_total_e2e_ms"] = round(total_warpcc_e2e_ms, 2)
        summary["warpdb_warpcc_total_exec_ms"] = round(total_warpcc_exec_ms, 2)
        summary["warpdb_warpcc_total_wall_ms"] = round(total_wc_wall_ms, 2)
        summary["warpdb_warpcc_geomean_speedup"] = round(geomean_wc, 3)
        summary["warpdb_warpcc_exec_geomean_speedup"] = round(geomean_wc_exec, 3)
        summary["warpdb_warpcc_wins_count"] = sum(1 for s in speedups_warpcc if s >= 1.0)
        summary["warpdb_warpcc_exec_wins_count"] = sum(1 for s in speedups_warpcc_exec if s >= 1.0)
        summary["warpdb_warpcc_median_compile_ms"] = round(float(statistics.median(warpcc_compiles)), 2)
        summary["warpcc_vs_ftlc_geomean_ratio"] = round(math.exp(sum(math.log(s) for s in warpcc_vs_ftlc) / len(warpcc_vs_ftlc)), 3)
    if run_fallback:
        geomean_fb = math.exp(sum(math.log(s) for s in speedups_fb) / len(speedups_fb))
        geomean_fb_exec = math.exp(sum(math.log(s) for s in speedups_fb_exec) / len(speedups_fb_exec))
        summary[f"warpdb_{fallback}_total_warm_ms"] = round(total_fb_e2e_ms, 2)
        summary[f"warpdb_{fallback}_total_e2e_ms"] = round(total_fb_e2e_ms, 2)
        summary[f"warpdb_{fallback}_total_exec_ms"] = round(total_fb_exec_ms, 2)
        summary[f"warpdb_{fallback}_geomean_speedup"] = round(geomean_fb, 3)
        summary[f"warpdb_{fallback}_exec_geomean_speedup"] = round(geomean_fb_exec, 3)
        summary[f"warpdb_{fallback}_wins_count"] = sum(1 for s in speedups_fb if s >= 1.0)
        summary[f"warpdb_{fallback}_median_compile_ms"] = round(float(statistics.median(fb_compiles)), 2)
        if run_warpcc and warpcc_vs_fb:
            summary[f"warpcc_vs_{fallback}_geomean_ratio"] = round(math.exp(sum(math.log(s) for s in warpcc_vs_fb) / len(warpcc_vs_fb)), 3)
    if run_polars:
        summary["polars_total_ms"] = round(total_polars_ms, 2)
        summary["warpdb_ftlc_geomean_vs_polars"] = round(math.exp(sum(math.log(s) for s in speedups_ftlc_vs_pl) / len(speedups_ftlc_vs_pl)), 3)
        summary["warpdb_ftlc_wins_vs_polars"] = sum(1 for s in speedups_ftlc_vs_pl if s >= 1.0)
        if run_warpcc:
            summary["warpdb_warpcc_geomean_vs_polars"] = round(math.exp(sum(math.log(s) for s in speedups_warpcc_vs_pl) / len(speedups_warpcc_vs_pl)), 3)
            summary["warpdb_warpcc_wins_vs_polars"] = sum(1 for s in speedups_warpcc_vs_pl if s >= 1.0)

    wcon.close()
    dcon.close()
    if pl_ctx is not None:
        del pl_ctx
    shutil.rmtree(cache_dir, ignore_errors=True)
    gc.collect()
    return {"summary": summary, "queries": per_query}


def measure_cli(include_warpcc: bool = False) -> Dict[str, Any]:
    out: Dict[str, Any] = {}
    if include_warpcc:
        wbin = str(resolve_compiler_binary("warpcc"))
        t0 = time.perf_counter()
        subprocess.run(
            ["make", "cli", f"FTLC={wbin}"],
            cwd=str(REPO_ROOT),
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        out["cli_warpcc_build_ms"] = round((time.perf_counter() - t0) * 1000.0, 1)
    t0 = time.perf_counter()
    subprocess.run(["make", "cli"], cwd=str(REPO_ROOT), check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    build_ms = (time.perf_counter() - t0) * 1000.0
    ts = []
    for _ in range(5):
        s0 = time.perf_counter()
        subprocess.run([str(CLI_BIN), "--version"], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        ts.append((time.perf_counter() - s0) * 1000.0)
    out.update({
        "cli_ftlc_build_ms": round(build_ms, 1),
        "cli_binary_kb": round(CLI_BIN.stat().st_size / 1024.0, 1),
        "cli_startup_ms": round(float(statistics.median(ts)), 2),
    })
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description="Run Official 22-Query TPC-H SF1 & SF10 Shootout.")
    ap.add_argument("--out", type=str, required=True)
    ap.add_argument("--data-dir", type=str, default="data")
    ap.add_argument("--scales", nargs="+", default=["1,10"])
    ap.add_argument("--skip-fallback-sf10", action="store_true")
    ap.add_argument("--include-warpcc", action="store_true")
    ap.add_argument("--include-polars", action="store_true")
    args = ap.parse_args()

    t_all = time.perf_counter()
    fallback = "clang" if platform.system() == "Darwin" else "gcc"
    cli_info = measure_cli(include_warpcc=args.include_warpcc)
    print("CLI metrics:", json.dumps(cli_info), flush=True)

    scales: List[int] = []
    for tok in args.scales:
        for x in tok.split(","):
            if x.strip():
                scales.append(int(x.strip()))
    results: Dict[str, Any] = {}
    for sf in scales:
        run_fb = not (sf >= 10 and args.skip_fallback_sf10)
        results[f"sf{sf}"] = run_scale_factor(
            sf,
            Path(args.data_dir),
            fallback,
            run_fb,
            run_warpcc=args.include_warpcc,
            run_polars=args.include_polars,
        )
        print(f"SF{sf} SUMMARY:", json.dumps(results[f"sf{sf}"]["summary"]), flush=True)

    payload = {
        "version": warpdb.__version__,
        "timing_methodology": "symmetric_e2e_fetchall_and_arrow",
        "platform": platform.system(),
        "machine": platform.machine(),
        "cpu_count": os.cpu_count(),
        "duckdb_version": duckdb.__version__,
        "polars_version": pl.__version__ if args.include_polars else None,
        "fallback_backend": fallback,
        "include_warpcc": bool(args.include_warpcc),
        "cli": cli_info,
        "elapsed_sec": round(time.perf_counter() - t_all, 2),
        "results": results,
    }
    out_p = Path(args.out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(json.dumps(payload, indent=2))
    print(f"\nSaved locked TPC-H shootout to {out_p}", flush=True)


if __name__ == "__main__":
    main()
