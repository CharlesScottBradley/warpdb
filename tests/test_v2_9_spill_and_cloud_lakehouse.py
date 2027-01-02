#!/usr/bin/env python3
"""WarpDB v2.9.0 tests: Complete Out-of-Core Disk Spill & Cloud Lakehouse / Iceberg REST I/O."""

import ctypes
import http.server
import json
import os
import socketserver
import sys
import tempfile
import threading
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

import warpdb


def _find_libwarpdb() -> str:
    for cand in [
        ROOT / "build" / "libwarpdb.dylib",
        ROOT / "build" / "libwarpdb.so",
    ]:
        if cand.exists():
            return str(cand)
    raise RuntimeError("libwarpdb not found under build/")


def _normalize(rows):
    out = []
    for r in rows:
        out.append(tuple(round(x, 6) if isinstance(x, float) else x for x in r))
    return out


def test_complete_out_of_core_spill():
    print("1. Testing Complete Out-of-Core Disk Spill (Grace Join, Spilling Agg, Streaming Ext Sort & DISTINCT ON)...")
    with tempfile.TemporaryDirectory(prefix="warpdb_v29_spill_") as tmp:
        spill_dir = os.path.join(tmp, "spill")
        os.makedirs(spill_dir, exist_ok=True)
        db_dir = os.path.join(tmp, "db")

        con_ref = warpdb.connect(db_dir, threads=4)
        # Build tables with strings, decimals, floats, lists, NULLs, and skewed keys
        con_ref.execute("""
            CREATE TABLE fact AS
            SELECT
                i AS id,
                CASE WHEN i % 17 = 0 THEN NULL ELSE 'key_' || CAST(i % 250 AS VARCHAR) END AS skey,
                CAST(i % 50 AS INTEGER) AS k2,
                CAST((i % 100) * 1.25 AS DECIMAL(12, 2)) AS dec_k,
                CAST((i % 100) * 0.5 AS DOUBLE) AS flt_k,
                CASE WHEN i % 3 = 0 THEN 'hot_skew_key' ELSE 'grp_' || CAST(i % 400 AS VARCHAR) END AS skew_k,
                'payload_' || CAST(i AS VARCHAR) || '_abcdefghijklmno' AS payload,
                (i * 7) % 1000 AS score,
                CAST((i % 50) + 1 AS DOUBLE) AS metric
            FROM range(1, 20001) t(i);
        """)
        con_ref.execute("""
            CREATE TABLE dim AS
            SELECT
                i AS did,
                CASE WHEN i % 19 = 0 THEN NULL ELSE 'key_' || CAST(i % 300 AS VARCHAR) END AS dkey,
                CAST(i % 50 AS INTEGER) AS dk2,
                CAST((i % 100) * 1.25 AS DECIMAL(12, 2)) AS ddec,
                CASE WHEN i <= 9000 THEN 'hot_skew_key' ELSE 'grp_' || CAST(i % 400 AS VARCHAR) END AS dskew,
                'dim_val_' || CAST(i AS VARCHAR) AS dval
            FROM range(1, 15001) t(i);
        """)
        con_ref.execute("""
            CREATE TABLE dim2 AS
            SELECT i AS k2, 'cat_' || CAST(i AS VARCHAR) AS cat_name
            FROM range(0, 60) t(i);
        """)
        con_ref.close()

        con_unlimited = warpdb.connect(db_dir, threads=4)
        con_spill = warpdb.connect(db_dir, threads=4)
        con_spill.execute(f"SET temp_directory = '{spill_dir}'")
        con_spill.execute("SET memory_limit = '2MB'")

        # (a) Grace Hash Join: GERMAN_STRING key + INNER & LEFT + NULLs
        cases = [
            (
                "grace-inner-str",
                "SELECT f.k2, COUNT(*) AS cnt, SUM(f.score) AS s FROM fact f INNER JOIN dim d ON f.skey = d.dkey GROUP BY f.k2 ORDER BY f.k2",
            ),
            (
                "grace-left-str-nulls",
                "SELECT f.k2, COUNT(*) AS cnt, COUNT(d.dval) AS matched FROM fact f LEFT JOIN dim d ON f.skey = d.dkey GROUP BY f.k2 ORDER BY f.k2",
            ),
            (
                "grace-multikey-str-int",
                "SELECT f.k2, COUNT(*) AS cnt FROM fact f INNER JOIN dim d ON f.skey = d.dkey AND f.k2 = d.dk2 GROUP BY f.k2 ORDER BY f.k2",
            ),
            (
                "grace-decimal128-key",
                "SELECT COUNT(*) AS cnt, SUM(f.score) AS s FROM fact f INNER JOIN dim d ON f.dec_k = d.ddec WHERE f.id <= 1000 AND d.did <= 1000",
            ),
            (
                "grace-semi",
                "SELECT COUNT(*) AS cnt, SUM(f.score) AS s FROM fact f WHERE EXISTS (SELECT 1 FROM dim d WHERE d.dkey = f.skey)",
            ),
            (
                "grace-anti-with-nulls",
                "SELECT COUNT(*) AS cnt, SUM(f.score) AS s FROM fact f WHERE NOT EXISTS (SELECT 1 FROM dim d WHERE d.dkey = f.skey)",
            ),
            (
                "grace-full-outer",
                "SELECT COUNT(*) AS total_rows, COUNT(f.id) AS f_cnt, COUNT(d.did) AS d_cnt FROM fact f FULL OUTER JOIN dim d ON f.skey = d.dkey AND f.k2 = d.dk2 WHERE COALESCE(f.id, 1) <= 2000 AND COALESCE(d.did, 1) <= 2000",
            ),
            (
                "grace-right-outer",
                "SELECT COUNT(*) AS total_rows, COUNT(f.id) AS f_cnt, COUNT(d.did) AS d_cnt FROM fact f RIGHT OUTER JOIN dim d ON f.skey = d.dkey AND f.k2 = d.dk2",
            ),
            (
                "grace-skew-recursive-subpart",
                "SELECT f.skew_k, COUNT(*) AS cnt FROM fact f INNER JOIN dim d ON f.skew_k = d.dskew WHERE f.id <= 400 AND d.did <= 9200 GROUP BY f.skew_k ORDER BY f.skew_k LIMIT 20",
            ),
            (
                "grace-multi-join-star",
                "SELECT d2.cat_name, COUNT(*) AS cnt FROM fact f INNER JOIN dim d ON f.skey = d.dkey AND f.k2 = d.dk2 INNER JOIN dim2 d2 ON f.k2 = d2.k2 GROUP BY d2.cat_name ORDER BY d2.cat_name",
            ),
            # (b) General Spilling Hash Aggregation: string keys + non-zero-init & finalizer aggs
            (
                "agg-spill-str-minmax-sum",
                "SELECT skey, COUNT(*) AS c, SUM(score) AS s, MIN(payload) AS mn, MAX(payload) AS mx FROM fact GROUP BY skey ORDER BY skey NULLS FIRST",
            ),
            (
                "agg-spill-count-distinct-str",
                "SELECT skey, COUNT(DISTINCT payload) AS cd, COUNT(DISTINCT k2) AS cdk FROM fact GROUP BY skey ORDER BY skey NULLS FIRST LIMIT 40",
            ),
            (
                "agg-spill-string-agg-ordered",
                "SELECT k2, STRING_AGG(skey, '|' ORDER BY id) AS sa FROM fact WHERE id <= 3000 GROUP BY k2 ORDER BY k2",
            ),
            (
                "agg-spill-array-jsonb-agg",
                "SELECT k2, ARRAY_AGG(score ORDER BY id) AS aa, JSONB_AGG(skey ORDER BY id) AS ja FROM fact WHERE id <= 1500 GROUP BY k2 ORDER BY k2 LIMIT 20",
            ),
            (
                "agg-spill-stddev-argmax",
                "SELECT skey, STDDEV_SAMP(metric) AS sd, ARG_MAX(payload, id) AS top_p FROM fact GROUP BY skey ORDER BY skey NULLS FIRST LIMIT 30",
            ),
            # (c) Streaming External Merge Sort with varlen strings & DISTINCT ON
            (
                "ext-sort-varlen-str",
                "SELECT id, skey, payload, score FROM fact ORDER BY skey NULLS LAST, score DESC, id ASC LIMIT 5000",
            ),
            (
                "ext-sort-distinct-on-str",
                "SELECT DISTINCT ON (skey) skey, id, payload, score FROM fact ORDER BY skey NULLS LAST, score DESC, id ASC",
            ),
        ]

        spilled_any = 0
        for tag, sql in cases:
            r_ref = con_unlimited.sql(sql)
            r_sp = con_spill.sql(sql)
            rows_ref = _normalize(r_ref.fetchall())
            rows_sp = _normalize(r_sp.fetchall())
            assert rows_ref == rows_sp, (
                f"[{tag}] Spill parity mismatch!\n"
                f"ref_rows={len(rows_ref)} sp_rows={len(rows_sp)}\n"
                f"ref[:5]={rows_ref[:5]}\nsp[:5]={rows_sp[:5]}"
            )
            st = r_sp.stats
            if st.spilled_bytes > 0:
                spilled_any += 1
            print(f"  [PASS] {tag} (spilled_bytes={st.spilled_bytes}, spill_files={st.spill_files})")

        assert spilled_any >= 10, f"Expected >= 10 queries to actually spill to disk, got {spilled_any}"

        # Verify zero leftover .spill files in temp_directory
        leftovers = [f for f in os.listdir(spill_dir) if f.endswith(".spill")]
        assert not leftovers, f"Leaked spill files in temp_directory: {leftovers}"

        con_unlimited.close()
        con_spill.close()
    print("  [PASS] Complete Out-of-Core Spill verified with zero temp leaks!")


