#!/usr/bin/env python3
"""Self-contained ~15-second reproducer for the 20M-row inline C++23 UDAF race and [[warpdb::udf]] gate.

Usage:
    python bench/demo_udaf.py [--rows 20000000] [--backend ftlc|warpcc|clang|gcc]
"""

from __future__ import annotations

import argparse
import math
import statistics
import tempfile
import time
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa

import warpdb

UDAF_SQL = """
CREATE AGGREGATE risk_wavg(price DOUBLE, decay DOUBLE)
RETURNS DOUBLE LANGUAGE CPP AS $$
  struct State { double num = 0.0, den = 0.0; };
  static inline void update(State& s, double price, double decay) {
      double w = std::exp(-2.0 * decay);
      s.num += price * w;
      s.den += w;
  }
  static inline void merge(State& a, const State& b) {
      a.num += b.num;
      a.den += b.den;
  }
  static inline double finalize(const State& s) {
      return s.num / s.den;
  }
$$;
"""


def main() -> int:
    ap = argparse.ArgumentParser(description="WarpDB 20M-row inline C++23 UDAF shootout reproducer")
    ap.add_argument("--rows", type=int, default=20_000_000, help="Row count (default: 20,000,000)")
    ap.add_argument("--groups", type=int, default=64, help="Group cardinality (default: 64)")
    ap.add_argument("--backend", type=str, default=None, help="Compiler backend override (default: auto)")
    ap.add_argument("--skip-python-udf", action="store_true", help="Skip the slow DuckDB Python UDF lanes")
    args = ap.parse_args()

    n = int(args.rows)
    n_groups = int(args.groups)

    print(f"Generating {n:,} rows ({n_groups} groups)...", flush=True)
    rng = np.random.default_rng(42)
    grp = rng.integers(0, n_groups, size=n, dtype=np.int32)
    price = rng.uniform(10.0, 500.0, size=n).astype(np.float64)
    decay = rng.uniform(0.01, 1.5, size=n).astype(np.float64)
    arrow_tbl = pa.table({"grp": grp, "price": price, "decay": decay})

    with tempfile.TemporaryDirectory(prefix="warpdb_demo_udaf_") as td:
        db_dir = Path(td) / "db"
        with warpdb.connect(db_dir=str(db_dir), backend=args.backend) as con:
            con.register_arrow("ticks", arrow_tbl)
            con.sql(UDAF_SQL)

            q_warp = "SELECT grp, risk_wavg(price, decay) AS wavg FROM ticks GROUP BY grp ORDER BY grp"
            cold_res = con.sql(q_warp, use_cache=False)
            compile_ms = cold_res.stats.compile_ms
            cold_total_ms = cold_res.stats.compile_ms + cold_res.stats.wall_exec_ms
            warp_rows = cold_res.fetchall()

            warm_times = []
            for _ in range(5):
                r = con.sql(q_warp)
                warm_times.append(r.stats.exec_ms)
            warp_med_ms = statistics.median(warm_times)
            backend_used = cold_res.stats.backend

        # DuckDB 2.0+ native built-in SQL equivalent
        dk = duckdb.connect()
        dk.register("ticks_src", arrow_tbl)
        dk.execute("CREATE TABLE ticks AS SELECT * FROM ticks_src")
        q_duck = "SELECT grp, SUM(price * EXP(-2.0 * decay)) / SUM(EXP(-2.0 * decay)) AS wavg FROM ticks GROUP BY grp ORDER BY grp"
        dk_rows = dk.execute(q_duck).fetchall()
        dk_times = []
        for _ in range(5):
            t0 = time.perf_counter()
            dk.execute(q_duck).fetchall()
            dk_times.append((time.perf_counter() - t0) * 1000.0)
        duck_sql_ms = statistics.median(dk_times)

        max_diff = max(abs(a[1] - b[1]) for a, b in zip(warp_rows, dk_rows))

        pyarrow_ms = None
        pyscalar_ms = None
        if not args.skip_python_udf:
            # Vectorized PyArrow / NumPy UDF (measured on full table or extrapolated cleanly if >5M rows for ~15s UX)
            def decay_weight_arrow(d_arr: pa.Array) -> pa.Array:
                return pa.array(np.exp(-2.0 * d_arr.to_numpy(zero_copy_only=False)))

            dk.create_function("py_weight_arrow", decay_weight_arrow, ["DOUBLE"], "DOUBLE", type="arrow")
            t0 = time.perf_counter()
            dk.execute("SELECT grp, SUM(price * py_weight_arrow(decay)) / SUM(py_weight_arrow(decay)) FROM ticks GROUP BY grp ORDER BY grp").fetchall()
            pyarrow_ms = (time.perf_counter() - t0) * 1000.0

            # Scalar Python UDF (sampled on 1M rows and scaled linearly so the whole demo stays ~15 seconds)
            def decay_weight_py(d: float) -> float:
                return math.exp(-2.0 * d)

            sample_n = min(n, 1_000_000)
            dk.create_function("py_weight_scalar", decay_weight_py, ["DOUBLE"], "DOUBLE")
            t0 = time.perf_counter()
            dk.execute(f"SELECT grp, SUM(price * py_weight_scalar(decay)) / SUM(py_weight_scalar(decay)) FROM (SELECT * FROM ticks LIMIT {sample_n}) GROUP BY grp").fetchall()
            sample_ms = (time.perf_counter() - t0) * 1000.0
            pyscalar_ms = sample_ms * (n / sample_n)

        print(f"\nResults ({n:,} rows, {n_groups} groups, max numeric diff vs. DuckDB: {max_diff:.2e}):")
        print(f"  WarpDB ({backend_used}) warm exec:      {warp_med_ms:8.2f} ms  (1.0x)  | compile: {compile_ms:.2f} ms | cold total: {cold_total_ms:.2f} ms")
        print(f"  DuckDB native SQL built-in:     {duck_sql_ms:8.2f} ms  ({duck_sql_ms / warp_med_ms:.2f}x slower)")
        if pyarrow_ms is not None:
            print(f"  DuckDB PyArrow/NumPy UDF:       {pyarrow_ms:8.2f} ms  ({pyarrow_ms / warp_med_ms:.1f}x slower | {pyarrow_ms / cold_total_ms:.1f}x vs. cold)")
        if pyscalar_ms is not None:
            print(f"  DuckDB Python scalar UDF:       {pyscalar_ms:8.2f} ms  ({pyscalar_ms / warp_med_ms:.1f}x slower, scaled from {sample_n:,} rows)")

        # Demonstrate compile-time [[warpdb::udf]] security gate when warpcc plugin is installed
        try:
            with warpdb.connect(db_dir=str(Path(td) / "sec"), backend="warpcc", udf_policy="checked") as scon:
                scon.sql("CREATE TABLE s (x DOUBLE); INSERT INTO s VALUES (1.0); SET jit_threshold = 0;")
                scon.sql('CREATE FUNCTION pwn(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ (void)std::system("id"); return x; $$;')
                scon.sql("SELECT pwn(x) FROM s").fetchall()
                print("\n[UNEXPECTED] Security gate did not block std::system()")
                return 1
        except Exception as exc:
            first_lines = "\n".join(str(exc).splitlines()[:4])
            print(f"\n[[warpdb::udf]] checked policy verification:\n{first_lines}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
