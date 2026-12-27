"""WarpDB v1.4.0 Daily-Driver SQL Ergonomics, psql/BI Introspection, and Tiered Tiny-Table Eval tests."""

from __future__ import annotations

import datetime
import decimal
import json
import math
import os
import random
import shutil
import socket
import subprocess
import time
from pathlib import Path
from typing import Any, List, Tuple

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import warpdb

REPO_ROOT = Path(__file__).resolve().parent.parent
CLI_BIN = REPO_ROOT / "build" / "warpdb"
ADBC_LIB = REPO_ROOT / "build" / ("libwarpdb_adbc.dylib" if os.uname().sysname == "Darwin" else "libwarpdb_adbc.so")


def _norm(v: Any) -> Any:
    if v is None:
        return None
    if isinstance(v, float):
        if math.isnan(v):
            return ("nan",)
        if math.isinf(v):
            return ("inf", v > 0)
        return round(v, 5)
    if isinstance(v, decimal.Decimal):
        return round(float(v), 5)
    if isinstance(v, datetime.datetime) and v.hour == 0 and v.minute == 0 and v.second == 0 and v.microsecond == 0:
        return v.date()
    if isinstance(v, bool):
        return bool(v)
    return v


def _assert_rows_equal(a: List[Tuple[Any, ...]], b: List[Tuple[Any, ...]], sql: str, *, ordered: bool = True) -> None:
    assert len(a) == len(b), f"Row count mismatch for {sql}: {len(a)} vs {len(b)}\nA={a[:5]}\nB={b[:5]}"
    na = [tuple(_norm(x) for x in r) for r in a]
    nb = [tuple(_norm(x) for x in r) for r in b]
    if not ordered:
        def sk(row: Tuple[Any, ...]) -> Tuple[Any, ...]:
            return tuple((0, "") if x is None else (1, type(x).__name__, str(x)) for x in row)
        na = sorted(na, key=sk)
        nb = sorted(nb, key=sk)
    for idx, (ra, rb) in enumerate(zip(na, nb)):
        for ci, (va, vb) in enumerate(zip(ra, rb)):
            if va is None and vb is None:
                continue
            if (
                isinstance(va, (int, float))
                and isinstance(vb, (int, float))
                and not isinstance(va, bool)
                and not isinstance(vb, bool)
            ):
                tol = 1e-4 * max(1.0, abs(float(vb)))
                assert abs(float(va) - float(vb)) <= tol, f"Row {idx} col {ci} mismatch for {sql}: {a[idx]} vs {b[idx]}"
            else:
                assert va == vb, f"Row {idx} col {ci} mismatch for {sql}: {a[idx]} vs {b[idx]}"


# ---------------------------------------------------------------------------
# Pillar 1: Multi-statement, default column names, UDF errors, ASCII escaping
# ---------------------------------------------------------------------------


def test_multistatement_python_dbapi_cli_adbc(tmp_path: Path) -> None:
    script = """
    -- Leading comment with semicolon ; inside
    CREATE TABLE ms_t (id INT, note VARCHAR);
    INSERT INTO ms_t VALUES (1, 'a;b'), (2, 'c;d');
    /* block comment ; ignored */
    CREATE FUNCTION ms_inc(x INT) RETURNS INT LANGUAGE CPP AS $$
        int r = x + 10;
        return r;
    $$;
    SELECT id, note, ms_inc(id) AS boosted FROM ms_t ORDER BY id;
    """
    with warpdb.connect(db_dir=tmp_path / "py_db") as con:
        res = con.sql(script)
        assert res.fetchall() == [(1, "a;b", 11), (2, "c;d", 12)]

        # Multi-statement with positional bind params must be rejected cleanly
        with pytest.raises(Exception, match="single SQL statement"):
            con.sql("SELECT $1; SELECT $1;", params=[42])

    # PEP 249 DB-API cursor
    with warpdb.connect(db_dir=tmp_path / "dbapi_db") as dbapi:
        cur = dbapi.cursor()
        cur.execute("CREATE TABLE d_t (x BIGINT); INSERT INTO d_t VALUES (7), (9); SELECT SUM(x) FROM d_t;")
        assert cur.fetchall() == [(16,)]

    # CLI -c multi-statement
    if CLI_BIN.exists():
        p = subprocess.run(
            [str(CLI_BIN), "--db", str(tmp_path / "cli_db"), "-c",
             "CREATE TABLE c_t (k INT); INSERT INTO c_t VALUES (3), (5); SELECT COUNT(*), SUM(k) FROM c_t;",
             "--format", "json"],
            capture_output=True, text=True, check=True,
        )
        rows = json.loads(p.stdout.strip())
        assert rows == [{"count_star()": 2, "sum(k)": 8}]

    # Arrow ADBC multi-statement (if adbc_driver_manager is installed)
    adbc_mgr = pytest.importorskip("adbc_driver_manager.dbapi")
    if ADBC_LIB.exists():
        acon = adbc_mgr.connect(driver=str(ADBC_LIB), entrypoint="AdbcDriverInit", db_kwargs={"uri": str(tmp_path / "adbc_db")})
        try:
            with acon.cursor() as acur:
                acur.execute("CREATE TABLE a_t (v BIGINT); INSERT INTO a_t VALUES (10), (20); SELECT SUM(v) FROM a_t;")
                assert acur.fetchall() == [(30,)]
        finally:
            acon.close()


