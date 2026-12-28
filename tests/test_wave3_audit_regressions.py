# Copyright (c) 2026 Charles Scott Bradley
# Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""Wave 3 comprehensive red-team regression tests (network/pgwire/httpfs/Flight/parsers/C ABI/ADBC/Python)."""

from __future__ import annotations

import datetime
import http.server
import socket
import socketserver
import subprocess
import threading
import time
from decimal import Decimal
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

import warpdb


CLI_BIN = Path(__file__).resolve().parent.parent / "build" / "warpdb"


def _free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def _wait_port(port: int, timeout: float = 5.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            sk = socket.create_connection(("127.0.0.1", port), timeout=0.1)
            sk.close()
            return
        except OSError:
            time.sleep(0.05)
    raise TimeoutError(f"port {port} did not open in {timeout}s")


def test_wave3_no_local_io_parquet_count_ssrf_and_pgwire_hardening(tmp_path: Path) -> None:
    """WDB-P0-33, WDB-P0-35, WDB-P0-38, WDB-P1-17, WDB-P1-18: pgwire --no-local-io, SSRF, pg_type, ReDoS, multi-stmt Parse."""
    if not CLI_BIN.exists():
        pytest.skip("CLI binary not built")
    psycopg = pytest.importorskip("psycopg")

    pq_file = tmp_path / "secret.parquet"
    pq.write_table(pa.table({"id": [1, 2, 3, 4, 5]}), pq_file)

    # Local HTTP server simulating IMDS/loopback SSRF target
    class _H(http.server.BaseHTTPRequestHandler):
        def do_GET(self) -> None:
            body = b"role\nadmin-role\n"
            self.send_response(200)
            self.send_header("Content-Type", "text/csv")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args: object) -> None:
            pass

    httpd = socketserver.TCPServer(("127.0.0.1", 0), _H)
    http_port = httpd.server_address[1]
    ht = threading.Thread(target=httpd.serve_forever, daemon=True)
    ht.start()

    pg_port = _free_port()
    srv = subprocess.Popen(
        [str(CLI_BIN), "serve", str(tmp_path / "pg_db"), "--host", "127.0.0.1", "--port", str(pg_port), "--no-local-io"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        _wait_port(pg_port)
        with psycopg.connect(f"host=127.0.0.1 port={pg_port} user=warpdb dbname=warpdb", autocommit=True) as conn:
            # WDB-P0-33: Parquet COUNT(*) fastpath must NOT bypass --no-local-io
            with pytest.raises(psycopg.Error, match="local filesystem|insufficient_privilege|disabled"):
                conn.execute(f"SELECT COUNT(*) FROM read_parquet('{pq_file}')").fetchall()

            # WDB-P0-35: Loopback/private SSRF blocked under --no-local-io
            with pytest.raises(psycopg.Error, match="private|loopback|SSRF|blocked|disallowed|forbidden|insufficient"):
                conn.execute(f"SELECT * FROM read_csv('http://127.0.0.1:{http_port}/meta.csv')").fetchall()

            # WDB-P1-18: User table with column named pg_type must NOT be hijacked by pg_catalog handler
            conn.execute("CREATE TABLE my_items (id BIGINT, pg_type BIGINT)")
            conn.execute("INSERT INTO my_items VALUES (1, 42)")
            assert conn.execute("SELECT id, pg_type FROM my_items").fetchall() == [(1, 42)]

            # WDB-P1-17: ReDoS pattern in pg_catalog query must complete linearly in <0.5s
            t0 = time.monotonic()
            conn.execute(
                "SELECT c.oid, n.nspname, c.relname FROM pg_catalog.pg_class c "
                "LEFT JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
                "WHERE c.relname OPERATOR(pg_catalog.~) '^(a+)+$'"
            ).fetchall()
            assert (time.monotonic() - t0) < 0.5

        # WDB-P0-38: Extended query multi-statement Parse smuggling rejected
        with psycopg.connect(f"host=127.0.0.1 port={pg_port} user=warpdb dbname=warpdb", autocommit=False) as conn:
            conn.execute("CREATE TABLE tx_t (id BIGINT)")
            conn.commit()
            with pytest.raises(psycopg.Error):
                conn.execute("SELECT * FROM nonexistent_table_xyz")
            with pytest.raises(psycopg.Error):
                conn.execute("ROLLBACK; INSERT INTO tx_t VALUES (999)", prepare=True)
            conn.rollback()
            assert conn.execute("SELECT COUNT(*) FROM tx_t").fetchone() == (0,)
    finally:
        srv.terminate()
        srv.wait(timeout=5)
        httpd.shutdown()


def test_wave3_http_cache_session_isolation(tmp_path: Path) -> None:
    """WDB-P0-34: Unauthenticated session 2 must NOT read authenticated session 1's cached HTTP response."""
    hits = {"authed": 0, "unauthed": 0}

    class _AuthH(http.server.BaseHTTPRequestHandler):
        def _handle(self, send_body: bool) -> None:
            if self.headers.get("Authorization") == "Bearer secret_tok_1":
                hits["authed"] += 1
                body = b"k,v\n1,SECRET_KEY_999\n"
                self.send_response(200)
                self.send_header("Content-Type", "text/csv")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                if send_body:
                    self.wfile.write(body)
            else:
                hits["unauthed"] += 1
                body = b"Forbidden"
                self.send_response(403)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                if send_body:
                    self.wfile.write(body)

        def do_GET(self) -> None:
            self._handle(True)

        def do_HEAD(self) -> None:
            self._handle(False)

        def log_message(self, *args: object) -> None:
            pass

    httpd = socketserver.TCPServer(("127.0.0.1", 0), _AuthH)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    try:
        url = f"http://127.0.0.1:{port}/private.csv"
        c1 = warpdb.connect(tmp_path / "c1")
        c2 = warpdb.connect(tmp_path / "c2")
        try:
            c1.sql(f"CREATE SECRET s1 (TYPE HTTP, TOKEN 'secret_tok_1', SCOPE 'http://127.0.0.1:{port}')")
            assert c1.sql(f"SELECT k, v FROM read_csv('{url}')").fetchall() == [(1, "SECRET_KEY_999")]
            with pytest.raises(RuntimeError):
                c2.sql(f"SELECT k, v FROM read_csv('{url}')")
            assert hits["unauthed"] >= 1
        finally:
            c1.close()
            c2.close()
    finally:
        httpd.shutdown()


def test_wave3_flight_auth_opaque_tickets_and_local_io_off(tmp_path: Path) -> None:
    """WDB-P0-36: WarpFlightServer requires Bearer auth when configured, uses opaque tickets, blocks local IO & DML in get_flight_info."""
    paf = pytest.importorskip("pyarrow.flight")
    from warpdb.flight import WarpFlightServer

    secret_csv = tmp_path / "local_secret.csv"
    secret_csv.write_text("a\nLOCAL_FILE_LEAKED\n", encoding="utf-8")

    port = _free_port()
    srv = WarpFlightServer(
        db_dir=tmp_path / "fl_db",
        location=f"grpc://127.0.0.1:{port}",
        auth_token="tok-xyz-123",
    )
    th = threading.Thread(target=srv.serve, daemon=True)
    th.start()
    _wait_port(port)
    try:
        client = paf.connect(f"grpc://127.0.0.1:{port}")
        # 1. Unauthenticated rejected
        with pytest.raises(paf.FlightError):
            client.get_flight_info(paf.FlightDescriptor.for_command(b"SELECT 1"))

        opts = paf.FlightCallOptions(headers=[(b"authorization", b"Bearer tok-xyz-123")])
        # 2. Forged raw SQL ticket in do_get rejected
        with pytest.raises(paf.FlightError):
            client.do_get(paf.Ticket(b"SELECT 1"), options=opts)

        # 3. DML in get_flight_info rejected
        with pytest.raises(paf.FlightError):
            client.get_flight_info(paf.FlightDescriptor.for_command(b"CREATE TABLE pwn (x BIGINT)"), options=opts)

        # 4. Local file read rejected by default (allow_local_io=False)
        with pytest.raises(paf.FlightError):
            client.get_flight_info(
                paf.FlightDescriptor.for_command(f"SELECT * FROM read_csv('{secret_csv}')".encode()),
                options=opts,
            )

        # 5. Valid authenticated SELECT via get_flight_info -> opaque ticket -> do_get succeeds
        info = client.get_flight_info(paf.FlightDescriptor.for_command(b"SELECT 42 AS ans"), options=opts)
        tkt = info.endpoints[0].ticket
        assert b"SELECT" not in tkt.ticket
        tbl = client.do_get(tkt, options=opts).read_all()
        assert tbl.to_pydict() == {"ans": [42]}
    finally:
        srv.shutdown()


def test_wave3_csv_json_hive_and_decimal256_hardening(tmp_path: Path) -> None:
    """WDB-P0-31, WDB-P0-32, WDB-P0-37, WDB-P1-15: CSV quoted NULLs, JSON BOM/>2048/dup-null, Hive leading zero, Decimal256 reject."""
    con = warpdb.connect(tmp_path / "p_db")
    try:
        # CSV quoted "NA"/"NULL"/"" preserved as strings
        csv_p = tmp_path / "q.csv"
        csv_p.write_text('id,s\n1,"NA"\n2,"NULL"\n3,""\n4,NA\n5,\n', encoding="utf-8")
        assert con.sql(f"SELECT id, s FROM read_csv('{csv_p}') ORDER BY id").fetchall() == [
            (1, "NA"),
            (2, "NULL"),
            (3, ""),
            (4, None),
            (5, None),
        ]

        # JSON UTF-8 BOM + >2048 row widening + duplicate key null overwrite
        j_bom = tmp_path / "bom.json"
        j_bom.write_bytes(b'\xef\xbb\xbf[{"a": 1}, {"a": 2}]')
        assert con.sql(f"SELECT a FROM read_json('{j_bom}') ORDER BY a").fetchall() == [(1,), (2,)]

        j_dup = tmp_path / "dup.ndjson"
        j_dup.write_text('{"id": 1, "a": 10, "a": null}\n{"id": 2, "a": 20}\n', encoding="utf-8")
        assert con.sql(f"SELECT id, a FROM read_json('{j_dup}') ORDER BY id").fetchall() == [(1, None), (2, 20)]

        j_wide = tmp_path / "wide.ndjson"
        lines = ['{"id": %d, "v": 1}\n' % i for i in range(2100)]
        lines.append('{"id": 2100, "v": 1.99, "extra": "late"}\n')
        j_wide.write_text("".join(lines), encoding="utf-8")
        row_last = con.sql(f"SELECT id, v, extra FROM read_json('{j_wide}') WHERE id = 2100").fetchone()
        assert row_last == (2100, 1.99, "late")

        # Hive partition leading zeros preserved as string
        hdir = tmp_path / "hive_root" / "zip=00123"
        hdir.mkdir(parents=True)
        pq.write_table(pa.table({"x": [7]}), hdir / "part.parquet")
        assert con.sql(f"SELECT x, zip FROM read_parquet('{tmp_path / 'hive_root' / '**' / '*.parquet'}')").fetchall() == [
            (7, "00123")
        ]

        # C ABI Decimal256 rejected cleanly instead of corrupting
        import ctypes
        from warpdb.native import _ArrowArray, _ArrowSchema

        d256 = pa.record_batch([pa.array([Decimal("1.23"), Decimal("4.56")], type=pa.decimal256(50, 2))], names=["d"])
        mem_con = warpdb.connect()
        try:
            c_arr = _ArrowArray()
            c_sch = _ArrowSchema()
            d256._export_to_c(ctypes.addressof(c_arr), ctypes.addressof(c_sch))
            rc = mem_con._lib.warpdb_register_arrow(
                mem_con._sess,
                b"bad_d256",
                ctypes.byref(c_sch),
                ctypes.byref(c_arr),
            )
            assert rc != 0, "C ABI must reject Decimal256"
        finally:
            mem_con.close()
    finally:
        con.close()


def test_wave3_python_thread_local_default_con_replacement_scan_and_dbapi(tmp_path: Path) -> None:
    """WDB-P1-4 & WDB-P1-20: Thread-local default conn, replacement-scan mutation safety, dbapi modulo vs %s."""
    # Thread-local module-level warpdb.sql() across 4 threads must not race or SIGSEGV
    errs: list[BaseException] = []

    def _w(tid: int) -> None:
        try:
            for k in range(10):
                r = warpdb.sql(f"SELECT {tid * 100 + k}").fetchone()
                assert r == (tid * 100 + k,)
        except BaseException as exc:
            errs.append(exc)

    ths = [threading.Thread(target=_w, args=(i,)) for i in range(4)]
    for t in ths:
        t.start()
    for t in ths:
        t.join(timeout=30.0)
    assert not errs, f"Threaded default_con errors: {errs}"

    # Replacement scan must see in-place NumPy/Pandas mutation (no stale id() cache)
    try:
        import pandas as pd  # type: ignore

        con = warpdb.connect(tmp_path / "rep_db")
        try:
            my_df = pd.DataFrame({"x": [1, 2, 3]})
            assert con.sql("SELECT SUM(x) FROM my_df").fetchone()[0] == 6
            my_df.loc[0, "x"] = 100
            assert con.sql("SELECT SUM(x) FROM my_df").fetchone()[0] == 105
        finally:
            con.close()
    except ImportError:
        pass

    # DB-API %s vs modulo (a)%s and $tag$?$tag$
    from warpdb.dbapi import _rewrite_param_placeholders

    assert _rewrite_param_placeholders("SELECT (a)%s FROM mt") == "SELECT (a)%s FROM mt"
    assert _rewrite_param_placeholders("SELECT $tag$?$tag$, ?") == "SELECT $tag$?$tag$, $1"

    dcon = warpdb.connect(str(tmp_path / "dbapi_db"))
    try:
        cur = dcon.cursor()
        cur.execute("CREATE TABLE mt (a BIGINT, s BIGINT)")
        cur.execute("INSERT INTO mt VALUES (10, 3)")
        cur.execute("SELECT (a)%s FROM mt")
        assert cur.fetchall() == [(1,)]
        cur.execute("SELECT ?, %s", (42, 7))
        assert cur.fetchall() == [(42, 7)]
    finally:
        dcon.close()
