"""Comprehensive C++23 Sanitizer Audit Driver (macOS UBSan + Linux ASan/UBSan).

Exercises CLI, storage v4 (WAL/tombstones/checkpoint/vacuum/transactions/DDL),
native Parquet/CSV/JSON readers & writers, memory-limited spill, httpfs + SigV4 + CR/LF guards,
multi-way joins/windows/CTEs/subqueries/ASOF/UDFs/UDAFs, and live pgwire (legitimate + hostile frames)
under the sanitizer-instrumented `build/warpdb_{ubsan,asan}` binary.
"""

from __future__ import annotations

import argparse
import http.server
import json
import os
import platform
import socket
import socketserver
import struct
import subprocess
import tempfile
import threading
import time
import zlib
from pathlib import Path
from typing import Any, Dict, List, Tuple

import pyarrow as pa
import pyarrow.parquet as pq

REPO_ROOT = Path(__file__).resolve().parent.parent
SAN_MARKERS = (
    "runtime error:",
    "AddressSanitizer",
    "UndefinedBehaviorSanitizer",
    "LeakSanitizer",
    "ERROR: AddressSanitizer",
    "SUMMARY: AddressSanitizer",
    "SUMMARY: UndefinedBehaviorSanitizer",
)


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _wait_tcp(port: int, timeout_s: float = 15.0) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise TimeoutError(f"Timed out waiting for sanitizer server on port {port}")


def _check_san_output(label: str, stderr: str, rc: int, expect_zero: bool = True) -> None:
    for m in SAN_MARKERS:
        if m in stderr:
            raise RuntimeError(f"Sanitizer error detected in [{label}]:\n{stderr}")
    if expect_zero and rc != 0:
        raise RuntimeError(f"Sanitizer check [{label}] exited with rc={rc}:\n{stderr}")


def _run_cli(
    bin_path: Path,
    args: List[str],
    env: Dict[str, str],
    label: str,
    expect_zero: bool = True,
) -> Tuple[int, str, str]:
    proc = subprocess.run(
        [str(bin_path), *args],
        capture_output=True,
        text=True,
        env=env,
        timeout=120,
    )
    _check_san_output(label, proc.stderr, proc.returncode, expect_zero=expect_zero)
    return proc.returncode, proc.stdout, proc.stderr


def _start_http_range_server(blob: bytes) -> Tuple[socketserver.ThreadingTCPServer, int]:
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, format: str, *args: Any) -> None:
            del format, args

        def _serve(self, head_only: bool) -> None:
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
                    end = min(total - 1, int(b_s) if b_s else total - 1)
                chunk = blob[start : end + 1]
                self.send_response(206)
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Range", f"bytes {start}-{end}/{total}")
                self.send_header("Content-Length", str(len(chunk)))
                self.end_headers()
                if not head_only:
                    self.wfile.write(chunk)
            else:
                self.send_response(200)
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Length", str(total))
                self.end_headers()
                if not head_only:
                    self.wfile.write(blob)

        def do_HEAD(self) -> None:
            self._serve(True)

        def do_GET(self) -> None:
            self._serve(False)

    class Server(socketserver.ThreadingTCPServer):
        allow_reuse_address = True
        daemon_threads = True

    srv = Server(("127.0.0.1", 0), Handler)
    port = int(srv.server_address[1])
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv, port