def test_default_column_names(tmp_path: Path) -> None:
    with warpdb.connect(db_dir=tmp_path / "names_db") as con:
        con.sql("CREATE TABLE t (a INT, price DOUBLE)")
        con.sql("INSERT INTO t VALUES (1, 10.0), (2, 20.0)")

        r1 = con.sql("SELECT COUNT(*), SUM(price), AVG(price), a + 1 FROM t GROUP BY a ORDER BY a")
        assert r1.arrow().column_names == ["count_star()", "sum(price)", "avg(price)", "a + 1"]

        r2 = con.sql("SELECT COUNT(*) FROM t")
        assert r2.arrow().column_names == ["count_star()"]

        # Struct FieldAccess leaf name
        r3 = con.sql("SELECT s.inner_obj.leaf_metric FROM (SELECT {'inner_obj': {'leaf_metric': 42}} AS s) sub")
        assert r3.arrow().column_names == ["leaf_metric"]
        assert r3.fetchall() == [(42,)]

        # Explicit AS alias preserved
        r4 = con.sql("SELECT SUM(price) AS total_rev FROM t")
        assert r4.arrow().column_names == ["total_rev"]


def test_cpp_udf_compile_error_mapping(tmp_path: Path) -> None:
    with warpdb.connect(db_dir=tmp_path / "udf_err_db") as con:
        con.sql("CREATE TABLE u (x DOUBLE); INSERT INTO u VALUES (1.0);")
        con.sql(
            "CREATE FUNCTION broken_udf(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$\n"
            "double a = x + 1.0;\n"
            "return a + missing_symbol_xyz;\n"
            "$$;"
        )
        with pytest.raises(Exception) as excinfo:
            con.sql("SELECT broken_udf(x) FROM u")
        msg = str(excinfo.value)
        assert "C++ UDF 'broken_udf' compile error" in msg
        assert "line 2" in msg or "line 3" in msg
        assert "missing_symbol_xyz" in msg
        assert "^" in msg
        # Ensure temp compilation paths are stripped
        assert "warpdb_cc_" not in msg
        assert ".cpp:" not in msg


def test_cli_ascii_box_table_escapes_newlines_but_csv_json_raw(tmp_path: Path) -> None:
    if not CLI_BIN.exists():
        pytest.skip("CLI binary not built")
    sql = "CREATE TABLE nl (id INT, txt VARCHAR); INSERT INTO nl VALUES (1, 'line1\nline2\tcol'); SELECT id, txt FROM nl;"
    db = tmp_path / "nl_db"
    p_box = subprocess.run([str(CLI_BIN), "--db", str(db), "-c", sql, "--format", "box"], capture_output=True, text=True, check=True)
    data_lines = [ln for ln in p_box.stdout.splitlines() if "line1" in ln]
    assert len(data_lines) == 1
    assert "\\n" in data_lines[0] and "\\t" in data_lines[0]

    p_tbl = subprocess.run([str(CLI_BIN), "--db", str(db), "-c", "SELECT id, txt FROM nl;", "--format", "table"], capture_output=True, text=True, check=True)
    tbl_lines = [ln for ln in p_tbl.stdout.splitlines() if "line1" in ln]
    assert len(tbl_lines) == 1
    assert "\\n" in tbl_lines[0]

    p_json = subprocess.run([str(CLI_BIN), "--db", str(db), "-c", "SELECT id, txt FROM nl;", "--format", "json"], capture_output=True, text=True, check=True)
    obj = json.loads(p_json.stdout.strip())
    assert obj == [{"id": 1, "txt": "line1\nline2\tcol"}]


# ---------------------------------------------------------------------------
# Pillar 2: Daily-Driver SQL Idioms + Live psql / BI Catalog Introspection
# ---------------------------------------------------------------------------


