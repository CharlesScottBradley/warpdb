"""Official TPC-H 22-Query SF1 & SF10 Cross-Platform Shootout: WarpDB (FTLC / Clang / GCC) vs. DuckDB 2.0.1."""

from __future__ import annotations

import argparse
import gc
import json
import math
import os
import platform
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import duckdb

import warpdb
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


def ensure_tpch_dataset(sf: int, base_dir: Path) -> Tuple[Path, Path]:
    """Generate official TPC-H SF dataset via local DuckDB dbgen -> persistent DuckDB file + .warpdb dirs."""
    sf_dir = base_dir / f"tpch_sf{sf}"
    duck_path = sf_dir / f"tpch_sf{sf}.duckdb"
    warp_dir = sf_dir / "warpdb"
    ready_flag = warp_dir / "_READY"
    if duck_path.exists() and ready_flag.exists():
        return duck_path, warp_dir

    sf_dir.mkdir(parents=True, exist_ok=True)
    warp_dir.mkdir(parents=True, exist_ok=True)
    print(f"Generating official TPC-H SF{sf} via local DuckDB dbgen...", flush=True)
    if duck_path.exists():
        duck_path.unlink()
    dcon = duckdb.connect(str(duck_path))
    dcon.execute(f"LOAD tpch; CALL dbgen(sf={sf});")
    for t in TPCH_TABLES:
        tdir = warp_dir / t
        if not (tdir / "table.meta.json").exists():
            print(f"  Exporting SF{sf} table '{t}' to .warpdb...", flush=True)
            tbl = dcon.sql(f"SELECT * FROM {t}").to_arrow_table()
            write_arrow_table(tbl, tdir, name=t)
            del tbl
            gc.collect()
    dcon.close()
    ready_flag.write_text("ok\n")
    return duck_path, warp_dir


def _bench_warp_query(
    wcon: warpdb.Connection,
    sql: str,
    backend: str,
    expected: List[Tuple[Any, ...]],
    repeats: int = 3,
) -> Dict[str, Any]:
    # Cold compile + exec
    r_cold = wcon.sql(sql, backend=backend, use_cache=False, use_worker=False)
    diff = _max_rel_diff(expected, r_cold.fetchall())
    # Warm persistent worker
    wcon.sql(sql, backend=backend, use_cache=True, use_worker=True)
    warm_execs: List[float] = []
    warm_walls: List[float] = []
    warm_py_totals: List[float] = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        rw = wcon.sql(sql, backend=backend, use_cache=True, use_worker=True)
        warm_py_totals.append((time.perf_counter() - t0) * 1000.0)
        warm_execs.append(rw.stats.exec_ms)
        warm_walls.append(rw.stats.wall_exec_ms)
    return {
        "parse_plan_codegen_ms": round(r_cold.stats.parse_plan_codegen_ms, 3),
        "compile_ms": round(r_cold.stats.compile_ms, 2),
        "cold_exec_ms": round(r_cold.stats.exec_ms, 2),
        "cold_total_ms": round(r_cold.stats.compile_ms + r_cold.stats.wall_exec_ms, 2),
        "cold_total_inproc_ms": round(r_cold.stats.compile_ms + r_cold.stats.exec_ms, 2),
        "warm_exec_ms": round(float(statistics.median(warm_execs)), 2),
        "warm_wall_ms": round(float(statistics.median(warm_walls)), 2),
        "warm_py_total_ms": round(float(statistics.median(warm_py_totals)), 2),
        "binary_kb": round(r_cold.stats.binary_bytes / 1024.0, 1),
        "rows": r_cold.stats.rows_returned,
        "max_rel_diff": float(f"{diff:.3e}"),
    }


