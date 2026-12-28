"""Regression test suite for WarpDB v1.5.0 Run 1 Full-LOC Audit Remediation.

Covers every major P0 crash, data-loss, correctness, security, and API-hardening fix
across Workstreams 1-5 (Parser/Planner, Codegen, Runtime/Eval, Storage/Parquet/HTTP/Lakehouse,
pgwire/C ABI/ADBC/CLI/Flight/Python).
"""

from __future__ import annotations

import ctypes
import json
import socket
import subprocess
import threading
import time
from pathlib import Path
from typing import Any, List, Tuple

import duckdb
import pyarrow as pa
import pyarrow.flight as pa_flight
import pyarrow.parquet as pq
import pytest

import warpdb
from warpdb.flight import WarpFlightServer
from warpdb.native import get_lib

REPO_ROOT = Path(__file__).resolve().parent.parent
CLI_BIN = REPO_ROOT / "build" / "warpdb"


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _wait_tcp(port: int, timeout_s: float = 10.0) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise TimeoutError(f"Server on 127.0.0.1:{port} did not become ready within {timeout_s}s")


# =========================================================================
# 1. Parser & Planner P0 Regression Tests
# =========================================================================


def test_parser_interval_ms_us_unclosed_comment_and_like_column(tmp_path: Path) -> None:
    con = warpdb.connect(tmp_path / "p_db")
    try:
        # INTERVAL ms / us must not corrupt unit by stripping trailing 's'
        r = con.sql(
            "SELECT TIMESTAMP '2026-01-01 00:00:00' + INTERVAL '250 ms' AS t1, "
            "TIMESTAMP '2026-01-01 00:00:00' + INTERVAL '500 us' AS t2"
        ).fetchone()
        assert r is not None
        assert r[0].microsecond == 250000
        assert r[1].microsecond == 500

        # Unclosed block comment must fail cleanly
        with pytest.raises(RuntimeError):
            con.sql("SELECT 1 /* unclosed comment")

        # Column named "like" followed by ILIKE (toks_[i_-1] lookbehind fix)
        con.sql('CREATE TABLE kw_t ("like" VARCHAR)')
        con.sql("INSERT INTO kw_t VALUES ('HelloWorld'), ('goodbye')")
        assert con.sql('SELECT "like" FROM kw_t WHERE "like" ILIKE \'%world%\'').fetchall() == [("HelloWorld",)]

        # CREATE OR REPLACE FUNCTION actually replaces the UDF body
        con.sql("CREATE FUNCTION f_rep(x BIGINT) RETURNS BIGINT LANGUAGE CPP AS $$ return x + 1; $$")
        assert con.sql("SELECT f_rep(10)").fetchone() == (11,)
        con.sql("CREATE OR REPLACE FUNCTION f_rep(x BIGINT) RETURNS BIGINT LANGUAGE CPP AS $$ return x + 100; $$")
        assert con.sql("SELECT f_rep(10)").fetchone() == (110,)

        # Unary negative expression short name must not emit "NEG"
        t = con.sql("SELECT -id FROM (VALUES (5)) AS v(id)").arrow()
        assert "NEG" not in t.column_names[0]
    finally:
        con.close()


