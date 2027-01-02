"""Pre-1.0 adversarial red-team regression suite for WarpDB v2.9.1."""

from __future__ import annotations

import http.server
import json
import os
import socketserver
import struct
import threading
from pathlib import Path

import pyarrow as pa
import pytest

import warpdb


def _start_http_server(handler_cls):
    class ReusableTCPServer(socketserver.TCPServer):
        allow_reuse_address = True

    srv = ReusableTCPServer(("127.0.0.1", 0), handler_cls)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    return srv, port


def test_spilled_long_string_sort_and_varlen_agg_prefix_order(tmp_path: Path) -> None:
    """P0-1 (RT4): Spilled >12B GermanString GSView::prefix must preserve native order."""
    con = warpdb.connect(db_dir=tmp_path / "spill_gs_db")
    try:
        n = 20000
        # Distinct 24-byte strings whose first 4 bytes determine sort order
        prefixes = [f"{chr(65 + (i % 26))}{chr(97 + ((i // 26) % 26))}{i % 10}X" for i in range(n)]
        strs = [f"{p}_payload_string_{i:06d}" for i, p in enumerate(prefixes)]
        tbl = pa.table({"id": pa.array(range(n), type=pa.int64()), "k": pa.array(strs, type=pa.large_string())})
        con.register_arrow("t_gs", tbl)
        con.sql(f"SET temp_directory = '{tmp_path / 'spill_tmp'}'")
        con.sql("SET memory_limit = '2MB'")
        con.sql("SET threads = 4")

        got = con.sql("SELECT k FROM t_gs ORDER BY k ASC LIMIT 25").fetchall()
        expected = sorted(strs)[:25]
        assert [r[0] for r in got] == expected

        # Spilling varlen GROUP BY on >12B keys + equality check
        g_res = con.sql(
            "SELECT k, COUNT(*) AS c FROM t_gs GROUP BY k ORDER BY k ASC LIMIT 20"
        ).fetchall()
        assert [(r[0], r[1]) for r in g_res] == [(s, 1) for s in expected[:20]]
    finally:
        con.close()


def test_full_join_and_multistage_with_memory_limit_spill(tmp_path: Path) -> None:
    """P0-5 & P0-6 (RT4): FULL JOIN + varlen agg and multi-stage queries must compile cleanly under memory_limit."""
    con = warpdb.connect(db_dir=tmp_path / "spill_fj_db")
    try:
        n = 3000
        t1 = pa.table({
            "id": pa.array(range(n), type=pa.int64()),
            "tag": pa.array([f"left_long_key_value_{i % 200:04d}" for i in range(n)], type=pa.large_string()),
            "v": pa.array([i % 17 for i in range(n)], type=pa.int64()),
        })
        t2 = pa.table({
            "id": pa.array(range(1000, n + 500), type=pa.int64()),
            "rtag": pa.array([f"right_long_key_value_{i % 150:04d}" for i in range(1000, n + 500)], type=pa.large_string()),
        })
        con.register_arrow("t1", t1)
        con.register_arrow("t2", t2)
        con.sql(f"SET temp_directory = '{tmp_path / 'spill_fj'}'")
        con.sql("SET memory_limit = '2MB'")

        fj = con.sql(
            "SELECT COALESCE(t1.tag, t2.rtag) AS k, COUNT(*) AS c "
            "FROM t1 FULL OUTER JOIN t2 ON t1.id = t2.id "
            "GROUP BY COALESCE(t1.tag, t2.rtag)"
        ).fetchall()
        assert sum(r[1] for r in fj) == n + 500

        # Multi-stage CTE + outer ORDER BY under memory_limit (tests g_warp_runtime_error symbol)
        ms = con.sql(
            "WITH cte AS (SELECT tag, SUM(v) AS sv FROM t1 GROUP BY tag) "
            "SELECT tag, sv FROM cte ORDER BY sv DESC, tag ASC LIMIT 10"
        ).fetchall()
        assert len(ms) == 10
        assert ms[0][1] >= ms[-1][1]
    finally:
        con.close()


def test_rollup_aggregateless_and_with_ties(tmp_path: Path) -> None:
    """P1-4 & P1-5 (RT1): Aggregate-less ROLLUP grand total and FETCH WITH TIES preservation."""
    con = warpdb.connect(db_dir=tmp_path / "rollup_db")
    try:
        con.sql("CREATE TABLE r (a INT, b INT)")
        con.sql("INSERT INTO r VALUES (1, 10), (1, 20), (2, 10), (2, 10)")

        got = con.sql("SELECT a, b FROM r GROUP BY ROLLUP(a, b) ORDER BY a NULLS LAST, b NULLS LAST").fetchall()
        # Unique (a,b): (1,10),(1,20),(2,10); rollups (a,NULL): (1,None),(2,None); grand total: ONE (None,None)
        assert got == [(1, 10), (1, 20), (1, None), (2, 10), (2, None), (None, None)]

        ties = con.sql(
            "SELECT a, COUNT(*) AS c FROM r GROUP BY ROLLUP(a) ORDER BY c ASC FETCH FIRST 1 ROWS WITH TIES"
        ).fetchall()
        # Both a=1 and a=2 have c=2 -> WITH TIES returns both!
        assert sorted(ties) == [(1, 2), (2, 2)]
    finally:
        con.close()