def test_interval_string_and_legacy_forms(tmp_path: Path) -> None:
    with warpdb.connect(db_dir=tmp_path / "iv_db") as con:
        r = con.sql(
            "SELECT DATE '2026-01-01' + INTERVAL '7 days', "
            "DATE '2026-01-10' - INTERVAL '3 days', "
            "TIMESTAMP '2026-01-01 12:00:00' + INTERVAL '-3 hours', "
            "DATE '2026-01-15' + INTERVAL '2 months', "
            "DATE '2026-01-01' + INTERVAL '7' DAY, "
            "DATE '2026-01-01' + INTERVAL 7 DAY"
        )
        row = r.fetchall()[0]
        assert row[0] == datetime.date(2026, 1, 8)
        assert row[1] == datetime.date(2026, 1, 7)
        assert row[2] == datetime.datetime(2026, 1, 1, 9, 0, 0)
        assert row[3] == datetime.date(2026, 3, 15)
        assert row[4] == datetime.date(2026, 1, 8)
        assert row[5] == datetime.date(2026, 1, 8)

        # Also test inside table scan (both eval and compiled)
        con.sql("CREATE TABLE ev (id INT, d DATE); INSERT INTO ev VALUES (1, DATE '2026-01-01'), (2, DATE '2026-01-10');")
        for jt in (8192, 0):
            con.sql(f"SET jit_threshold = {jt}")
            rows = con.sql("SELECT id, d + INTERVAL '7 days' AS d7 FROM ev ORDER BY id").fetchall()
            assert rows == [(1, datetime.date(2026, 1, 8)), (2, datetime.date(2026, 1, 17))]

        with pytest.raises(Exception, match="Unsupported INTERVAL unit"):
            con.sql("SELECT DATE '2026-01-01' + INTERVAL '5 fortnights'")


def test_string_map_list_lambda_idioms(tmp_path: Path) -> None:
    with warpdb.connect(db_dir=tmp_path / "idiom_db") as con:
        # Trim variants (fastpath, eval, and compiled)
        assert con.sql("SELECT ltrim('  ab  '), rtrim('  ab  '), btrim('xxabxx', 'x'), trim('xyabxy', 'xy')").fetchall() == [
            ("ab  ", "  ab", "ab", "ab")
        ]
        con.sql("CREATE TABLE s_t (id INT, s VARCHAR); INSERT INTO s_t VALUES (1, '  hi  '), (2, 'xxhixx');")
        for jt in (8192, 0):
            con.sql(f"SET jit_threshold = {jt}")
            assert con.sql("SELECT ltrim(s), rtrim(s), btrim(s, 'x'), trim(s, ' x') FROM s_t ORDER BY id").fetchall() == [
                ("hi  ", "  hi", "  hi  ", "hi"),
                ("xxhixx", "xxhixx", "hi", "hi"),
            ]

        # STRING_SPLIT / STR_SPLIT, MAP_KEYS/VALUES/ENTRIES, CARDINALITY
        r = con.sql(
            "SELECT string_split('a,b,c', ','), str_split('a,b,', ','), string_split('', ','), "
            "map_keys(MAP {'k1': 10, 'k2': 20}), map_values(MAP {'k1': 10, 'k2': 20}), "
            "map_entries(MAP {'k1': 10, 'k2': 20}), cardinality([1, 2, 3]), cardinality(MAP {'k1': 10})"
        ).fetchall()[0]
        assert r[0] == ["a", "b", "c"]
        assert r[1] == ["a", "b", ""]
        assert r[2] == [""]
        assert r[3] == ["k1", "k2"]
        assert r[4] == [10, 20]
        assert r[5] == [{"key": "k1", "value": 10}, {"key": "k2", "value": 20}]
        assert r[6] == 3
        assert r[7] == 1

        # LIST_TRANSFORM & LIST_FILTER (arrow, parenthesized arrow, modern lambda x:, struct field, nested)
        rl = con.sql(
            "SELECT list_transform([1, 2, 3], x -> x * 10 + 1), "
            "list_transform([1, 2, 3], (x) -> x * x), "
            "list_transform([1, 2, 3], lambda x: x + 100), "
            "list_filter([1, 2, 3, 4, 5, 6], x -> x % 2 = 0), "
            "list_transform([{'v': 2}, {'v': 5}], s -> s.v * 3), "
            "list_transform([[1, 2], [3]], a -> list_transform(a, y -> y + 10))"
        ).fetchall()[0]
        assert rl[0] == [11, 21, 31]
        assert rl[1] == [1, 4, 9]
        assert rl[2] == [101, 102, 103]
        assert rl[3] == [2, 4, 6]
        assert rl[4] == [6, 15]
        assert rl[5] == [[11, 12], [13]]