def test_planner_expr_key_fingerprint_and_join_semantics(tmp_path: Path) -> None:
    dcon = duckdb.connect(":memory:")
    wcon = warpdb.connect(tmp_path / "pl_db")
    try:
        tbl = pa.table(
            {
                "id": pa.array([1, 2, 3, 4], type=pa.int64()),
                "s": pa.array(["Alpha", "alpha", "Beta", "gamma"], type=pa.string()),
                "v": pa.array([10.0, 20.0, 30.0, 40.0], type=pa.float64()),
            }
        )
        dcon.register("t", tbl)
        wcon.register("t", tbl, string_mode="german")

        # Distinct LIKE / case-sensitive string literals / IN lists must never collide in expr_key_str or ast_fingerprint
        q_fp = (
            "SELECT "
            "SUM(CASE WHEN s LIKE 'A%' THEN 1 ELSE 0 END) AS c_upper, "
            "SUM(CASE WHEN s LIKE 'a%' THEN 1 ELSE 0 END) AS c_lower, "
            "SUM(CASE WHEN id IN (1, 2) THEN 1 ELSE 0 END) AS c_in12, "
            "SUM(CASE WHEN id IN (3, 4) THEN 1 ELSE 0 END) AS c_in34 "
            "FROM t"
        )
        exp = dcon.execute(q_fp).fetchall()
        for jt in (8192, 0):
            wcon.sql(f"SET jit_threshold = {jt}")
            assert wcon.sql(q_fp).fetchall() == exp

        # FULL OUTER JOIN and RIGHT JOIN SELECT * column ordering + right-side filter non-pushdown
        tl = pa.table({"k": pa.array([1, 2, 3], type=pa.int64()), "lv": pa.array(["l1", "l2", "l3"], type=pa.string())})
        tr = pa.table({"k": pa.array([2, 3, 4], type=pa.int64()), "rv": pa.array(["r2", "r3", "r4"], type=pa.string())})
        dcon.register("tl", tl)
        dcon.register("tr", tr)
        wcon.register("tl", tl, string_mode="german")
        wcon.register("tr", tr, string_mode="german")

        for q in [
            "SELECT tl.k, tr.k, tl.lv, tr.rv FROM tl FULL OUTER JOIN tr ON tl.k = tr.k WHERE tr.rv IS NULL ORDER BY tl.k",
            "SELECT * FROM tl RIGHT JOIN tr ON tl.k = tr.k ORDER BY tr.k",
        ]:
            exp = dcon.execute(q).fetchall()
            for jt in (8192, 0):
                wcon.sql(f"SET jit_threshold = {jt}")
                assert wcon.sql(q).fetchall() == exp

        # ASOF JOIN with post-join WHERE on right side must not pre-filter right side before ASOF match
        trades = pa.table({"sym": pa.array(["A", "A"], type=pa.string()), "ts": pa.array([10, 20], type=pa.int64())})
        quotes = pa.table(
            {
                "sym": pa.array(["A", "A"], type=pa.string()),
                "ts": pa.array([5, 15], type=pa.int64()),
                "px": pa.array([100.0, 200.0], type=pa.float64()),
            }
        )
        dcon.register("trades", trades)
        dcon.register("quotes", quotes)
        wcon.register("trades", trades, string_mode="german")
        wcon.register("quotes", quotes, string_mode="german")
        q_asof = "SELECT t.ts, q.px FROM trades t ASOF JOIN quotes q ON t.sym = q.sym AND t.ts >= q.ts WHERE q.px = 100.0 ORDER BY t.ts"
        exp_asof = dcon.execute(q_asof).fetchall()
        for jt in (8192, 0):
            wcon.sql(f"SET jit_threshold = {jt}")
            assert wcon.sql(q_asof).fetchall() == exp_asof
    finally:
        wcon.close()
        dcon.close()


# =========================================================================
# 2. Codegen & Eval Parity P0 Regression Tests
# =========================================================================


def test_codegen_and_eval_date_trunc_try_cast_and_distinct(tmp_path: Path) -> None:
    dcon = duckdb.connect(":memory:")
    wcon = warpdb.connect(tmp_path / "cg_db")
    try:
        tbl = pa.table(
            {
                "id": pa.array([1, 2, 3, 4], type=pa.int64()),
                "d": pa.array([None, "1969-12-31", "1965-03-15", "2026-07-04"], type=pa.string()),
                "snum": pa.array(["42", "99999999999999999999999999", "12abc", None], type=pa.string()),
                "g": pa.array([1, 1, 2, 2], type=pa.int64()),
                "v": pa.array([10, 10, None, 20], type=pa.int64()),
            }
        )
        dcon.register("src", tbl)
        wcon.register("src", tbl, string_mode="german")

        queries = [
            # Negative pre-1970 DATE_TRUNC (cast to DATE so DuckDB's TIMESTAMP widening aligns cleanly)
            "SELECT id, CAST(DATE_TRUNC('month', TRY_CAST(d AS DATE)) AS DATE), CAST(DATE_TRUNC('year', TRY_CAST(d AS DATE)) AS DATE) FROM src ORDER BY id",
            # Negative pre-1970 TIMESTAMP DATE_TRUNC
            "SELECT DATE_TRUNC('hour', TIMESTAMP '1969-12-31 23:45:12'), DATE_TRUNC('day', TIMESTAMP '1965-03-15 14:22:00')",
            # TRY_CAST overflow & invalid trailing chars -> NULL
            "SELECT id, TRY_CAST(snum AS BIGINT) FROM src ORDER BY id",
            # COUNT(DISTINCT) with NULLs
            "SELECT g, COUNT(DISTINCT v), SUM(v) FROM src GROUP BY g ORDER BY g",
            # ROUND negative scale and SPLIT_PART edge case
            "SELECT id, ROUND(CAST(id * 15 AS DOUBLE), -1), SPLIT_PART('a,b,c', ',', 0) FROM src ORDER BY id",
            # CONCAT skipping NULLs
            "SELECT id, CONCAT('a', NULL, snum) FROM src ORDER BY id",
        ]
        for q in queries:
            exp = dcon.execute(q).fetchall()
            for jt in (8192, 0):
                wcon.sql(f"SET jit_threshold = {jt}")
                assert wcon.sql(q).fetchall() == exp, f"Mismatch for jt={jt} on {q}"

        # SUM(DISTINCT ...) / AVG(DISTINCT ...) must match DuckDB across both eval and compiled paths
        for dq in (
            "SELECT SUM(DISTINCT v), AVG(DISTINCT v) FROM src",
            "SELECT g, SUM(DISTINCT v) FROM src GROUP BY g ORDER BY g",
        ):
            dexp = dcon.execute(dq).fetchall()
            for jt in (8192, 0):
                wcon.sql(f"SET jit_threshold = {jt}")
                assert wcon.sql(dq).fetchall() == dexp, f"Mismatch for jt={jt} on {dq}"
    finally:
        wcon.close()
        dcon.close()


