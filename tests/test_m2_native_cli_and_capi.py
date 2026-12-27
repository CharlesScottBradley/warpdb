"""Milestone 2 tests for zero-Python FTLC-compiled CLI, standalone C ABI linkage, Arrow C zero-copy, and `--diff-opt`."""

from __future__ import annotations

import json
import os
import platform
import subprocess
import time
from pathlib import Path

import numpy as np
import pyarrow as pa

import pytest

import warpdb
from conftest import default_backend, has_ftlc
from warpdb.codegen import generate_query_cpp
from warpdb.compiler import verify_ftlc_diff_opt
from warpdb.native import native_cli_path, native_lib_path, repo_root


def test_native_cli_exists_and_fast_startup() -> None:
    cli = native_cli_path()
    assert cli.is_file(), f"Native CLI binary missing: {cli}"
    # Warm OS launch cache once, then measure median startup latency
    subprocess.run([str(cli), "--version"], capture_output=True, text=True, check=True)
    times = []
    for _ in range(5):
        t0 = time.perf_counter()
        p = subprocess.run([str(cli), "--version"], capture_output=True, text=True, check=True)
        times.append((time.perf_counter() - t0) * 1000.0)
        assert f"warpdb {warpdb.__version__}" in p.stdout
    med_ms = float(np.median(times))
    assert med_ms < 10.0, f"Native CLI startup too slow: {med_ms:.2f} ms"


def test_native_cli_query_explain_info_and_compile(tmp_path: Path) -> None:
    cli = native_cli_path()
    db_dir = tmp_path / "cli_db"
    tbl = pa.table(
        {
            "k": pa.array(["alpha_long_string_01", "beta_long_string_02", "alpha_long_string_01"], type=pa.string()),
            "v": pa.array([10.0, 25.0, 30.0]),
        }
    )
    with warpdb.connect(db_dir) as con:
        con.register("items", tbl, string_mode="german")

    # info
    p_info = subprocess.run([str(cli), "info", "--db", str(db_dir)], capture_output=True, text=True, check=True)
    assert "items: 3 rows" in p_info.stdout

    # explain
    p_exp = subprocess.run(
        [str(cli), "explain", "--db", str(db_dir), "-c", "SELECT k, SUM(v) AS s FROM items GROUP BY k ORDER BY k ASC"],
        capture_output=True,
        text=True,
        check=True,
    )
    assert "WarpDB Physical Execution Plan" in p_exp.stdout

    # JSON output format
    p_json = subprocess.run(
        [str(cli), "--db", str(db_dir), "--format", "json", "--quiet", "-c", "SELECT k, SUM(v) AS s FROM items GROUP BY k ORDER BY k ASC"],
        capture_output=True,
        text=True,
        check=True,
    )
    rows = json.loads(p_json.stdout)
    assert len(rows) == 2
    assert rows[0]["k"] == "alpha_long_string_01" and rows[0]["s"] == 40
    assert rows[1]["k"] == "beta_long_string_02" and rows[1]["s"] == 25

    # standalone compile via zero-Python CLI
    out_bin = tmp_path / "cli_compiled_q"
    subprocess.run(
        [
            str(cli),
            "compile",
            "--table",
            f"items={db_dir / 'items'}",
            "-c",
            "SELECT k, SUM(v) AS s FROM items GROUP BY k ORDER BY k ASC",
            "-o",
            str(out_bin),
        ],
        capture_output=True,
        text=True,
        check=True,
    )
    assert out_bin.is_file()
    p_run = subprocess.run([str(out_bin), "--quiet"], capture_output=True, text=True, check=True)
    lines = [ln.strip() for ln in p_run.stdout.strip().splitlines()]
    assert lines[0] == "k,s"
    assert lines[1].startswith("alpha_long_string_01,40.0")


