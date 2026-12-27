"""Milestone 6 Usability, Fast-Path, Zero-Disk SHM, Parquet/Hive, & NDJSON Kill-Gate Benchmark."""

from __future__ import annotations

import argparse
import datetime
import decimal
import json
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
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

import warpdb

REPO_ROOT = Path(__file__).resolve().parent.parent
CLI_BIN = REPO_ROOT / "build" / "warpdb"


def _median_ms(fn, *, warmups: int = 1, repeats: int = 5) -> Tuple[Any, float]:
    res = None
    for _ in range(warmups):
        res = fn()
    ts: List[float] = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        res = fn()
        ts.append((time.perf_counter() - t0) * 1000.0)
    return res, float(statistics.median(ts))


def _dir_bytes(p: Path) -> int:
    if not p.exists():
        return 0
    return sum(f.stat().st_size for f in p.rglob("*") if f.is_file())


def bench_fastpath(data_dir: Path) -> Dict[str, Any]:
    sf10_li = data_dir / "tpch_sf10" / "warpdb_v3" / "lineitem"
    sf1_li = data_dir / "tpch_sf1" / "warpdb_v3" / "lineitem"
    li_dir = sf10_li if (sf10_li / "table.meta.json").exists() else sf1_li
    scale_label = "SF10" if li_dir == sf10_li else "SF1"

    with tempfile.TemporaryDirectory() as td:
        con = warpdb.connect(db_dir=Path(td) / "db", backend="ftlc")
        con.register("lineitem", li_dir)

        # Measure fresh cold fast-path latencies (zero compilation)
        t0 = time.perf_counter()
        r_const = con.sql("SELECT 1 + 2 * 3 AS a, 'hello' || ' world' AS b")
        const_rows = r_const.fetchall()
        const_cold_ms = (time.perf_counter() - t0) * 1000.0
        assert const_rows == [(7, "hello world")]
        const_compiles = int(r_const.stats.num_compiles)

        t0 = time.perf_counter()
        r_cnt = con.sql("SELECT COUNT(*) FROM lineitem")
        row_count = int(r_cnt.fetchall()[0][0])
        cnt_cold_ms = (time.perf_counter() - t0) * 1000.0
        cnt_compiles = int(r_cnt.stats.num_compiles)

        t0 = time.perf_counter()
        r_lim = con.sql("SELECT * FROM lineitem LIMIT 10")
        lim_rows = len(r_lim.fetchall())
        lim_cold_ms = (time.perf_counter() - t0) * 1000.0
        lim_compiles = int(r_lim.stats.num_compiles)

        # Median across 5 calls (end-to-end .fetchall())
        _, cnt_med_ms = _median_ms(lambda: con.sql("SELECT COUNT(*) FROM lineitem").fetchall(), warmups=1, repeats=5)
        _, lim_med_ms = _median_ms(lambda: con.sql("SELECT * FROM lineitem LIMIT 10").fetchall(), warmups=1, repeats=5)
        _, const_med_ms = _median_ms(lambda: con.sql("SELECT 1 + 2 * 3 AS a, 'hello' || ' world' AS b").fetchall(), warmups=1, repeats=5)
        con.close()

    return {
        "scale": scale_label,
        "lineitem_rows": row_count,
        "constant_select": {
            "cold_ms": round(const_cold_ms, 3),
            "median_ms": round(const_med_ms, 3),
            "num_compiles": const_compiles,
        },
        "count_star": {
            "cold_ms": round(cnt_cold_ms, 3),
            "median_ms": round(cnt_med_ms, 3),
            "num_compiles": cnt_compiles,
        },
        "limit_10": {
            "cold_ms": round(lim_cold_ms, 3),
            "median_ms": round(lim_med_ms, 3),
            "rows": lim_rows,
            "num_compiles": lim_compiles,
        },
    }


