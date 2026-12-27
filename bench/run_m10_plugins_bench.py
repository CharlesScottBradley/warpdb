#!/usr/bin/env python3
"""Track 1 (v1.2.0) benchmark: 10M-row REGEXP_MATCHES and REGEXP_REPLACE under
WarpDB (warpcc compile-time `re` DFA plugin), WarpDB (ftlc/clang/gcc hoisted std::regex),
DuckDB (RE2), and Polars.
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import shutil
import statistics
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List

import duckdb
import numpy as np
import polars as pl
import pyarrow as pa

import warpdb


def _build_10m_log_table(n_rows: int = 10_000_000) -> pa.Table:
    templates = [
        "2026-12-23 GET /api/v1/orders/10421 200 12ms",
        "2026-12-24 POST /api/v2/users/99310 201 340ms",
        "2026-12-25 GET /healthz 200 1ms",
        "2026-12-26 DELETE /api/v1/orders/88712 404 9ms",
        "2026-12-26 GET /static/app.bundle.js 304 2ms",
        "2026-12-26 POST /api/v1/payments/77123 502 1840ms",
        "2026-12-26 PUT /api/v2/items/44019 200 45ms",
        "2026-12-26 GET /metrics/prometheus 200 6ms",
        "2026-12-26 POST /api/v1/orders/55190 201 88ms",
        "2026-12-26 GET /api/v3/search?q=widget 200 17ms",
    ]
    # Build 10M rows quickly by repeating a 10K-element Arrow array 1,000x via concat/take.
    base_10k = pa.array([templates[i % len(templates)] for i in range(10_000)], type=pa.string())
    reps = n_rows // 10_000
    msg_col = pa.chunked_array([base_10k] * reps).combine_chunks()
    id_col = pa.array(np.arange(n_rows, dtype=np.int32))
    return pa.table({"id": id_col, "msg": msg_col})


def _median_ms(fn, warmup: int = 1, reps: int = 5):
    res = None
    for _ in range(warmup):
        res = fn()
    ts: List[float] = []
    for _ in range(reps):
        t0 = time.perf_counter()
        res = fn()
        ts.append((time.perf_counter() - t0) * 1000.0)
    return res, statistics.median(ts)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--rows", type=int, default=10_000_000)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()

    sys_name = platform.system().lower()
    is_mac = sys_name == "darwin"
    fallback = "clang" if is_mac else "gcc"
    tmp = Path(tempfile.mkdtemp(prefix="warpdb_v12_plug_"))
    try:
        tbl = _build_10m_log_table(args.rows)
        db_dir = tmp / "db"
        cache_dir = tmp / "cache"
        wcon = warpdb.connect(db_dir, backend="warpcc", cache_dir=cache_dir)
        wcon.register("logs", tbl, string_mode="german")

        dcon = duckdb.connect()
        dcon.execute("CREATE TABLE logs AS SELECT * FROM tbl")
        pl_df = pl.from_arrow(tbl)

        # Warm up compilers
        _ = wcon.sql("SELECT COUNT(*) FROM logs", backend="warpcc", use_cache=False, use_worker=False)
        _ = wcon.sql("SELECT COUNT(*) FROM logs", backend="ftlc", use_cache=False, use_worker=False)

        benchmarks = [
            {
                "name": "regexp_matches_filter_10m",
                "wsql": "SELECT COUNT(*) AS c FROM logs WHERE REGEXP_MATCHES(msg, '/api/v[0-9]+/orders/[0-9]+')",
                "dsql": "SELECT COUNT(*) AS c FROM logs WHERE regexp_matches(msg, '/api/v[0-9]+/orders/[0-9]+')",
                "pl_fn": lambda: pl_df.filter(pl.col("msg").str.contains(r"/api/v[0-9]+/orders/[0-9]+")).height,
            },
            {
                "name": "regexp_matches_alt_latency_10m",
                "wsql": "SELECT COUNT(*) AS c FROM logs WHERE msg ~ '(POST|DELETE) /api/v[12]/.* (201|404|502) [0-9]{2,4}ms'",
                "dsql": "SELECT COUNT(*) AS c FROM logs WHERE regexp_matches(msg, '(POST|DELETE) /api/v[12]/.* (201|404|502) [0-9]{2,4}ms')",
                "pl_fn": lambda: pl_df.filter(pl.col("msg").str.contains(r"(POST|DELETE) /api/v[12]/.* (201|404|502) [0-9]{2,4}ms")).height,
            },
            {
                "name": "regexp_replace_selective_10m",
                "wsql": "SELECT COUNT(*) AS c, SUM(LENGTH(REGEXP_REPLACE(msg, '[0-9]{5}', 'XXXXX'))) AS s FROM logs WHERE REGEXP_MATCHES(msg, '502 [0-9]+ms')",
                "dsql": "SELECT COUNT(*) AS c, SUM(length(regexp_replace(msg, '[0-9]{5}', 'XXXXX'))) AS s FROM logs WHERE regexp_matches(msg, '502 [0-9]+ms')",
                "pl_fn": lambda: pl_df.filter(pl.col("msg").str.contains(r"502 [0-9]+ms")).select(
                    pl.len(), pl.col("msg").str.replace(r"[0-9]{5}", "XXXXX").str.len_chars().sum()
                ),
            },
        ]

        results: Dict[str, Any] = {
            "version": warpdb.__version__,
            "timing_methodology": "symmetric_e2e_fetchall",
            "platform": "macos_arm64" if is_mac else "linux_aarch64",
            "cpu_count": os.cpu_count() or 1,
            "rows": args.rows,
            "queries": {},
        }

        for b in benchmarks:
            name = b["name"]
            wsql = b["wsql"]
            dsql = b["dsql"]
            d_val, d_ms = _median_ms(lambda: dcon.execute(dsql).fetchall())
            p_res, p_ms = _median_ms(b["pl_fn"])
            # Verify Polars cell-by-cell parity against DuckDB
            if isinstance(p_res, int):
                assert [(p_res,)] == d_val, f"{name} Polars mismatch: {p_res} vs {d_val}"
            else:
                assert p_res.rows() == d_val, f"{name} Polars mismatch: {p_res.rows()} vs {d_val}"

            entry: Dict[str, Any] = {
                "duckdb_ms": round(d_ms, 3),
                "polars_ms": round(p_ms, 3),
                "expected": [list(r) for r in d_val],
                "backends": {},
            }
            for be in ("warpcc", "ftlc", fallback):
                r_cold = wcon.sql(wsql, backend=be, use_cache=False, use_worker=False)
                assert r_cold.fetchall() == d_val, f"{name} {be} mismatch: {r_cold.fetchall()} vs {d_val}"
                # Warm runs via persistent worker (symmetric end-to-end .fetchall())
                _ = wcon.sql(wsql, backend=be, use_cache=True, use_worker=True).fetchall()
                exec_ts = []
                wall_ts = []
                e2e_ts = []
                for _ in range(5):
                    t0 = time.perf_counter()
                    rw = wcon.sql(wsql, backend=be, use_cache=True, use_worker=True)
                    _ = rw.fetchall()
                    e2e_ts.append((time.perf_counter() - t0) * 1000.0)
                    exec_ts.append(rw.stats.exec_ms)
                    wall_ts.append(rw.stats.wall_exec_ms)
                w_exec = statistics.median(exec_ts)
                w_wall = statistics.median(wall_ts)
                w_e2e = statistics.median(e2e_ts)
                entry["backends"][be] = {
                    "compile_ms": round(r_cold.stats.compile_ms, 3),
                    "warm_e2e_ms": round(w_e2e, 3),
                    "warm_exec_ms": round(w_exec, 3),
                    "warm_wall_ms": round(w_wall, 3),
                    "speedup_vs_duckdb": round(d_ms / max(w_e2e, 1e-6), 3),
                    "speedup_vs_polars": round(p_ms / max(w_e2e, 1e-6), 3),
                    "speedup_exec_vs_duckdb": round(d_ms / max(w_exec, 1e-6), 3),
                    "speedup_exec_vs_polars": round(p_ms / max(w_exec, 1e-6), 3),
                }
            # Cross-backend speedup (warpcc re plugin vs ftlc std::regex)
            ftlc_e = entry["backends"]["ftlc"]["warm_e2e_ms"]
            wcc_e = entry["backends"]["warpcc"]["warm_e2e_ms"]
            entry["warpcc_re_vs_ftlc_std_regex"] = round(ftlc_e / max(wcc_e, 1e-6), 3)
            entry["warpcc_compile_vs_ftlc_std_regex"] = round(
                entry["backends"]["ftlc"]["compile_ms"] / max(entry["backends"]["warpcc"]["compile_ms"], 1e-6), 3
            )
            results["queries"][name] = entry
            print(
                f"{name:32s} | warpcc(re): {wcc_e:6.2f}ms e2e ({entry['backends']['warpcc']['warm_exec_ms']:5.2f}ms exec, comp {entry['backends']['warpcc']['compile_ms']:5.1f}ms) | "
                f"ftlc(std): {ftlc_e:6.2f}ms | DuckDB: {d_ms:6.2f}ms | Polars: {p_ms:6.2f}ms | "
                f"vsDuck={entry['backends']['warpcc']['speedup_vs_duckdb']:.2f}x vsStd={entry['warpcc_re_vs_ftlc_std_regex']:.2f}x"
            )

        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
        print(f"Wrote locked regex plugin benchmark -> {args.out}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