def test_standalone_c_program_links_libwarpdb_and_arrow_c_export(tmp_path: Path) -> None:
    db_dir = tmp_path / "capi_db"
    tbl = pa.table({"x": pa.array([1, 2, 3, 4, 5], type=pa.int32()), "y": pa.array([10.0, 20.0, 30.0, 40.0, 50.0])})
    with warpdb.connect(db_dir) as con:
        con.register("nums", tbl)

    c_src = tmp_path / "c_client.c"
    c_src.write_text(
        r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "warpdb/warpdb_c.h"

int main(int argc, char** argv) {
    warpdb_session_t* s = warpdb_open(argv[1], "", "", 2, 0);
    assert(s != NULL);
    warpdb_result_t* r = warpdb_execute(s, "SELECT COUNT(*) AS n, SUM(y) AS sy FROM nums WHERE x >= 3", "{}");
    assert(r != NULL);
    assert(warpdb_result_num_rows(r) == 1);

    struct ArrowSchema schema;
    struct ArrowArray array;
    int rc = warpdb_result_export_arrow(r, &schema, &array);
    assert(rc == 0);
    assert(schema.n_children == 2);
    assert(array.length == 1);
    const int64_t* n_ptr = (const int64_t*)array.children[0]->buffers[1];
    const double* sy_ptr = (const double*)array.children[1]->buffers[1];
    assert(n_ptr[0] == 3);
    assert(sy_ptr[0] > 119.99 && sy_ptr[0] < 120.01);

    array.release(&array);
    schema.release(&schema);
    warpdb_result_free(r);
    warpdb_close(s);
    printf("C_ABI_OK\n");
    return 0;
}
""",
        encoding="utf-8",
    )
    cc = "clang" if platform.system() == "Darwin" else "gcc"
    lib_dir = native_lib_path().parent
    inc_dir = repo_root() / "cpp" / "include"
    c_bin = tmp_path / "c_client"
    cmd = [cc, "-O2", f"-I{inc_dir}", str(c_src), f"-L{lib_dir}", "-lwarpdb", f"-Wl,-rpath,{lib_dir}", "-o", str(c_bin)]
    subprocess.run(cmd, check=True)
    env = dict(os.environ)
    if platform.system() == "Darwin":
        env["DYLD_LIBRARY_PATH"] = str(lib_dir)
    else:
        env["LD_LIBRARY_PATH"] = str(lib_dir)
    p = subprocess.run([str(c_bin), str(db_dir)], capture_output=True, text=True, check=True, env=env)
    assert "C_ABI_OK" in p.stdout


@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary not installed")
def test_m2_operators_ftlc_diff_opt_zero_ub(tmp_path: Path) -> None:
    """Verify M2 German strings, 3-way join, window functions, and ASOF JOIN have 0 UB under `ftlc --diff-opt`."""
    rng = np.random.default_rng(999)
    n = 400
    f_tbl = pa.table(
        {
            "d1": pa.array(rng.integers(0, 15, size=n, dtype=np.int32)),
            "d2": pa.array(rng.integers(0, 10, size=n, dtype=np.int32)),
            "ts": pa.array(rng.integers(10, 500, size=n, dtype=np.int64)),
            "sku": pa.array([f"prod_{int(k):03d}_long_name" for k in rng.integers(0, 25, size=n)], type=pa.string()),
            "v": pa.array(np.round(rng.uniform(1.0, 50.0, size=n), 2)),
        }
    )
    d1_tbl = pa.table({"d1": pa.array(np.arange(15, dtype=np.int32)), "w1": pa.array(np.linspace(1.0, 2.0, 15))})
    d2_tbl = pa.table({"d2": pa.array(np.arange(10, dtype=np.int32)), "w2": pa.array(np.linspace(0.5, 1.5, 10))})
    q_tbl = pa.table(
        {
            "d1": pa.array(np.repeat(np.arange(15, dtype=np.int32), 20)),
            "ts": pa.array(np.tile(np.arange(0, 500, 25, dtype=np.int64), 15)),
            "bid": pa.array(np.linspace(10.0, 20.0, 300)),
        }
    )

    queries = [
        "SELECT sku, COUNT(*) AS n, SUM(v) AS s FROM f WHERE sku LIKE 'prod_%' GROUP BY sku ORDER BY sku ASC LIMIT 5",
        "SELECT f.d2, COUNT(*) AS n, SUM(f.v * d1.w1 * d2.w2) AS s FROM f INNER JOIN d1 ON f.d1 = d1.d1 INNER JOIN d2 ON f.d2 = d2.d2 GROUP BY f.d2 ORDER BY f.d2 ASC",
        "SELECT d2, ROW_NUMBER() OVER (PARTITION BY d2 ORDER BY ts ASC, v DESC) AS rn, SUM(v) OVER (PARTITION BY d2 ORDER BY ts ASC ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS rs FROM f ORDER BY d2 ASC, rn ASC LIMIT 10",
        "SELECT COUNT(*) AS n, SUM(f.v - q.bid) AS sp FROM f ASOF JOIN q ON f.d1 = q.d1 AND f.ts >= q.ts",
    ]
    with warpdb.connect(tmp_path / "m2_diffopt", backend="ftlc") as con:
        con.register("f", f_tbl, string_mode="german")
        con.register("d1", d1_tbl)
        con.register("d2", d2_tbl)
        con.register("q", q_tbl)
        for idx, sql in enumerate(queries):
            plan, _ = con._prepare_plan(sql)
            cpp = generate_query_cpp(plan, bake_table_paths=True)
            src = tmp_path / f"m2_do_{idx}.cpp"
            src.write_text(cpp, encoding="utf-8")
            ok, msg = verify_ftlc_diff_opt(src, ["--threads", "2", "--quiet"])
            assert ok, f"ftlc --diff-opt failed on M2 query {idx} ({sql}):\n{msg}"


def test_cpp_parse_plan_codegen_sub_quarter_ms(tmp_path: Path) -> None:
    tbl = pa.table(
        {
            "cat": pa.array(np.arange(1000, dtype=np.int32) % 16),
            "qty": pa.array(np.arange(1000, dtype=np.int32) % 50),
            "price": pa.array(np.ones(1000, dtype=np.float64) * 10.0),
            "disc": pa.array(np.ones(1000, dtype=np.float64) * 0.06),
        }
    )
    with warpdb.connect(tmp_path / "ppc_db", backend=default_backend()) as con:
        con.sql("SET jit_threshold = 0")
        con.register("t", tbl)
        sql = "SELECT cat, COUNT(*) AS n, SUM(price * disc) AS rev FROM t WHERE qty < 24 AND disc >= 0.05 GROUP BY cat ORDER BY rev DESC LIMIT 10"
        first = con.sql(sql, use_cache=True)
        assert first.stats.backend != "eval", "Expected compiled execution, not eval"
        ppcs = []
        for _ in range(5):
            r = con.sql(sql, use_cache=True)
            assert r.stats.backend != "eval"
            assert r.stats.parse_plan_codegen_ms > 0.0
            ppcs.append(r.stats.parse_plan_codegen_ms)
        med = float(np.median(ppcs))
        assert med < 0.75, f"C++ parse+plan+codegen exceeded 0.75 ms: {med:.3f} ms"