def run_audit(mode: str) -> Dict[str, Any]:
    bin_path = REPO_ROOT / "build" / (f"warpdb_{mode}")
    if not bin_path.is_file():
        raise FileNotFoundError(f"Sanitizer binary not found: {bin_path} (run `make {mode}`)")

    env = os.environ.copy()
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"
    if mode == "asan":
        env["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=1:abort_on_error=0:strict_string_checks=1"

    checks_passed: List[str] = []
    t0 = time.monotonic()

    with tempfile.TemporaryDirectory(prefix=f"warpdb_san_{mode}_") as td:
        tmp = Path(td)
        db_dir = tmp / "db"
        pq_path = tmp / "data.parquet"
        csv_path = tmp / "data.csv"
        json_path = tmp / "data.jsonl"
        out_pq = tmp / "out.parquet"
        out_csv = tmp / "out.csv"

        # Prepare test files
        n = 4096
        tbl = pa.table(
            {
                "id": pa.array(list(range(n)), type=pa.int64()),
                "grp": pa.array([i % 32 for i in range(n)], type=pa.int64()),
                "val": pa.array([None if i % 17 == 0 else float(i % 100) * 1.25 for i in range(n)], type=pa.float64()),
                "tag": pa.array(
                    [None if i % 19 == 0 else (f"s{i%7}" if i % 2 == 0 else f"long_german_string_payload_{i%23:02d}") for i in range(n)],
                    type=pa.string(),
                ),
            }
        )
        pq.write_table(tbl, pq_path, row_group_size=1024, compression="snappy")
        csv_path.write_text("k,name,score\n1,alpha,10.5\n2,beta_long_string_val,20.25\n3,gamma,30.0\n", encoding="utf-8")
        json_path.write_text(
            '{"id":1,"grp":1,"meta":"hello"}\n{"id":2,"grp":2,"meta":"world_long_string_payload"}\n{"id":3,"grp":1,"meta":null}\n',
            encoding="utf-8",
        )

        # Check 1: v4 DML, WAL, checkpoint, vacuum, multi-table transactions, DDL
        sql_tx = (
            "CREATE TABLE t_a (id BIGINT NOT NULL, g INT, v DOUBLE, s VARCHAR);"
            "CREATE TABLE t_b (k BIGINT, lbl VARCHAR);"
            "INSERT INTO t_a VALUES (1, 1, 10.5, 'short'), (2, 1, NULL, 'long_german_string_over_twelve'), (3, 2, 30.0, '');"
            "INSERT INTO t_b VALUES (1, 'one'), (2, 'two');"
            "BEGIN;"
            "UPDATE t_a SET v = 99.0 WHERE id = 1;"
            "DELETE FROM t_b WHERE k = 2;"
            "CREATE TABLE t_tmp (z INT);"
            "INSERT INTO t_tmp VALUES (7);"
            "ALTER TABLE t_a ADD COLUMN extra INT DEFAULT 5;"
            "ROLLBACK;"
            "BEGIN;"
            "UPDATE t_a SET v = 25.0 WHERE id = 1;"
            "INSERT INTO t_b VALUES (3, 'three');"
            "COMMIT;"
            "CHECKPOINT;"
            "VACUUM t_a ORDER BY id ASC;"
            "SELECT a.id, a.v, a.s, b.lbl FROM t_a a LEFT JOIN t_b b ON a.id = b.k ORDER BY a.id;"
        )
        _, out1, _ = _run_cli(bin_path, ["--db", str(db_dir), "--format", "csv", "-c", sql_tx], env, "dml_tx_ddl_vacuum")
        assert "1,25,short,one" in out1, f"Unexpected tx output: {out1!r}"
        checks_passed.append("dml_tx_ddl_vacuum")

        # Check 2: Parquet, CSV, JSON readers + COPY TO Parquet/CSV + analytics/windows/CTEs/setops/UDFs/UDAFs
        sql_io = (
            f"SELECT grp, COUNT(*), SUM(val), MEDIAN(val) FROM read_parquet('{pq_path}') WHERE grp < 8 GROUP BY grp ORDER BY grp;"
            f"SELECT * FROM read_csv('{csv_path}') ORDER BY k;"
            f"SELECT * FROM read_json('{json_path}') ORDER BY id;"
            f"COPY (SELECT id, grp, val, tag FROM read_parquet('{pq_path}') WHERE id < 200) TO '{out_pq}' (FORMAT PARQUET);"
            f"COPY (SELECT id, grp, val FROM read_parquet('{pq_path}') WHERE id < 50) TO '{out_csv}' (FORMAT CSV);"
            f"SELECT COUNT(*) FROM read_parquet('{out_pq}');"
            "WITH w AS (SELECT id, grp, ROW_NUMBER() OVER (PARTITION BY grp ORDER BY id DESC) AS rn FROM "
            f"read_parquet('{pq_path}') WHERE id < 300) SELECT COUNT(*) FROM w WHERE rn <= 2;"
            "CREATE FUNCTION san_udf(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return x * 2.0 + 1.0; $$;"
            "CREATE AGGREGATE san_udaf(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ "
            "struct State { double s = 0.0; }; "
            "static inline void update(State& st, double v) { st.s += v; } "
            "static inline void merge(State& a, const State& b) { a.s += b.s; } "
            "static inline double finalize(const State& st) { return st.s; } $$;"
            f"SELECT grp, san_udaf(san_udf(val)) FROM read_parquet('{pq_path}') WHERE val IS NOT NULL AND grp < 4 GROUP BY grp ORDER BY grp;"
        )
        _run_cli(bin_path, ["--db", str(db_dir), "--format", "csv", "-c", sql_io], env, "io_analytics_udf_udaf")
        checks_passed.append("io_analytics_udf_udaf")

        # Check 3: Memory-limited spill + FULL/RIGHT/ASOF joins + set ops + Zstd Parquet
        pq_zstd = tmp / "zstd.parquet"
        pq.write_table(tbl, pq_zstd, row_group_size=1024, compression="zstd")
        sql_spill = (
            "SET memory_limit = '512KB';"
            f"SELECT id, tag, SUM(val) FROM read_parquet('{pq_zstd}') GROUP BY id, tag ORDER BY id LIMIT 10;"
            "CREATE TABLE j_l (k BIGINT, ts BIGINT, lv DOUBLE);"
            "CREATE TABLE j_r (k BIGINT, ts BIGINT, rv DOUBLE);"
            "INSERT INTO j_l VALUES (1, 10, 1.0), (1, 25, 2.0), (2, 15, 3.0), (3, 30, 4.0);"
            "INSERT INTO j_r VALUES (1, 5, 10.0), (1, 20, 20.0), (2, 20, 30.0), (4, 10, 40.0);"
            "SELECT l.k, r.k FROM j_l l FULL OUTER JOIN j_r r ON l.k = r.k ORDER BY l.k NULLS LAST, r.k NULLS LAST;"
            "SELECT l.k, l.ts, r.rv FROM j_l l ASOF JOIN j_r r ON l.k = r.k AND l.ts >= r.ts ORDER BY l.k, l.ts;"
            "SELECT k FROM j_l INTERSECT SELECT k FROM j_r ORDER BY k;"
            "SELECT k FROM j_l EXCEPT SELECT k FROM j_r ORDER BY k;"
        )
        _run_cli(bin_path, ["--db", str(db_dir), "--format", "csv", "-c", sql_spill], env, "spill_zstd_joins_asof")
        checks_passed.append("spill_zstd_joins_asof")

        # Check 4: httpfs Range-request + AWS SigV4 + CR/LF rejection
        srv, hport = _start_http_range_server(pq_path.read_bytes())
        try:
            sql_http = (
                f"CREATE SECRET s_san (TYPE S3, KEY_ID 'AKIA_TEST', SECRET 'SECRET_TEST', REGION 'us-east-1', "
                f"ENDPOINT '127.0.0.1:{hport}', URL_STYLE 'path', USE_SSL false);"
                "PRAGMA secrets;"
                "SELECT grp, COUNT(*) FROM read_parquet('s3://bkt/data.parquet') WHERE grp = 5 GROUP BY grp;"
            )
            _, out_h, _ = _run_cli(bin_path, ["--db", str(db_dir), "--format", "csv", "-c", sql_http], env, "httpfs_sigv4")
            assert "5,128" in out_h, f"Unexpected httpfs output: {out_h!r}"
            assert "SECRET_TEST" not in out_h and "AKIA_TEST" not in out_h
            # CR/LF injection rejected cleanly without UB/ASan issue
            _run_cli(
                bin_path,
                ["--db", str(db_dir), "-c", f"SELECT * FROM read_parquet('http://127.0.0.1:{hport}/a.parquet\r\nX-Bad: 1')"],
                env,
                "httpfs_crlf_reject",
                expect_zero=False,
            )
        finally:
            srv.shutdown()
            srv.server_close()
        checks_passed.append("httpfs_sigv4_and_crlf")

        # Check 5: Live pgwire server under sanitizer (legitimate + hostile/malformed TCP frames)
        pport = _free_port()
        pg_proc = subprocess.Popen(
            [str(bin_path), "serve", str(tmp / "pg_san_db"), "--host", "127.0.0.1", "--port", str(pport), "--threads", "2"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        try:
            _wait_tcp(pport, timeout_s=15.0)
            # Send hostile frames over raw socket
            with socket.create_connection(("127.0.0.1", pport), timeout=5.0) as s:
                raw_body = struct.pack("!I", 196608) + b"unterminated_startup_no_nul"
                s.sendall(struct.pack("!I", len(raw_body) + 4) + raw_body)
                s.recv(64)

            with socket.create_connection(("127.0.0.1", pport), timeout=5.0) as s:
                s.settimeout(5.0)
                st_body = struct.pack("!I", 196608) + b"user\x00warpdb\x00database\x00warpdb\x00\x00"
                s.sendall(struct.pack("!I", len(st_body) + 4) + st_body)
                # Drain until ReadyForQuery 'Z'
                buf = b""
                while b"Z\x00\x00\x00\x05" not in buf:
                    chunk = s.recv(4096)
                    if not chunk:
                        break
                    buf += chunk
                # Hostile Parse + Bind + Describe + Execute + Close + oversized frame
                p_valid = b"s0\x00SELECT $1\x00" + struct.pack("!H", 0)
                s.sendall(b"P" + struct.pack("!I", 4 + len(p_valid)) + p_valid)
                s.sendall(b"B" + struct.pack("!I", 4 + 6) + b"\x00s0\x00" + struct.pack("!H", 5000))
                s.sendall(b"S" + struct.pack("!I", 4))
                s.sendall(b"D" + struct.pack("!I", 4 + 4) + b"Pbad")
                s.sendall(b"S" + struct.pack("!I", 4))
                s.sendall(b"E" + struct.pack("!I", 4 + 2) + b"p\x00")
                s.sendall(b"S" + struct.pack("!I", 4))
                s.sendall(b"Q" + struct.pack("!I", 32 * 1024 * 1024))
                time.sleep(0.15)

            # Legitimate psycopg client + transactions + default UDF block check
            import psycopg

            with psycopg.connect(host="127.0.0.1", port=pport, user="warpdb", dbname="warpdb", autocommit=False) as conn:
                with conn.cursor() as cur:
                    cur.execute("CREATE TABLE pt (id INT, v DOUBLE, s VARCHAR)")
                    cur.execute("INSERT INTO pt VALUES (1, 1.5, 'abc'), (2, 2.5, 'long_string_payload_here')")
                conn.commit()
                with conn.cursor() as cur:
                    cur.execute("UPDATE pt SET v = 999.0 WHERE id = 1")
                conn.rollback()
                with conn.cursor() as cur:
                    cur.execute("SELECT id, v, s FROM pt WHERE id = %s", (1,))
                    assert cur.fetchone() == (1, 1.5, "abc")
                    try:
                        cur.execute("CREATE FUNCTION bad(x INT) RETURNS INT LANGUAGE CPP AS $$ return x; $$")
                        raise AssertionError("Expected InsufficientPrivilege")
                    except psycopg.errors.InsufficientPrivilege:
                        pass
                conn.rollback()
        finally:
            pg_proc.terminate()
            _, pg_err = pg_proc.communicate(timeout=15)
            _check_san_output("pgwire_server", pg_err, 0, expect_zero=False)
        checks_passed.append("pgwire_hostile_and_psycopg_tx")

        # Check 6: Nested columnar types (LIST/STRUCT/MAP), Dremel Parquet R/W, UNNEST, ARRAY_AGG, nested JSON
        nested_pq = tmp / "nested.parquet"
        nested_pq_out = tmp / "nested_out.parquet"
        nested_json = tmp / "nested.jsonl"
        ntbl = pa.table(
            {
                "id": pa.array([1, 2, 3], type=pa.int64()),
                "nums": pa.array([[10, 20], [], [30, None, 40]], type=pa.list_(pa.int64())),
                "info": pa.array(
                    [{"a": 100, "b": "short"}, {"a": 200, "b": "long_nested_string_val"}, None],
                    type=pa.struct([("a", pa.int64()), ("b", pa.string())]),
                ),
                "kv": pa.array(
                    [[("k1", 1), ("k2", 2)], [], [("long_map_key_val", 9)]],
                    type=pa.map_(pa.string(), pa.int64()),
                ),
            }
        )
        pq.write_table(ntbl, nested_pq)
        nested_json.write_text(
            '{"id":1,"user":{"name":"alice","age":30},"tags":["a","b"]}\n'
            '{"id":2,"user":{"name":"bob_long_name_value","age":40},"tags":["c"]}\n',
            encoding="utf-8",
        )
        sql_nested_1 = (
            f"CREATE TABLE nt AS SELECT * FROM read_parquet('{nested_pq}');"
            "SELECT id, info.a, info.b, kv['k1'] FROM nt ORDER BY id;"
        )
        _, out_n1, _ = _run_cli(bin_path, ["--db", str(db_dir), "--format", "csv", "-c", sql_nested_1], env, "nested_struct_map")
        assert "1,100,short,1" in out_n1, f"Unexpected nested output: {out_n1!r}"
        sql_nested_2 = (
            "SELECT id, UNNEST(nums) AS x FROM nt ORDER BY id, x NULLS LAST;"
            "SELECT id, ARRAY_AGG(x) FROM (SELECT id, UNNEST(nums) AS x FROM nt) sub GROUP BY id ORDER BY id;"
            f"COPY (SELECT id, nums, info, kv FROM nt) TO '{nested_pq_out}' (FORMAT PARQUET);"
            f"SELECT id, info.a FROM read_parquet('{nested_pq_out}') ORDER BY id;"
        )
        _, out_n2, _ = _run_cli(bin_path, ["--db", str(db_dir), "--format", "csv", "-c", sql_nested_2], env, "nested_unnest_parquet_rt")
        assert "1,100" in out_n2 and "2,200" in out_n2, f"Unexpected nested roundtrip output: {out_n2!r}"
        _, out_n3, _ = _run_cli(
            bin_path,
            ["--db", str(db_dir), "--format", "csv", "-c", f"SELECT id, user.name, user.age FROM read_json('{nested_json}') ORDER BY id;"],
            env,
            "nested_json",
        )
        assert "alice,30" in out_n3, f"Unexpected nested JSON output: {out_n3!r}"
        checks_passed.append("nested_types_dremel_json")

        # Check 7: Delta Lake (_delta_log time travel) + Apache Iceberg v2 (Avro OCF deflate manifests)
        def _avro_zz(v: int) -> bytes:
            u = (v << 1) ^ (v >> 63)
            out = bytearray()
            while u >= 0x80:
                out.append((u & 0x7F) | 0x80)
                u >>= 7
            out.append(u)
            return bytes(out)

        def _avro_b(b: bytes) -> bytes:
            return _avro_zz(len(b)) + b

        def _write_avro(p: Path, schema_d: dict, payload: bytes, cnt: int) -> None:
            sync = b"WARPDB_SAN_SYNC!"
            hdr = bytearray(b"Obj\x01")
            meta = {b"avro.schema": json.dumps(schema_d).encode("utf-8"), b"avro.codec": b"deflate"}
            hdr += _avro_zz(len(meta))
            for k, v in meta.items():
                hdr += _avro_b(k) + _avro_b(v)
            hdr += _avro_zz(0) + sync
            comp = zlib.compressobj(level=6, wbits=-zlib.MAX_WBITS)
            blk = comp.compress(payload) + comp.flush()
            hdr += _avro_zz(cnt) + _avro_zz(len(blk)) + blk + sync
            p.write_bytes(bytes(hdr))

        dt_root = tmp / "san_delta"
        (dt_root / "_delta_log").mkdir(parents=True)
        dt_p0 = dt_root / "part0.parquet"
        dt_p1 = dt_root / "part1.parquet"
        pq.write_table(pa.table({"id": pa.array([1, 2], type=pa.int64()), "v": pa.array([10.0, 20.0], type=pa.float64())}), dt_p0)
        pq.write_table(pa.table({"id": pa.array([3], type=pa.int64()), "v": pa.array([30.0], type=pa.float64())}), dt_p1)
        (dt_root / "_delta_log" / "00000000000000000000.json").write_text(
            json.dumps({"protocol": {"minReaderVersion": 1, "minWriterVersion": 2}}) + "\n"
            + json.dumps({"metaData": {"id": "san", "format": {"provider": "parquet"}, "schemaString": "{\"type\":\"struct\",\"fields\":[]}", "partitionColumns": []}}) + "\n"
            + json.dumps({"add": {"path": "part0.parquet", "partitionValues": {}, "size": dt_p0.stat().st_size, "modificationTime": 1, "dataChange": True}}) + "\n",
            encoding="utf-8",
        )
        (dt_root / "_delta_log" / "00000000000000000001.json").write_text(
            json.dumps({"add": {"path": "part1.parquet", "partitionValues": {}, "size": dt_p1.stat().st_size, "modificationTime": 2, "dataChange": True}}) + "\n",
            encoding="utf-8",
        )

        ice_root = tmp / "san_iceberg"
        (ice_root / "metadata").mkdir(parents=True)
        (ice_root / "data").mkdir(parents=True)
        ice_dp = ice_root / "data" / "f0.parquet"
        pq.write_table(pa.table({"id": pa.array([7, 8], type=pa.int64()), "v": pa.array([70.5, 80.5], type=pa.float64())}), ice_dp)
        m_schema = {
            "type": "record",
            "name": "manifest_entry",
            "fields": [
                {"name": "status", "type": "int"},
                {
                    "name": "data_file",
                    "type": {
                        "type": "record",
                        "name": "r2",
                        "fields": [
                            {"name": "content", "type": "int"},
                            {"name": "file_path", "type": "string"},
                            {"name": "file_format", "type": "string"},
                            {"name": "record_count", "type": "long"},
                            {"name": "file_size_in_bytes", "type": "long"},
                        ],
                    },
                },
            ],
        }
        m_path = ice_root / "metadata" / "m0.avro"
        m_payload = (
            _avro_zz(1)
            + _avro_zz(0)
            + _avro_b(str(ice_dp).encode("utf-8"))
            + _avro_b(b"PARQUET")
            + _avro_zz(2)
            + _avro_zz(ice_dp.stat().st_size)
        )
        _write_avro(m_path, m_schema, m_payload, 1)
        ml_schema = {
            "type": "record",
            "name": "manifest_file",
            "fields": [
                {"name": "manifest_path", "type": "string"},
                {"name": "manifest_length", "type": "long"},
                {"name": "partition_spec_id", "type": "int"},
                {"name": "content", "type": "int"},
                {"name": "added_files_count", "type": "int"},
                {"name": "existing_files_count", "type": "int"},
            ],
        }
        ml_path = ice_root / "metadata" / "ml0.avro"
        ml_payload = (
            _avro_b(str(m_path).encode("utf-8"))
            + _avro_zz(m_path.stat().st_size)
            + _avro_zz(0)
            + _avro_zz(0)
            + _avro_zz(1)
            + _avro_zz(0)
        )
        _write_avro(ml_path, ml_schema, ml_payload, 1)
        (ice_root / "metadata" / "v1.metadata.json").write_text(
            json.dumps(
                {
                    "format-version": 2,
                    "table-uuid": "00000000-0000-0000-0000-000000000002",
                    "location": str(ice_root),
                    "current-snapshot-id": 101,
                    "schemas": [
                        {
                            "schema-id": 0,
                            "type": "struct",
                            "fields": [
                                {"id": 1, "name": "id", "required": False, "type": "long"},
                                {"id": 2, "name": "v", "required": False, "type": "double"},
                            ],
                        }
                    ],
                    "current-schema-id": 0,
                    "snapshots": [{"snapshot-id": 101, "manifest-list": str(ml_path)}],
                }
            ),
            encoding="utf-8",
        )
        (ice_root / "metadata" / "version-hint.text").write_text("1\n", encoding="utf-8")

        _, out_l1, _ = _run_cli(bin_path, ["--db", str(db_dir), "--format", "csv", "-c", f"SELECT COUNT(*), SUM(v) FROM delta_scan('{dt_root}');"], env, "lakehouse_delta_latest")
        _, out_l2, _ = _run_cli(bin_path, ["--db", str(db_dir), "--format", "csv", "-c", f"SELECT COUNT(*), SUM(v) FROM delta_scan('{dt_root}') VERSION AS OF 0;"], env, "lakehouse_delta_v0")
        _, out_l3, _ = _run_cli(bin_path, ["--db", str(db_dir), "--format", "csv", "-c", f"SELECT COUNT(*), SUM(v) FROM iceberg_scan('{ice_root}') SNAPSHOT AS OF 101;"], env, "lakehouse_iceberg_avro")
        assert "3,60" in out_l1 and "2,30" in out_l2 and "2,151" in out_l3, f"Unexpected lakehouse outputs: {out_l1!r} / {out_l2!r} / {out_l3!r}"
        checks_passed.append("lakehouse_delta_iceberg_avro")

        # Check 8: Standard C ADBC 1.1.0 driver (`libwarpdb_adbc_{mode}`) under sanitizer
        lib_ext = "dylib" if platform.system() == "Darwin" else "so"
        adbc_lib = REPO_ROOT / "build" / f"libwarpdb_adbc_{mode}.{lib_ext}"
        if adbc_lib.is_file():
            cxx = os.environ.get("WARPDB_SAN_CXX") or ("clang++" if platform.system() == "Darwin" else "g++")
            adbc_src = tmp / "adbc_san_smoke.cpp"
            adbc_bin = tmp / "adbc_san_smoke"
            adbc_src.write_text(
                """#include <cassert>
#include <cstring>
#include <cstdio>
#include "warpdb/adbc.h"

extern "C" AdbcStatusCode WarpdbAdbcDriverInit(int version, void* raw_driver, struct AdbcError* error);

static void drain_stream(struct ArrowArrayStream* st) {
    struct ArrowSchema sc{};
    assert(st->get_schema(st, &sc) == 0);
    if (sc.release) sc.release(&sc);
    while (true) {
        struct ArrowArray ar{};
        assert(st->get_next(st, &ar) == 0);
        if (!ar.release) break;
        ar.release(&ar);
    }
    if (st->release) st->release(st);
}

int main() {
    struct AdbcDriver drv{};
    struct AdbcError err{};
    assert(WarpdbAdbcDriverInit(ADBC_VERSION_1_1_0, &drv, &err) == ADBC_STATUS_OK);

    struct AdbcDatabase db{};
    assert(drv.DatabaseNew(&db, &err) == ADBC_STATUS_OK);
    assert(drv.DatabaseInit(&db, &err) == ADBC_STATUS_OK);

    struct AdbcConnection conn{};
    assert(drv.ConnectionNew(&conn, &err) == ADBC_STATUS_OK);
    assert(drv.ConnectionInit(&conn, &db, &err) == ADBC_STATUS_OK);

    struct ArrowArrayStream info_s{};
    assert(drv.ConnectionGetInfo(&conn, nullptr, 0, &info_s, &err) == ADBC_STATUS_OK);
    drain_stream(&info_s);

    struct ArrowArrayStream tt_s{};
    assert(drv.ConnectionGetTableTypes(&conn, &tt_s, &err) == ADBC_STATUS_OK);
    drain_stream(&tt_s);

    struct AdbcStatement stmt{};
    assert(drv.StatementNew(&conn, &stmt, &err) == ADBC_STATUS_OK);
    assert(drv.StatementSetSqlQuery(&stmt, "CREATE TABLE t_adbc (id BIGINT, v DOUBLE, s VARCHAR)", &err) == ADBC_STATUS_OK);
    int64_t rows_aff = -1;
    assert(drv.StatementExecuteQuery(&stmt, nullptr, &rows_aff, &err) == ADBC_STATUS_OK);

    assert(drv.StatementSetSqlQuery(&stmt, "INSERT INTO t_adbc VALUES (1, 12.5, 'alpha'), (2, 27.5, 'long_adbc_string_val')", &err) == ADBC_STATUS_OK);
    assert(drv.StatementExecuteQuery(&stmt, nullptr, &rows_aff, &err) == ADBC_STATUS_OK);

    assert(drv.StatementSetSqlQuery(&stmt, "SELECT id, v, s FROM t_adbc ORDER BY id", &err) == ADBC_STATUS_OK);
    assert(drv.StatementPrepare(&stmt, &err) == ADBC_STATUS_OK);
    struct ArrowArrayStream q_s{};
    assert(drv.StatementExecuteQuery(&stmt, &q_s, &rows_aff, &err) == ADBC_STATUS_OK);
    drain_stream(&q_s);

    struct ArrowArrayStream obj_s{};
    assert(drv.ConnectionGetObjects(&conn, ADBC_OBJECT_DEPTH_ALL, nullptr, nullptr, nullptr, nullptr, nullptr, &obj_s, &err) == ADBC_STATUS_OK);
    drain_stream(&obj_s);

    assert(drv.StatementRelease(&stmt, &err) == ADBC_STATUS_OK);
    assert(drv.ConnectionRelease(&conn, &err) == ADBC_STATUS_OK);
    assert(drv.DatabaseRelease(&db, &err) == ADBC_STATUS_OK);
    if (drv.release) assert(drv.release(&drv, &err) == ADBC_STATUS_OK);
    if (err.release) err.release(&err);
    std::puts("ADBC_SAN_OK");
    return 0;
}
""",
                encoding="utf-8",
            )
            san_flags = (
                ["-fsanitize=address,undefined"]
                if mode == "asan"
                else ["-fsanitize=undefined", "-fno-sanitize-recover=all"]
            )
            cmd = [
                cxx,
                "-std=c++23",
                "-O1",
                "-g",
                "-fno-omit-frame-pointer",
                *san_flags,
                f"-I{REPO_ROOT / 'cpp' / 'include'}",
                str(adbc_src),
                str(adbc_lib),
                f"-Wl,-rpath,{REPO_ROOT / 'build'}",
                "-o",
                str(adbc_bin),
                "-pthread",
            ]
            subprocess.run(cmd, check=True, capture_output=True, text=True)
            proc_adbc = subprocess.run([str(adbc_bin)], capture_output=True, text=True, env=env, timeout=60)
            _check_san_output("adbc_driver_sanitizer", proc_adbc.stderr, proc_adbc.returncode, expect_zero=True)
            assert "ADBC_SAN_OK" in proc_adbc.stdout, proc_adbc.stdout
            checks_passed.append("adbc_driver_sanitizer")

        # Check 9: v1.4.0 daily-driver idioms, tiny-table eval tier, multi-statement, and psql catalog introspection
        sql_v14 = (
            "CREATE TABLE dd_t (id BIGINT NOT NULL, grp VARCHAR, val DOUBLE, d DATE);"
            "INSERT INTO dd_t VALUES (1, '  a  ', 10.5, DATE '2026-01-01'), (2, 'xxbxx', NULL, DATE '2026-01-10'), (3, 'a', 29.5, DATE '2026-02-01');"
            "DELETE FROM dd_t WHERE id = 2;"
            "INSERT INTO dd_t VALUES (4, 'c', 50.0, DATE '2026-03-01');"
            "SELECT grp, COUNT(*), SUM(val), AVG(val), MIN(d + INTERVAL '7 days') FROM dd_t GROUP BY grp ORDER BY grp;"
            "SELECT * FROM (VALUES (1, 'x'), (2, 'y')) AS vt(k, v) ORDER BY k;"
            "SELECT * FROM generate_series(1, 10, 2);"
            "SELECT * FROM range(DATE '2026-01-01', DATE '2026-01-05', INTERVAL '1 day');"
            "SUMMARIZE dd_t;"
            "SELECT ltrim('  hi  '), rtrim('  hi  '), btrim('xxhixx', 'x'), "
            "string_split('a,b,c', ','), map_keys(MAP {'a': 1, 'b': 2}), map_values(MAP {'a': 1, 'b': 2}), "
            "map_entries(MAP {'a': 1, 'b': 2}), list_transform([1, 2, 3], x -> x * 10), list_filter([1, 2, 3, 4], x -> x % 2 = 0);"
            "SELECT x, first_value(x) OVER (ORDER BY x), last_value(x) OVER (ORDER BY x), "
            "nth_value(x, 2) OVER (ORDER BY x), ntile(2) OVER (ORDER BY x), "
            "percent_rank() OVER (ORDER BY x), cume_dist() OVER (ORDER BY x) "
            "FROM (VALUES (10), (20), (20), (30)) AS wt(x) ORDER BY x;"
        )
        _, out_v14, _ = _run_cli(bin_path, ["--db", str(tmp / "dd_san_db"), "--format", "csv", "-c", sql_v14], env, "daily_driver_eval_and_idioms")
        assert "10,10,10,,1,0,0.25" in out_v14 or "10,10,10" in out_v14, f"Unexpected v1.4 sanitizer output: {out_v14!r}"

        # Also exercise psql-style pg_catalog & information_schema.columns introspection under sanitizer
        pport2 = _free_port()
        pg_proc2 = subprocess.Popen(
            [str(bin_path), "serve", str(tmp / "dd_san_db"), "--host", "127.0.0.1", "--port", str(pport2), "--threads", "2", "--allow-cpp-udf"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        try:
            _wait_tcp(pport2, timeout_s=15.0)
            import psycopg  # type: ignore

            with psycopg.connect(f"host=127.0.0.1 port={pport2} user=warpdb dbname=warpdb", autocommit=True) as pcon2:
                pcon2.execute("CREATE VIEW dd_v AS SELECT * FROM dd_t")
                pcon2.execute("CREATE FUNCTION dd_f(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return x + 1.0; $$")
                c_rows = pcon2.execute("SELECT table_name, column_name, data_type FROM information_schema.columns").fetchall()
                assert any(r[0] == "dd_t" and r[1] == "id" for r in c_rows)
                p_rows = pcon2.execute(
                    "SELECT n.nspname, p.proname, pg_catalog.pg_get_function_result(p.oid), "
                    "pg_catalog.pg_get_function_arguments(p.oid), p.prokind "
                    "FROM pg_catalog.pg_proc p LEFT JOIN pg_catalog.pg_namespace n ON n.oid = p.pronamespace"
                ).fetchall()
                assert any(r[1] == "dd_f" for r in p_rows)
                r_rows = pcon2.execute(
                    "SELECT c.oid, n.nspname, c.relname FROM pg_catalog.pg_class c "
                    "LEFT JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
                    "WHERE c.relname OPERATOR(pg_catalog.~) '^(dd_t)$'"
                ).fetchall()
                assert len(r_rows) == 1
                oid = r_rows[0][0]
                a_rows = pcon2.execute(
                    f"SELECT a.attname, pg_catalog.format_type(a.atttypid, a.atttypmod), '', a.attnotnull, '', '', '', a.attstorage "
                    f"FROM pg_catalog.pg_attribute a WHERE a.attrelid = '{oid}'"
                ).fetchall()
                assert len(a_rows) == 4
        finally:
            pg_proc2.terminate()
            _, pg_err2 = pg_proc2.communicate(timeout=15)
            _check_san_output("pgwire_psql_introspection_san", pg_err2, 0, expect_zero=False)
        checks_passed.append("daily_driver_eval_and_idioms")

        # Check 10: v1.4.1 pre-release security hardening probes under sanitizer
        sec_db = tmp / "sec_san_db"
        # 10a: Deep SQL nesting (4000 parens), unterminated literals, invalid SET backend
        deep_sql = "SELECT " + ("(" * 4000) + "1" + (")" * 4000)
        _run_cli(bin_path, ["--db", str(sec_db), "-c", deep_sql], env, "sec_deep_sql_depth", expect_zero=False)
        _run_cli(bin_path, ["--db", str(sec_db), "-c", "SELECT 'unterminated"], env, "sec_unterminated_str", expect_zero=False)
        _run_cli(bin_path, ["--db", str(sec_db), "-c", 'SELECT "unterminated'], env, "sec_unterminated_ident", expect_zero=False)
        _run_cli(bin_path, ["--db", str(sec_db), "-c", "SET backend = 'bogus_backend'"], env, "sec_bad_backend", expect_zero=False)
        # 10b: Table path traversal rejection
        _run_cli(bin_path, ["--db", str(sec_db), "-c", 'CREATE TABLE "../escape_tbl" (a INT)'], env, "sec_table_traversal", expect_zero=False)
        # 10c: Deep JSON nesting (1000 levels) rejected cleanly without stack overflow
        deep_json = tmp / "deep_san.json"
        deep_json.write_text(("[" * 1000) + "1" + ("]" * 1000), encoding="utf-8")
        _run_cli(bin_path, ["--db", str(sec_db), "-c", f"SELECT * FROM read_json('{deep_json}')"], env, "sec_deep_json", expect_zero=False)
        # 10d: Crafted Parquet Thrift overflow & bad Snappy varint rejected cleanly without UB/OOM
        bad_pq = tmp / "bad_thrift_san.parquet"
        bad_thrift = b"\x18\xff\xff\xff\xff\x07"
        bad_pq.write_bytes(b"PAR1" + bad_thrift + struct.pack("<I", len(bad_thrift)) + b"PAR1")
        _run_cli(bin_path, ["--db", str(sec_db), "-c", f"SELECT * FROM read_parquet('{bad_pq}')"], env, "sec_bad_parquet", expect_zero=False)
        # 10e: Delta ../ path traversal rejected cleanly
        bad_dt = tmp / "bad_delta_san"
        (bad_dt / "_delta_log").mkdir(parents=True)
        (bad_dt / "_delta_log" / "00000000000000000000.json").write_text(
            json.dumps({"protocol": {"minReaderVersion": 1, "minWriterVersion": 2}}) + "\n"
            + json.dumps({"metaData": {"id": "bd", "format": {"provider": "parquet"}, "schemaString": "{\"type\":\"struct\",\"fields\":[]}", "partitionColumns": []}}) + "\n"
            + json.dumps({"add": {"path": "../../data.parquet", "partitionValues": {}, "size": 100, "modificationTime": 1, "dataChange": True}}) + "\n",
            encoding="utf-8",
        )
        _run_cli(bin_path, ["--db", str(sec_db), "-c", f"SELECT * FROM delta_scan('{bad_dt}')"], env, "sec_delta_traversal", expect_zero=False)
        # 10f: Modulo edge cases (% 0 -> NULL, INT64_MIN % -1 -> 0) across eval & compiled + --emit-cpp
        sql_mod = (
            "CREATE TABLE mod_t (a BIGINT, b BIGINT);"
            "INSERT INTO mod_t VALUES (10, 0), (-9223372036854775807 - 1, -1), (10, 3);"
            "SET jit_threshold = 8192;"
            "SELECT a % b FROM mod_t ORDER BY b;"
            "SET jit_threshold = 0;"
            "SELECT a % b FROM mod_t ORDER BY b;"
        )
        _, out_mod, _ = _run_cli(bin_path, ["--db", str(sec_db), "--format", "csv", "-c", sql_mod], env, "sec_modulo_eval_compiled")
        assert "0\n" in out_mod and "1\n" in out_mod, f"Unexpected modulo output: {out_mod!r}"
        _, out_emit, _ = _run_cli(bin_path, ["query", "--db", str(sec_db), "--emit-cpp", "-c", "SELECT COUNT(*) FROM mod_t"], env, "sec_emit_cpp")
        assert "int main(" in out_emit, "Expected generated C++ from --emit-cpp"
        # 10g: Checked UDF structural escapes (brace breakout, #include, State dtor) rejected cleanly
        _run_cli(
            bin_path,
            ["--db", str(sec_db), "--udf-policy", "checked", "-c", "CREATE FUNCTION bad_b(x INT) RETURNS INT LANGUAGE CPP AS $$ return x; } int main_esc(){return 0;} int f(int y){ return y; $$"],
            env,
            "sec_udf_brace_breakout",
            expect_zero=False,
        )
        _run_cli(
            bin_path,
            ["--db", str(sec_db), "--udf-policy", "checked", "-c", "CREATE FUNCTION bad_inc(x INT) RETURNS INT LANGUAGE CPP AS $$ #include \"/etc/hosts\"\nreturn x; $$"],
            env,
            "sec_udf_preprocessor",
            expect_zero=False,
        )
        # 10h: UTF-16 JSON surrogate pairs + unique-key GROUP BY (fd_tracked_slots slot-0) + SUBSTR(TIMESTAMP)
        sur_jsonl = tmp / "surrogates_san.jsonl"
        sur_jsonl.write_text(
            '{"id":1,"msg":"ok \\ud83d\\udd25 \\ud83d\\udc99"}\n'
            '{"id":2,"msg":"lone \\ud83d end"}\n',
            encoding="utf-8",
        )
        _, out_sur, _ = _run_cli(
            bin_path,
            ["--db", str(sec_db), "--format", "csv", "-c", f"SELECT id, msg FROM read_json('{sur_jsonl}') ORDER BY id;"],
            env,
            "sec_json_surrogate_pairs",
        )
        assert "\U0001f525" in out_sur and "\U0001f499" in out_sur and "\ufffd" in out_sur, f"Unexpected surrogate output: {out_sur!r}"
        sql_fd_setup = (
            "CREATE TABLE ev_san (id BIGINT, likes BIGINT, ts TIMESTAMP);"
            "INSERT INTO ev_san VALUES (1, 10, TIMESTAMP '2026-12-08 09:00:00'), (2, 200, TIMESTAMP '2026-12-09 10:00:00');"
            "CHECKPOINT;"
            "SET jit_threshold = 0;"
            "SELECT id, likes, COUNT(*) FROM ev_san GROUP BY id, likes ORDER BY id;"
        )
        _, out_fd, _ = _run_cli(bin_path, ["--db", str(sec_db), "--format", "csv", "-c", sql_fd_setup], env, "sec_fd_slot0")
        assert "2,200,1" in out_fd, f"Unexpected fd output: {out_fd!r}"
        _, out_ts, _ = _run_cli(
            bin_path,
            ["--db", str(sec_db), "--format", "csv", "-c", "SET jit_threshold = 0; SELECT SUBSTR(ts, 1, 10), COUNT(*) FROM ev_san GROUP BY SUBSTR(ts, 1, 10) ORDER BY 1;"],
            env,
            "sec_substr_ts",
        )
        assert "2026-12-08,1" in out_ts and "2026-12-09,1" in out_ts, f"Unexpected ts output: {out_ts!r}"
        checks_passed.append("v1_4_1_security_hardening")

        # Check 11: C ABI (`libwarpdb_{mode}`) + Arrow C Data Interface sliced-struct roundtrip + NULL guards
        capi_lib = REPO_ROOT / "build" / f"libwarpdb_{mode}.{lib_ext}"
        if capi_lib.is_file():
            cxx = os.environ.get("WARPDB_SAN_CXX") or ("clang++" if platform.system() == "Darwin" else "g++")
            capi_src = tmp / "capi_san_smoke.cpp"
            capi_bin = tmp / "capi_san_smoke"
            capi_src.write_text(
                """#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "warpdb/warpdb_c.h"

static void noop_release_schema(struct ArrowSchema* s) { s->release = nullptr; }
static void noop_release_array(struct ArrowArray* a) { a->release = nullptr; }

int main() {
    // 1. NULL session guards must never crash
    assert(warpdb_execute(nullptr, "SELECT 1", "{}") == nullptr);
    assert(warpdb_register_table(nullptr, "t", "/tmp") == -1);
    assert(warpdb_register_udf(nullptr, "f", "[]", "BIGINT", "return 1;", "") == -1);
    assert(warpdb_generate_cpp(nullptr, "SELECT 1", 0) == nullptr);

    // 2. Open in-memory session and register a sliced Arrow Struct column (offset = 1, length = 2)
    warpdb_session_t* sess = warpdb_open("", "", "", 2, 1);
    assert(sess != nullptr);

    int64_t ids[2] = {1, 2};
    int64_t st_a[4] = {10, 20, 30, 40};
    int32_t st_b_offs[5] = {0, 4, 7, 10, 10};
    const char st_b_chars[] = "zeroonetwo";

    const void* id_bufs[2] = {nullptr, ids};
    const void* a_bufs[2] = {nullptr, st_a};
    const void* b_bufs[3] = {nullptr, st_b_offs, st_b_chars};
    const void* st_bufs[1] = {nullptr};
    const void* root_bufs[1] = {nullptr};

    ArrowSchema s_a{"l", "a", nullptr, 0, 0, nullptr, nullptr, noop_release_schema, nullptr};
    ArrowSchema s_b{"u", "b", nullptr, 0, 0, nullptr, nullptr, noop_release_schema, nullptr};
    ArrowSchema* st_s_ch[2] = {&s_a, &s_b};
    ArrowSchema s_st{"+s", "st", nullptr, 0, 2, st_s_ch, nullptr, noop_release_schema, nullptr};
    ArrowSchema s_id{"l", "id", nullptr, 0, 0, nullptr, nullptr, noop_release_schema, nullptr};
    ArrowSchema* root_s_ch[2] = {&s_id, &s_st};
    ArrowSchema root_s{"+s", "", nullptr, 0, 2, root_s_ch, nullptr, noop_release_schema, nullptr};

    ArrowArray a_a{4, 0, 0, 2, 0, a_bufs, nullptr, nullptr, noop_release_array, nullptr};
    ArrowArray a_b{4, 0, 0, 3, 0, b_bufs, nullptr, nullptr, noop_release_array, nullptr};
    ArrowArray* st_a_ch[2] = {&a_a, &a_b};
    ArrowArray a_st{2, 0, 1, 1, 2, st_bufs, st_a_ch, nullptr, noop_release_array, nullptr};
    ArrowArray a_id{2, 0, 0, 2, 0, id_bufs, nullptr, nullptr, noop_release_array, nullptr};
    ArrowArray* root_a_ch[2] = {&a_id, &a_st};
    ArrowArray root_a{2, 0, 0, 1, 2, root_bufs, root_a_ch, nullptr, noop_release_array, nullptr};

    assert(warpdb_register_arrow(sess, "sl_san", &root_s, &root_a) == 0);

    warpdb_result_t* res = warpdb_execute(sess, "SELECT id, st.a, st.b FROM sl_san ORDER BY id", "{}");
    assert(res != nullptr);
    assert(warpdb_result_num_rows(res) == 2);

    ArrowSchema out_s{};
    ArrowArray out_a{};
    assert(warpdb_result_export_arrow(res, &out_s, &out_a) == 0);
    assert(out_a.length == 2 && out_a.n_children == 3);
    const int64_t* got_a = static_cast<const int64_t*>(out_a.children[1]->buffers[1]);
    assert(got_a[0] == 20 && got_a[1] == 30);

    if (out_a.release) out_a.release(&out_a);
    if (out_s.release) out_s.release(&out_s);
    warpdb_result_free(res);
    warpdb_close(sess);
    std::puts("CAPI_SAN_OK");
    return 0;
}
""",
                encoding="utf-8",
            )
            san_flags = (
                ["-fsanitize=address,undefined"]
                if mode == "asan"
                else ["-fsanitize=undefined", "-fno-sanitize-recover=all"]
            )
            cmd = [
                cxx,
                "-std=c++23",
                "-O1",
                "-g",
                "-fno-omit-frame-pointer",
                *san_flags,
                f"-I{REPO_ROOT / 'cpp' / 'include'}",
                str(capi_src),
                str(capi_lib),
                f"-Wl,-rpath,{REPO_ROOT / 'build'}",
                "-o",
                str(capi_bin),
                "-pthread",
            ]
            subprocess.run(cmd, check=True, capture_output=True, text=True)
            proc_capi = subprocess.run([str(capi_bin)], capture_output=True, text=True, env=env, timeout=60)
            _check_san_output("capi_arrow_sanitizer", proc_capi.stderr, proc_capi.returncode, expect_zero=True)
            assert "CAPI_SAN_OK" in proc_capi.stdout, proc_capi.stdout
            checks_passed.append("capi_arrow_sanitizer")

    return {
        "mode": mode,
        "status": "pass",
        "checks_passed": checks_passed,
        "findings": 0,
        "elapsed_s": round(time.monotonic() - t0, 2),
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=["ubsan", "asan"], required=True)
    ap.add_argument("--json-out", default="")
    args = ap.parse_args()
    res = run_audit(args.mode)
    txt = json.dumps(res, indent=2)
    print(txt)
    if args.json_out:
        Path(args.json_out).write_text(txt + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
