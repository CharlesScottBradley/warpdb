"""Milestone 8 (v0.7.0) verification suite:
1. Remote httpfs / S3 SigV4 / R2 / HTTPS streaming Range-request Parquet & CREATE SECRET (G8-1)
2. PostgreSQL wire protocol (pgwire v3) server mode via psycopg & psql (G8-2)
3. Inline C++23 UDAFs & standalone ETL --format / --no-header / --stdin + ftlc --diff-opt (G8-3)
4. Zero-disk kernel SHM output slab + transparent >16MB fallback + Top-K pushdown (Perf Hunt #3)
"""

from __future__ import annotations

import datetime
import decimal
import hashlib
import hmac
import http.server
import json
import os
import shutil
import socket
import socketserver
import ssl
import subprocess
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple
from urllib.parse import quote as url_quote, urlsplit

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

import warpdb
from conftest import default_backend, has_ftlc

REPO_ROOT = Path(__file__).resolve().parents[1]
CLI_BIN = REPO_ROOT / "build" / "warpdb"


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _sigv4_expected(
    method: str,
    path: str,
    query: str,
    headers: Dict[str, str],
    signed_headers: List[str],
    amz_date: str,
    date_stamp: str,
    region: str,
    service: str,
    secret_key: str,
    payload_hash: str,
) -> str:
    canonical_headers = "".join(f"{h}:{headers.get(h, '').strip()}\n" for h in signed_headers)
    signed_hdr_str = ";".join(signed_headers)
    canonical_request = "\n".join(
        [method, url_quote(path, safe="/-_.~"), query, canonical_headers, signed_hdr_str, payload_hash]
    )
    scope = f"{date_stamp}/{region}/{service}/aws4_request"
    string_to_sign = "\n".join(
        [
            "AWS4-HMAC-SHA256",
            amz_date,
            scope,
            hashlib.sha256(canonical_request.encode("utf-8")).hexdigest(),
        ]
    )
    k_date = hmac.new(("AWS4" + secret_key).encode("utf-8"), date_stamp.encode("utf-8"), hashlib.sha256).digest()
    k_region = hmac.new(k_date, region.encode("utf-8"), hashlib.sha256).digest()
    k_service = hmac.new(k_region, service.encode("utf-8"), hashlib.sha256).digest()
    k_signing = hmac.new(k_service, b"aws4_request", hashlib.sha256).digest()
    return hmac.new(k_signing, string_to_sign.encode("utf-8"), hashlib.sha256).hexdigest()


class _RangeServer:
    """Thread-safe HTTP/1.1 or HTTPS Range server with optional AWS SigV4 verification."""

    def __init__(
        self,
        files: Dict[str, bytes],
        *,
        require_sigv4: Optional[Tuple[str, str, str]] = None,
        ssl_context: Optional[ssl.SSLContext] = None,
    ) -> None:
        self.files = files
        self.require_sigv4 = require_sigv4  # (access_key, secret_key, region)
        self.requests: List[Tuple[str, str, int]] = []
        self.paths: List[str] = []
        self.bytes_sent = 0
        self.sigv4_verified = 0
        self.lock = threading.Lock()
        parent = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt: str, *args: Any) -> None:
                return

            def _check_sigv4(self, method: str) -> bool:
                if parent.require_sigv4 is None:
                    return True
                exp_key, exp_sec, exp_reg = parent.require_sigv4
                auth = self.headers.get("Authorization", "")
                if not auth.startswith("AWS4-HMAC-SHA256 "):
                    self.send_response(403)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return False
                parts: Dict[str, str] = {}
                for kv in auth[len("AWS4-HMAC-SHA256 "):].split(","):
                    kv = kv.strip()
                    if "=" in kv:
                        k, v = kv.split("=", 1)
                        parts[k.strip()] = v.strip()
                cred = parts.get("Credential", "").split("/")
                if len(cred) != 5 or cred[0] != exp_key or cred[2] != exp_reg or cred[3] != "s3":
                    self.send_response(403)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return False
                signed_hdrs = [h.strip().lower() for h in parts.get("SignedHeaders", "").split(";") if h.strip()]
                amz_date = self.headers.get("x-amz-date", "")
                payload_hash = self.headers.get("x-amz-content-sha256", "")
                low_hdrs = {k.lower(): v for k, v in self.headers.items()}
                sp = urlsplit(self.path)
                expected_sig = _sigv4_expected(
                    method,
                    sp.path,
                    sp.query,
                    low_hdrs,
                    signed_hdrs,
                    amz_date,
                    cred[1],
                    exp_reg,
                    "s3",
                    exp_sec,
                    payload_hash,
                )
                if not hmac.compare_digest(expected_sig, parts.get("Signature", "")):
                    self.send_response(403)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return False
                with parent.lock:
                    parent.sigv4_verified += 1
                return True

            def _serve(self, head_only: bool) -> None:
                method = "HEAD" if head_only else "GET"
                if not self._check_sigv4(method):
                    return
                sp = urlsplit(self.path)
                with parent.lock:
                    parent.paths.append(sp.path)
                blob = parent.files.get(sp.path)
                if blob is None:
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                total = len(blob)
                rng = self.headers.get("Range")
                if rng and rng.startswith("bytes="):
                    spec = rng[6:].split(",")[0].strip()
                    a_s, b_s = spec.split("-", 1)
                    if a_s == "":
                        tail = int(b_s)
                        start = max(0, total - tail)
                        end = total - 1
                    else:
                        start = int(a_s)
                        end = int(b_s) if b_s else total - 1
                    end = min(end, total - 1)
                    chunk = blob[start : end + 1]
                    self.send_response(206)
                    self.send_header("Accept-Ranges", "bytes")
                    self.send_header("Content-Range", f"bytes {start}-{end}/{total}")
                    self.send_header("Content-Length", str(len(chunk)))
                    self.end_headers()
                    if not head_only:
                        self.wfile.write(chunk)
                        with parent.lock:
                            parent.bytes_sent += len(chunk)
                            parent.requests.append((method, rng, len(chunk)))
                    else:
                        with parent.lock:
                            parent.requests.append((method, rng, 0))
                else:
                    self.send_response(200)
                    self.send_header("Accept-Ranges", "bytes")
                    self.send_header("Content-Length", str(total))
                    self.end_headers()
                    if not head_only:
                        self.wfile.write(blob)
                        with parent.lock:
                            parent.bytes_sent += total
                            parent.requests.append((method, "full", total))
                    else:
                        with parent.lock:
                            parent.requests.append((method, "head", 0))

            def do_HEAD(self) -> None:
                self._serve(True)

            def do_GET(self) -> None:
                self._serve(False)

        class Server(socketserver.ThreadingTCPServer):
            allow_reuse_address = True
            daemon_threads = True

        self._srv = Server(("127.0.0.1", 0), Handler)
        if ssl_context is not None:
            self._srv.socket = ssl_context.wrap_socket(self._srv.socket, server_side=True)
        self.port = int(self._srv.server_address[1])
        self._thread = threading.Thread(target=self._srv.serve_forever, daemon=True)
        self._thread.start()

    def reset_counters(self) -> None:
        with self.lock:
            self.requests.clear()
            self.bytes_sent = 0
            self.sigv4_verified = 0

    def close(self) -> None:
        self._srv.shutdown()
        self._srv.server_close()


def _make_partitioned_parquet(path: Path, n_groups: int = 32, rows_per_rg: int = 8192) -> Tuple[pa.Table, bytes]:
    """Create a multi-row-group Parquet file where each RG has disjoint grp values for strong pruning."""
    rng = np.random.default_rng(2026)
    grps: List[np.ndarray] = []
    vals: List[np.ndarray] = []
    pads: List[np.ndarray] = []
    ids: List[np.ndarray] = []
    offset = 0
    for g in range(n_groups):
        grps.append(np.full(rows_per_rg, g, dtype=np.int64))
        vals.append(rng.uniform(1.0, 500.0, size=rows_per_rg).astype(np.float64))
        pads.append(rng.integers(0, 10_000_000, size=rows_per_rg, dtype=np.int64))
        ids.append(np.arange(offset, offset + rows_per_rg, dtype=np.int64))
        offset += rows_per_rg
    tbl = pa.table(
        {
            "id": pa.array(np.concatenate(ids)),
            "grp": pa.array(np.concatenate(grps)),
            "val": pa.array(np.concatenate(vals)),
            "pad1": pa.array(np.concatenate(pads)),
            "pad2": pa.array(np.concatenate(pads) * 3 + 7),
            "pad3": pa.array(np.concatenate(pads) * 5 + 11),
            "pad4": pa.array(np.concatenate(pads) * 7 + 13),
        }
    )
    pq.write_table(tbl, path, row_group_size=rows_per_rg, compression="snappy")
    return tbl, path.read_bytes()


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
# WORKSTREAM 1 (G8-1): Remote httpfs / S3 SigV4 / HTTPS / CREATE SECRET
# =========================================================================