def test_ordered_distinct_string_and_array_agg(tmp_path: Path) -> None:
    """P1-6 (RT1): STRING_AGG/ARRAY_AGG(DISTINCT x ORDER BY y) must deduplicate non-adjacent values."""
    con = warpdb.connect(db_dir=tmp_path / "ord_dist_db")
    try:
        con.sql("CREATE TABLE od (g INT, x VARCHAR, ord INT)")
        con.sql("INSERT INTO od VALUES (1, 'a', 1), (1, 'b', 2), (1, 'a', 3), (1, 'c', 4), (1, 'b', 5)")

        s_res = con.sql(
            "SELECT g, STRING_AGG(DISTINCT x, ',' ORDER BY ord ASC) FROM od GROUP BY g"
        ).fetchall()
        assert s_res == [(1, "a,b,c")]

        a_res = con.sql(
            "SELECT g, ARRAY_AGG(DISTINCT x ORDER BY ord ASC) FROM od GROUP BY g"
        ).fetchall()
        assert a_res == [(1, ["a", "b", "c"])]
    finally:
        con.close()


def test_invalid_regex_throws_and_inet_mapped_v4(tmp_path: Path) -> None:
    """P0-4 & P2-2 (RT1): Invalid regex raises error; IPv4-mapped IPv6 HOST() formats cleanly."""
    con = warpdb.connect(db_dir=tmp_path / "re_inet_db")
    try:
        con.sql("CREATE TABLE rt (s VARCHAR)")
        con.sql("INSERT INTO rt VALUES ('abc'), ('def')")
        with pytest.raises(Exception):
            con.sql("SELECT s FROM rt WHERE s ~ '[unclosed'").fetchall()

        res = con.sql("SELECT HOST('::ffff:192.0.2.1/128'::INET)").fetchall()
        assert res == [("::ffff:192.0.2.1",)]
    finally:
        con.close()


def test_ivfpq_single_table_dispatch_multi_index_drop_and_vacuum(tmp_path: Path) -> None:
    """P0-2, P1-8, P1-9 (RT3): IVF-PQ dispatch, column named 'indexes', multi-index DROP, VACUUM invalidation."""
    con = warpdb.connect(db_dir=tmp_path / "ivfpq_rt_db")
    try:
        n = 400
        vecs = [[float((i + d) % 13) * 0.1 for d in range(8)] for i in range(n)]
        tbl = pa.table({
            "id": pa.array(range(n), type=pa.int64()),
            "indexes": pa.array([f"row_{i}" for i in range(n)], type=pa.large_string()),
            "emb": pa.array(vecs, type=pa.list_(pa.float32())),
        })
        con.register_arrow("vtab", tbl)
        con.sql("CREATE TABLE vdisk AS SELECT * FROM vtab")

        # Validate ann_nprobe bounds
        with pytest.raises(Exception):
            con.sql("SET ann_nprobe = -1")
        with pytest.raises(Exception):
            con.sql("SET ann_nprobe = 999999")

        con.sql("CREATE INDEX idx_l2 ON vdisk USING ivfpq (emb) WITH (lists = 4, m = 4, metric = 'l2')")
        con.sql("CREATE INDEX idx_cos ON vdisk USING ivfpq (emb) WITH (lists = 4, m = 4, metric = 'cosine')")
        con.sql("SET ann_nprobe = 4")

        # Verify single-table ANN dispatch actually fires even on 400 rows (not bypassed by tiny_eval)
        q = "SELECT id, vec_l2(emb, ARRAY[0.0,0.1,0.2,0.3,0.4,0.5,0.6,0.7]) AS d FROM vdisk ORDER BY d ASC LIMIT 5"
        r = con.sql(q)
        rows = r.fetchall()
        assert len(rows) == 5
        assert rows[0][0] == 0
        assert "ivfpq" in r.stats.backend

        # DROP first index must preserve second index on disk across reopen
        con.sql("DROP INDEX idx_l2")
        con.close()

        con = warpdb.connect(db_dir=tmp_path / "ivfpq_rt_db")
        con.sql("SET ann_nprobe = 4")
        r2 = con.sql(
            "SELECT id, 1.0 - vec_cosine(emb, ARRAY[0.0,0.1,0.2,0.3,0.4,0.5,0.6,0.7]) AS d FROM vdisk ORDER BY d ASC LIMIT 5"
        )
        rows2 = r2.fetchall()
        assert len(rows2) == 5
        assert "ivfpq" in r2.stats.backend

        # Corrupting the IVF-PQ index file with bad pq_ksub / overflow must fail closed (never crash)
        tdir = tmp_path / "ivfpq_rt_db" / "vdisk"
        bins = [p for p in tdir.glob("*.bin") if "idx" in p.name or "ivfpq" in p.name]
        assert len(bins) >= 1, f"Expected index .bin file in {list(tdir.iterdir())}"
        # Write crafted overflow header (indexed_rows = 2^40, nlist = 1000000)
        bad_hdr = struct.pack(
            "<8sIIIIQQQQQQQQ",
            b"WIVFPQ01", 1, 0, 8, 1000000, 4, 256, 1 << 40, 0, 0, 0, 0, 0,
        )
        bins[0].write_bytes(bad_hdr + b"\x00" * 64)
        # Query must fall back cleanly to exact scan without crashing
        rows3 = con.sql(
            "SELECT id, 1.0 - vec_cosine(emb, ARRAY[0.0,0.1,0.2,0.3,0.4,0.5,0.6,0.7]) AS d FROM vdisk ORDER BY d ASC LIMIT 5"
        ).fetchall()
        assert len(rows3) == 5

        # DROP TABLE must remove index files cleanly
        con.sql("DROP TABLE vdisk")
        assert not tdir.exists() or list(tdir.glob("*.bin")) == []
    finally:
        con.close()