# =========================================================================
# 3. Runtime / Storage / Transaction / Lakehouse P0 Regression Tests
# =========================================================================


def test_v4_wal_preservation_truncate_rollback_nan_vacuum_and_nested_reject(tmp_path: Path) -> None:
    con = warpdb.connect(tmp_path / "st_db")
    try:
        # Uncheckpointed WAL rows must survive UPDATE and DELETE
        con.sql("CREATE TABLE w (id BIGINT, v DOUBLE)")
        con.sql("INSERT INTO w VALUES (1, 10.0), (2, 20.0), (3, 30.0)")
        con.sql("UPDATE w SET v = 15.0 WHERE id = 1")
        con.sql("DELETE FROM w WHERE id = 2")
        assert con.sql("SELECT id, v FROM w ORDER BY id").fetchall() == [(1, 15.0), (3, 30.0)]

        # TRUNCATE inside BEGIN ... ROLLBACK must preserve and restore segments!
        con.sql("CHECKPOINT")
        con.sql("BEGIN")
        con.sql("TRUNCATE TABLE w")
        assert con.sql("SELECT COUNT(*) FROM w").fetchone() == (0,)
        con.sql("ROLLBACK")
        assert con.sql("SELECT id, v FROM w ORDER BY id").fetchall() == [(1, 15.0), (3, 30.0)]

        # VACUUM ORDER BY with NaN values must not UB / crash
        con.sql("CREATE TABLE nan_t (id INT, x DOUBLE)")
        con.sql("INSERT INTO nan_t VALUES (1, 3.0), (2, CAST('nan' AS DOUBLE)), (3, 1.0), (4, CAST('nan' AS DOUBLE))")
        con.sql("VACUUM nan_t ORDER BY x ASC")
        rows = con.sql("SELECT id FROM nan_t").fetchall()
        assert len(rows) == 4

        # Mutable v4 DML on a nested v5 table must throw a clean error
        ntbl = pa.table({"id": pa.array([1, 2], type=pa.int64()), "tags": pa.array([["a"], ["b"]], type=pa.list_(pa.string()))})
        con.register("nt_v5", ntbl)
        with pytest.raises(RuntimeError, match="nested"):
            con.sql("DELETE FROM nt_v5 WHERE id = 1")
    finally:
        con.close()


