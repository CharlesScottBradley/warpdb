#!/usr/bin/env python3
"""Milestone 8 (v0.7.0) Ecosystem & Performance Hunt #3 Benchmark Harness.

Measures and locks raw metrics for all Milestone 8 kill gates:
  G8-1: Remote httpfs & mock-S3 SigV4 streaming Range-request Parquet (<15% byte transfer, 0-compile footer COUNT(*), LRU cache)
  G8-2: Live PostgreSQL wire protocol (pgwire v3) server throughput via psycopg (Simple & Extended parameterized queries)
  G8-3: 20M-row inline C++23 UDAF compile (<30ms FTLC) & execution speedup vs DuckDB Python UDF (>50x target) + ftlc --diff-opt
  Perf Hunt #3: Zero-disk 16MB kernel SHM output slab IPC overhead & Top-K pushdown
"""

from __future__ import annotations

import argparse
import hashlib
import hmac
import http.server
import json
import os
import platform
import shutil
import socket
import socketserver
import statistics
import subprocess
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple
from urllib.parse import urlsplit

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
import psycopg

import warpdb

REPO_ROOT = Path(__file__).resolve().parents[1]
CLI_BIN = REPO_ROOT / "build" / "warpdb"

WAVG_BODY = """
struct State { double sw = 0.0; double w = 0.0; };
static inline void update(State& s, double x, double wt) { s.sw += x * wt; s.w += wt; }
static inline void merge(State& a, const State& b) { a.sw += b.sw; a.w += b.w; }
static inline double finalize(const State& s) { return s.w > 0.0 ? s.sw / s.w : 0.0; }
"""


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
    raise TimeoutError(f"Server on 127.0.0.1:{port} not ready after {timeout_s}s")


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
        [method, path, query, canonical_headers, signed_hdr_str, payload_hash]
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