class _MockCloudState:
    def __init__(self):
        self.lock = threading.Lock()
        self.objects: dict[str, bytes] = {}
        self.headers_seen: list[tuple[str, str, dict[str, str]]] = []
        self.tables: dict[tuple[str, str], dict] = {}
        self.warehouse_base = ""


def _make_mock_handler(state: _MockCloudState):
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def _record(self, method: str):
            hdrs = {k.lower(): v for k, v in self.headers.items()}
            with state.lock:
                state.headers_seen.append((method, self.path, hdrs))
            return hdrs

        def do_HEAD(self):
            self._record("HEAD")
            path = self.path.split("?", 1)[0]
            with state.lock:
                data = state.objects.get(path)
            if data is None:
                self.send_response(404)
                self.end_headers()
                return
            self.send_response(200)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Accept-Ranges", "bytes")
            self.end_headers()

        def do_GET(self):
            self._record("GET")
            path = self.path.split("?", 1)[0]
            if path == "/v1/config":
                body = json.dumps({"defaults": {}, "overrides": {}}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            if path.startswith("/v1/namespaces/") and "/tables/" in path:
                rest = path[len("/v1/namespaces/"):]
                ns, tbl = rest.split("/tables/", 1)
                with state.lock:
                    meta = state.tables.get((ns, tbl))
                if meta is None:
                    self.send_response(404)
                    self.send_header("Content-Length", "2")
                    self.end_headers()
                    self.wfile.write(b"{}")
                    return
                body = json.dumps({"metadata-location": meta["location"] + "/metadata/rest.metadata.json", "metadata": meta}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return

            with state.lock:
                data = state.objects.get(path)
            if data is None:
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            rng = self.headers.get("Range")
            if rng and rng.startswith("bytes="):
                lo_s, hi_s = rng[6:].split("-", 1)
                lo = int(lo_s)
                hi = int(hi_s) if hi_s else len(data) - 1
                chunk = data[lo : hi + 1]
                self.send_response(206)
                self.send_header("Content-Range", f"bytes {lo}-{lo + len(chunk) - 1}/{len(data)}")
                self.send_header("Content-Length", str(len(chunk)))
                self.end_headers()
                self.wfile.write(chunk)
                return
            self.send_response(200)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_PUT(self):
            hdrs = self._record("PUT")
            path = self.path.split("?", 1)[0]
            cl = int(self.headers.get("Content-Length", "0"))
            data = self.rfile.read(cl) if cl > 0 else b""
            with state.lock:
                if hdrs.get("if-none-match") == "*" and path in state.objects:
                    self.send_response(412)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                state.objects[path] = data
            self.send_response(200)
            self.send_header("ETag", '"mock-etag-1"')
            self.send_header("Content-Length", "0")
            self.end_headers()

        def do_POST(self):
            self._record("POST")
            path = self.path.split("?", 1)[0]
            cl = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(cl) if cl > 0 else b"{}"
            req = json.loads(raw.decode())
            # Create table: POST /v1/namespaces/{ns}/tables
            if path.startswith("/v1/namespaces/") and path.endswith("/tables"):
                ns = path[len("/v1/namespaces/") : -len("/tables")]
                tbl = req["name"]
                loc = f"{state.warehouse_base}/wh/{ns}/{tbl}"
                meta = {
                    "format-version": 2,
                    "table-uuid": "11111111-2222-4333-8444-555555555555",
                    "location": loc,
                    "last-sequence-number": 0,
                    "last-updated-ms": 0,
                    "last-column-id": len(req["schema"]["fields"]),
                    "current-schema-id": 0,
                    "schemas": [req["schema"]],
                    "default-spec-id": 0,
                    "partition-specs": [{"spec-id": 0, "fields": []}],
                    "default-sort-order-id": 0,
                    "sort-orders": [{"order-id": 0, "fields": []}],
                    "snapshots": [],
                    "snapshot-log": [],
                    "refs": {},
                }
                with state.lock:
                    state.tables[(ns, tbl)] = meta
                body = json.dumps({"metadata-location": loc + "/metadata/v0.metadata.json", "metadata": meta}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return

            # Commit table: POST /v1/namespaces/{ns}/tables/{tbl}
            if path.startswith("/v1/namespaces/") and "/tables/" in path:
                rest = path[len("/v1/namespaces/"):]
                ns, tbl = rest.split("/tables/", 1)
                with state.lock:
                    meta = state.tables.get((ns, tbl))
                    if meta is None:
                        self.send_response(404)
                        self.end_headers()
                        return
                    for r in req.get("requirements", []):
                        if r.get("type") == "assert-ref-snapshot-id":
                            cur_sid = meta.get("current-snapshot-id", None)
                            if cur_sid != r.get("snapshot-id"):
                                self.send_response(409)
                                self.send_header("Content-Length", "0")
                                self.end_headers()
                                return
                    for u in req.get("updates", []):
                        act = u.get("action")
                        if act == "add-snapshot":
                            snap = u["snapshot"]
                            meta["snapshots"].append(snap)
                            meta["last-sequence-number"] = snap["sequence-number"]
                        elif act == "set-snapshot-ref":
                            meta["current-snapshot-id"] = u["snapshot-id"]
                            meta["refs"][u["ref-name"]] = {
                                "snapshot-id": u["snapshot-id"],
                                "type": u["type"],
                            }
                    body = json.dumps({"metadata-location": meta["location"] + "/metadata/rest.metadata.json", "metadata": meta}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return

            self.send_response(404)
            self.end_headers()

    return Handler


def test_cloud_lakehouse_and_iceberg_rest():
    print("2. Testing Cloud Lakehouse I/O (gs://, COPY TO s3://, Writable Iceberg v2, Iceberg REST Catalog, C ABI v2)...")
    state = _MockCloudState()
    httpd = socketserver.ThreadingTCPServer(("127.0.0.1", 0), _make_mock_handler(state))
    port = httpd.server_address[1]
    state.warehouse_base = f"http://127.0.0.1:{port}"
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()

    try:
        with tempfile.TemporaryDirectory(prefix="warpdb_v29_cloud_") as tmp:
            con = warpdb.connect(os.path.join(tmp, "db"), threads=4)
            con.execute("""
                CREATE TABLE sales AS
                SELECT i AS id, 'prod_' || CAST(i % 5 AS VARCHAR) AS prod, CAST(i * 10.5 AS DOUBLE) AS amt
                FROM range(1, 51) t(i);
            """)

            # 2a. GCS HMAC SigV4 write & read (gs://)
            con.execute(f"""
                CREATE SECRET gcs_hmac (
                    TYPE GCS,
                    KEY_ID 'GOOG1ETESTKEY',
                    SECRET 'testsecretvalue',
                    ENDPOINT '127.0.0.1:{port}',
                    URL_STYLE 'path',
                    USE_SSL false,
                    SCOPE 'gs://hmac-bucket/'
                );
            """)
            con.execute("COPY (SELECT id, prod, amt FROM sales WHERE id <= 20) TO 'gs://hmac-bucket/out/sales.parquet'")
            got = con.execute("SELECT COUNT(*), SUM(id) FROM read_parquet('gs://hmac-bucket/out/sales.parquet')").fetchall()
            assert got == [(20, 210)], f"gs:// round-trip mismatch: {got}"
            with state.lock:
                put_hdrs = [h for m, p, h in state.headers_seen if m == "PUT" and p == "/hmac-bucket/out/sales.parquet"]
            assert put_hdrs and put_hdrs[-1].get("authorization", "").startswith("AWS4-HMAC-SHA256 "), put_hdrs
            assert put_hdrs[-1].get("x-amz-content-sha256") != "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
            print("  [PASS] gs:// SigV4 COPY TO + read_parquet round-trip")

            # 2b. GCS OAuth2 Bearer write & read (gs://)
            con.execute(f"""
                CREATE SECRET gcs_bearer (
                    TYPE GCS,
                    SECRET 'ya29.mock_oauth_token',
                    ENDPOINT '127.0.0.1:{port}',
                    URL_STYLE 'path',
                    USE_SSL false,
                    SCOPE 'gs://bearer-bucket/'
                );
            """)
            con.execute("COPY (SELECT id, prod FROM sales WHERE id <= 5) TO 'gs://bearer-bucket/b.csv'")
            got_b = con.execute("SELECT COUNT(*) FROM read_csv('gs://bearer-bucket/b.csv')").fetchall()
            assert got_b == [(5,)], f"gs:// bearer CSV mismatch: {got_b}"
            with state.lock:
                b_hdrs = [h for m, p, h in state.headers_seen if m == "PUT" and p == "/bearer-bucket/b.csv"]
            assert b_hdrs and b_hdrs[-1].get("authorization") == "Bearer ya29.mock_oauth_token", b_hdrs
            print("  [PASS] gs:// OAuth2 Bearer COPY TO + read_csv round-trip")

            # 2c. S3 COPY TO Parquet & JSON round-trip
            con.execute(f"""
                CREATE SECRET s3_mock (
                    TYPE S3,
                    KEY_ID 'AKIAIOSFODNN7EXAMPLE',
                    SECRET 'wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY',
                    REGION 'us-east-1',
                    ENDPOINT '127.0.0.1:{port}',
                    URL_STYLE 'path',
                    USE_SSL false
                );
            """)
            con.execute("COPY (SELECT id, prod, amt FROM sales WHERE id <= 15) TO 's3://mybucket/export/s.parquet'")
            got_s3 = con.execute("SELECT COUNT(*), SUM(id) FROM read_parquet('s3://mybucket/export/s.parquet')").fetchall()
            assert got_s3 == [(15, 120)], f"s3:// round-trip mismatch: {got_s3}"
            print("  [PASS] s3:// SigV4 COPY TO Parquet + read_parquet round-trip")

            # 2d. Writable Local Apache Iceberg v2 (2 appends + time travel + bounds pruning)
            ice_local = os.path.join(tmp, "ice_local")
            r1 = con.sql(f"COPY (SELECT id, prod, amt FROM sales WHERE id <= 25) TO '{ice_local}' (FORMAT ICEBERG)").fetchall()
            snap1 = int(r1[0][0].split("snap=")[1])
            r2 = con.sql(f"COPY (SELECT id, prod, amt FROM sales WHERE id > 25) TO '{ice_local}' (FORMAT ICEBERG)").fetchall()
            snap2 = int(r2[0][0].split("snap=")[1])
            assert snap2 > snap1
            all_rows = con.execute(f"SELECT COUNT(*), SUM(id) FROM iceberg_scan('{ice_local}')").fetchall()
            assert all_rows == [(50, 1275)], f"Local Iceberg append mismatch: {all_rows}"
            v1_rows = con.execute(f"SELECT COUNT(*), SUM(id) FROM iceberg_scan('{ice_local}', snapshot_id => {snap1})").fetchall()
            assert v1_rows == [(25, 325)], f"Local Iceberg time-travel mismatch: {v1_rows}"
            pruned_rows = con.execute(f"SELECT COUNT(*), MIN(id), MAX(id) FROM iceberg_scan('{ice_local}') WHERE id > 30").fetchall()
            assert pruned_rows == [(20, 31, 50)], f"Local Iceberg bounds filter mismatch: {pruned_rows}"
            print(f"  [PASS] Local Writable Iceberg v2 (2 appends, snap1={snap1}, snap2={snap2}, time-travel + bounds)")

            # 2e. Writable Remote S3 Iceberg v2 (verifying If-None-Match: * conditional commit!)
            con.execute("COPY (SELECT id, prod, amt FROM sales WHERE id <= 10) TO 's3://mybucket/ice_s3' (FORMAT ICEBERG)")
            con.execute("COPY (SELECT id, prod, amt FROM sales WHERE id > 10 AND id <= 20) TO 's3://mybucket/ice_s3' (FORMAT ICEBERG)")
            s3_ice_rows = con.execute("SELECT COUNT(*), SUM(id) FROM iceberg_scan('s3://mybucket/ice_s3')").fetchall()
            assert s3_ice_rows == [(20, 210)], f"Remote S3 Iceberg mismatch: {s3_ice_rows}"
            with state.lock:
                meta_puts = [h for m, p, h in state.headers_seen if m == "PUT" and p.endswith(".metadata.json")]
            assert len(meta_puts) >= 2 and all(h.get("if-none-match") == "*" for h in meta_puts), meta_puts
            print("  [PASS] Remote s3:// Writable Iceberg v2 with If-None-Match conditional metadata commit")

            # 2f. Zero-Dep Iceberg REST Catalog (auto-create + 2 commits + iceberg_scan read!)
            rest_uri = f"rest+http://127.0.0.1:{port}/v1/namespaces/analytics/tables/events"
            con.execute(f"COPY (SELECT id, prod, amt FROM sales WHERE id <= 12) TO '{rest_uri}' (FORMAT ICEBERG)")
            con.execute(f"COPY (SELECT id, prod, amt FROM sales WHERE id > 12 AND id <= 30) TO '{rest_uri}' (FORMAT ICEBERG)")
            rest_rows = con.execute(f"SELECT COUNT(*), SUM(id) FROM iceberg_scan('{rest_uri}')").fetchall()
            assert rest_rows == [(30, 465)], f"Iceberg REST catalog round-trip mismatch: {rest_rows}"
            print("  [PASS] Iceberg REST Catalog create + 2 atomic commits + iceberg_scan read")

            con.close()

            # 2g. Direct C ABI v2 tests (capabilities, allow_remote_io, set_secret, export_iceberg)
            lib = ctypes.CDLL(_find_libwarpdb())
            lib.warpdb_abi_version.restype = ctypes.c_uint32
            lib.warpdb_capabilities.restype = ctypes.c_uint64
            lib.warpdb_open.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int32, ctypes.c_int32]
            lib.warpdb_open.restype = ctypes.c_void_p
            lib.warpdb_close.argtypes = [ctypes.c_void_p]
            lib.warpdb_set_allow_remote_io.argtypes = [ctypes.c_void_p, ctypes.c_int32]
            lib.warpdb_set_allow_remote_io.restype = ctypes.c_int32
            lib.warpdb_get_allow_remote_io.argtypes = [ctypes.c_void_p]
            lib.warpdb_get_allow_remote_io.restype = ctypes.c_int32
            lib.warpdb_set_secret.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p]
            lib.warpdb_set_secret.restype = ctypes.c_int32
            lib.warpdb_drop_secret.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
            lib.warpdb_drop_secret.restype = ctypes.c_int32
            lib.warpdb_export_iceberg.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_int64)]
            lib.warpdb_export_iceberg.restype = ctypes.c_int32
            lib.warpdb_execute.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
            lib.warpdb_execute.restype = ctypes.c_void_p
            lib.warpdb_result_free.argtypes = [ctypes.c_void_p]
            lib.warpdb_last_error.restype = ctypes.c_char_p

            assert lib.warpdb_abi_version() == 2
            caps = lib.warpdb_capabilities()
            want_bits = (1 << 17) | (1 << 18) | (1 << 19)
            assert (caps & want_bits) == want_bits, f"Missing v2.9 capability bits: {hex(caps)}"

            sess = lib.warpdb_open(os.path.join(tmp, "capi_db").encode(), b"", b"", 2, 0)
            assert sess
            try:
                assert lib.warpdb_get_allow_remote_io(sess) == 1
                assert lib.warpdb_set_allow_remote_io(sess, 0) == 0
                assert lib.warpdb_get_allow_remote_io(sess) == 0
                snap_out = ctypes.c_int64(0)
                rc = lib.warpdb_export_iceberg(sess, b"SELECT 1 AS a", b"s3://mybucket/blocked", ctypes.byref(snap_out))
                assert rc == -1
                err = lib.warpdb_last_error().decode()
                assert "remote i/o is disabled" in err.lower(), f"Unexpected error: {err}"

                # Enable remote I/O + register secret via C ABI + export via warpdb_export_iceberg
                assert lib.warpdb_set_allow_remote_io(sess, 1) == 0
                opts = json.dumps({
                    "key_id": "CAPIKEY",
                    "secret": "CAPISECRET_NEVER_LEAK",
                    "endpoint": f"127.0.0.1:{port}",
                    "url_style": "path",
                    "use_ssl": False,
                }).encode()
                assert lib.warpdb_set_secret(sess, b"capi_s3", b"S3", opts) == 0
                rc2 = lib.warpdb_export_iceberg(sess, b"SELECT 42 AS a, 'ok' AS b", b"s3://mybucket/capi_ice", ctypes.byref(snap_out))
                assert rc2 == 0 and snap_out.value > 0, f"warpdb_export_iceberg failed: {lib.warpdb_last_error()}"
                assert lib.warpdb_drop_secret(sess, b"capi_s3") == 0
            finally:
                lib.warpdb_close(sess)
            print(f"  [PASS] C ABI v2 (caps={hex(caps)}, allow_remote_io, set/drop_secret, export_iceberg)")
    finally:
        httpd.shutdown()
        httpd.server_close()


if __name__ == "__main__":
    test_complete_out_of_core_spill()
    test_cloud_lakehouse_and_iceberg_rest()
    print("\nALL WarpDB v2.9.0 SPILL & CLOUD LAKEHOUSE TESTS PASSED (100%)")