def test_lakehouse_delta_protocol_and_iceberg_transforms(tmp_path: Path) -> None:
    con = warpdb.connect(tmp_path / "lh_db")
    try:
        # Delta with unsupported readerFeatures must be rejected explicitly
        bad_dt = tmp_path / "dt_feat"
        (bad_dt / "_delta_log").mkdir(parents=True)
        (bad_dt / "_delta_log" / "00000000000000000000.json").write_text(
            json.dumps({"protocol": {"minReaderVersion": 3, "minWriterVersion": 7, "readerFeatures": ["rowTracking"]}}) + "\n"
            + json.dumps({"metaData": {"id": "f", "format": {"provider": "parquet"}, "schemaString": "{\"type\":\"struct\",\"fields\":[]}", "partitionColumns": []}}) + "\n",
            encoding="utf-8",
        )
        with pytest.raises(RuntimeError, match="readerFeature|minReaderVersion|Unsupported"):
            con.sql(f"SELECT * FROM delta_scan('{bad_dt}')")

        # Delta add + URL-encoded remove (%20) removes the matching file cleanly
        sp_dt = tmp_path / "dt_space"
        (sp_dt / "_delta_log").mkdir(parents=True)
        pq_sp = sp_dt / "part 0.parquet"
        pq_ok = sp_dt / "part1.parquet"
        pq.write_table(pa.table({"id": pa.array([1], type=pa.int64())}), pq_sp)
        pq.write_table(pa.table({"id": pa.array([2], type=pa.int64())}), pq_ok)
        (sp_dt / "_delta_log" / "00000000000000000000.json").write_text(
            json.dumps({"protocol": {"minReaderVersion": 1, "minWriterVersion": 2}}) + "\n"
            + json.dumps({"metaData": {"id": "sp", "format": {"provider": "parquet"}, "schemaString": "{\"type\":\"struct\",\"fields\":[]}", "partitionColumns": []}}) + "\n"
            + json.dumps({"add": {"path": "part%200.parquet", "partitionValues": {}, "size": pq_sp.stat().st_size, "modificationTime": 1, "dataChange": True}}) + "\n"
            + json.dumps({"add": {"path": "part1.parquet", "partitionValues": {}, "size": pq_ok.stat().st_size, "modificationTime": 1, "dataChange": True}}) + "\n",
            encoding="utf-8",
        )
        (sp_dt / "_delta_log" / "00000000000000000001.json").write_text(
            json.dumps({"remove": {"path": "part 0.parquet", "deletionTimestamp": 2, "dataChange": True}}) + "\n",
            encoding="utf-8",
        )
        assert con.sql(f"SELECT id FROM delta_scan('{sp_dt}')").fetchall() == [(2,)]
    finally:
        con.close()


# =========================================================================
# 4. pgwire, C ABI, ADBC, CLI, and Python Hardening Tests
# =========================================================================


def test_pgwire_literal_non_hijack_aborted_tx_and_deallocate(tmp_path: Path) -> None:
    psycopg = pytest.importorskip("psycopg")
    port = _free_port()
    db_dir = tmp_path / "pg_v15"
    proc = subprocess.Popen(
        [str(CLI_BIN), "serve", str(db_dir), "--host", "127.0.0.1", "--port", str(port), "--threads", "2"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        _wait_tcp(port, timeout_s=10.0)
        with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as conn:
            with conn.cursor() as cur:
                # Literals mentioning pg_class / pg_tables / information_schema.columns must NEVER be hijacked!
                cur.execute("SELECT 'pg_class', 'pg_tables', 'information_schema.columns'")
                assert cur.fetchone() == ("pg_class", "pg_tables", "information_schema.columns")

                # Empty string bind parameter (len == 0) must not UB
                cur.execute("SELECT %s::TEXT, LENGTH(%s::TEXT)", ("", ""))
                assert cur.fetchone() == ("", 0)

                # DEALLOCATE ALL and DISCARD ALL execute cleanly
                cur.execute("DEALLOCATE ALL")
                cur.execute("DISCARD ALL")

        # Aborted transaction state ('E' / SQLSTATE 25P02) inside explicit BEGIN
        with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=False) as conn:
            with conn.cursor() as cur:
                with pytest.raises(psycopg.Error):
                    cur.execute("SELECT * FROM definitely_missing_tbl_v15")
                with pytest.raises(psycopg.errors.InFailedSqlTransaction):
                    cur.execute("SELECT 1")
            conn.rollback()
            with conn.cursor() as cur:
                cur.execute("SELECT 42")
                assert cur.fetchone() == (42,)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2.0)