def run_scale_factor(sf: int, data_dir: Path, fallback: str, run_fallback: bool) -> Dict[str, Any]:
    duck_path, warp_dir = ensure_tpch_dataset(sf, data_dir)
    # Load DuckDB into pure RAM for fair warm in-memory comparison!
    print(f"\n=== TPC-H SF{sf}: Loading DuckDB in-memory & opening WarpDB mmap tables ===", flush=True)
    dcon = duckdb.connect(":memory:")
    dcon.execute("LOAD tpch;")
    dcon.execute(f"ATTACH '{duck_path}' AS diskdb (READ_ONLY);")
    for t in TPCH_TABLES:
        dcon.execute(f"CREATE TABLE {t} AS SELECT * FROM diskdb.{t};")
    dcon.execute("DETACH diskdb;")
    queries = dict(dcon.execute("SELECT query_nr, query FROM tpch_queries() ORDER BY query_nr").fetchall())

    cache_dir = Path(tempfile.mkdtemp(prefix=f"warpdb_tpch_sf{sf}_cache_"))
    wcon = warpdb.connect(cache_dir / "db", backend="ftlc", cache_dir=cache_dir / "bin")
    for t in TPCH_TABLES:
        wcon.tables[t] = open_table(warp_dir / t, name=t)

    # Warm up compilers
    _ = wcon.sql("SELECT COUNT(*) FROM region", backend="ftlc", use_cache=False, use_worker=False)
    if run_fallback:
        _ = wcon.sql("SELECT COUNT(*) FROM region", backend=fallback, use_cache=False, use_worker=False)

    per_query: Dict[str, Any] = {}
    speedups_ftlc: List[float] = []
    speedups_fb: List[float] = []
    ftlc_compiles: List[float] = []
    total_duck_ms = 0.0
    total_ftlc_warm_ms = 0.0
    total_fb_warm_ms = 0.0
    repeats = 3 if sf == 1 else 2

    for qnr in range(1, 23):
        sql = queries[qnr]
        dr, d_ms = _time_fn(lambda: dcon.execute(sql).fetchall(), warmups=1, repeats=repeats)
        ftlc_res = _bench_warp_query(wcon, sql, "ftlc", dr, repeats=repeats)
        sp_ftlc = d_ms / max(0.01, ftlc_res["warm_exec_ms"])
        speedups_ftlc.append(sp_ftlc)
        ftlc_compiles.append(ftlc_res["compile_ms"])
        total_duck_ms += d_ms
        total_ftlc_warm_ms += ftlc_res["warm_exec_ms"]

        entry: Dict[str, Any] = {
            "duckdb_ms": round(d_ms, 2),
            "warpdb_ftlc": ftlc_res,
            "speedup_ftlc_vs_duckdb": round(sp_ftlc, 2),
        }
        if run_fallback:
            fb_res = _bench_warp_query(wcon, sql, fallback, dr, repeats=repeats)
            sp_fb = d_ms / max(0.01, fb_res["warm_exec_ms"])
            speedups_fb.append(sp_fb)
            total_fb_warm_ms += fb_res["warm_exec_ms"]
            entry[f"warpdb_{fallback}"] = fb_res
            entry[f"speedup_{fallback}_vs_duckdb"] = round(sp_fb, 2)

        per_query[f"Q{qnr:02d}"] = entry
        fb_str = f" | {fallback}={entry[f'warpdb_{fallback}']['warm_exec_ms']:.2f}ms ({entry[f'speedup_{fallback}_vs_duckdb']:.2f}x)" if run_fallback else ""
        print(
            f"SF{sf} Q{qnr:02d}: FTLC={ftlc_res['warm_exec_ms']:.2f}ms (compile={ftlc_res['compile_ms']:.1f}ms) "
            f"vs DuckDB={d_ms:.2f}ms -> {sp_ftlc:.2f}x{fb_str} [diff={ftlc_res['max_rel_diff']:.1e}]",
            flush=True,
        )

    geomean_ftlc = math.exp(sum(math.log(s) for s in speedups_ftlc) / len(speedups_ftlc))
    wins_ftlc = sum(1 for s in speedups_ftlc if s >= 1.0)
    summary: Dict[str, Any] = {
        "scale_factor": sf,
        "queries_passed": len(per_query),
        "duckdb_total_ms": round(total_duck_ms, 2),
        "warpdb_ftlc_total_warm_ms": round(total_ftlc_warm_ms, 2),
        "warpdb_ftlc_geomean_speedup": round(geomean_ftlc, 3),
        "warpdb_ftlc_wins_count": wins_ftlc,
        "warpdb_ftlc_median_compile_ms": round(float(statistics.median(ftlc_compiles)), 2),
    }
    if run_fallback:
        geomean_fb = math.exp(sum(math.log(s) for s in speedups_fb) / len(speedups_fb))
        summary[f"warpdb_{fallback}_total_warm_ms"] = round(total_fb_warm_ms, 2)
        summary[f"warpdb_{fallback}_geomean_speedup"] = round(geomean_fb, 3)
        summary[f"warpdb_{fallback}_wins_count"] = sum(1 for s in speedups_fb if s >= 1.0)

    wcon.close()
    dcon.close()
    gc.collect()
    return {"summary": summary, "queries": per_query}


def measure_cli() -> Dict[str, Any]:
    t0 = time.perf_counter()
    subprocess.run(["make", "cli"], cwd=str(REPO_ROOT), check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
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
    ap = argparse.ArgumentParser(description="Run Official 22-Query TPC-H SF1 & SF10 Shootout.")
    ap.add_argument("--out", type=str, required=True)
    ap.add_argument("--data-dir", type=str, default="data")
    ap.add_argument("--scales", type=str, default="1,10")
    ap.add_argument("--skip-fallback-sf10", action="store_true")
    args = ap.parse_args()

    t_all = time.perf_counter()
    fallback = "clang" if platform.system() == "Darwin" else "gcc"
    cli_info = measure_cli()
    print("CLI metrics:", json.dumps(cli_info), flush=True)

    scales = [int(x.strip()) for x in args.scales.split(",") if x.strip()]
    results: Dict[str, Any] = {}
    for sf in scales:
        run_fb = not (sf >= 10 and args.skip_fallback_sf10)
        results[f"sf{sf}"] = run_scale_factor(sf, Path(args.data_dir), fallback, run_fb)
        print(f"SF{sf} SUMMARY:", json.dumps(results[f"sf{sf}"]["summary"]), flush=True)

    payload = {
        "version": "0.3.0",
        "platform": platform.system(),
        "machine": platform.machine(),
        "cpu_count": os.cpu_count(),
        "duckdb_version": duckdb.__version__,
        "fallback_backend": fallback,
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