class RangeServer:
    def __init__(self, files: Dict[str, bytes], require_sigv4: Optional[Tuple[str, str, str]] = None) -> None:
        self.files = files
        self.require_sigv4 = require_sigv4
        self.requests = 0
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
                    if "=" in kv:
                        k, v = kv.strip().split("=", 1)
                        parts[k.strip()] = v.strip()
                cred = parts.get("Credential", "").split("/")
                if len(cred) != 5 or cred[0] != exp_key or cred[2] != exp_reg or cred[3] != "s3":
                    self.send_response(403)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return False
                signed_hdrs = [h.strip().lower() for h in parts.get("SignedHeaders", "").split(";") if h.strip()]
                low_hdrs = {k.lower(): v for k, v in self.headers.items()}
                sp = urlsplit(self.path)
                expected_sig = _sigv4_expected(
                    method,
                    sp.path,
                    sp.query,
                    low_hdrs,
                    signed_hdrs,
                    self.headers.get("x-amz-date", ""),
                    cred[1],
                    exp_reg,
                    "s3",
                    exp_sec,
                    self.headers.get("x-amz-content-sha256", ""),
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
                        start = max(0, total - int(b_s))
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
                            parent.requests += 1
                    else:
                        with parent.lock:
                            parent.requests += 1
                else:
                    self.send_response(200)
                    self.send_header("Accept-Ranges", "bytes")
                    self.send_header("Content-Length", str(total))
                    self.end_headers()
                    if not head_only:
                        self.wfile.write(blob)
                        with parent.lock:
                            parent.bytes_sent += total
                            parent.requests += 1
                    else:
                        with parent.lock:
                            parent.requests += 1

            def do_HEAD(self) -> None:
                self._serve(True)

            def do_GET(self) -> None:
                self._serve(False)

        class Server(socketserver.ThreadingTCPServer):
            allow_reuse_address = True
            daemon_threads = True

        self._srv = Server(("127.0.0.1", 0), Handler)
        self.port = int(self._srv.server_address[1])
        self._thread = threading.Thread(target=self._srv.serve_forever, daemon=True)
        self._thread.start()

    def reset(self) -> None:
        with self.lock:
            self.requests = 0
            self.bytes_sent = 0
            self.sigv4_verified = 0

    def close(self) -> None:
        self._srv.shutdown()
        self._srv.server_close()


def bench_g8_1_httpfs_s3(work_dir: Path) -> Dict[str, Any]:
    rng = np.random.default_rng(2026)
    n_groups = 64
    rows_per_rg = 8192
    grps, vals, ids, p1, p2, p3, p4 = [], [], [], [], [], [], []
    off = 0
    for g in range(n_groups):
        grps.append(np.full(rows_per_rg, g, dtype=np.int64))
        vals.append(rng.uniform(1.0, 1000.0, size=rows_per_rg).astype(np.float64))
        ids.append(np.arange(off, off + rows_per_rg, dtype=np.int64))
        base = rng.integers(0, 10_000_000, size=rows_per_rg, dtype=np.int64)
        p1.append(base)
        p2.append(base * 3 + 1)
        p3.append(base * 5 + 7)
        p4.append(base * 7 + 13)
        off += rows_per_rg
    tbl = pa.table(
        {
            "id": pa.array(np.concatenate(ids)),
            "grp": pa.array(np.concatenate(grps)),
            "val": pa.array(np.concatenate(vals)),
            "p1": pa.array(np.concatenate(p1)),
            "p2": pa.array(np.concatenate(p2)),
            "p3": pa.array(np.concatenate(p3)),
            "p4": pa.array(np.concatenate(p4)),
        }
    )
    pq_path = work_dir / "remote_events.parquet"
    pq.write_table(tbl, pq_path, row_group_size=rows_per_rg, compression="snappy")
    raw = pq_path.read_bytes()
    file_bytes = len(raw)

    d_exp = duckdb.sql(
        f"SELECT grp, COUNT(*) AS cnt, SUM(val) AS sv FROM '{pq_path}' WHERE grp = 7 GROUP BY grp"
    ).fetchall()

    # 1. HTTP footer COUNT(*) and selective Range Parquet + LRU cache hit
    http_srv = RangeServer({"/lake/events.parquet": raw, "/lake/events_sel.parquet": raw})
    ak = "AKIABENCHKEY0001"
    sk = "BenchSecretKeyForSigV4Audit0000123456"
    s3_srv = RangeServer({"/bucket/events.parquet": raw}, require_sigv4=(ak, sk, "us-east-1"))
    try:
        con = warpdb.connect(db_dir=work_dir / "db_http")
        u_cnt = f"http://127.0.0.1:{http_srv.port}/lake/events.parquet"
        t0 = time.perf_counter()
        rc = con.sql(f"SELECT COUNT(*) FROM '{u_cnt}'")
        cnt_wall = (time.perf_counter() - t0) * 1000.0
        cnt_bytes = http_srv.bytes_sent
        cnt_reqs = http_srv.requests
        cnt_ok = rc.fetchall() == [(tbl.num_rows,)] and rc.stats.compile_ms == 0.0

        http_srv.reset()
        u_sel = f"http://127.0.0.1:{http_srv.port}/lake/events_sel.parquet"
        t0 = time.perf_counter()
        rs = con.sql(f"SELECT grp, COUNT(*) AS cnt, SUM(val) AS sv FROM '{u_sel}' WHERE grp = 7 GROUP BY grp")
        sel_wall = (time.perf_counter() - t0) * 1000.0
        sel_rows = rs.fetchall()
        sel_bytes = http_srv.bytes_sent
        sel_reqs = http_srv.requests
        sel_ok = (
            len(sel_rows) == 1
            and sel_rows[0][0] == d_exp[0][0]
            and sel_rows[0][1] == d_exp[0][1]
            and abs(sel_rows[0][2] - d_exp[0][2]) < 1e-4
        )

        # LRU cache repeat
        http_srv.reset()
        t0 = time.perf_counter()
        rs2 = con.sql(f"SELECT grp, COUNT(*) AS cnt, SUM(val) AS sv FROM '{u_sel}' WHERE grp = 7 GROUP BY grp")
        lru_wall = (time.perf_counter() - t0) * 1000.0
        _ = rs2.fetchall()
        lru_reqs = http_srv.requests
        lru_bytes = http_srv.bytes_sent

        # Mock-S3 SigV4 selective query
        con.sql(
            f"CREATE SECRET bench_s3 (TYPE S3, KEY_ID '{ak}', SECRET '{sk}', "
            f"REGION 'us-east-1', ENDPOINT '127.0.0.1:{s3_srv.port}', URL_STYLE 'path', USE_SSL false)"
        )
        t0 = time.perf_counter()
        rs3 = con.sql(
            "SELECT grp, COUNT(*) AS cnt, SUM(val) AS sv FROM 's3://bucket/events.parquet' WHERE grp = 7 GROUP BY grp"
        )
        s3_wall = (time.perf_counter() - t0) * 1000.0
        s3_rows = rs3.fetchall()
        s3_bytes = s3_srv.bytes_sent
        s3_reqs = s3_srv.requests
        s3_sig = s3_srv.sigv4_verified
        s3_ok = (
            len(s3_rows) == 1
            and s3_rows[0][0] == d_exp[0][0]
            and s3_rows[0][1] == d_exp[0][1]
            and abs(s3_rows[0][2] - d_exp[0][2]) < 1e-4
        )
        con.close()

        # Standalone FTLC CLI against S3 SigV4
        s3_srv.reset()
        cli_sql = (
            f"CREATE SECRET cs (TYPE S3, KEY_ID '{ak}', SECRET '{sk}', REGION 'us-east-1', "
            f"ENDPOINT '127.0.0.1:{s3_srv.port}', URL_STYLE 'path', USE_SSL false); "
            "SELECT grp, COUNT(*) AS cnt FROM 's3://bucket/events.parquet' WHERE grp = 7 GROUP BY grp;"
        )
        p = subprocess.run(
            [str(CLI_BIN), "--db", str(work_dir / "db_cli_s3"), "-q", "--format", "csv", "-c", cli_sql],
            capture_output=True,
            text=True,
            check=True,
        )
        cli_ok = p.stdout.strip().splitlines()[-1].strip() == f"7,{rows_per_rg}"
        cli_ratio_pct = round(100.0 * s3_srv.bytes_sent / file_bytes, 3)

        return {
            "num_rows": tbl.num_rows,
            "num_row_groups": n_groups,
            "file_bytes": file_bytes,
            "footer_count_star": {
                "bytes_transferred": cnt_bytes,
                "transfer_ratio_pct": round(100.0 * cnt_bytes / file_bytes, 3),
                "http_requests": cnt_reqs,
                "compile_ms": round(rc.stats.compile_ms, 3),
                "wall_ms": round(cnt_wall, 3),
                "parity_ok": cnt_ok,
            },
            "http_selective_range": {
                "bytes_transferred": sel_bytes,
                "transfer_ratio_pct": round(100.0 * sel_bytes / file_bytes, 3),
                "http_requests": sel_reqs,
                "wall_ms": round(sel_wall, 3),
                "lru_cached_wall_ms": round(lru_wall, 3),
                "lru_cached_http_requests": lru_reqs,
                "lru_cached_bytes": lru_bytes,
                "parity_ok": sel_ok,
            },
            "s3_sigv4_selective_range": {
                "bytes_transferred": s3_bytes,
                "transfer_ratio_pct": round(100.0 * s3_bytes / file_bytes, 3),
                "http_requests": s3_reqs,
                "sigv4_verified_requests": s3_sig,
                "wall_ms": round(s3_wall, 3),
                "parity_ok": s3_ok,
            },
            "standalone_cli_s3_sigv4": {
                "transfer_ratio_pct": cli_ratio_pct,
                "sigv4_verified_requests": s3_srv.sigv4_verified,
                "parity_ok": cli_ok,
            },
        }
    finally:
        http_srv.close()
        s3_srv.close()


def bench_g8_2_pgwire(work_dir: Path) -> Dict[str, Any]:
    db_dir = work_dir / "db_pg"
    rng = np.random.default_rng(77)
    n = 1_000_000
    tbl = pa.table(
        {
            "region": pa.array(rng.integers(0, 16, size=n, dtype=np.int64)),
            "amount": pa.array(rng.uniform(1.0, 500.0, size=n).astype(np.float64)),
        }
    )
    con = warpdb.connect(db_dir=db_dir, backend="ftlc")
    con.register("orders_pg", tbl)
    con.sql("CREATE TABLE orders_pg_p AS SELECT * FROM orders_pg")
    con.close()

    port = _free_port()
    proc = subprocess.Popen(
        [str(CLI_BIN), "serve", str(db_dir), "--host", "127.0.0.1", "--port", str(port), "--backend", "ftlc"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        _wait_tcp(port, timeout_s=10.0)
        simple_ms: List[float] = []
        ext_ms: List[float] = []
        errors = 0
        with psycopg.connect(host="127.0.0.1", port=port, user="warpdb", dbname="warpdb", autocommit=True) as conn:
            with conn.cursor() as cur:
                # Warmup
                cur.execute("SELECT region, COUNT(*), SUM(amount) FROM orders_pg_p WHERE region = 3 GROUP BY region")
                _ = cur.fetchall()
                cur.execute("SELECT region, COUNT(*), SUM(amount) FROM orders_pg_p WHERE region = %s GROUP BY region", (3,))
                _ = cur.fetchall()

                # Simple Query benchmark (50 iterations)
                for _ in range(50):
                    t0 = time.perf_counter()
                    cur.execute("SELECT region, COUNT(*), SUM(amount) FROM orders_pg_p WHERE region = 3 GROUP BY region")
                    r = cur.fetchall()
                    simple_ms.append((time.perf_counter() - t0) * 1000.0)
                    if len(r) != 1:
                        errors += 1

                # Extended Query parameterized benchmark (100 iterations cycling $1 = 0..15)
                for i in range(100):
                    t0 = time.perf_counter()
                    cur.execute(
                        "SELECT region, COUNT(*), SUM(amount) FROM orders_pg_p WHERE region = %s GROUP BY region",
                        (i % 16,),
                    )
                    r = cur.fetchall()
                    ext_ms.append((time.perf_counter() - t0) * 1000.0)
                    if len(r) != 1 or r[0][0] != (i % 16):
                        errors += 1

        psql_ok: Optional[bool] = None
        psql_bin = shutil.which("psql")
        if psql_bin:
            p = subprocess.run(
                [
                    psql_bin,
                    "-h",
                    "127.0.0.1",
                    "-p",
                    str(port),
                    "-U",
                    "warpdb",
                    "-d",
                    "warpdb",
                    "-At",
                    "-c",
                    "SELECT COUNT(*) FROM orders_pg_p",
                ],
                capture_output=True,
                text=True,
                check=True,
            )
            psql_ok = p.stdout.strip() == str(n)

        simple_ms.sort()
        ext_ms.sort()
        s_p50 = statistics.median(simple_ms)
        e_p50 = statistics.median(ext_ms)
        return {
            "table_rows": n,
            "protocol_errors": errors,
            "simple_query_50x": {
                "p50_ms": round(s_p50, 3),
                "p95_ms": round(simple_ms[int(len(simple_ms) * 0.95)], 3),
                "qps": round(1000.0 / s_p50, 1),
            },
            "extended_param_100x": {
                "p50_ms": round(e_p50, 3),
                "p95_ms": round(ext_ms[int(len(ext_ms) * 0.95)], 3),
                "qps": round(1000.0 / e_p50, 1),
            },
            "psql_verified": psql_ok,
        }
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2.0)


def bench_g8_3_udaf_20m(work_dir: Path) -> Dict[str, Any]:
    rng = np.random.default_rng(42)
    n = 20_000_000
    g = rng.integers(0, 64, size=n, dtype=np.int64)
    x = rng.uniform(1.0, 1000.0, size=n).astype(np.float64)
    w = rng.uniform(0.1, 10.0, size=n).astype(np.float64)
    tbl = pa.table({"g": pa.array(g), "x": pa.array(x), "w": pa.array(w)})

    con = warpdb.connect(db_dir=work_dir / "db_udaf", backend="ftlc")
    con.register("t20m", tbl)
    con.sql(f"CREATE AGGREGATE wavg(x DOUBLE, w DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ {WAVG_BODY} $$")
    sql = "SELECT g, wavg(x, w) AS wa FROM t20m GROUP BY g ORDER BY g"

    # Cold compile + exec
    r_cold = con.sql(sql, use_cache=False)
    compile_ms = r_cold.stats.compile_ms
    w_rows = r_cold.fetchall()

    # Warm runs (5x median, symmetric end-to-end .fetchall())
    _ = con.sql(sql).fetchall()
    exec_times: List[float] = []
    wall_times: List[float] = []
    for _ in range(5):
        t0 = time.perf_counter()
        rw = con.sql(sql)
        _ = rw.fetchall()
        wall_times.append((time.perf_counter() - t0) * 1000.0)
        exec_times.append(rw.stats.exec_ms)

    # ftlc --diff-opt UB audit on a 20K slice with identical query/UDAF
    small_tbl = pa.table({"g": pa.array(g[:20_000]), "x": pa.array(x[:20_000]), "w": pa.array(w[:20_000])})
    con.register("tsm", small_tbl)
    diff_cpp = con.generate_cpp("SELECT g, wavg(x, w) AS wa FROM tsm GROUP BY g ORDER BY g", bake_table_paths=True)
    diff_src = work_dir / "udaf_diff.cpp"
    diff_src.write_text(diff_cpp, encoding="utf-8")
    con.close()
    diff_ok, _ = warpdb.verify_ftlc_diff_opt(diff_src, ["--quiet"])

    # DuckDB native SQL baseline on all 20M rows (1 warmup + 5 timed reps)
    dcon = duckdb.connect()
    dcon.register("t20m", tbl)
    d_rows = dcon.sql("SELECT g, SUM(x * w) / SUM(w) AS wa FROM t20m GROUP BY g ORDER BY g").fetchall()
    d_native_ms: List[float] = []
    for _ in range(5):
        t0 = time.perf_counter()
        d_rows = dcon.sql("SELECT g, SUM(x * w) / SUM(w) AS wa FROM t20m GROUP BY g ORDER BY g").fetchall()
        d_native_ms.append((time.perf_counter() - t0) * 1000.0)

    max_diff = max(abs(wr[1] - dr[1]) for wr, dr in zip(w_rows, d_rows))
    parity_ok = len(w_rows) == len(d_rows) == 64 and max_diff < 1e-9

    # DuckDB Python scalar UDF baseline (computing weighted product per row across 20M rows)
    def py_mul(a: float, b: float) -> float:
        return a * b

    dcon.create_function("py_mul", py_mul, ["DOUBLE", "DOUBLE"], "DOUBLE")
    # Time full 20M rows directly (no extrapolation!)
    t0 = time.perf_counter()
    d_py_rows = dcon.sql("SELECT g, SUM(py_mul(x, w)) / SUM(w) AS wa FROM t20m GROUP BY g ORDER BY g").fetchall()
    duckdb_py_udf_ms = (time.perf_counter() - t0) * 1000.0
    assert len(d_py_rows) == 64
    dcon.close()

    w_exec = statistics.median(exec_times)
    w_wall = statistics.median(wall_times)
    d_nat = statistics.median(d_native_ms)

    return {
        "num_rows": n,
        "num_groups": 64,
        "warpdb_ftlc_compile_ms": round(compile_ms, 3),
        "warpdb_exec_ms": round(w_exec, 3),
        "warpdb_wall_ms": round(w_wall, 3),
        "warpdb_rows_per_sec": int(n / (w_exec / 1000.0)),
        "duckdb_native_sql_ms": round(d_nat, 3),
        "duckdb_python_udf_ms": round(duckdb_py_udf_ms, 3),
        "speedup_vs_duckdb_python_udf_x": round(duckdb_py_udf_ms / w_wall, 1),
        "speedup_vs_duckdb_native_sql_x": round(d_nat / w_wall, 2),
        "max_abs_diff": float(f"{max_diff:.3e}"),
        "parity_ok": parity_ok,
        "ftlc_diff_opt_ok": diff_ok,
    }


def bench_perf_hunt_3_shm_and_topk(work_dir: Path) -> Dict[str, Any]:
    rng = np.random.default_rng(99)
    n = 1_000_000
    tbl = pa.table(
        {
            "k": pa.array(rng.integers(0, 64, size=n, dtype=np.int64)),
            "rk": pa.array(rng.integers(0, 100_000, size=n, dtype=np.int64)),
            "v": pa.array(rng.uniform(1.0, 500.0, size=n).astype(np.float64)),
        }
    )
    db_dir = work_dir / "db_shm"
    con = warpdb.connect(db_dir=db_dir, backend="ftlc")
    con.register("t1m", tbl)

    q_fast = "SELECT k, COUNT(*) AS c, SUM(v) AS sv FROM t1m WHERE k < 8 GROUP BY k ORDER BY k"
    _ = con.sql(q_fast, use_worker=True).fetchall()
    _ = con.sql(q_fast, use_worker=False).fetchall()

    shm_wall, shm_exec, oneshot_wall = [], [], []
    for _ in range(15):
        t0 = time.perf_counter()
        r = con.sql(q_fast, use_worker=True)
        shm_wall.append((time.perf_counter() - t0) * 1000.0)
        shm_exec.append(r.stats.exec_ms)
    for _ in range(15):
        t0 = time.perf_counter()
        _ = con.sql(q_fast, use_worker=False)
        oneshot_wall.append((time.perf_counter() - t0) * 1000.0)

    fb_dir = db_dir / "_out_fb"
    fb_files = len(list(fb_dir.iterdir())) if fb_dir.exists() else 0

    # Top-K pushdown on 100K-group Radix GROUP BY ORDER BY sv DESC LIMIT 20
    q_topk = "SELECT rk, SUM(v) AS sv, COUNT(*) AS c FROM t1m GROUP BY rk ORDER BY sv DESC, rk ASC LIMIT 20"
    _ = con.sql(q_topk).fetchall()
    tk_wall, tk_exec = [], []
    for _ in range(7):
        t0 = time.perf_counter()
        r = con.sql(q_topk)
        tk_wall.append((time.perf_counter() - t0) * 1000.0)
        tk_exec.append(r.stats.exec_ms)
    con.close()

    dcon = duckdb.connect()
    dcon.register("t1m", tbl)
    d_tk = []
    for _ in range(7):
        t0 = time.perf_counter()
        _ = dcon.sql(q_topk).fetchall()
        d_tk.append((time.perf_counter() - t0) * 1000.0)
    dcon.close()

    sw = statistics.median(shm_wall)
    se = statistics.median(shm_exec)
    ow = statistics.median(oneshot_wall)
    return {
        "shm_slab_ipc": {
            "shm_wall_ms": round(sw, 3),
            "shm_exec_ms": round(se, 3),
            "shm_ipc_overhead_ms": round(max(0.0, sw - se), 3),
            "oneshot_disk_wall_ms": round(ow, 3),
            "wall_speedup_vs_oneshot_x": round(ow / sw, 2),
            "disk_fallback_files": fb_files,
        },
        "radix_topk_100k_groups": {
            "warpdb_wall_ms": round(statistics.median(tk_wall), 3),
            "warpdb_exec_ms": round(statistics.median(tk_exec), 3),
            "duckdb_wall_ms": round(statistics.median(d_tk), 3),
            "speedup_vs_duckdb_x": round(statistics.median(d_tk) / statistics.median(tk_wall), 2),
        },
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True, help="Output JSON path")
    args = ap.parse_args()

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    ftlc_ver = ""
    ftlc_bin = warpdb.resolve_compiler_binary("ftlc")
    if ftlc_bin:
        p = subprocess.run([str(ftlc_bin), "--version"], capture_output=True, text=True)
        ftlc_ver = (p.stdout or p.stderr).strip().splitlines()[0]

    with tempfile.TemporaryDirectory(prefix="warpdb_m8_bench_") as td:
        work = Path(td)
        print("[1/4] Running G8-1 httpfs / S3 SigV4 Range Parquet benchmark...")
        g8_1 = bench_g8_1_httpfs_s3(work)
        print("[2/4] Running G8-2 pgwire v3 server throughput benchmark...")
        g8_2 = bench_g8_2_pgwire(work)
        print("[3/4] Running G8-3 20M-row inline C++23 UDAF benchmark...")
        g8_3 = bench_g8_3_udaf_20m(work)
        print("[4/4] Running Perf Hunt #3 SHM IPC & Top-K pushdown benchmark...")
        ph3 = bench_perf_hunt_3_shm_and_topk(work)

    payload = {
        "warpdb_version": warpdb.__version__,
        "platform": {
            "system": platform.system(),
            "machine": platform.machine(),
            "cpu_count": os.cpu_count(),
            "python": platform.python_version(),
            "duckdb": duckdb.__version__,
            "psycopg": psycopg.__version__,
            "ftlc": ftlc_ver,
        },
        "g8_1_httpfs_s3": g8_1,
        "g8_2_pgwire_v3": g8_2,
        "g8_3_udaf_20m": g8_3,
        "perf_hunt_3_shm_topk": ph3,
    }
    out_path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    print(f"Wrote locked Milestone 8 ecosystem results to {out_path.name}")
    print(json.dumps(payload, indent=2))


if __name__ == "__main__":
    main()