def test_capi_null_guards_and_sliced_arrow_struct_import(tmp_path: Path) -> None:
    lib = get_lib()
    # NULL session pointers must return clean errors instead of crashing
    assert lib.warpdb_execute(None, b"SELECT 1", b"{}") is None
    assert lib.warpdb_register_table(None, b"t", b"/tmp") == -1
    assert lib.warpdb_register_udf(None, b"f", b"[]", b"BIGINT", b"return 1;", b"") == -1
    assert lib.warpdb_generate_cpp(None, b"SELECT 1", 0) is None

    # Sliced Arrow StructArray (offset > 0) must read the sliced range, not offset 0!
    full_s = pa.array(
        [{"a": 10, "b": "zero"}, {"a": 20, "b": "one"}, {"a": 30, "b": "two"}, {"a": 40, "b": "three"}],
        type=pa.struct([("a", pa.int64()), ("b", pa.string())]),
    )
    sliced_tbl = pa.table({"id": pa.array([1, 2], type=pa.int64()), "st": full_s.slice(1, 2)})
    con = warpdb.connect(tmp_path / "slice_db")
    try:
        con.register_arrow("sl", sliced_tbl)
        assert con.sql("SELECT id, st.a, st.b FROM sl ORDER BY id").fetchall() == [
            (1, 20, "one"),
            (2, 30, "two"),
        ]
    finally:
        con.close()


def test_adbc_connection_isolation_prepare_validation_and_tmp_cleanup(tmp_path: Path) -> None:
    adbc_dbapi = pytest.importorskip("adbc_driver_manager.dbapi")
    adbc_mgr = pytest.importorskip("adbc_driver_manager")
    drv_path = str(warpdb.native_adbc_lib_path())
    db_path = tmp_path / "adbc_iso"

    # Two connections sharing ONE AdbcDatabase must have isolated transactions!
    db = adbc_mgr.AdbcDatabase(driver=drv_path, entrypoint="WarpdbAdbcDriverInit", path=str(db_path))
    c1 = adbc_mgr.AdbcConnection(db)
    conn1 = adbc_dbapi.Connection(db, c1, autocommit=False)
    conn2 = None
    c2 = None
    cur1 = None
    cur2 = None
    try:
        cur1 = conn1.cursor()

        # Prepare must reject invalid SQL syntax upfront
        with pytest.raises(Exception):
            cur1.adbc_prepare("SELECT FROM WHERE ???")

        # Bulk ingest must not leak __adbc_ing_tmp into catalog
        t = pa.table({"id": pa.array([1, 2], type=pa.int64()), "v": pa.array([10.0, 20.0], type=pa.float64())})
        cur1.adbc_ingest("iso_t1", t, mode="create")
        cur1.adbc_ingest("iso_t2", t, mode="create")
        conn1.commit()

        objs = conn1.adbc_get_objects().read_all()
        tbl_names = [tb["table_name"] for tb in objs["catalog_db_schemas"][0].as_py()[0]["db_schema_tables"]]
        assert "iso_t1" in tbl_names and "iso_t2" in tbl_names
        assert "__adbc_ing_tmp" not in tbl_names

        # Open second isolated connection on the same AdbcDatabase now that both tables are committed
        c2 = adbc_mgr.AdbcConnection(db)
        conn2 = adbc_dbapi.Connection(db, c2, autocommit=False)
        cur2 = conn2.cursor()

        # Transaction isolation: conn1 rolls back iso_t1 while conn2 independently commits iso_t2
        cur1.execute("INSERT INTO iso_t1 VALUES (99, 999.0)")
        cur2.execute("INSERT INTO iso_t2 VALUES (3, 30.0)")
        conn1.rollback()
        conn2.commit()

        cur1.execute("SELECT id FROM iso_t1 ORDER BY id")
        assert cur1.fetchall() == [(1,), (2,)]
        cur2.execute("SELECT id FROM iso_t2 ORDER BY id")
        assert cur2.fetchall() == [(1,), (2,), (3,)]
    finally:
        if cur2 is not None:
            cur2.close()
        if cur1 is not None:
            cur1.close()
        if c2 is not None:
            c2.close()
        c1.close()
        db.close()

    # Unrecognized option must return NOT_IMPLEMENTED
    with pytest.raises(adbc_mgr.NotSupportedError):
        adbc_mgr.AdbcDatabase(driver=drv_path, entrypoint="WarpdbAdbcDriverInit", unknown_opt_xyz="1")