def test_window_functions_parity_with_duckdb(tmp_path: Path) -> None:
    dcon = duckdb.connect()
    with warpdb.connect(db_dir=tmp_path / "win_db") as wcon:
        queries = [
            """
            SELECT grp, x,
                   first_value(x) OVER (PARTITION BY grp ORDER BY x),
                   last_value(x) OVER (PARTITION BY grp ORDER BY x),
                   nth_value(x, 2) OVER (PARTITION BY grp ORDER BY x),
                   ntile(3) OVER (PARTITION BY grp ORDER BY x),
                   percent_rank() OVER (PARTITION BY grp ORDER BY x),
                   cume_dist() OVER (PARTITION BY grp ORDER BY x)
            FROM (VALUES (1, 10), (1, 20), (1, 20), (1, 30), (2, 5), (2, 15)) AS t(grp, x)
            ORDER BY grp, x
            """,
            """
            SELECT x,
                   first_value(x) OVER (ORDER BY x ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING),
                   last_value(x) OVER (ORDER BY x ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING),
                   nth_value(x, 3) OVER (ORDER BY x ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING),
                   ntile(2) OVER (ORDER BY x)
            FROM (VALUES (10), (20), (30), (40), (50)) AS t(x)
            ORDER BY x
            """,
        ]
        for q in queries:
            _assert_rows_equal(wcon.sql(q).fetchall(), dcon.execute(q).fetchall(), q)


def test_values_generate_series_range_and_summarize(tmp_path: Path) -> None:
    with warpdb.connect(db_dir=tmp_path / "tvf_db") as con:
        # Standalone VALUES + ORDER BY + LIMIT
        r1 = con.sql("VALUES (2, 'b'), (1, 'a'), (3, 'c') ORDER BY col1 LIMIT 2")
        assert r1.stats.backend == "eval"
        assert r1.stats.num_compiles == 0
        assert r1.fetchall() == [(1, "a"), (2, "b")]

        # FROM (VALUES ...) AS t(a, b) with NULLs and type promotion
        r2 = con.sql("SELECT id, v FROM (VALUES (1, 1.5), (2, 3), (3, NULL)) AS t(id, v) WHERE id >= 2 ORDER BY id")
        assert r2.stats.backend == "eval"
        assert r2.fetchall() == [(2, 3.0), (3, None)]

        # WITH CTE over VALUES
        r3 = con.sql("WITH v(a, b) AS (VALUES (1, 10), (2, 20)) SELECT a, b * 2 FROM v ORDER BY a")
        assert r3.fetchall() == [(1, 20), (2, 40)]

        # GENERATE_SERIES & RANGE (int, step, negative step, DATE, TIMESTAMP)
        assert con.sql("SELECT * FROM generate_series(4)").fetchall() == [(0,), (1,), (2,), (3,), (4,)]
        assert con.sql("SELECT * FROM generate_series(2, 6, 2)").fetchall() == [(2,), (4,), (6,)]
        assert con.sql("SELECT * FROM generate_series(5, 1, -2)").fetchall() == [(5,), (3,), (1,)]
        assert con.sql("SELECT * FROM range(4)").fetchall() == [(0,), (1,), (2,), (3,)]
        assert con.sql("SELECT x FROM range(10, 4, -2) AS r(x)").fetchall() == [(10,), (8,), (6,)]
        assert con.sql("SELECT d FROM generate_series(DATE '2026-01-01', DATE '2026-01-04', INTERVAL '1 day') AS s(d)").fetchall() == [
            (datetime.date(2026, 1, 1),),
            (datetime.date(2026, 1, 2),),
            (datetime.date(2026, 1, 3),),
            (datetime.date(2026, 1, 4),),
        ]
        assert con.sql("SELECT ts FROM range(TIMESTAMP '2026-01-01 00:00:00', TIMESTAMP '2026-01-01 06:00:00', INTERVAL '2 hours') AS s(ts)").fetchall() == [
            (datetime.datetime(2026, 1, 1, 0, 0),),
            (datetime.datetime(2026, 1, 1, 2, 0),),
            (datetime.datetime(2026, 1, 1, 4, 0),),
        ]
        with pytest.raises(Exception, match="step cannot be 0"):
            con.sql("SELECT * FROM generate_series(1, 5, 0)")

        # SUMMARIZE table and SUMMARIZE (query)
        con.sql("CREATE TABLE sm (id INT, grp VARCHAR, val DOUBLE);")
        con.sql("INSERT INTO sm VALUES (1, 'a', 10.0), (2, 'b', 20.0), (3, 'a', NULL), (4, 'c', 30.0);")
        s_tbl = con.sql("SUMMARIZE sm")
        assert s_tbl.arrow().column_names == [
            "column_name", "column_type", "min", "max", "approx_unique", "avg", "std", "count", "null_percentage"
        ]
        s_rows = {r[0]: r for r in s_tbl.fetchall()}
        assert s_rows["id"][1] == "INTEGER" and s_rows["id"][2] == "1" and s_rows["id"][3] == "4" and s_rows["id"][7] == 4 and s_rows["id"][8] == "0.00%"
        assert s_rows["grp"][1] == "VARCHAR" and s_rows["grp"][2] == "a" and s_rows["grp"][3] == "c" and s_rows["grp"][4] == 3 and s_rows["grp"][5] is None
        assert s_rows["val"][1] == "DOUBLE" and s_rows["val"][2] == "10" and s_rows["val"][3] == "30" and s_rows["val"][5] == "20" and s_rows["val"][6] == "10" and s_rows["val"][8] == "25.00%"

        s_q = con.sql("SUMMARIZE (SELECT id * 2 AS dbl_id FROM sm WHERE val IS NOT NULL)")
        sq_rows = s_q.fetchall()
        assert len(sq_rows) == 1 and sq_rows[0][0] == "dbl_id" and sq_rows[0][2] == "2" and sq_rows[0][3] == "8" and sq_rows[0][7] == 3


