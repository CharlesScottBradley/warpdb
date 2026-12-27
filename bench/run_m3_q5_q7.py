"""Milestone 3 Q5 (20M German Strings) & Q7 (10M Partitioned Window) Gap-Closure Verification Benchmark."""

from __future__ import annotations

import argparse
import gc
import json
import os
import platform
import statistics
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import duckdb
import numpy as np
import polars as pl
import pyarrow as pa

import warpdb
from bench.run_m2_shootout import _bench_warpdb, _max_rel_diff, _time_fn, ensure_m2_datasets
from warpdb.storage import open_table


def main() -> None:
    ap = argparse.ArgumentParser(description="Verify M3 Q5 & Q7 speedups vs DuckDB & Polars.")
    ap.add_argument("--out", type=str, required=True)
    ap.add_argument("--m2-dir", type=str, default="data/m2_bench")
    args = ap.parse_args()

    fallback = "clang" if platform.system() == "Darwin" else "gcc"
    m2_paths = ensure_m2_datasets(Path(args.m2_dir))
    cache_dir = Path(tempfile.mkdtemp(prefix="warpdb_m3_q57_"))
    benchmarks: Dict[str, Any] = {}

    # Q5: 20M Umbra 16-byte German String prefix LIKE + GROUP BY (12.5K groups) + TOP-20
    gs_h = open_table(m2_paths["gs_20m"], name="gs_20m")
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
    q5_pr, q5_pm = _time_fn(
        lambda: gs_pl.lazy()
        .filter(pl.col("sku").str.starts_with("prod_"))
        .group_by("sku")
        .agg([pl.len().alias("n"), pl.col("val").sum().alias("s")])
        .sort(["s", "sku"], descending=[True, False])
        .limit(20)
        .collect()
    )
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

    # Q7: 10M Partitioned Window Function (256 partitions)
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

    payload = {
        "version": "0.4.0",
        "platform": platform.system(),
        "machine": platform.machine(),
        "cpu_count": os.cpu_count(),
        "duckdb_version": duckdb.__version__,
        "polars_version": pl.__version__,
        "fallback_backend": fallback,
        "benchmarks": benchmarks,
    }
    out_p = Path(args.out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(json.dumps(payload, indent=2))
    print(f"Saved M3 Q5/Q7 verification to {out_p}", flush=True)


if __name__ == "__main__":
    main()