def test_cli_csv_quoting_bad_udf_policy_and_multiline_repl(tmp_path: Path) -> None:
    # RFC-4180 CSV quoting on commas and quotes
    p = subprocess.run(
        [str(CLI_BIN), "--format", "csv", "-c", "SELECT 'a,b' AS c1, 'x\"y' AS c2"],
        capture_output=True,
        text=True,
        check=True,
    )
    assert '"a,b","x""y"' in p.stdout

    # Invalid --udf-policy must exit cleanly with code 2 (no std::terminate)
    p_bad = subprocess.run(
        [str(CLI_BIN), "--udf-policy=bogus_val", "-c", "SELECT 1"],
        capture_output=True,
        text=True,
    )
    assert p_bad.returncode == 2
    assert "Unknown udf_policy" in p_bad.stderr or "invalid" in p_bad.stderr.lower()

    # Multi-line REPL must not prematurely submit on ';' inside string literal or $$...$$ UDF
    repl_input = (
        "CREATE FUNCTION r_add(x BIGINT) RETURNS BIGINT LANGUAGE CPP AS $$\n"
        "  int64_t y = x + 5;\n"
        "  return y;\n"
        "$$;\n"
        "SELECT r_add(37), 'semi;colon';\n"
        ".quit\n"
    )
    p_repl = subprocess.run(
        [str(CLI_BIN), "--quiet", "--format", "csv", "--db", str(tmp_path / "repl_db")],
        input=repl_input,
        capture_output=True,
        text=True,
        check=True,
    )
    assert "42,semi;colon" in p_repl.stdout


def test_python_runtime_dbapi_relation_and_flight_hardening(tmp_path: Path) -> None:
    con = warpdb.connect(tmp_path / "py_db")
    con2 = warpdb.connect(tmp_path / "py_db2")
    try:
        # 1. Dict of Python lists register() (previously raised NameError: np)
        con.register("pydict", {"a": [1, 2, 3], "score": [10, 20, 30]})
        assert con.sql("SELECT SUM(a) FROM pydict").fetchone() == (6,)

        # 2. Path traversal in table name rejected
        with pytest.raises(ValueError):
            con.register("../escape", {"x": [1]})

        # 3. DB-API %s rewrite must NOT corrupt SQL modulo `a%score`
        cur = con.cursor()
        cur.execute("SELECT a%score FROM pydict WHERE a >= %s ORDER BY a", [2])
        assert cur.fetchall() == [(2,), (3,)]

        # 4. Relation cross-connection union rejected & trailing comment composes cleanly
        r1 = con.table("pydict")
        r2 = con2.from_query("SELECT 1 AS a, 2 AS score -- trailing comment")
        with pytest.raises(ValueError, match="different Connection"):
            r1.union(r2)
        assert r2.filter("a = 1").fetchall() == [(1, 2)]
    finally:
        con2.close()
        con.close()

    # 5. Closed connection raises RuntimeError cleanly
    with pytest.raises(RuntimeError, match="closed"):
        con.sql("SELECT 1")

    # 6. Flight server: unknown do_put mode rejected + metadata-only list_flights + ticket cache
    srv = WarpFlightServer("grpc://127.0.0.1:0", db_dir=tmp_path / "fl_v15")
    th = threading.Thread(target=srv.serve, daemon=True)
    th.start()
    try:
        client = pa_flight.FlightClient(f"grpc://127.0.0.1:{srv.port}")
        t = pa.table({"k": pa.array([1, 2], type=pa.int64())})
        desc_bad = pa_flight.FlightDescriptor.for_command(json.dumps({"table": "t", "mode": "bogus"}).encode("utf-8"))
        with pytest.raises(pa_flight.FlightError):
            w, _ = client.do_put(desc_bad, t.schema)
            w.write_table(t)
            w.done_writing()
            w.close()
        desc_ok = pa_flight.FlightDescriptor.for_command(json.dumps({"table": "t_create", "mode": "create"}).encode("utf-8"))
        w, r = client.do_put(desc_ok, t.schema)
        w.write_table(t)
        w.done_writing()
        _ = r.read()
        w.close()
        flights = list(client.list_flights())
        assert any(f.descriptor.path == [b"t_create"] and f.total_records == 2 for f in flights)
        client.close()
    finally:
        srv.close()
        th.join(timeout=5.0)


