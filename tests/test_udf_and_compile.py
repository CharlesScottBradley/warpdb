"""Tests for zero-FFI inline C++23 UDFs, FTLC JSON diagnostics, standalone export, and `--diff-opt`."""

from __future__ import annotations

import math
import subprocess
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import warpdb
from conftest import default_backend, has_ftlc
from warpdb.codegen import generate_query_cpp
from warpdb.compiler import CompileError, verify_ftlc_diff_opt


def _py_bs_call(S: float, K: float, T: float, r: float, v: float) -> float:
    srt = v * math.sqrt(T)
    d1 = (math.log(S / K) + (r + 0.5 * v * v) * T) / srt
    d2 = d1 - srt
    nd1 = 0.5 * (1.0 + math.erf(d1 / math.sqrt(2.0)))
    nd2 = 0.5 * (1.0 + math.erf(d2 / math.sqrt(2.0)))
    return S * nd1 - K * math.exp(-r * T) * nd2


def test_cpp_udf_register_and_sql_create_function(tmp_path: Path) -> None:
    rng = np.random.default_rng(77)
    n = 5000
    S = rng.uniform(80.0, 120.0, size=n)
    K = rng.uniform(85.0, 115.0, size=n)
    T = rng.uniform(0.1, 2.0, size=n)
    r = np.full(n, 0.04, dtype=np.float64)
    v = rng.uniform(0.15, 0.50, size=n)
    opt_s = [None if i % 13 == 0 else float(S[i]) for i in range(n)]

    tbl = pa.table({"S": S, "K": K, "T": T, "r": r, "v": v, "opt_s": pa.array(opt_s, type=pa.float64())})

    bs_body = """
    double srt = v * std::sqrt(T);
    double d1 = (std::log(S / K) + (r + 0.5 * v * v) * T) / srt;
    double d2 = d1 - srt;
    constexpr double inv_s2 = 0.70710678118654752440;
    double nd1 = 0.5 * (1.0 + std::erf(d1 * inv_s2));
    double nd2 = 0.5 * (1.0 + std::erf(d2 * inv_s2));
    return S * nd1 - K * std::exp(-r * T) * nd2;
    """

    with warpdb.connect(tmp_path / "udf_db", backend=default_backend()) as con:
        con.register("opts", tbl)
        # Register via SQL DDL `CREATE FUNCTION ... LANGUAGE CPP`
        con.sql(
            f"CREATE FUNCTION bs_call(S DOUBLE, K DOUBLE, T DOUBLE, r DOUBLE, v DOUBLE) "
            f"RETURNS DOUBLE LANGUAGE CPP AS $${bs_body}$$;"
        )
        res = con.sql(
            "SELECT COUNT(*) AS n, SUM(bs_call(S, K, T, r, v)) AS tot "
            "FROM opts WHERE bs_call(S, K, T, r, v) > 10.0"
        )
        got_n, got_tot = res.fetchone()

        py_vals = [_py_bs_call(S[i], K[i], T[i], r[i], v[i]) for i in range(n)]
        exp_filt = [x for x in py_vals if x > 10.0]
        assert got_n == len(exp_filt)
        assert math.isclose(got_tot, sum(exp_filt), rel_tol=1e-9, abs_tol=1e-6)

        # NULL propagation into C++ UDF
        res_null = con.sql("SELECT COUNT(bs_call(opt_s, K, T, r, v)) AS cn FROM opts")
        assert res_null.fetchone()[0] == sum(1 for x in opt_s if x is not None)


def test_bad_cpp_udf_surfaces_ftlc_json_diagnostics(tmp_path: Path) -> None:
    tbl = pa.table({"x": [1.0, 2.0, 3.0]})
    with warpdb.connect(tmp_path / "diag_db", backend=default_backend()) as con:
        con.register("t", tbl)
        con.register_cpp_udf("broken_fn", [("x", "DOUBLE")], "DOUBLE", "return undeclared_var_xyz + x;")
        with pytest.raises((CompileError, RuntimeError)) as exc_info:
            con.sql("SELECT SUM(broken_fn(x)) FROM t")
        if has_ftlc() and isinstance(exc_info.value, CompileError):
            assert len(exc_info.value.diagnostics) >= 1
            assert any("undeclared" in str(d.get("message", "")).lower() for d in exc_info.value.diagnostics)
        else:
            assert "undeclared_var_xyz" in str(exc_info.value)


