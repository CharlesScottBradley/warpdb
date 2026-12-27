#!/usr/bin/env python3
"""Self-contained ~15-second reproducer for the 20M-row inline C++23 UDAF race and [[warpdb::udf]] gate.

Usage:
    python bench/demo_udaf.py [--rows 20000000] [--backend ftlc|warpcc|clang|gcc]
"""

from __future__ import annotations

import argparse
import json
import math
import os
import platform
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


def _max_diff(a_rows, b_rows) -> float:
    assert len(a_rows) == len(b_rows), f"Row count mismatch: {len(a_rows)} != {len(b_rows)}"
    return max(abs(float(a[1]) - float(b[1])) for a, b in zip(a_rows, b_rows))


def main() -> int:
    ap = argparse.ArgumentParser(description="WarpDB 20M-row inline C++23 UDAF shootout reproducer")
    ap.add_argument("--rows", type=int, default=20_000_000, help="Row count (default: 20,000,000)")
    ap.add_argument("--groups", type=int, default=64, help="Group cardinality (default: 64)")
    ap.add_argument("--backend", type=str, default=None, help="Compiler backend override (default: auto)")
    ap.add_argument("--skip-python-udf", action="store_true", help="Skip the slow DuckDB Python UDF lanes")
    ap.add_argument("--out", type=Path, default=None, help="Optional JSON output path for locked results")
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
            t_cold0 = time.perf_counter()
            cold_res = con.sql(q_warp, use_cache=False)
            warp_rows = cold_res.fetchall()
            cold_e2e_ms = (time.perf_counter() - t_cold0) * 1000.0
            compile_ms = cold_res.stats.compile_ms
            cold_total_ms = cold_res.stats.compile_ms + cold_res.stats.wall_exec_ms

            # Warmup persistent worker once, then time symmetric end-to-end .fetchall()
            _ = con.sql(q_warp).fetchall()
            warm_exec_times = []
            warm_e2e_times = []
            for _ in range(5):
                t0 = time.perf_counter()
                r = con.sql(q_warp)
                _ = r.fetchall()
                warm_e2e_times.append((time.perf_counter() - t0) * 1000.0)
                warm_exec_times.append(r.stats.exec_ms)
            warp_exec_ms = statistics.median(warm_exec_times)
            warp_e2e_ms = statistics.median(warm_e2e_times)
            backend_used = cold_res.stats.backend

        # DuckDB 2.0+ native built-in SQL equivalent (fair single-pass CTE computing EXP once per row)
        dk = duckdb.connect()
        dk.register("ticks_src", arrow_tbl)
        dk.execute("CREATE TABLE ticks AS SELECT * FROM ticks_src")
        q_duck = (
            "WITH w AS (SELECT grp, price, EXP(-2.0 * decay) AS wt FROM ticks) "
            "SELECT grp, SUM(price * wt) / SUM(wt) AS wavg FROM w GROUP BY grp ORDER BY grp"
        )
        dk_rows = dk.execute(q_duck).fetchall()
        dk_times = []
        for _ in range(5):
            t0 = time.perf_counter()
            dk.execute(q_duck).fetchall()
            dk_times.append((time.perf_counter() - t0) * 1000.0)
        duck_sql_ms = statistics.median(dk_times)

        max_diff = _max_diff(warp_rows, dk_rows)
        assert max_diff < 1e-9, f"WarpDB vs DuckDB SQL mismatch: {max_diff}"

        pyarrow_ms = None
        pyscalar_ms = None
        if not args.skip_python_udf:
            # Vectorized PyArrow / NumPy UDF (fair single-pass CTE, warmed, full n rows, parity checked)
            def decay_weight_arrow(d_arr: pa.Array) -> pa.Array:
                return pa.array(np.exp(-2.0 * d_arr.to_numpy(zero_copy_only=False)))

            dk.create_function("py_weight_arrow", decay_weight_arrow, ["DOUBLE"], "DOUBLE", type="arrow")
            q_pa = (
                "WITH w AS (SELECT grp, price, py_weight_arrow(decay) AS wt FROM ticks) "
                "SELECT grp, SUM(price * wt) / SUM(wt) AS wavg FROM w GROUP BY grp ORDER BY grp"
            )
            pa_rows = dk.execute(q_pa).fetchall()
            assert _max_diff(pa_rows, dk_rows) < 1e-9, "DuckDB PyArrow UDF parity mismatch"
            pa_times = []
            for _ in range(3):
                t0 = time.perf_counter()
                dk.execute(q_pa).fetchall()
                pa_times.append((time.perf_counter() - t0) * 1000.0)
            pyarrow_ms = statistics.median(pa_times)

            # Scalar Python UDF (fair single-pass CTE, warmed on 200K rows, measured on full n rows, parity checked)
            def decay_weight_py(d: float) -> float:
                return math.exp(-2.0 * d)

            dk.create_function("py_weight_scalar", decay_weight_py, ["DOUBLE"], "DOUBLE")
            dk.execute(
                "WITH w AS (SELECT grp, price, py_weight_scalar(decay) AS wt FROM (SELECT * FROM ticks LIMIT 200000)) "
                "SELECT grp, SUM(price * wt) / SUM(wt) FROM w GROUP BY grp"
            ).fetchall()
            q_py = (
                "WITH w AS (SELECT grp, price, py_weight_scalar(decay) AS wt FROM ticks) "
                "SELECT grp, SUM(price * wt) / SUM(wt) AS wavg FROM w GROUP BY grp ORDER BY grp"
            )
            t0 = time.perf_counter()
            py_rows = dk.execute(q_py).fetchall()
            pyscalar_ms = (time.perf_counter() - t0) * 1000.0
            assert _max_diff(py_rows, dk_rows) < 1e-9, "DuckDB Python scalar UDF parity mismatch"

        print(f"\nResults ({n:,} rows, {n_groups} groups, symmetric .fetchall() e2e, max diff vs. DuckDB: {max_diff:.2e}):")
        print(
            f"  WarpDB ({backend_used}) warm e2e:       {warp_e2e_ms:8.2f} ms  (exec: {warp_exec_ms:.2f} ms) | "
            f"compile: {compile_ms:.2f} ms | cold e2e: {cold_e2e_ms:.2f} ms"
        )
        print(
            f"  DuckDB native SQL (1-pass CTE): {duck_sql_ms:8.2f} ms  "
            f"({duck_sql_ms / warp_e2e_ms:.2f}x vs. e2e | {duck_sql_ms / warp_exec_ms:.2f}x vs. exec)"
        )
        if pyarrow_ms is not None:
            print(
                f"  DuckDB PyArrow UDF (1-pass):    {pyarrow_ms:8.2f} ms  "
                f"({pyarrow_ms / warp_e2e_ms:.1f}x vs. e2e | {pyarrow_ms / cold_e2e_ms:.1f}x vs. cold)"
            )
        if pyscalar_ms is not None:
            print(
                f"  DuckDB Python scalar (1-pass):  {pyscalar_ms:8.2f} ms  "
                f"({pyscalar_ms / warp_e2e_ms:.1f}x vs. e2e | {pyscalar_ms / cold_e2e_ms:.1f}x vs. cold)"
            )

        # Demonstrate compile-time [[warpdb::udf]] security gate when warpcc plugin is installed
        udf_gate_blocked = False
        try:
            with warpdb.connect(db_dir=str(Path(td) / "sec"), backend="warpcc", udf_policy="checked") as scon:
                scon.sql("CREATE TABLE s (x DOUBLE); INSERT INTO s VALUES (1.0); SET jit_threshold = 0;")
                scon.sql('CREATE FUNCTION pwn(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ (void)std::system("id"); return x; $$;')
                scon.sql("SELECT pwn(x) FROM s").fetchall()
                print("\n[UNEXPECTED] Security gate did not block std::system()")
                return 1
        except Exception as exc:
            udf_gate_blocked = True
            first_lines = "\n".join(str(exc).splitlines()[:4])
            print(f"\n[[warpdb::udf]] checked policy verification:\n{first_lines}")

        if args.out is not None:
            payload = {
                "version": warpdb.__version__,
                "timing_methodology": "symmetric_e2e_fetchall_single_pass_cte",
                "platform": platform.system(),
                "machine": platform.machine(),
                "cpu_count": os.cpu_count() or 1,
                "duckdb_version": duckdb.__version__,
                "rows": n,
                "groups": n_groups,
                "backend": backend_used,
                "max_abs_diff": float(f"{max_diff:.3e}"),
                "warpdb_compile_ms": round(compile_ms, 2),
                "warpdb_cold_e2e_ms": round(cold_e2e_ms, 2),
                "warpdb_cold_total_ms": round(cold_total_ms, 2),
                "warpdb_warm_e2e_ms": round(warp_e2e_ms, 2),
                "warpdb_warm_exec_ms": round(warp_exec_ms, 2),
                "warpdb_rows_per_sec_e2e": int(n / max(warp_e2e_ms / 1000.0, 1e-9)),
                "warpdb_rows_per_sec_exec": int(n / max(warp_exec_ms / 1000.0, 1e-9)),
                "duckdb_sql_ms": round(duck_sql_ms, 2),
                "speedup_e2e_vs_duckdb_sql": round(duck_sql_ms / max(warp_e2e_ms, 1e-6), 2),
                "speedup_exec_vs_duckdb_sql": round(duck_sql_ms / max(warp_exec_ms, 1e-6), 2),
                "udf_gate_blocked": udf_gate_blocked,
            }
            if pyarrow_ms is not None:
                payload["duckdb_pyarrow_udf_ms"] = round(pyarrow_ms, 2)
                payload["speedup_e2e_vs_pyarrow_udf"] = round(pyarrow_ms / max(warp_e2e_ms, 1e-6), 1)
                payload["speedup_cold_vs_pyarrow_udf"] = round(pyarrow_ms / max(cold_e2e_ms, 1e-6), 1)
            if pyscalar_ms is not None:
                payload["duckdb_python_scalar_udf_ms"] = round(pyscalar_ms, 2)
                payload["speedup_e2e_vs_python_scalar_udf"] = round(pyscalar_ms / max(warp_e2e_ms, 1e-6), 1)
                payload["speedup_cold_vs_python_scalar_udf"] = round(pyscalar_ms / max(cold_e2e_ms, 1e-6), 1)
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
            print(f"\nSaved symmetric UDAF shootout -> {args.out}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