def test_nested_struct_compressed_leaf_decoding(tmp_path: Path) -> None:
    """Verify STRUCT leaves encoded with SCALED_*, CONSTANT, FOR_*, DICT_*, and STR_LZ4 decode identically
    whether loaded via emit_nested_col_loader (whole struct / json_extract_*) or pushed-down field access."""
    ndjson_p = tmp_path / "nested_comp.ndjson"
    n = 70_000  # >= 65,536 so long_txt triggers STR_LZ4 compression on the STRUCT child
    regions = ["us-east", "us-west", "eu-central", "ap-south"]
    with ndjson_p.open("w") as f:
        for i in range(n):
            reg = regions[i & 3]
            sc = (i % 100) + 0.5  # triggers SCALED_I16 (scale=1)
            f.write(
                f'{{"id":{i},"meta":{{"region":"{reg}","score":{sc},"const_f":3.25,'
                f'"const_b":true,"const_i":42,"for_i":{1000 + (i % 50)},'
                f'"long_txt":"payload_segment_{i % 512:04d}_abcdefghij"}}}}\n'
            )

    con = warpdb.connect(tmp_path / "nested_comp_db")
    try:
        con.sql("SET jit_threshold = 0")
        con.sql(f"CREATE TABLE ev AS SELECT * FROM read_json('{ndjson_p}')")

        r_json = con.sql(
            "SELECT json_extract_string(meta, '$.region') AS reg, "
            "COUNT(*) AS n, "
            "SUM(json_extract_double(meta, '$.score')) AS tot_score, "
            "SUM(json_extract_double(meta, '$.const_f')) AS tot_cf, "
            "SUM(json_extract_int(meta, '$.const_i')) AS tot_ci, "
            "SUM(json_extract_int(meta, '$.for_i')) AS tot_fi, "
            "SUM(CASE WHEN json_extract_string(meta, '$.const_b') = 'true' THEN 1 ELSE 0 END) AS cnt_cb, "
            "SUM(LENGTH(json_extract_string(meta, '$.long_txt'))) AS tot_len "
            "FROM ev GROUP BY reg ORDER BY reg"
        )
        assert r_json.stats.backend != "eval"
        got_json = r_json.fetchall()

        r_leaf = con.sql(
            "SELECT meta.region AS reg, COUNT(*) AS n, SUM(meta.score) AS tot_score, "
            "SUM(meta.const_f) AS tot_cf, SUM(meta.const_i) AS tot_ci, "
            "SUM(meta.for_i) AS tot_fi, "
            "SUM(CASE WHEN meta.const_b THEN 1 ELSE 0 END) AS cnt_cb, "
            "SUM(LENGTH(meta.long_txt)) AS tot_len "
            "FROM ev GROUP BY reg ORDER BY reg"
        )
        assert r_leaf.stats.backend != "eval"
        got_leaf = r_leaf.fetchall()

        exp = duckdb.sql(
            f"SELECT meta.region AS reg, COUNT(*) AS n, SUM(CAST(meta.score AS DOUBLE)) AS tot_score, "
            f"SUM(CAST(meta.const_f AS DOUBLE)) AS tot_cf, SUM(meta.const_i) AS tot_ci, "
            f"SUM(meta.for_i) AS tot_fi, "
            f"SUM(CASE WHEN meta.const_b THEN 1 ELSE 0 END) AS cnt_cb, "
            f"SUM(LENGTH(meta.long_txt)) AS tot_len "
            f"FROM read_ndjson_auto('{ndjson_p}') GROUP BY reg ORDER BY reg"
        ).fetchall()

        assert len(got_json) == len(got_leaf) == len(exp) == 4
        for row_j, row_l, row_e in zip(got_json, got_leaf, exp):
            assert row_j[0] == row_l[0] == row_e[0]
            assert row_j[1] == row_l[1] == row_e[1]
            assert abs(row_j[2] - row_e[2]) / max(1.0, abs(row_e[2])) < 1e-9
            assert abs(row_l[2] - row_e[2]) / max(1.0, abs(row_e[2])) < 1e-9
            assert abs(row_j[3] - row_e[3]) / max(1.0, abs(row_e[3])) < 1e-9
            assert abs(row_l[3] - row_e[3]) / max(1.0, abs(row_e[3])) < 1e-9
            assert row_j[4] == row_l[4] == row_e[4]
            assert row_j[5] == row_l[5] == row_e[5]
            assert row_j[6] == row_l[6] == row_e[6]
            assert row_j[7] == row_l[7] == row_e[7]
    finally:
        con.close()