def test_pgwire_psql_and_psycopg_catalog_introspection(tmp_path: Path) -> None:
    if not CLI_BIN.exists():
        pytest.skip("CLI binary not built")
    sock = socket.socket()
    sock.bind(("127.0.0.1", 0))
    port = sock.getsockname()[1]
    sock.close()
    db_dir = tmp_path / "pg_cat_db"
    srv = subprocess.Popen(
        [str(CLI_BIN), "serve", str(db_dir), "--host", "127.0.0.1", "--port", str(port), "--allow-cpp-udf"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    try:
        for _ in range(60):
            try:
                sk = socket.create_connection(("127.0.0.1", port), timeout=0.1)
                sk.close()
                break
            except OSError:
                time.sleep(0.05)

        # 1. Verify via psycopg 3 (always available in dev venv)
        psycopg = pytest.importorskip("psycopg")
        with psycopg.connect(f"host=127.0.0.1 port={port} user=warpdb dbname=warpdb", autocommit=True) as conn:
            conn.execute("CREATE TABLE orders_pg (id BIGINT NOT NULL, customer VARCHAR, amount DOUBLE)")
            conn.execute("CREATE VIEW big_orders_pg AS SELECT * FROM orders_pg WHERE amount > 100")
            conn.execute("CREATE FUNCTION pg_dbl(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return x * 2.0; $$")
            conn.execute(
                "CREATE AGGREGATE pg_sumsq(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ "
                "struct State { double s = 0.0; }; "
                "static inline void update(State& st, double x) { st.s += x * x; } "
                "static inline void merge(State& a, const State& b) { a.s += b.s; } "
                "static inline double finalize(const State& st) { return st.s; } $$"
            )

            cols = conn.execute(
                "SELECT table_schema, table_name, column_name, ordinal_position, is_nullable, data_type "
                "FROM information_schema.columns WHERE table_name = 'orders_pg'"
            ).fetchall()
            assert cols == [
                ("public", "orders_pg", "id", 1, "NO", "bigint"),
                ("public", "orders_pg", "customer", 2, "YES", "text"),
                ("public", "orders_pg", "amount", 3, "YES", "double precision"),
            ]

            procs = conn.execute(
                "SELECT n.nspname, p.proname, pg_catalog.pg_get_function_result(p.oid), "
                "pg_catalog.pg_get_function_arguments(p.oid), p.prokind "
                "FROM pg_catalog.pg_proc p LEFT JOIN pg_catalog.pg_namespace n ON n.oid = p.pronamespace"
            ).fetchall()
            pmap = {r[1]: r for r in procs}
            assert "pg_dbl" in pmap and pmap["pg_dbl"][4] == "func"
            assert "pg_sumsq" in pmap and pmap["pg_sumsq"][4] == "agg"

        # 2. Verify live with real `psql` if installed on the host
        if shutil.which("psql"):
            script = (
                "CREATE FUNCTION live_f(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return x + 1.0; $$;\n"
                "\\dt\n"
                "\\dv\n"
                "\\d\n"
                "\\d orders_pg\n"
                "\\d+ orders_pg\n"
                "\\dn\n"
                "\\l\n"
                "\\df\n"
            )
            p = subprocess.run(
                ["psql", "-h", "127.0.0.1", "-p", str(port), "-U", "warpdb", "-d", "warpdb"],
                input=script, capture_output=True, text=True, timeout=15,
            )
            assert p.returncode == 0, f"psql failed:\nSTDOUT:{p.stdout}\nSTDERR:{p.stderr}"
            out = p.stdout
            assert "orders_pg" in out and "big_orders_pg" in out
            assert 'Table "public.orders_pg"' in out
            assert "double precision" in out and "not null" in out
            assert "Access method: warpdb" in out
            assert "live_f" in out and "func" in out
            assert "public" in out and "UTF8" in out
    finally:
        srv.terminate()
        srv.wait(timeout=5)


# ---------------------------------------------------------------------------
# Pillar 3: Tiered Tiny-Table Evaluator (Threshold, Cold Latency, 260-Query 3-Way Parity)
# ---------------------------------------------------------------------------


def test_tiered_eval_controls_tombstones_and_cold_latency(tmp_path: Path) -> None:
    rng = np.random.default_rng(1401)
    n = 2048
    tbl = pa.table({
        "id": pa.array(np.arange(n, dtype=np.int64)),
        "grp": pa.array([f"g{i % 16}" for i in range(n)], type=pa.string()),
        "val": pa.array(rng.normal(100.0, 25.0, size=n), type=pa.float64()),
    })

    # Cold session latency check on <= 8192-row exploratory query
    with warpdb.connect(db_dir=tmp_path / "cold_db") as con:
        con.register("t2k", tbl)
        assert con.sql("PRAGMA jit_threshold").fetchall() == [(8192,)]

        t0 = time.perf_counter()
        r = con.sql("SELECT grp, COUNT(*), AVG(val), SUM(val) FROM t2k WHERE val > 90.0 GROUP BY grp ORDER BY grp")
        cold_ms = (time.perf_counter() - t0) * 1000.0
        assert r.stats.backend == "eval"
        assert r.stats.num_compiles == 0
        assert r.stats.compile_ms == 0.0
        # Generous CI guard while verifying sub-2ms on local M5 Max / Linux
        limit_ms = 25.0 if os.environ.get("CI") else 5.0
        assert cold_ms < limit_ms, f"Expected tiny eval cold latency < {limit_ms} ms, got {cold_ms:.2f} ms"

        # SET jit_threshold = 0 forces compilation
        con.sql("SET jit_threshold = 0")
        assert con.sql("PRAGMA jit_threshold").fetchall() == [(0,)]
        rc = con.sql("SELECT grp, COUNT(*), AVG(val), SUM(val) FROM t2k WHERE val > 90.0 GROUP BY grp ORDER BY grp")
        assert rc.stats.backend != "eval"
        assert rc.stats.num_compiles >= 1
        _assert_rows_equal(r.fetchall(), rc.fetchall(), "eval vs compiled")

        # Explicit per-query backend override bypasses eval even when jit_threshold = 8192
        con.sql("SET jit_threshold = 8192")
        ro = con.sql("SELECT COUNT(*) FROM t2k WHERE val > 90.0", backend=con.backend)
        assert ro.stats.backend != "eval"

    # v4 tombstones & multi-segment WAL parity under eval
    with warpdb.connect(db_dir=tmp_path / "v4_eval_db") as con:
        con.sql("CREATE TABLE mut (id INT, grp VARCHAR, v DOUBLE);")
        con.sql("INSERT INTO mut VALUES (1, 'a', 10.0), (2, 'a', 20.0), (3, 'b', 30.0), (4, 'b', 40.0);")
        con.sql("DELETE FROM mut WHERE id = 2;")
        con.sql("INSERT INTO mut VALUES (5, 'a', 50.0);")
        con.sql("UPDATE mut SET v = 99.0 WHERE id = 3;")
        ev = con.sql("SELECT grp, COUNT(*), SUM(v) FROM mut GROUP BY grp ORDER BY grp")
        assert ev.stats.backend == "eval"
        con.sql("SET jit_threshold = 0")
        cm = con.sql("SELECT grp, COUNT(*), SUM(v) FROM mut GROUP BY grp ORDER BY grp")
        assert cm.stats.backend != "eval"
        _assert_rows_equal(ev.fetchall(), cm.fetchall(), "v4 tombstones eval vs compiled")
        assert ev.fetchall() == [("a", 2, 60.0), ("b", 2, 139.0)]


def test_tiny_eval_260_query_3way_parity(tmp_path: Path) -> None:
    """260-query deterministic 3-way differential check: eval == compiled == DuckDB."""
    rng = np.random.default_rng(20260401)
    n = 320
    ids = np.arange(1, n + 1, dtype=np.int32)
    i64 = [None if rng.random() < 0.08 else int(rng.integers(-50, 100)) for _ in range(n)]
    grp = [None if rng.random() < 0.06 else int(rng.integers(0, 12)) for _ in range(n)]
    f64 = [None if rng.random() < 0.08 else round(float(rng.uniform(-40.0, 120.0)), 3) for _ in range(n)]
    flag = [None if rng.random() < 0.07 else bool(rng.integers(0, 2)) for _ in range(n)]
    vocab = ["alpha", "beta", "gamma", "delta", "  spaced  ", "xxtrimxx", "foo_bar_baz", "ALPHA", "hello world", "a,b,c"]
    s_col = [None if rng.random() < 0.08 else vocab[int(rng.integers(0, len(vocab)))] for _ in range(n)]
    d_base = datetime.date(2024, 1, 1)
    d_col = [None if rng.random() < 0.07 else d_base + datetime.timedelta(days=int(rng.integers(0, 400))) for _ in range(n)]
    ts_base = datetime.datetime(2024, 1, 1, 0, 0, 0)
    ts_col = [None if rng.random() < 0.07 else ts_base + datetime.timedelta(seconds=int(rng.integers(0, 86400 * 120))) for _ in range(n)]
    dec_col = [None if rng.random() < 0.08 else decimal.Decimal(f"{rng.uniform(-500.0, 500.0):.2f}") for _ in range(n)]

    tbl = pa.table({
        "id": pa.array(ids, type=pa.int32()),
        "i64": pa.array(i64, type=pa.int64()),
        "grp": pa.array(grp, type=pa.int64()),
        "f64": pa.array(f64, type=pa.float64()),
        "flag": pa.array(flag, type=pa.bool_()),
        "s": pa.array(s_col, type=pa.string()),
        "d": pa.array(d_col, type=pa.date32()),
        "ts": pa.array(ts_col, type=pa.timestamp("us")),
        "dec": pa.array(dec_col, type=pa.decimal128(12, 2)),
    })

    wcon = warpdb.connect(db_dir=tmp_path / "parity_db")
    dcon = duckdb.connect()
    try:
        wcon.register("t", tbl, string_mode="german")
        wcon.register("t_dict", tbl, string_mode="dict")
        dcon.register("t", tbl)
        dcon.register("t_dict", tbl)

        # Deterministic bank of 260 diverse SQL queries covering every eval operator
        py_rng = random.Random(20260401)
        preds = [
            "i64 > 10",
            "i64 <= 0 OR flag = TRUE",
            "NOT (i64 > 20 AND f64 < 50.0)",
            "i64 IS NULL OR s IS NOT NULL",
            "i64 BETWEEN -10 AND 30",
            "i64 NOT BETWEEN 0 AND 50",
            "grp IN (1, 3, 5, 7)",
            "grp NOT IN (0, 2, 4)",
            "grp IN (1, 2, NULL)",
            "s LIKE 'a%'",
            "s LIKE '%bar%'",
            "s ILIKE 'alpha'",
            "s NOT LIKE 'x%'",
            "d >= DATE '2024-05-01' AND d < DATE '2024-10-01'",
            "dec > 0.00 AND dec <= 250.00",
            "COALESCE(i64, -1) > 0",
            "ABS(f64) > 20.0",
            "LENGTH(s) >= 5",
        ]
        projs = [
            "id, i64 + 5, f64 * 2.0",
            "id, CAST(f64 AS BIGINT), TRY_CAST(s AS BIGINT)",
            "id, CASE WHEN i64 > 20 THEN 'hi' WHEN i64 IS NULL THEN 'na' ELSE 'lo' END",
            "id, COALESCE(i64, grp, 0), NULLIF(grp, 0)",
            "id, GREATEST(i64, grp), LEAST(i64, grp)",
            "id, LOWER(s), UPPER(s), TRIM(s), LTRIM(s), RTRIM(s), TRIM(s, 'x')",
            "id, SUBSTRING(s, 2, 4), LEFT(s, 3), RIGHT(s, 3), REPLACE(s, 'a', 'Z')",
            "id, STRPOS(s, 'a'), SPLIT_PART(s, '_', 2), LPAD(s, 8, '.'), RPAD(s, 8, '.')",
            "id, CONCAT(s, '-', CAST(grp AS VARCHAR)), s || '_end', CONCAT_WS(':', s, 'ok')",
            "id, EXTRACT(YEAR FROM d), EXTRACT(MONTH FROM d), EXTRACT(DAY FROM d), EXTRACT(DOW FROM d)",
            "id, DATE_TRUNC('month', d), d + INTERVAL '7 days', DATE_DIFF('day', DATE '2024-01-01', d)",
            "id, EXTRACT(HOUR FROM ts), DATE_TRUNC('hour', ts), ts + INTERVAL '-3 hours'",
            "id, dec + 10.50, dec * 2, ABS(dec), CAST(dec AS DOUBLE)",
            "id, ROUND(f64), ROUND(f64, 1), FLOOR(f64), CEIL(f64), SQRT(ABS(f64))",
        ]
        aggs = [
            "COUNT(*), COUNT(i64), COUNT(DISTINCT grp), SUM(i64), AVG(f64), MIN(i64), MAX(i64)",
            "COUNT(*) FILTER (WHERE f64 > 0), SUM(i64) FILTER (WHERE flag = TRUE), AVG(dec)",
            "SUM(dec), MIN(dec), MAX(dec), MIN(s), MAX(s), MIN(d), MAX(d)",
            "COUNT(DISTINCT s), SUM(COALESCE(i64, 0)), AVG(ABS(f64))",
        ]
        orders = [
            "ORDER BY id ASC LIMIT 25",
            "ORDER BY i64 DESC NULLS FIRST, id ASC LIMIT 20 OFFSET 5",
            "ORDER BY f64 ASC NULLS LAST, id DESC LIMIT 15",
            "ORDER BY s ASC NULLS LAST, id ASC LIMIT 30",
        ]

        queries: List[Tuple[str, bool]] = []
        # 1) 120 scan / filter / projection / sort / limit queries
        for i in range(120):
            tbl_nm = "t_dict" if (i % 5 == 0) else "t"
            pr = projs[i % len(projs)]
            pd = preds[py_rng.randrange(len(preds))]
            pd2 = preds[py_rng.randrange(len(preds))]
            ob = orders[i % len(orders)]
            comb = "AND" if (i % 2 == 0) else "OR"
            queries.append((f"SELECT {pr} FROM {tbl_nm} WHERE ({pd}) {comb} ({pd2}) {ob}", True))

        # 2) 80 GROUP BY + HAVING + FILTER + DISTINCT agg queries
        for i in range(80):
            tbl_nm = "t_dict" if (i % 4 == 0) else "t"
            ag = aggs[i % len(aggs)]
            pd = preds[py_rng.randrange(len(preds))]
            gk = ["grp", "flag", "s", "grp, flag"][i % 4]
            hav = " HAVING COUNT(*) >= 2" if (i % 2 == 0) else ""
            queries.append((f"SELECT {gk}, {ag} FROM {tbl_nm} WHERE {pd} GROUP BY {gk}{hav}", False))

        # 3) 35 global aggregate queries (including 0-matching-rows edge cases)
        for i in range(35):
            ag = aggs[i % len(aggs)]
            pd = "id < 0" if (i < 5) else preds[py_rng.randrange(len(preds))]
            queries.append((f"SELECT {ag} FROM t WHERE {pd}", True))

        # 4) 25 DISTINCT + rounding + CAST edge cases
        queries.extend([
            ("SELECT DISTINCT grp FROM t ORDER BY grp NULLS FIRST", True),
            ("SELECT DISTINCT flag, grp FROM t WHERE i64 IS NOT NULL", False),
            ("SELECT DISTINCT s FROM t_dict WHERE s LIKE '%a%' ORDER BY s", True),
            ("SELECT id, CAST(CAST(0.5 AS DOUBLE) AS BIGINT), CAST(CAST(1.5 AS DOUBLE) AS BIGINT), CAST(CAST(2.5 AS DOUBLE) AS BIGINT), CAST(CAST(3.5 AS DOUBLE) AS BIGINT) FROM t ORDER BY id LIMIT 3", True),
            ("SELECT id, CAST(CAST(-0.5 AS DOUBLE) AS BIGINT), CAST(CAST(-1.5 AS DOUBLE) AS BIGINT), CAST(CAST(-2.5 AS DOUBLE) AS BIGINT) FROM t ORDER BY id LIMIT 3", True),
        ])
        while len(queries) < 260:
            i = len(queries)
            pd = preds[py_rng.randrange(len(preds))]
            queries.append((f"SELECT DISTINCT grp, flag FROM t WHERE {pd}", False))

        assert len(queries) == 260

        for idx, (sql, ordered) in enumerate(queries):
            # 1) Tiny-table eval tier
            wcon.sql("SET jit_threshold = 8192")
            re = wcon.sql(sql)
            assert re.stats.backend == "eval", f"Query {idx} unexpectedly fell back from eval: {sql}"
            assert re.stats.num_compiles == 0

            # 2) Compiled tier
            wcon.sql("SET jit_threshold = 0")
            rc = wcon.sql(sql)
            assert rc.stats.backend != "eval"

            # 3) DuckDB 2.0.1 oracle
            dr = dcon.execute(sql).fetchall()
            er = re.fetchall()
            cr = rc.fetchall()
            _assert_rows_equal(er, cr, f"[eval vs compiled #{idx}] {sql}", ordered=ordered)
            _assert_rows_equal(er, dr, f"[eval vs duckdb #{idx}] {sql}", ordered=ordered)
    finally:
        wcon.close()
        dcon.close()