def test_http_range_parquet_pruning_and_duckdb_parity(tmp_path: Path) -> None:
    pq_path = tmp_path / "events.parquet"
    _, raw = _make_partitioned_parquet(pq_path, n_groups=32, rows_per_rg=8192)
    srv = _RangeServer({"/data/events.parquet": raw})
    try:
        url = f"http://127.0.0.1:{srv.port}/data/events.parquet"
        con = warpdb.connect(db_dir=tmp_path / "db")
        res = con.sql(
            f"SELECT grp, COUNT(*) AS cnt, SUM(val) AS s FROM '{url}' WHERE grp = 7 GROUP BY grp"
        )
        rows = res.fetchall()
        ratio = srv.bytes_sent / len(raw)
        assert ratio < 0.15, f"Expected <15% byte transfer ratio, got {ratio:.2%}"
        assert res.stats.http_requests >= 2
        assert res.stats.http_bytes_read > 0

        drows = duckdb.sql(
            f"SELECT grp, COUNT(*) AS cnt, SUM(val) AS s FROM '{pq_path}' WHERE grp = 7 GROUP BY grp"
        ).fetchall()
        assert len(rows) == 1 and rows[0][0] == drows[0][0] and rows[0][1] == drows[0][1]
        assert abs(rows[0][2] - drows[0][2]) < 1e-4

        # Repeat identical query: LRU block cache serves 100% locally (0 network requests)
        srv.reset_counters()
        res2 = con.sql(
            f"SELECT grp, COUNT(*) AS cnt, SUM(val) AS s FROM '{url}' WHERE grp = 7 GROUP BY grp"
        )
        assert res2.fetchall()[0][1] == drows[0][1]
        assert srv.bytes_sent == 0, f"Expected 0 network bytes on LRU cache hit, got {srv.bytes_sent}"
        assert res2.stats.http_requests == 0
        con.close()
    finally:
        srv.close()


def test_http_range_parquet_footer_count_star_fastpath(tmp_path: Path) -> None:
    pq_path = tmp_path / "count_only.parquet"
    tbl, raw = _make_partitioned_parquet(pq_path, n_groups=32, rows_per_rg=8192)
    srv = _RangeServer({"/count/data.parquet": raw})
    try:
        url = f"http://127.0.0.1:{srv.port}/count/data.parquet"
        con = warpdb.connect(db_dir=tmp_path / "db")
        res = con.sql(f"SELECT COUNT(*) AS c FROM '{url}'")
        assert res.fetchall() == [(tbl.num_rows,)]
        assert res.stats.compile_ms == 0.0, f"Expected 0ms compile on footer COUNT(*), got {res.stats.compile_ms}"
        ratio = srv.bytes_sent / len(raw)
        assert ratio < 0.02, f"Expected <2% bytes for footer-only COUNT(*), got {ratio:.2%}"
        con.close()
    finally:
        srv.close()


def test_http_read_parquet_fn_and_explain_analyze_telemetry(tmp_path: Path) -> None:
    pq_path = tmp_path / "explain.parquet"
    _, raw = _make_partitioned_parquet(pq_path, n_groups=16, rows_per_rg=4096)
    srv = _RangeServer({"/exp/t.parquet": raw})
    try:
        url = f"http://127.0.0.1:{srv.port}/exp/t.parquet"
        con = warpdb.connect(db_dir=tmp_path / "db")
        res = con.sql(f"SELECT COUNT(*) FROM read_parquet('{url}') WHERE grp = 5")
        assert res.fetchall() == [(4096,)]

        srv2 = _RangeServer({"/exp/t2.parquet": raw})
        try:
            url2 = f"http://127.0.0.1:{srv2.port}/exp/t2.parquet"
            ex = con.sql(f"EXPLAIN ANALYZE SELECT SUM(val) FROM '{url2}' WHERE grp = 3").fetchall()[0][0]
            assert "HTTP:" in ex, f"Expected HTTP telemetry in EXPLAIN ANALYZE, got: {ex}"
        finally:
            srv2.close()
        con.close()
    finally:
        srv.close()


def test_http_remote_csv_and_ndjson(tmp_path: Path) -> None:
    csv_bytes = b"id,name,score\n1,alice,10.5\n2,bob,20.25\n3,carol,30.75\n"
    ndj_bytes = (
        b'{"id":10,"tag":"alpha","v":1.5}\n'
        b'{"id":20,"tag":"beta","v":2.5}\n'
        b'{"id":30,"tag":"alpha","v":4.0}\n'
    )
    srv = _RangeServer({"/raw/sample.csv": csv_bytes, "/raw/sample.ndjson": ndj_bytes})
    try:
        con = warpdb.connect(db_dir=tmp_path / "db")
        c_rows = con.sql(
            f"SELECT COUNT(*), SUM(score) FROM 'http://127.0.0.1:{srv.port}/raw/sample.csv'"
        ).fetchall()
        assert c_rows[0][0] == 3 and abs(c_rows[0][1] - 61.5) < 1e-6

        j_rows = con.sql(
            f"SELECT tag, SUM(v) AS sv FROM 'http://127.0.0.1:{srv.port}/raw/sample.ndjson' GROUP BY tag ORDER BY tag"
        ).fetchall()
        assert j_rows == [("alpha", 5.5), ("beta", 2.5)]
        con.close()
    finally:
        srv.close()


def test_s3_sigv4_create_secret_redaction_and_pruning(tmp_path: Path) -> None:
    pq_path = tmp_path / "s3_events.parquet"
    _, raw = _make_partitioned_parquet(pq_path, n_groups=32, rows_per_rg=8192)
    ak = "TESTACCESSKEY0000001"
    sk = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY"
    reg = "us-west-2"
    srv = _RangeServer({"/analytics/events.parquet": raw}, require_sigv4=(ak, sk, reg))
    try:
        con = warpdb.connect(db_dir=tmp_path / "db")
        con.sql(
            f"CREATE SECRET s3_local (TYPE S3, KEY_ID '{ak}', SECRET '{sk}', "
            f"REGION '{reg}', ENDPOINT '127.0.0.1:{srv.port}', URL_STYLE 'path', USE_SSL false)"
        )
        # PRAGMA secrets must list secret metadata without EVER exposing the secret value
        sec_rows = con.sql("PRAGMA secrets").fetchall()
        sec_text = str(sec_rows)
        assert "s3_local" in sec_text
        assert sk not in sec_text, "Secret value leaked in PRAGMA secrets output"

        res = con.sql(
            "SELECT grp, COUNT(*) AS cnt, SUM(val) AS s "
            "FROM 's3://analytics/events.parquet' WHERE grp = 11 GROUP BY grp"
        )
        rows = res.fetchall()
        assert srv.sigv4_verified >= 2, f"Expected verified SigV4 requests, got {srv.sigv4_verified}"
        ratio = srv.bytes_sent / len(raw)
        assert ratio < 0.15, f"Expected <15% S3 byte transfer ratio, got {ratio:.2%}"

        drows = duckdb.sql(
            f"SELECT grp, COUNT(*) AS cnt, SUM(val) AS s FROM '{pq_path}' WHERE grp = 11 GROUP BY grp"
        ).fetchall()
        assert rows[0][0] == 11 and rows[0][1] == drows[0][1] and abs(rows[0][2] - drows[0][2]) < 1e-4

        # CREATE OR REPLACE SECRET + DROP SECRET lifecycle
        con.sql(
            f"CREATE OR REPLACE SECRET s3_local (TYPE S3, KEY_ID '{ak}', SECRET '{sk}', "
            f"REGION '{reg}', ENDPOINT '127.0.0.1:{srv.port}', URL_STYLE 'path', USE_SSL false)"
        )
        con.sql("DROP SECRET IF EXISTS s3_local")
        after_drop = con.sql("PRAGMA secrets").fetchall()
        assert "s3_local" not in str(after_drop)
        con.close()
    finally:
        srv.close()


def test_r2_secret_and_sigv4_execution(tmp_path: Path) -> None:
    pq_path = tmp_path / "r2_events.parquet"
    _, raw = _make_partitioned_parquet(pq_path, n_groups=16, rows_per_rg=4096)
    ak = "R2KEY1234567890"
    sk = "R2SECRET9876543210ABCDEF"
    srv = _RangeServer({"/lake/r2data.parquet": raw}, require_sigv4=(ak, sk, "auto"))
    try:
        con = warpdb.connect(db_dir=tmp_path / "db")
        con.sql(
            f"CREATE SECRET r2_sec (TYPE R2, KEY_ID '{ak}', SECRET '{sk}', "
            f"REGION 'auto', ENDPOINT '127.0.0.1:{srv.port}', URL_STYLE 'path', USE_SSL false)"
        )
        rows = con.sql("SELECT COUNT(*) FROM 'r2://lake/r2data.parquet' WHERE grp = 2").fetchall()
        assert rows == [(4096,)]
        assert srv.sigv4_verified >= 2
        con.close()
    finally:
        srv.close()