def test_standalone_compile_cli_and_execution(tmp_path: Path) -> None:
    tbl = pa.table({"cat": np.array([1, 2, 1, 3, 2], dtype=np.int32), "val": np.array([10.0, 20.0, 30.0, 40.0, 50.0])})
    db_dir = tmp_path / "standalone_db"
    with warpdb.connect(db_dir, backend=default_backend()) as con:
        t_handle = con.register("items", tbl)
        out_bin = tmp_path / "report_bin"
        art, _ = con.compile_standalone(
            "SELECT cat, COUNT(*) AS n, SUM(val) AS s FROM items GROUP BY cat ORDER BY cat ASC",
            out_bin,
            backend=default_backend(),
            bake_table_paths=True,
        )
        assert out_bin.is_file()
        assert art.binary_bytes > 0

    # Execute standalone binary with ZERO Python/WarpDB runtime involvement
    proc = subprocess.run([str(out_bin)], capture_output=True, text=True, check=True)
    lines = [ln.strip() for ln in proc.stdout.strip().splitlines()]
    assert lines[0] == "cat,n,s"
    assert lines[1].startswith("1,2,40.0")
    assert lines[2].startswith("2,2,70.0")
    assert lines[3].startswith("3,1,40.0")


@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary required for --diff-opt")
def test_ftlc_diff_opt_zero_ub_discrepancies(tmp_path: Path) -> None:
    """Verify generated C++23 code produces identical output at -O0 and -O3 via `ftlc --diff-opt`."""
    rng = np.random.default_rng(1234)
    n = 1000
    f_tbl = pa.table(
        {
            "k": rng.integers(0, 20, size=n, dtype=np.int32),
            "x": rng.uniform(1.0, 50.0, size=n).astype(np.float64),
            "y": rng.uniform(0.01, 0.5, size=n).astype(np.float64),
        }
    )
    d_tbl = pa.table({"k": np.arange(0, 15, dtype=np.int32), "w": np.linspace(1.0, 2.0, 15, dtype=np.float64)})

    queries = [
        "SELECT COUNT(*) AS n, SUM(x * y) AS s FROM f WHERE x > 10.0 AND y < 0.3",
        "SELECT k, COUNT(*) AS n, SUM(x) AS sx FROM f GROUP BY k ORDER BY k ASC LIMIT 5",
        "SELECT f.k, SUM(f.x * d.w) AS sw FROM f INNER JOIN d ON f.k = d.k GROUP BY f.k ORDER BY f.k ASC LIMIT 5",
        "SELECT COUNT(*) AS n, SUM(sq_udf(x, y)) AS su FROM f WHERE sq_udf(x, y) > 5.0",
    ]
    with warpdb.connect(tmp_path / "diffopt_db", backend="ftlc") as con:
        con.register("f", f_tbl)
        con.register("d", d_tbl)
        con.register_cpp_udf("sq_udf", [("a", "DOUBLE"), ("b", "DOUBLE")], "DOUBLE", "return std::sqrt(a) * (1.0 + b);")
        for idx, q in enumerate(queries):
            plan, _ = con._prepare_plan(q, {}, backend="ftlc", use_cache=False, threads=2)
            cpp = generate_query_cpp(plan, bake_table_paths=True)
            src = tmp_path / f"diffopt_{idx}.cpp"
            src.write_text(cpp, encoding="utf-8")
            ok, msg = verify_ftlc_diff_opt(src, ["--threads", "2", "--quiet"])
            assert ok, f"ftlc --diff-opt failed on query {idx} ({q}):\n{msg}"