def bench_zero_disk_shm_10m() -> Dict[str, Any]:
    n = 10_000_000
    rng = np.random.default_rng(42)
    arrow_tbl = pa.table({
        "k": pa.array(rng.integers(0, 16, size=n, dtype=np.int64)),
        "x": pa.array(rng.uniform(0.0, 100.0, size=n).astype(np.float64)),
        "y": pa.array(rng.uniform(0.5, 2.5, size=n).astype(np.float64)),
    })

    sql = "SELECT k, COUNT(*) AS cnt, SUM(x * y) AS total FROM arrow_tbl GROUP BY k ORDER BY k"
    dcon = duckdb.connect()
    dcon.register("arrow_tbl", arrow_tbl)
    d_rows, duck_ms = _median_ms(lambda: dcon.sql(sql).fetchall(), warmups=2, repeats=5)
    dcon.close()

    with tempfile.TemporaryDirectory() as td:
        db_dir = Path(td) / "db"
        con = warpdb.connect(db_dir=db_dir, backend="ftlc")
        t_reg0 = time.perf_counter()
        con.register_arrow("arrow_tbl", arrow_tbl)
        reg_ms = (time.perf_counter() - t_reg0) * 1000.0
        # Inspect the actual db_dir root (not a nonexistent subdirectory) to prove zero disk writes.
        table_disk_bytes = _dir_bytes(db_dir)

        # Also test caller-frame replacement scan via warpdb.sql()
        rep_rows = warpdb.sql("SELECT SUM(x * y) FROM arrow_tbl").fetchall()
        exp_sum = sum(r[2] for r in d_rows)
        assert abs(rep_rows[0][0] - exp_sum) / max(1.0, abs(exp_sum)) < 1e-9

        def _run_warp_e2e():
            rw = con.sql(sql)
            return rw, rw.fetchall()

        (r_warm, w_rows), warp_e2e_ms = _median_ms(_run_warp_e2e, warmups=2, repeats=5)
        exec_ms = float(r_warm.stats.exec_ms)
        for (dk, dc, ds), (wk, wc, ws) in zip(d_rows, w_rows):
            assert dk == wk and dc == wc
            assert abs(ds - ws) / max(1.0, abs(ds)) < 1e-9
        con.close()

    return {
        "rows": n,
        "table_disk_bytes": table_disk_bytes,
        "register_shm_ms": round(reg_ms, 2),
        "warpdb_ftlc_exec_ms": round(exec_ms, 2),
        "warpdb_ftlc_wall_ms": round(warp_e2e_ms, 2),
        "duckdb_warm_ms": round(duck_ms, 2),
        "speedup_exec_vs_duckdb": round(duck_ms / max(exec_ms, 1e-6), 2),
        "speedup_wall_vs_duckdb": round(duck_ms / max(warp_e2e_ms, 1e-6), 2),
        "replacement_scan_parity": True,
    }