def test_https_self_signed_verify_toggle_and_standalone_cli(tmp_path: Path) -> None:
    if not shutil.which("openssl"):
        pytest.skip("openssl CLI not available")
    cert = tmp_path / "cert.pem"
    key = tmp_path / "key.pem"
    subprocess.run(
        [
            "openssl",
            "req",
            "-x509",
            "-newkey",
            "rsa:2048",
            "-keyout",
            str(key),
            "-out",
            str(cert),
            "-days",
            "1",
            "-nodes",
            "-subj",
            "/CN=127.0.0.1",
        ],
        check=True,
        capture_output=True,
    )
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(certfile=str(cert), keyfile=str(key))

    pq_path = tmp_path / "tls_events.parquet"
    _, raw = _make_partitioned_parquet(pq_path, n_groups=16, rows_per_rg=4096)
    srv = _RangeServer({"/secure/events.parquet": raw}, ssl_context=ctx)
    try:
        url = f"https://127.0.0.1:{srv.port}/secure/events.parquet"
        con = warpdb.connect(db_dir=tmp_path / "db")
        # Default strict TLS verification must reject self-signed cert
        assert con.sql("PRAGMA http_verify_ssl").fetchall() == [("true",)]
        with pytest.raises(Exception):
            con.sql(f"SELECT COUNT(*) FROM '{url}'")

        # Disabling verification strictly for local self-signed test succeeds
        con.sql("SET http_verify_ssl = false")
        assert con.sql("PRAGMA http_verify_ssl").fetchall() == [("false",)]
        res = con.sql(f"SELECT grp, COUNT(*) FROM '{url}' WHERE grp = 4 GROUP BY grp")
        assert res.fetchall() == [(4, 4096)]
        assert srv.bytes_sent / len(raw) < 0.20
        con.close()

        # Verify standalone FTLC CLI binary also reads https:// with SET http_verify_ssl = false
        srv.reset_counters()
        proc = subprocess.run(
            [
                str(CLI_BIN),
                "--db",
                str(tmp_path / "cli_db"),
                "-q",
                "-c",
                f"SET http_verify_ssl = false; SELECT grp, COUNT(*) AS c FROM '{url}' WHERE grp = 6 GROUP BY grp;",
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        assert "6,4096" in proc.stdout.replace(" ", "") or ("6" in proc.stdout and "4096" in proc.stdout)
        assert srv.bytes_sent / len(raw) < 0.20
    finally:
        srv.close()


def test_standalone_ftlc_cli_s3_sigv4_parquet(tmp_path: Path) -> None:
    pq_path = tmp_path / "cli_s3.parquet"
    _, raw = _make_partitioned_parquet(pq_path, n_groups=16, rows_per_rg=4096)
    ak = "AKIAFTLCCLI0001"
    sk = "SecretKeyForStandaloneFtlcBinary123456"
    srv = _RangeServer({"/bucket/cli.parquet": raw}, require_sigv4=(ak, sk, "us-east-1"))
    try:
        sql = (
            f"CREATE SECRET s (TYPE S3, KEY_ID '{ak}', SECRET '{sk}', REGION 'us-east-1', "
            f"ENDPOINT '127.0.0.1:{srv.port}', URL_STYLE 'path', USE_SSL false); "
            "SELECT grp, COUNT(*) AS n FROM 's3://bucket/cli.parquet' WHERE grp = 9 GROUP BY grp;"
        )
        proc = subprocess.run(
            [str(CLI_BIN), "--db", str(tmp_path / "cli_s3_db"), "-q", "--format", "csv", "-c", sql],
            capture_output=True,
            text=True,
            check=True,
        )
        lines = [ln.strip() for ln in proc.stdout.strip().splitlines() if ln.strip()]
        assert lines[-1] == "9,4096", f"Unexpected CLI S3 output: {proc.stdout!r}"
        assert srv.sigv4_verified >= 2
        assert srv.bytes_sent / len(raw) < 0.20
    finally:
        srv.close()


# =========================================================================
# WORKSTREAM 2 (G8-2): PostgreSQL Wire Protocol (pgwire v3) Server Mode
# =========================================================================


@pytest.fixture()
def pgwire_server(tmp_path: Path):
    port = _free_port()
    db_dir = tmp_path / "pgdb"
    proc = subprocess.Popen(
        [str(CLI_BIN), "serve", str(db_dir), "--host", "127.0.0.1", "--port", str(port), "--backend", default_backend(), "--threads", "4"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        _wait_tcp(port, timeout_s=10.0)
        yield port, db_dir, proc
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2.0)


@pytest.fixture()
def pgwire_server_cpp_udf(tmp_path: Path):
    port = _free_port()
    db_dir = tmp_path / "pgdb_udf"
    proc = subprocess.Popen(
        [
            str(CLI_BIN),
            "serve",
            str(db_dir),
            "--host",
            "127.0.0.1",
            "--port",
            str(port),
            "--backend",
            default_backend(),
            "--threads",
            "4",
            "--allow-cpp-udf",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        _wait_tcp(port, timeout_s=10.0)
        yield port, db_dir, proc
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2.0)


def test_pgwire_psycopg_simple_and_ddl_dml(pgwire_server) -> None:
    psycopg = pytest.importorskip("psycopg")
    port, _, _ = pgwire_server
    with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.execute("SELECT 1 + 2 AS a, 'hello_warp' AS b")
            assert cur.fetchall() == [(3, "hello_warp")]

            cur.execute("CREATE TABLE items (id BIGINT, name VARCHAR, price DOUBLE)")
            cur.execute("INSERT INTO items VALUES (1, 'alpha', 10.5), (2, 'beta_long_german_string_payload', 25.0), (3, 'gamma', 40.0)")
            cur.execute("UPDATE items SET price = 30.0 WHERE id = 2")
            cur.execute("DELETE FROM items WHERE id = 1")
            cur.execute("SELECT id, name, price FROM items ORDER BY id")
            rows = cur.fetchall()
            assert rows == [(2, "beta_long_german_string_payload", 30.0), (3, "gamma", 40.0)]


def test_pgwire_psycopg_extended_params_text_and_binary(pgwire_server) -> None:
    psycopg = pytest.importorskip("psycopg")
    port, _, _ = pgwire_server
    with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.execute("CREATE TABLE metrics (k BIGINT, v DOUBLE, lbl VARCHAR)")
            cur.execute(
                "INSERT INTO metrics VALUES "
                "(1, 10.0, 'a'), (1, 20.0, 'b'), (2, 30.0, 'c'), (3, 40.0, 'd'), (3, 50.0, 'e')"
            )
            # Repeated Extended Query executions with different parameter values (warm persistent worker reuse)
            for key_val, exp_cnt, exp_sum in [(1, 2, 30.0), (2, 1, 30.0), (3, 2, 90.0)]:
                cur.execute("SELECT COUNT(*), SUM(v) FROM metrics WHERE k = %s", (key_val,))
                r = cur.fetchone()
                assert r == (exp_cnt, exp_sum)

            # Binary result format over Extended Query
            cur.execute("SELECT k, v, lbl FROM metrics WHERE k = %s ORDER BY v", (3,), binary=True)
            brows = cur.fetchall()
            assert brows == [(3, 40.0, "d"), (3, 50.0, "e")]


def test_pgwire_all_data_types_and_nulls(pgwire_server) -> None:
    psycopg = pytest.importorskip("psycopg")
    port, _, _ = pgwire_server
    with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.execute(
                "CREATE TABLE typed_t ("
                "i4 INT, i8 BIGINT, f8 DOUBLE, b BOOLEAN, s VARCHAR, d DATE, dec DECIMAL(10, 2))"
            )
            cur.execute(
                "INSERT INTO typed_t VALUES "
                "(42, 9000000000, 3.25, true, 'short', DATE '2026-06-15', CAST('123.45' AS DECIMAL(10, 2))), "
                "(NULL, 7, NULL, false, 'this_string_is_longer_than_twelve_bytes', DATE '1999-12-31', CAST('-9.50' AS DECIMAL(10, 2)))"
            )
            cur.execute("SELECT i4, i8, f8, b, s, d, dec FROM typed_t ORDER BY i8 DESC")
            rows = cur.fetchall()
            assert len(rows) == 2
            assert rows[0][0] == 42 and rows[0][1] == 9000000000 and abs(rows[0][2] - 3.25) < 1e-9
            assert rows[0][3] is True and rows[0][4] == "short"
            assert rows[0][5] == datetime.date(2026, 6, 15)
            assert rows[0][6] == decimal.Decimal("123.45")
            assert rows[1][0] is None and rows[1][2] is None and rows[1][3] is False
            assert rows[1][4] == "this_string_is_longer_than_twelve_bytes"
            assert rows[1][5] == datetime.date(1999, 12, 31)
            assert rows[1][6] == decimal.Decimal("-9.50")


def test_pgwire_pg_catalog_and_introspection(pgwire_server) -> None:
    psycopg = pytest.importorskip("psycopg")
    port, _, _ = pgwire_server
    with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.execute("SELECT version()")
            ver = cur.fetchone()[0]
            assert "WarpDB" in ver and warpdb.__version__ in ver

            cur.execute("SELECT current_database()")
            assert cur.fetchone()[0] == "warpdb"

            cur.execute("SELECT current_schema()")
            assert cur.fetchone()[0] == "public"

            cur.execute("CREATE TABLE catalog_probe (x BIGINT)")
            cur.execute("SELECT tablename FROM pg_tables")
            tnames = [r[0] for r in cur.fetchall()]
            assert "catalog_probe" in tnames

            cur.execute("SELECT oid, typname FROM pg_type")
            types = dict(cur.fetchall())
            assert types.get(20) == "int8" and types.get(25) == "text"


def test_pgwire_cpp_udf_udaf_and_multistage_cte(pgwire_server_cpp_udf) -> None:
    psycopg = pytest.importorskip("psycopg")
    port, _, _ = pgwire_server_cpp_udf
    with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.execute("CREATE TABLE sales (grp BIGINT, amt DOUBLE, wt DOUBLE)")
            cur.execute("INSERT INTO sales VALUES (1, 10.0, 2.0), (1, 20.0, 6.0), (2, 5.0, 1.0), (2, 15.0, 3.0)")
            cur.execute(
                "CREATE FUNCTION boost(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return x * 1.1; $$"
            )
            cur.execute(
                "CREATE AGGREGATE pg_wavg(x DOUBLE, w DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ "
                "struct State { double sw = 0.0; double w = 0.0; }; "
                "static inline void update(State& s, double x, double wt) { s.sw += x * wt; s.w += wt; } "
                "static inline void merge(State& a, const State& b) { a.sw += b.sw; a.w += b.w; } "
                "static inline double finalize(const State& s) { return s.w > 0.0 ? s.sw / s.w : 0.0; } $$"
            )
            cur.execute(
                "WITH boosted AS (SELECT grp, boost(amt) AS bamt, wt FROM sales) "
                "SELECT grp, pg_wavg(bamt, wt) AS wa FROM boosted GROUP BY grp ORDER BY grp"
            )
            rows = cur.fetchall()
            assert len(rows) == 2
            assert rows[0][0] == 1 and abs(rows[0][1] - 19.25) < 1e-6
            assert rows[1][0] == 2 and abs(rows[1][1] - 13.75) < 1e-6


def test_pgwire_error_recovery_and_concurrent_clients(pgwire_server) -> None:
    psycopg = pytest.importorskip("psycopg")
    port, _, _ = pgwire_server
    with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.execute("CREATE TABLE shared_t (x BIGINT)")
            cur.execute("INSERT INTO shared_t VALUES (10), (20), (30)")
            with pytest.raises(psycopg.Error):
                cur.execute("SELECT FROM SYNTAX ERROR !!!")
            # Connection remains healthy after ErrorResponse
            cur.execute("SELECT SUM(x) FROM shared_t")
            assert cur.fetchone() == (60,)

    errors: List[Exception] = []
    results: List[int] = []

    def worker(cid: int) -> None:
        try:
            with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as c:
                with c.cursor() as cur:
                    for i in range(5):
                        cur.execute("SELECT SUM(x) + %s FROM shared_t", (cid * 10 + i,))
                        results.append(cur.fetchone()[0])
        except Exception as exc:
            errors.append(exc)

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(3)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(timeout=15.0)
    assert not errors, f"Concurrent pgwire client errors: {errors}"
    assert len(results) == 15


def test_pgwire_cancel_request(pgwire_server_cpp_udf) -> None:
    psycopg = pytest.importorskip("psycopg")
    port, db_dir, _ = pgwire_server_cpp_udf
    # Pre-populate a moderately large table in db_dir via WarpDB Python API or pgwire
    with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as setup_c:
        with setup_c.cursor() as cur:
            cur.execute(
                "CREATE FUNCTION burn_pg(x BIGINT) RETURNS DOUBLE LANGUAGE CPP AS $$ "
                "double s = (double)x; for (int i = 0; i < 4000; ++i) s = std::sin(s) + 1.0; return s; $$"
            )
            cur.execute("CREATE TABLE big_cancel (id BIGINT)")
            vals = ",".join(f"({i})" for i in range(4000))
            cur.execute(f"INSERT INTO big_cancel VALUES {vals}")

    with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as conn:
        # CancelRequest must succeed gracefully (either QueryCanceled or fast completion) and leave connection alive
        exc_box: List[Exception] = []

        def run_heavy() -> None:
            try:
                with conn.cursor() as cur:
                    cur.execute("SELECT SUM(burn_pg(a.id + b.id)) FROM big_cancel a CROSS JOIN big_cancel b")
                    cur.fetchall()
            except Exception as e:
                exc_box.append(e)

        th = threading.Thread(target=run_heavy)
        th.start()
        time.sleep(0.25)
        conn.cancel()
        th.join(timeout=10.0)
        assert not th.is_alive(), "CancelRequest failed to interrupt heavy pgwire query within 10s"
        assert exc_box, "Expected cancellation exception on interrupted CROSS JOIN query"

        # Connection stays usable after CancelRequest
        with conn.cursor() as cur:
            cur.execute("SELECT COUNT(*) FROM big_cancel")
            assert cur.fetchone() == (4000,)


def test_pgwire_psql_cli_client(pgwire_server) -> None:
    psql = shutil.which("psql")
    if not psql:
        pytest.skip("psql binary not installed on this host")
    port, _, _ = pgwire_server
    proc = subprocess.run(
        [
            psql,
            "-h",
            "127.0.0.1",
            "-p",
            str(port),
            "-U",
            "warpdb",
            "-d",
            "warpdb",
            "-v",
            "ON_ERROR_STOP=1",
            "-At",
            "-F",
            "|",
            "-c",
            "CREATE TABLE pqt (k BIGINT, v DOUBLE); INSERT INTO pqt VALUES (1, 12.5), (1, 7.5), (2, 5.0); SELECT k, SUM(v) FROM pqt GROUP BY k ORDER BY k;",
        ],
        capture_output=True,
        text=True,
        check=True,
    )
    lines = [ln.strip() for ln in proc.stdout.strip().splitlines() if "|" in ln]
    assert lines == ["1|20", "2|5"], f"Unexpected psql output: {proc.stdout!r}"


# =========================================================================
# WORKSTREAM 3 (G8-3): Inline C++23 UDAFs & Standalone CLI ETL
# =========================================================================


WAVG_BODY = """
struct State { double sw = 0.0; double w = 0.0; };
static inline void update(State& s, double x, double wt) { s.sw += x * wt; s.w += wt; }
static inline void merge(State& a, const State& b) { a.sw += b.sw; a.w += b.w; }
static inline double finalize(const State& s) { return s.w > 0.0 ? s.sw / s.w : 0.0; }
"""

COVAR_BETA_BODY = """
struct State { int64_t n = 0; double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0; };
static inline void update(State& s, double x, double y) {
    ++s.n; s.sx += x; s.sy += y; s.sxx += x * x; s.sxy += x * y;
}
static inline void merge(State& a, const State& b) {
    a.n += b.n; a.sx += b.sx; a.sy += b.sy; a.sxx += b.sxx; a.sxy += b.sxy;
}
static inline double finalize(const State& s) {
    if (s.n < 2) return 0.0;
    double dn = static_cast<double>(s.n);
    double denom = s.sxx - (s.sx * s.sx) / dn;
    return denom > 1e-12 ? (s.sxy - (s.sx * s.sy) / dn) / denom : 0.0;
}
"""


def test_udaf_global_and_dense_group_by_parity(tmp_path: Path) -> None:
    rng = np.random.default_rng(7)
    n = 100_000
    tbl = pa.table(
        {
            "g": pa.array(rng.integers(0, 32, size=n, dtype=np.int64)),
            "x": pa.array(rng.uniform(1.0, 100.0, size=n).astype(np.float64)),
            "w": pa.array(rng.uniform(0.1, 10.0, size=n).astype(np.float64)),
        }
    )
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register_arrow("t", tbl)
    con.sql(f"CREATE AGGREGATE wavg(x DOUBLE, w DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ {WAVG_BODY} $$")

    # Global UDAF
    g_res = con.sql("SELECT wavg(x, w) FROM t").fetchall()[0][0]
    exp_g = duckdb.sql("SELECT SUM(x * w) / SUM(w) FROM tbl").fetchall()[0][0]
    assert abs(g_res - exp_g) < 1e-9

    # Dense-array GROUP BY UDAF
    w_rows = con.sql("SELECT g, wavg(x, w) AS wa FROM t GROUP BY g ORDER BY g").fetchall()
    d_rows = duckdb.sql("SELECT g, SUM(x * w) / SUM(w) AS wa FROM tbl GROUP BY g ORDER BY g").fetchall()
    assert len(w_rows) == len(d_rows) == 32
    for (wg, wv), (dg, dv) in zip(w_rows, d_rows):
        assert wg == dg and abs(wv - dv) < 1e-9
    con.close()


def test_udaf_flat_string_group_by_and_filter_having_nulls(tmp_path: Path) -> None:
    tbl = pa.table(
        {
            "cat": pa.array(["alpha", "alpha", "alpha", "beta", "beta", "gamma", "gamma"], type=pa.string()),
            "x": pa.array([10.0, 20.0, None, 5.0, 15.0, None, None], type=pa.float64()),
            "w": pa.array([1.0, 3.0, 2.0, 2.0, 2.0, 1.0, 1.0], type=pa.float64()),
            "flag": pa.array([1, 1, 1, 0, 1, 1, 1], type=pa.int64()),
        }
    )
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register_arrow("t", tbl)
    con.register_cpp_udaf("wavg", [("x", "float64"), ("w", "float64")], "float64", WAVG_BODY)

    # All-NULL group ('gamma') must yield SQL NULL
    rows = con.sql("SELECT cat, wavg(x, w) AS wa FROM t GROUP BY cat ORDER BY cat").fetchall()
    assert rows[0][0] == "alpha" and abs(rows[0][1] - 17.5) < 1e-9
    assert rows[1][0] == "beta" and abs(rows[1][1] - 10.0) < 1e-9
    assert rows[2][0] == "gamma" and rows[2][1] is None

    # FILTER (WHERE ...) + HAVING
    frows = con.sql(
        "SELECT cat, wavg(x, w) FILTER (WHERE flag = 1) AS wa "
        "FROM t GROUP BY cat HAVING wavg(x, w) FILTER (WHERE flag = 1) > 14.0 ORDER BY cat"
    ).fetchall()
    assert len(frows) == 2
    assert frows[0][0] == "alpha" and abs(frows[0][1] - 17.5) < 1e-9
    assert frows[1][0] == "beta" and abs(frows[1][1] - 15.0) < 1e-9
    con.close()


def test_udaf_sorted_streaming_and_radix_high_cardinality(tmp_path: Path) -> None:
    rng = np.random.default_rng(19)
    n = 150_000
    # 1. Sorted streaming GROUP BY
    sk = np.repeat(np.arange(15_000, dtype=np.int64), 10)
    sx = rng.uniform(1.0, 50.0, size=n).astype(np.float64)
    sy = 2.5 * sx + rng.normal(0.0, 0.5, size=n).astype(np.float64)
    sorted_tbl = pa.table({"k": pa.array(sk), "x": pa.array(sx), "y": pa.array(sy)})

    # 2. High-cardinality unsorted GROUP BY (forces 2-pass 64-partition Radix GROUP BY)
    uk = rng.integers(0, 80_000, size=n, dtype=np.int64)
    unsorted_tbl = pa.table({"k": pa.array(uk), "x": pa.array(sx), "y": pa.array(sy)})

    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register_arrow("st", sorted_tbl)
    con.register_arrow("ut", unsorted_tbl)
    con.sql(f"CREATE AGGREGATE covar_beta(x DOUBLE, y DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ {COVAR_BETA_BODY} $$")

    s_rows = con.sql("SELECT k, covar_beta(x, y) AS b FROM st GROUP BY k ORDER BY k LIMIT 25").fetchall()
    ds_rows = duckdb.sql(
        "SELECT k, COALESCE(COVAR_POP(x, y) / NULLIF(VAR_POP(x), 0), 0.0) AS b "
        "FROM sorted_tbl GROUP BY k ORDER BY k LIMIT 25"
    ).fetchall()
    for (wk, wb), (dk, db) in zip(s_rows, ds_rows):
        assert wk == dk and abs(wb - db) < 1e-6

    u_rows = con.sql("SELECT k, covar_beta(x, y) AS b FROM ut GROUP BY k ORDER BY k LIMIT 25").fetchall()
    du_rows = duckdb.sql(
        "SELECT k, CASE WHEN COUNT(*) < 2 THEN 0.0 ELSE COALESCE(COVAR_POP(x, y) / NULLIF(VAR_POP(x), 0), 0.0) END AS b "
        "FROM unsorted_tbl GROUP BY k ORDER BY k LIMIT 25"
    ).fetchall()
    for (wk, wb), (dk, db) in zip(u_rows, du_rows):
        assert wk == dk and abs(wb - db) < 1e-6
    con.close()


def test_udaf_scalar_subquery_replace_drop_and_compile_error(tmp_path: Path) -> None:
    tbl = pa.table(
        {
            "id": pa.array([1, 2, 3, 4], type=pa.int64()),
            "x": pa.array([10.0, 20.0, 30.0, 40.0], type=pa.float64()),
            "w": pa.array([1.0, 1.0, 1.0, 5.0], type=pa.float64()),
        }
    )
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register_arrow("t", tbl)
    con.sql(f"CREATE AGGREGATE wavg(x DOUBLE, w DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ {WAVG_BODY} $$")

    # Weighted avg = (10 + 20 + 30 + 200)/8 = 32.5 -> only id=4 (40.0) exceeds it
    sub_rows = con.sql("SELECT id FROM t WHERE x > (SELECT wavg(x, w) FROM t)").fetchall()
    assert sub_rows == [(4,)]

    # CREATE OR REPLACE AGGREGATE changes behavior cleanly
    con.sql(
        "CREATE OR REPLACE AGGREGATE wavg(x DOUBLE, w DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ "
        "struct State { double mx = -1e300; }; "
        "static inline void update(State& s, double x, double) { if (x > s.mx) s.mx = x; } "
        "static inline void merge(State& a, const State& b) { if (b.mx > a.mx) a.mx = b.mx; } "
        "static inline double finalize(const State& s) { return s.mx; } $$"
    )
    assert con.sql("SELECT wavg(x, w) FROM t").fetchall() == [(40.0,)]

    # DROP AGGREGATE removes it
    con.sql("DROP AGGREGATE IF EXISTS wavg")
    with pytest.raises(Exception):
        con.sql("SELECT wavg(x, w) FROM t")

    # Bad C++23 UDAF surfaces structured compiler diagnostic
    con.sql(
        "CREATE AGGREGATE broken_agg(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ "
        "struct State { int v = 0; }; "
        "static inline void update(State& s, double x) { s.v += undeclared_symbol_xyz(x); } "
        "static inline void merge(State&, const State&) {} "
        "static inline double finalize(const State& s) { return s.v; } $$"
    )
    with pytest.raises(warpdb.CompileError) as ei:
        con.sql("SELECT broken_agg(x) FROM t")
    assert "undeclared" in str(ei.value).lower() or "error" in str(ei.value).lower()
    con.close()


def test_standalone_etl_formats_and_stdin_pipe(tmp_path: Path) -> None:
    tbl = pa.table(
        {
            "grp": pa.array(["east", "west", "east"], type=pa.string()),
            "val": pa.array([10.0, 20.0, 30.0], type=pa.float64()),
            "wt": pa.array([1.0, 2.0, 3.0], type=pa.float64()),
        }
    )
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register("events", tbl, string_mode="german")
    con.sql(f"CREATE AGGREGATE wavg(x DOUBLE, w DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ {WAVG_BODY} $$")

    out_bin = tmp_path / "etl_agg"
    art, _ = con.compile_standalone(
        "SELECT grp, COUNT(*) AS n, wavg(val, wt) AS wa FROM events GROUP BY grp ORDER BY grp",
        out_bin,
        backend=default_backend(),
    )
    assert out_bin.exists() and art.binary_bytes > 0

    # 1. Default CSV + --no-header
    p_csv = subprocess.run([str(out_bin), "--quiet"], capture_output=True, text=True, check=True)
    assert p_csv.stdout.splitlines()[0] == "grp,n,wa"
    p_nh = subprocess.run([str(out_bin), "--quiet", "--no-header"], capture_output=True, text=True, check=True)
    assert len(p_nh.stdout.splitlines()) == 2 and p_nh.stdout.splitlines()[0].startswith("east,2,25.0")

    # 2. --format ndjson
    p_ndj = subprocess.run([str(out_bin), "--quiet", "--format", "ndjson"], capture_output=True, text=True, check=True)
    objs = [json.loads(line) for line in p_ndj.stdout.strip().splitlines()]
    assert len(objs) == 2
    assert objs[0]["grp"] == "east" and objs[0]["n"] == 2 and abs(objs[0]["wa"] - 25.0) < 1e-6
    assert objs[1]["grp"] == "west" and objs[1]["n"] == 1 and abs(objs[1]["wa"] - 20.0) < 1e-6

    # 3. --format table & --no-header
    p_tbl = subprocess.run([str(out_bin), "--quiet", "--format", "table"], capture_output=True, text=True, check=True)
    assert "grp" in p_tbl.stdout and "|" in p_tbl.stdout and "-+-" in p_tbl.stdout
    p_tbl_nh = subprocess.run([str(out_bin), "--quiet", "--format", "table", "--no-header"], capture_output=True, text=True, check=True)
    assert "-+-" not in p_tbl_nh.stdout and len(p_tbl_nh.stdout.strip().splitlines()) == 2

    # 4. --stdin CSV pipe -> --format ndjson (completely independent of original .warpdb files!)
    csv_in = (
        "grp,val,wt\n"
        "north,100.0,1.0\n"
        "north,200.0,3.0\n"
        "\"south,usa\",50.0,2.0\n"
    )
    p_stdin = subprocess.run(
        [str(out_bin), "--quiet", "--stdin", "--format", "ndjson"],
        input=csv_in,
        capture_output=True,
        text=True,
        check=True,
    )
    sobjs = [json.loads(line) for line in p_stdin.stdout.strip().splitlines()]
    assert len(sobjs) == 2
    assert sobjs[0]["grp"] == "north" and sobjs[0]["n"] == 2 and abs(sobjs[0]["wa"] - 175.0) < 1e-6
    assert sobjs[1]["grp"] == "south,usa" and sobjs[1]["n"] == 1 and abs(sobjs[1]["wa"] - 50.0) < 1e-6
    con.close()


@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary required for --diff-opt")
def test_ftlc_diff_opt_udaf_and_topk_zero_ub(tmp_path: Path) -> None:
    rng = np.random.default_rng(31)
    n = 20_000
    tbl = pa.table(
        {
            "k": pa.array(rng.integers(0, 64, size=n, dtype=np.int64)),
            "x": pa.array(rng.uniform(1.0, 100.0, size=n).astype(np.float64)),
            "w": pa.array(rng.uniform(0.5, 5.0, size=n).astype(np.float64)),
        }
    )
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register_arrow("t", tbl)
    con.sql(f"CREATE AGGREGATE wavg(x DOUBLE, w DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ {WAVG_BODY} $$")

    sql = "SELECT k, wavg(x, w) AS wa FROM t GROUP BY k ORDER BY wa DESC LIMIT 10"
    cpp_src = con.generate_cpp(sql, bake_table_paths=True)
    src_path = tmp_path / "udaf_diff_opt.cpp"
    src_path.write_text(cpp_src, encoding="utf-8")
    ok, out = warpdb.verify_ftlc_diff_opt(src_path, ["--quiet"])
    assert ok, f"ftlc --diff-opt detected optimization divergence on UDAF+TopK:\n{out}"
    con.close()


# =========================================================================
# WORKSTREAM 4 (Perf Hunt #3): Zero-Disk SHM Output Slab & Top-K Pushdown
# =========================================================================


def test_shm_output_slab_zero_disk_and_all_types(tmp_path: Path) -> None:
    tbl = pa.table(
        {
            "i32": pa.array([1, 2, None, 4], type=pa.int32()),
            "i64": pa.array([100, 200, 300, 400], type=pa.int64()),
            "f64": pa.array([1.5, None, 3.5, 4.5], type=pa.float64()),
            "b": pa.array([True, False, True, None], type=pa.bool_()),
            "s": pa.array(["short", "a_very_long_german_string_blob_12345", None, "ok"], type=pa.string()),
        }
    )
    db_dir = tmp_path / "db"
    con = warpdb.connect(db_dir=db_dir, backend=default_backend())
    con.sql("SET jit_threshold = 0")
    con.register_arrow("t", tbl)

    # Execute twice so persistent worker handles both via zero-disk SHM slab
    fb_dir = db_dir / "_out_fb"
    for _ in range(2):
        res = con.sql("SELECT i32, i64, f64, b, s FROM t ORDER BY i64")
        assert res.stats.backend != "eval", "Expected compiled SHM slab execution"
        rows = res.fetchall()
        assert rows == [
            (1, 100, 1.5, True, "short"),
            (2, 200, None, False, "a_very_long_german_string_blob_12345"),
            (None, 300, 3.5, True, None),
            (4, 400, 4.5, None, "ok"),
        ]
    # Zero files written into fallback output directory on SHM hot path
    assert not fb_dir.exists() or list(fb_dir.iterdir()) == [], f"Unexpected disk fallback files: {list(fb_dir.iterdir())}"

    # Zero-row result also round-trips cleanly via SHM slab
    empty_res = con.sql("SELECT i64, s FROM t WHERE i64 > 9999")
    assert empty_res.stats.backend != "eval"
    assert empty_res.fetchall() == []
    assert not fb_dir.exists() or list(fb_dir.iterdir()) == []

    # Multi-stage CTE query also uses SHM slab cleanly
    cte_res = con.sql(
        "WITH sub AS (SELECT i64, s FROM t WHERE i64 >= 200) SELECT COUNT(*), MAX(i64) FROM sub"
    )
    assert cte_res.stats.backend != "eval"
    assert cte_res.fetchall() == [(3, 400)]
    con.close()


def test_shm_oversized_result_transparent_fallback(tmp_path: Path) -> None:
    # 2,400,000 rows x (int64 + float64) = 38.4 MB > 16 MB SHM slab -> transparent file fallback
    n = 2_400_000
    a = np.arange(n, dtype=np.int64)
    b = (a * 0.5).astype(np.float64)
    tbl = pa.table({"a": pa.array(a), "b": pa.array(b)})

    con = warpdb.connect(db_dir=tmp_path / "db", backend=default_backend())
    con.register_arrow("big_out", tbl)
    res = con.sql("SELECT a, b FROM big_out")
    arr = res.arrow()
    assert arr.num_rows == n
    assert arr.column("a")[0].as_py() == 0
    assert arr.column("a")[n - 1].as_py() == n - 1
    assert abs(arr.column("b")[n - 1].as_py() - (n - 1) * 0.5) < 1e-6

    # Subsequent small query cleanly returns to the SHM fast path without error
    small = con.sql("SELECT COUNT(*), SUM(a) FROM big_out").fetchall()
    assert small == [(n, n * (n - 1) // 2)]
    con.close()


def test_topk_pushdown_dense_and_radix_groupby_parity(tmp_path: Path) -> None:
    rng = np.random.default_rng(101)
    n = 250_000
    # Dense key range 0..255
    dense_tbl = pa.table(
        {
            "k": pa.array(rng.integers(0, 256, size=n, dtype=np.int64)),
            "v": pa.array(rng.uniform(0.1, 100.0, size=n).astype(np.float64)),
        }
    )
    # High-cardinality key range 0..99,999 (forces 64-partition Radix GROUP BY)
    radix_tbl = pa.table(
        {
            "k": pa.array(rng.integers(0, 100_000, size=n, dtype=np.int64)),
            "v": pa.array(rng.uniform(0.1, 100.0, size=n).astype(np.float64)),
        }
    )
    con = warpdb.connect(db_dir=tmp_path / "db", backend=default_backend())
    con.register_arrow("dt", dense_tbl)
    con.register_arrow("rt", radix_tbl)

    for tname, ptbl in [("dt", dense_tbl), ("rt", radix_tbl)]:
        for q in [
            f"SELECT k, SUM(v) AS sv, COUNT(*) AS c FROM {tname} GROUP BY k ORDER BY sv DESC, k ASC LIMIT 20",
            f"SELECT k, SUM(v) AS sv, COUNT(*) AS c FROM {tname} GROUP BY k ORDER BY sv ASC, k DESC LIMIT 15 OFFSET 5",
        ]:
            w_rows = con.sql(q).fetchall()
            dq = q.replace(f"FROM {tname}", "FROM ptbl")
            d_rows = duckdb.sql(dq).fetchall()
            assert len(w_rows) == len(d_rows)
            for (wk, wv, wc), (dk, dv, dc) in zip(w_rows, d_rows):
                assert wk == dk and wc == dc and abs(wv - dv) < 1e-6
    con.close()


# =========================================================================
# ADDITIONAL EDGE-CASE & PROTOCOL COVERAGE TESTS (G8-1, G8-2, G8-3, SHM)
# =========================================================================


def test_s3_env_var_credentials_sigv4(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    pq_path = tmp_path / "env_s3.parquet"
    _, raw = _make_partitioned_parquet(pq_path, n_groups=16, rows_per_rg=4096)
    ak = "AKIAENVTEST0001"
    sk = "EnvSecretKeyForSigV4Validation9999"
    srv = _RangeServer({"/envbkt/items.parquet": raw}, require_sigv4=(ak, sk, "eu-central-1"))
    try:
        monkeypatch.setenv("AWS_ACCESS_KEY_ID", ak)
        monkeypatch.setenv("AWS_SECRET_ACCESS_KEY", sk)
        monkeypatch.setenv("AWS_REGION", "eu-central-1")
        monkeypatch.setenv("S3_ENDPOINT", f"http://127.0.0.1:{srv.port}")
        monkeypatch.setenv("S3_URL_STYLE", "path")
        con = warpdb.connect(db_dir=tmp_path / "db")
        rows = con.sql("SELECT grp, COUNT(*) FROM 's3://envbkt/items.parquet' WHERE grp = 8 GROUP BY grp").fetchall()
        assert rows == [(8, 4096)]
        assert srv.sigv4_verified >= 2
        con.close()
    finally:
        srv.close()


def test_http_404_error_reported_cleanly(tmp_path: Path) -> None:
    srv = _RangeServer({})
    try:
        con = warpdb.connect(db_dir=tmp_path / "db")
        with pytest.raises(Exception) as ei:
            con.sql(f"SELECT COUNT(*) FROM 'http://127.0.0.1:{srv.port}/missing/file.parquet'")
        assert "404" in str(ei.value) or "http" in str(ei.value).lower() or "failed" in str(ei.value).lower()
        con.close()
    finally:
        srv.close()


def test_http_range_parquet_multiple_groups_in_predicate(tmp_path: Path) -> None:
    pq_path = tmp_path / "multi_rg.parquet"
    _, raw = _make_partitioned_parquet(pq_path, n_groups=32, rows_per_rg=4096)
    srv = _RangeServer({"/mrg/data.parquet": raw})
    try:
        url = f"http://127.0.0.1:{srv.port}/mrg/data.parquet"
        con = warpdb.connect(db_dir=tmp_path / "db")
        res = con.sql(
            f"SELECT grp, COUNT(*) AS c, MIN(val), MAX(val) FROM '{url}' "
            "WHERE grp IN (2, 15, 29) GROUP BY grp ORDER BY grp"
        )
        rows = res.fetchall()
        drows = duckdb.sql(
            f"SELECT grp, COUNT(*) AS c, MIN(val), MAX(val) FROM '{pq_path}' "
            "WHERE grp IN (2, 15, 29) GROUP BY grp ORDER BY grp"
        ).fetchall()
        assert len(rows) == 3
        for r, d in zip(rows, drows):
            assert r[0] == d[0] and r[1] == d[1] and abs(r[2] - d[2]) < 1e-6 and abs(r[3] - d[3]) < 1e-6
        assert srv.bytes_sent / len(raw) < 0.25
        con.close()
    finally:
        srv.close()


def test_pgwire_multi_statement_simple_query_and_null_params(pgwire_server) -> None:
    psycopg = pytest.importorskip("psycopg")
    port, _, _ = pgwire_server
    with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as conn:
        with conn.cursor() as cur:
            # Multi-statement Simple Query batch
            cur.execute(
                "CREATE TABLE batch_t (a BIGINT, b DOUBLE); "
                "INSERT INTO batch_t VALUES (1, 1.5), (2, 2.5), (3, 3.5); "
                "SELECT COUNT(*), SUM(b) FROM batch_t"
            )
            # Advance to last result set
            while cur.nextset():
                pass
            assert cur.fetchall() == [(3, 7.5)]

            # Multi-parameter Extended Query
            cur.execute("SELECT a, b FROM batch_t WHERE a >= %s AND b <= %s ORDER BY a", (2, 3.0))
            assert cur.fetchall() == [(2, 2.5)]


def test_pgwire_information_schema_and_empty_query(pgwire_server) -> None:
    psycopg = pytest.importorskip("psycopg")
    port, _, _ = pgwire_server
    with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as conn:
        with conn.cursor() as cur:
            cur.execute("CREATE TABLE info_probe (id BIGINT)")
            cur.execute("SELECT table_schema, table_name, table_type FROM information_schema.tables")
            rows = cur.fetchall()
            assert ("public", "info_probe", "BASE TABLE") in rows

            cur.execute("SHOW server_version")
            assert cur.fetchone() is not None
            cur.execute("SHOW transaction_isolation")
            assert cur.fetchone() == ("read committed",)
            cur.execute("SHOW client_encoding")
            assert cur.fetchone() == ("UTF8",)


def test_pgwire_persistent_catalog_across_server_restart(tmp_path: Path) -> None:
    psycopg = pytest.importorskip("psycopg")
    db_dir = tmp_path / "persist_pg"
    port1 = _free_port()
    p1 = subprocess.Popen(
        [str(CLI_BIN), "serve", str(db_dir), "--host", "127.0.0.1", "--port", str(port1), "--backend", default_backend()],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        _wait_tcp(port1)
        with psycopg.connect(host="127.0.0.1", port=port1, user="warpdb", dbname="warpdb", autocommit=True) as c1:
            with c1.cursor() as cur:
                cur.execute("CREATE TABLE durable_t (k BIGINT, v DOUBLE)")
                cur.execute("INSERT INTO durable_t VALUES (10, 100.5), (20, 200.5)")
    finally:
        p1.terminate()
        p1.wait(timeout=5.0)

    port2 = _free_port()
    p2 = subprocess.Popen(
        [str(CLI_BIN), "serve", str(db_dir), "--host", "127.0.0.1", "--port", str(port2), "--backend", default_backend()],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        _wait_tcp(port2)
        with psycopg.connect(host="127.0.0.1", port=port2, user="warpdb", dbname="warpdb", autocommit=True) as c2:
            with c2.cursor() as cur:
                cur.execute("SELECT COUNT(*), SUM(v) FROM durable_t")
                assert cur.fetchone() == (2, 301.0)
    finally:
        p2.terminate()
        p2.wait(timeout=5.0)


def test_udaf_range_span_and_multiple_udafs_in_same_select(tmp_path: Path) -> None:
    range_body = """
    struct State { double lo = 1e300; double hi = -1e300; };
    static inline void update(State& s, double x) { if (x < s.lo) s.lo = x; if (x > s.hi) s.hi = x; }
    static inline void merge(State& a, const State& b) { if (b.lo < a.lo) a.lo = b.lo; if (b.hi > a.hi) a.hi = b.hi; }
    static inline double finalize(const State& s) { return s.hi - s.lo; }
    """
    tbl = pa.table(
        {
            "g": pa.array([1, 1, 1, 2, 2, 2], type=pa.int64()),
            "x": pa.array([2.0, 10.0, 6.0, 5.0, 25.0, 15.0], type=pa.float64()),
            "w": pa.array([1.0, 3.0, 1.0, 2.0, 2.0, 1.0], type=pa.float64()),
        }
    )
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register_arrow("t", tbl)
    con.register_cpp_udaf("wavg", [("x", "float64"), ("w", "float64")], "float64", WAVG_BODY)
    con.register_cpp_udaf("range_span", [("x", "float64")], "float64", range_body)

    rows = con.sql(
        "SELECT g, wavg(x, w) AS wa, range_span(x) AS sp, COUNT(*) AS n FROM t GROUP BY g ORDER BY g"
    ).fetchall()
    assert len(rows) == 2
    assert rows[0][0] == 1 and abs(rows[0][1] - 7.6) < 1e-9 and abs(rows[0][2] - 8.0) < 1e-9 and rows[0][3] == 3
    assert rows[1][0] == 2 and abs(rows[1][1] - 15.0) < 1e-9 and abs(rows[1][2] - 20.0) < 1e-9 and rows[1][3] == 3
    con.close()


def test_udaf_german_string_arg_and_all_null_global(tmp_path: Path) -> None:
    len_sum_body = """
    struct State { int64_t total = 0; };
    static inline void update(State& s, const GSView& v) { s.total += static_cast<int64_t>(v.len); }
    static inline void merge(State& a, const State& b) { a.total += b.total; }
    static inline int64_t finalize(const State& s) { return s.total; }
    """
    tbl = pa.table(
        {
            "g": pa.array([1, 1, 2], type=pa.int64()),
            "s": pa.array(["abc", "defghijklmnop", None], type=pa.string()),
            "x": pa.array([None, None, None], type=pa.float64()),
            "w": pa.array([1.0, 2.0, 3.0], type=pa.float64()),
        }
    )
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register_arrow("t", tbl)
    con.register_cpp_udaf("str_len_sum", [("s", "string")], "int64", len_sum_body)
    con.register_cpp_udaf("wavg", [("x", "float64"), ("w", "float64")], "float64", WAVG_BODY)

    rows = con.sql("SELECT g, str_len_sum(s) FROM t GROUP BY g ORDER BY g").fetchall()
    assert rows == [(1, 16), (2, None)]

    # All-NULL global UDAF returns NULL
    assert con.sql("SELECT wavg(x, w) FROM t").fetchall() == [(None,)]
    con.close()


def test_standalone_stdin_headless_csv_and_null_and_compressed_cols(tmp_path: Path) -> None:
    # Create a table whose integer column is FOR_U8 and float column is SCALED_I16, with NULLs
    rng = np.random.default_rng(55)
    n = 1000
    tbl = pa.table(
        {
            "k": pa.array(rng.integers(100, 110, size=n, dtype=np.int64)),
            "v": pa.array(np.round(rng.uniform(1.0, 50.0, size=n), 2)),
            "opt": pa.array([None if i % 5 == 0 else float(i % 10) for i in range(n)], type=pa.float64()),
        }
    )
    con = warpdb.connect(db_dir=tmp_path / "db", backend=default_backend())
    con.register_arrow("src", tbl)
    out_bin = tmp_path / "etl_comp"
    con.compile_standalone(
        "SELECT k, COUNT(*) AS c, SUM(v) AS sv, SUM(opt) AS so FROM src GROUP BY k ORDER BY k",
        out_bin,
        backend=default_backend(),
    )
    # Feed headless CSV (no header row!) with NULL cells
    csv_headless = "101,10.25,2.0\n101,20.75,\n102,5.50,NULL\n102,4.50,3.0\n"
    p = subprocess.run(
        [str(out_bin), "--quiet", "--stdin", "--format", "ndjson"],
        input=csv_headless,
        capture_output=True,
        text=True,
        check=True,
    )
    objs = [json.loads(ln) for ln in p.stdout.strip().splitlines()]
    assert len(objs) == 2
    assert objs[0]["k"] == 101 and objs[0]["c"] == 2 and abs(objs[0]["sv"] - 31.0) < 1e-6 and abs(objs[0]["so"] - 2.0) < 1e-6
    assert objs[1]["k"] == 102 and objs[1]["c"] == 2 and abs(objs[1]["sv"] - 10.0) < 1e-6 and abs(objs[1]["so"] - 3.0) < 1e-6
    con.close()


def test_standalone_ndjson_escaping_and_nulls(tmp_path: Path) -> None:
    tbl = pa.table(
        {
            "id": pa.array([1, 2], type=pa.int64()),
            "txt": pa.array(['quote "here" \\ slash\tand\nline', None], type=pa.string()),
            "flag": pa.array([True, False], type=pa.bool_()),
        }
    )
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register("esc", tbl)
    out_bin = tmp_path / "etl_esc"
    con.compile_standalone("SELECT id, txt, flag FROM esc ORDER BY id", out_bin, backend=default_backend())
    p = subprocess.run([str(out_bin), "--quiet", "--format", "ndjson"], capture_output=True, text=True, check=True)
    objs = [json.loads(ln) for ln in p.stdout.strip().splitlines()]
    assert objs == [
        {"id": 1, "txt": 'quote "here" \\ slash\tand\nline', "flag": True},
        {"id": 2, "txt": None, "flag": False},
    ]
    con.close()


def test_topk_pushdown_edge_cases_limit_zero_overflow_and_nulls(tmp_path: Path) -> None:
    rng = np.random.default_rng(77)
    n = 120_000
    vals: List[Optional[float]] = [None if (i % 50 == 0) else float(rng.uniform(1.0, 50.0)) for i in range(n)]
    tbl = pa.table(
        {
            "k": pa.array(rng.integers(0, 128, size=n, dtype=np.int64)),
            "v": pa.array(vals, type=pa.float64()),
        }
    )
    con = warpdb.connect(db_dir=tmp_path / "db", backend=default_backend())
    con.register_arrow("tk", tbl)

    # LIMIT 0
    assert con.sql("SELECT k, SUM(v) AS s FROM tk GROUP BY k ORDER BY s DESC LIMIT 0").fetchall() == []
    # LIMIT > total groups
    all_rows = con.sql("SELECT k, SUM(v) AS s FROM tk GROUP BY k ORDER BY s DESC LIMIT 500").fetchall()
    d_rows = duckdb.sql("SELECT k, SUM(v) AS s FROM tbl GROUP BY k ORDER BY s DESC LIMIT 500").fetchall()
    assert len(all_rows) == len(d_rows) == 128
    assert all_rows[0][0] == d_rows[0][0] and abs(all_rows[0][1] - d_rows[0][1]) < 1e-6
    con.close()


def test_shm_slab_decimal_date_timestamp_dict_string_roundtrip(tmp_path: Path) -> None:
    tbl = pa.table(
        {
            "d": pa.array([datetime.date(2025, 1, 15), datetime.date(2026, 12, 26)], type=pa.date32()),
            "ts": pa.array(
                [datetime.datetime(2025, 1, 15, 8, 30, 0), datetime.datetime(2026, 12, 26, 18, 45, 30)],
                type=pa.timestamp("us"),
            ),
            "cat": pa.array(["low", "high"], type=pa.string()),
            "dec": pa.array([decimal.Decimal("1234.56"), decimal.Decimal("-78.90")], type=pa.decimal128(12, 2)),
        }
    )
    db_dir = tmp_path / "db"
    con = warpdb.connect(db_dir=db_dir, backend=default_backend())
    con.sql("SET jit_threshold = 0")
    con.register_arrow("rich", tbl)
    res = con.sql("SELECT d, ts, cat, dec FROM rich ORDER BY d")
    assert res.stats.backend != "eval", "Expected compiled SHM slab round-trip"
    rows = res.fetchall()
    assert rows == [
        (datetime.date(2025, 1, 15), datetime.datetime(2025, 1, 15, 8, 30, 0), "low", decimal.Decimal("1234.56")),
        (datetime.date(2026, 12, 26), datetime.datetime(2026, 12, 26, 18, 45, 30), "high", decimal.Decimal("-78.90")),
    ]
    fb_dir = db_dir / "_out_fb"
    assert not fb_dir.exists() or list(fb_dir.iterdir()) == []
    con.close()


def test_shm_slab_multistage_scalar_and_in_subquery(tmp_path: Path) -> None:
    tbl = pa.table(
        {
            "id": pa.array(list(range(1, 21)), type=pa.int64()),
            "grp": pa.array([i % 4 for i in range(20)], type=pa.int64()),
            "val": pa.array([float(i * 10) for i in range(1, 21)], type=pa.float64()),
        }
    )
    db_dir = tmp_path / "db"
    con = warpdb.connect(db_dir=db_dir, backend=default_backend())
    con.sql("SET jit_threshold = 0")
    con.register_arrow("ms", tbl)
    res = con.sql(
        "SELECT id, val FROM ms "
        "WHERE val > (SELECT AVG(val) FROM ms) "
        "AND grp IN (SELECT grp FROM ms GROUP BY grp HAVING SUM(val) > 500.0) "
        "ORDER BY id"
    )
    assert res.stats.backend != "eval"
    rows = res.fetchall()
    drows = duckdb.sql(
        "SELECT id, val FROM tbl "
        "WHERE val > (SELECT AVG(val) FROM tbl) "
        "AND grp IN (SELECT grp FROM tbl GROUP BY grp HAVING SUM(val) > 500.0) "
        "ORDER BY id"
    ).fetchall()
    assert rows == drows
    fb_dir = db_dir / "_out_fb"
    assert not fb_dir.exists() or list(fb_dir.iterdir()) == []
    con.close()


@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary required for --diff-opt")
def test_ftlc_diff_opt_radix_topk_zero_ub(tmp_path: Path) -> None:
    rng = np.random.default_rng(88)
    n = 120_000
    tbl = pa.table(
        {
            "k": pa.array(rng.integers(0, 60_000, size=n, dtype=np.int64)),
            "v": pa.array(rng.uniform(1.0, 100.0, size=n).astype(np.float64)),
        }
    )
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register_arrow("r", tbl)
    sql = "SELECT k, SUM(v) AS sv, COUNT(*) AS c FROM r GROUP BY k ORDER BY sv DESC, k ASC LIMIT 12"
    cpp_src = con.generate_cpp(sql, bake_table_paths=True)
    src_path = tmp_path / "radix_topk_diff_opt.cpp"
    src_path.write_text(cpp_src, encoding="utf-8")
    ok, out = warpdb.verify_ftlc_diff_opt(src_path, ["--quiet"])
    assert ok, f"ftlc --diff-opt detected divergence on Radix Top-K:\n{out}"
    con.close()


def test_version_bump_0_7_0_everywhere(tmp_path: Path) -> None:
    ver = warpdb.__version__
    assert tuple(int(x) for x in ver.split(".")) >= (0, 7, 0)
    con = warpdb.connect(db_dir=tmp_path / "db")
    assert con.sql("PRAGMA version").fetchall() == [(ver,)]
    con.close()
    p = subprocess.run([str(CLI_BIN), "--version"], capture_output=True, text=True, check=True)
    assert ver in p.stdout