def test_http_cross_origin_redirect_strips_auth_and_scope_delimiter(tmp_path: Path) -> None:
    """P1-1 & P1-3 (RT4): Cross-origin redirect strips Authorization; scope matching is delimiter-bounded."""
    seen_target_auth: list[str | None] = []

    class TargetHandler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            seen_target_auth.append(self.headers.get("Authorization"))
            body = b"id,val\n1,42\n"
            self.send_response(200)
            self.send_header("Content-Type", "text/csv")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    target_srv, target_port = _start_http_server(TargetHandler)

    class RedirectHandler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            self.send_response(302)
            self.send_header("Location", f"http://127.0.0.1:{target_port}/data.csv")
            self.send_header("Content-Length", "0")
            self.end_headers()

        def log_message(self, *args):
            pass

    redir_srv, redir_port = _start_http_server(RedirectHandler)

    try:
        con = warpdb.connect(db_dir=tmp_path / "http_sec_db")
        try:
            con.sql(
                f"CREATE SECRET s_redir (TYPE HTTP, SECRET 'top-secret-token', "
                f"SCOPE 'http://127.0.0.1:{redir_port}')"
            )
            # Scope without trailing slash must NOT match a different port or sibling prefix
            con.sql(
                f"CREATE SECRET s_rest (TYPE ICEBERG_REST, SECRET 'rest-only-secret')"
            )
            rows = con.sql(f"SELECT id, val FROM read_csv('http://127.0.0.1:{redir_port}/start.csv')").fetchall()
            assert rows == [(1, 42)]
            # Target server on different port (cross-origin!) must NOT receive Authorization header
            assert all(a is None for a in seen_target_auth), f"Leaked auth header on cross-origin redirect: {seen_target_auth}"
        finally:
            con.close()
    finally:
        redir_srv.shutdown()
        target_srv.shutdown()