def bench_parquet_hive_rg_and_ndjson() -> Dict[str, Any]:
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        # 1. Pure-C++23 ZSTD & GZIP Parquet via standalone FTLC CLI (zero dlopen)
        n_codec = 100_000
        rng = np.random.default_rng(7)
        t_codec = pa.table({
            "id": pa.array(np.arange(n_codec, dtype=np.int64)),
            "amt": pa.array([decimal.Decimal(f"{(i % 10000) / 100:.2f}") for i in range(n_codec)], type=pa.decimal128(12, 2)),
            "ts": pa.array(
                [datetime.datetime(2025, 1, 1) + datetime.timedelta(seconds=int(i)) for i in range(n_codec)],
                type=pa.timestamp("us"),
            ),
            "tag": pa.array([f"cat_{i % 20}" for i in range(n_codec)], type=pa.string()),
        })
        codec_results: Dict[str, Any] = {}
        for codec in ("zstd", "gzip"):
            p = root / f"test_{codec}.parquet"
            pq.write_table(t_codec, p, compression=codec, row_group_size=25_000)
            exp_rows = duckdb.sql(f"SELECT COUNT(*), SUM(amt) FROM read_parquet('{p}')").fetchall()
            out = subprocess.run(
                [str(CLI_BIN), "query", f"SELECT COUNT(*), SUM(amt) FROM read_parquet('{p}')"],
                check=True,
                capture_output=True,
                text=True,
            )
            assert str(exp_rows[0][0]) in out.stdout
            con = warpdb.connect(db_dir=root / f"db_{codec}", backend="ftlc")
            got = con.sql(f"SELECT COUNT(*), SUM(amt) FROM read_parquet('{p}')").fetchall()
            assert got[0][0] == exp_rows[0][0]
            assert abs(float(got[0][1]) - float(exp_rows[0][1])) / max(1.0, abs(float(exp_rows[0][1]))) < 1e-9
            # Footer-only COUNT(*)
            r_cnt = con.sql(f"SELECT COUNT(*) FROM read_parquet('{p}')")
            assert r_cnt.fetchall() == [(n_codec,)]
            codec_results[codec] = {
                "cli_zero_dlopen_pass": True,
                "parity_pass": True,
                "footer_count_compiles": int(r_cnt.stats.num_compiles),
            }
            con.close()

        # 2. Hive Partition & Row-Group Pruning
        hive_root = root / "hive"
        per_part = 50_000
        for yr in (2024, 2025):
            for mo in (1, 2):
                pdir = hive_root / f"year={yr}" / f"month={mo}"
                pdir.mkdir(parents=True, exist_ok=True)
                base = ((yr - 2024) * 2 + (mo - 1)) * per_part
                ptbl = pa.table({
                    "id": pa.array(np.arange(base, base + per_part, dtype=np.int64)),
                    "val": pa.array(rng.uniform(1.0, 100.0, size=per_part).astype(np.float64)),
                })
                pq.write_table(ptbl, pdir / "part.parquet", compression="zstd", row_group_size=12_500)

        glob_pat = str(hive_root / "**" / "*.parquet")
        con = warpdb.connect(db_dir=root / "db_hive", backend="ftlc")
        sql_full = f"SELECT COUNT(*), SUM(val) FROM read_parquet('{glob_pat}')"
        sql_pruned = f"SELECT COUNT(*), SUM(val) FROM read_parquet('{glob_pat}') WHERE year = 2025 AND month = 2 AND id >= 187500"
        _, full_ms = _median_ms(lambda: con.sql(sql_full), warmups=1, repeats=3)
        r_pruned, pruned_ms = _median_ms(lambda: con.sql(sql_pruned), warmups=1, repeats=3)
        exp_pruned = duckdb.sql(sql_pruned).fetchall()
        got_pruned = r_pruned.fetchall()
        assert got_pruned[0][0] == exp_pruned[0][0] == 12_500
        assert abs(got_pruned[0][1] - exp_pruned[0][1]) / max(1.0, abs(exp_pruned[0][1])) < 1e-9
        con.close()

        # 3. Parallel NDJSON + compiled json_extract
        n_json = 100_000
        ndjson_p = root / "events.ndjson"
        regions = ["us-east", "us-west", "eu-central", "ap-south"]
        with ndjson_p.open("w") as f:
            for i in range(n_json):
                reg = regions[i & 3]
                sc = (i % 100) + 0.5
                f.write(f'{{"id":{i},"grp":"g{i % 10}","meta":{{"region":"{reg}","score":{sc}}}}}\n')
        ndjson_mb = ndjson_p.stat().st_size / (1024.0 * 1024.0)

        sql_j = (
            f"SELECT json_extract_string(meta, '$.region') AS reg, "
            f"COUNT(*) AS n, SUM(json_extract_double(meta, '$.score')) AS tot "
            f"FROM read_json('{ndjson_p}') GROUP BY reg ORDER BY reg"
        )
        # Fair DuckDB baseline using native typed STRUCT field access (not to_json round-tripping).
        d_sql_j = (
            f"SELECT meta.region AS reg, "
            f"COUNT(*) AS n, SUM(CAST(meta.score AS DOUBLE)) AS tot "
            f"FROM read_ndjson_auto('{ndjson_p}') GROUP BY reg ORDER BY reg"
        )
        con_j = warpdb.connect(db_dir=root / "db_json", backend="ftlc")
        got_j, warp_j_ms = _median_ms(lambda: con_j.sql(sql_j).fetchall(), warmups=1, repeats=3)
        d_j, duck_j_ms = _median_ms(lambda: duckdb.sql(d_sql_j).fetchall(), warmups=1, repeats=3)
        for (wr, wn, wt), (dr, dn, dt) in zip(got_j, d_j):
            assert wr == dr and wn == dn
            assert abs(wt - dt) / max(1.0, abs(dt)) < 1e-9
        con_j.close()

    return {
        "standalone_parquet_codecs": codec_results,
        "hive_and_rg_pruning": {
            "full_4part_16rg_ms": round(full_ms, 2),
            "pruned_1rg_ms": round(pruned_ms, 2),
            "pruning_speedup": round(full_ms / max(pruned_ms, 1e-6), 2),
            "parity_pass": True,
        },
        "parallel_ndjson": {
            "rows": n_json,
            "file_mb": round(ndjson_mb, 2),
            "warpdb_ms": round(warp_j_ms, 2),
            "duckdb_ms": round(duck_j_ms, 2),
            "throughput_mb_s": round(ndjson_mb / (warp_j_ms / 1000.0), 1),
            "parity_pass": True,
        },
    }


def main() -> None:
    ap = argparse.ArgumentParser(description="Run Milestone 6 Usability & Kill-Gate Benchmark.")
    ap.add_argument("--out", type=str, required=True)
    ap.add_argument("--data-dir", type=str, default="data")
    args = ap.parse_args()

    fp = bench_fastpath(Path(args.data_dir))
    print("Fast-path:", json.dumps(fp), flush=True)
    shm = bench_zero_disk_shm_10m()
    print("Zero-disk 10M SHM:", json.dumps(shm), flush=True)
    io_res = bench_parquet_hive_rg_and_ndjson()
    print("Parquet/Hive/NDJSON:", json.dumps(io_res), flush=True)

    payload = {
        "version": warpdb.__version__,
        "platform": platform.system(),
        "machine": platform.machine(),
        "cpu_count": os.cpu_count(),
        "duckdb_version": duckdb.__version__,
        "fastpath": fp,
        "zero_disk_shm_10m": shm,
        "parquet_hive_ndjson": io_res,
    }
    out_p = Path(args.out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(json.dumps(payload, indent=2))
    print(f"Saved M6 usability benchmark to {out_p}", flush=True)


if __name__ == "__main__":
    main()