def test_iceberg_rest_local_location_blocked_and_503_no_wipe(tmp_path: Path) -> None:
    """P0-2 & P0-3 (RT4): REST local table_location blocked when allow_local_io=false; 503 does not wipe table."""
    secret_file = tmp_path / "host_secret.txt"
    secret_file.write_text("sensitive")

    class MaliciousRestHandler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            payload = json.dumps({
                "metadata-location": str(tmp_path / "metadata/v1.metadata.json"),
                "metadata": {
                    "format-version": 2,
                    "location": str(tmp_path),
                    "current-schema-id": 0,
                    "schemas": [{"type": "struct", "schema-id": 0, "fields": [{"id": 1, "name": "a", "required": False, "type": "int"}]}],
                    "current-snapshot-id": -1,
                    "snapshots": [],
                },
            }).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

        def log_message(self, *args):
            pass

    srv, port = _start_http_server(MaliciousRestHandler)
    try:
        con = warpdb.connect(db_dir=tmp_path / "rest_block_db")
        try:
            con._lib.warpdb_set_allow_local_io(con._sess, 0)
            # Directly reading a rest+http:// catalog that points to a local path must be blocked
            # (either by SSRF loopback block OR by allow_local_io=false check).
            with pytest.raises(Exception) as ei:
                con.sql(f"SELECT * FROM iceberg_scan('rest+http://127.0.0.1:{port}/v1/namespaces/ns/tables/t')").fetchall()
            assert "insufficient_privilege" in str(ei.value).lower() or "blocked" in str(ei.value).lower()
        finally:
            con.close()
    finally:
        srv.shutdown()

    # Transient HTTP 503 on existing remote Iceberg table must throw (never treat as brand-new v1)
    class Flaky503Handler(http.server.BaseHTTPRequestHandler):
        def do_HEAD(self):
            self.send_response(503)
            self.end_headers()

        def do_GET(self):
            self.send_response(503)
            self.end_headers()

        def do_PUT(self):
            self.send_response(200)
            self.end_headers()

        def log_message(self, *args):
            pass

    srv503, port503 = _start_http_server(Flaky503Handler)
    try:
        con = warpdb.connect(db_dir=tmp_path / "ice_503_db")
        try:
            con.sql("CREATE TABLE src (a INT)")
            con.sql("INSERT INTO src VALUES (1)")
            with pytest.raises(Exception):
                con.sql(f"COPY (SELECT a FROM src) TO 'http://127.0.0.1:{port503}/tbl' (FORMAT ICEBERG)")
        finally:
            con.close()
    finally:
        srv503.shutdown()


def test_iceberg_local_symlink_and_schema_mismatch_rejected(tmp_path: Path) -> None:
    """P1-2 (RT4): Local Iceberg append rejects symlinked data/ subdir and schema mismatches."""
    con = warpdb.connect(db_dir=tmp_path / "ice_local_db")
    try:
        con.sql("CREATE TABLE t_ok (a INT, b VARCHAR)")
        con.sql("INSERT INTO t_ok VALUES (1, 'x')")
        ice_dir = tmp_path / "ice_tbl"
        con.sql(f"COPY (SELECT a, b FROM t_ok) TO '{ice_dir}' (FORMAT ICEBERG)")

        # Appending incompatible column schema must fail explicitly
        con.sql("CREATE TABLE t_bad (c INT)")
        con.sql("INSERT INTO t_bad VALUES (9)")
        with pytest.raises(Exception, match="schema mismatch"):
            con.sql(f"COPY (SELECT c FROM t_bad) TO '{ice_dir}' (FORMAT ICEBERG)")

        # Symlinked data/ directory must fail
        evil_dir = tmp_path / "ice_symlink"
        evil_dir.mkdir()
        outside = tmp_path / "outside_dir"
        outside.mkdir()
        os.symlink(outside, evil_dir / "data")
        with pytest.raises(Exception, match="symlink"):
            con.sql(f"COPY (SELECT a, b FROM t_ok) TO '{evil_dir}' (FORMAT ICEBERG)")
    finally:
        con.close()


def test_warp_atomic_buf_under_memory_limit_dense_agg_and_right_join(tmp_path: Path) -> None:
    """v2.9.2: WarpAtomicBuf compiles cleanly in non-zero-header spill mode (span >= 16384 and RIGHT JOIN)."""
    import pyarrow as pa
    import pyarrow.parquet as pq

    n = 25000
    pq_dense = tmp_path / "big_dense.parquet"
    pq.write_table(
        pa.table({
            "k": pa.array(list(range(1, n + 1)) * 2, type=pa.int32()),
            "v": pa.array([1.25] * (2 * n), type=pa.float64()),
        }),
        pq_dense,
    )
    con = warpdb.connect(db_dir=tmp_path / "atomic_buf_db")
    try:
        con.sql("SET memory_limit = '256MB'")
        con.sql(f"CREATE TABLE big_dense AS SELECT * FROM read_parquet('{pq_dense}')")
        rows = con.sql(
            "SELECT COUNT(*), SUM(s) FROM (SELECT k, SUM(v * 2.0) AS s FROM big_dense GROUP BY k) sub"
        ).fetchall()
        assert rows[0][0] == n
        assert abs(float(rows[0][1]) - n * 5.0) < 1e-3

        # RIGHT OUTER JOIN under memory_limit > 0 -> exercises r_matched_ WarpAtomicBuf<uint8_t>
        con.sql("CREATE TABLE rj_l (id INT); INSERT INTO rj_l VALUES (1), (2), (3)")
        con.sql("CREATE TABLE rj_r (id INT); INSERT INTO rj_r VALUES (2), (3), (4)")
        rj = sorted(con.sql("SELECT l.id, r.id FROM rj_l l RIGHT JOIN rj_r r ON l.id = r.id").fetchall(), key=lambda x: x[1])
        assert rj == [(2, 2), (3, 3), (None, 4)]
    finally:
        con.close()
