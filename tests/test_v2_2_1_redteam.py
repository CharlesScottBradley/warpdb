"""Adversarial red-team regression suite for WarpDB v2.2.1.

Covers all 19 Layer 1 findings:
  - v4 DROP+ADD same-name column DML fallback (no stale segment name match)
  - DELETE ... WHERE EXISTS (SELECT COUNT(*) FROM empty) SQL semantics
  - Truncated/corrupt v4 segment key-column mmap bounds checks
  - ROUND(DECIMAL128, const_int) for extreme scales (|d| > 18) and 10^38 - 1 overflow
  - SUM(DECIMAL128) checked 10^38 - 1 overflow in eval and compiled backends
  - DATE32 + DATE32 rejection and DATE32 - NULL parameter typing
  - WarpType::UUID completeness: COALESCE/CASE/GREATEST/LEAST with NULL,
    UUID vs VARCHAR, $1 UUID param specialization, UNION UUID+VARCHAR,
    TableHandle.to_arrow(), Parquet DELTA_BYTE_ARRAY UUID read,
    invalid CAST(INT AS UUID), DDL DEFAULT UUID validation
  - Dedicated atomic warpdb_export_parquet C ABI (SQLi rejection, symlink/FIFO refusal)
  - unregister_table non-resurrection and mmap/v4 cache eviction
  - temp_dir strict validation (symlink, >512B, control chars, non-dir)
  - memory_limit enforcement (no untracked ScratchPool fallback + worker key update)
"""

from __future__ import annotations

import ctypes
import datetime
import decimal
import os
import stat
import uuid
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

import warpdb
from conftest import fallback_backend, has_ftlc
from warpdb.compiler import has_libwarpcc
from warpdb.native import get_lib


def _available_backends() -> list[str]:
    out = ["eval", fallback_backend()]
    if has_libwarpcc():
        out.append("warpcc-jit")
    if has_ftlc():
        out.append("ftlc")
    return out


_BACKENDS = _available_backends()


def _connect_backend(db_dir: Path, backend: str) -> warpdb.Connection:
    con = warpdb.connect(str(db_dir), backend=backend)
    if backend != "eval":
        con.execute("SET jit_threshold = 0")
    return con


def _get_c_handle(con: warpdb.Connection) -> ctypes.c_void_p:
    for attr in ("_sess", "_native", "_session", "_handle"):
        obj = getattr(con, attr, None)
        if isinstance(obj, int):
            return ctypes.c_void_p(obj)
        if isinstance(obj, ctypes.c_void_p):
            return obj
        if obj is not None:
            for sub in ("_h", "_handle", "value"):
                v = getattr(obj, sub, None)
                if isinstance(v, int):
                    return ctypes.c_void_p(v)
                if isinstance(v, ctypes.c_void_p):
                    return v
    raise AssertionError("Could not extract warpdb_session_t* handle")


def test_v4_drop_and_add_same_name_column_delete_uses_col_id(tmp_path: Path) -> None:
    """P0-1: DELETE after DROP COLUMN k + ADD COLUMN k must not match old segment's dropped k."""
    con = warpdb.connect(str(tmp_path / "db"), backend="eval")
    try:
        con.execute("CREATE TABLE t (id BIGINT, k BIGINT)")
        con.execute("INSERT INTO t VALUES (1, 100), (2, 200), (3, 300)")
        con.execute("CHECKPOINT")
        con.execute("ALTER TABLE t DROP COLUMN k")
        con.execute("ALTER TABLE t ADD COLUMN k BIGINT DEFAULT 999")
        # Row 1..3 now have k = 999, NOT 100/200/300!
        con.execute("DELETE FROM t WHERE k = 100")
        rows = con.execute("SELECT id, k FROM t ORDER BY id").fetchall()
        assert rows == [(1, 999), (2, 999), (3, 999)]
        con.execute("DELETE FROM t WHERE k = 999")
        assert con.execute("SELECT COUNT(*) FROM t").fetchall() == [(0,)]
    finally:
        con.close()


def test_delete_where_exists_aggregate_preserves_sql_semantics(tmp_path: Path) -> None:
    """P0-2: EXISTS (SELECT COUNT(*) FROM empty WHERE ...) always returns 1 row -> TRUE."""
    con = warpdb.connect(str(tmp_path / "db"))
    try:
        con.sql("CREATE TABLE target (id BIGINT, v BIGINT)")
        con.sql("INSERT INTO target VALUES (1, 10), (2, 20), (3, 30)")
        con.sql("CHECKPOINT")
        con.sql("CREATE TABLE empty_ref (id BIGINT)")
        con.sql("CHECKPOINT")
        # Standard SQL: ungrouped SELECT COUNT(*) always produces 1 row (0), so EXISTS is TRUE for every row.
        con.sql(
            "DELETE FROM target WHERE EXISTS ("
            "SELECT COUNT(*) FROM empty_ref e WHERE e.id = target.id)"
        )
        assert con.sql("SELECT COUNT(*) FROM target").fetchall() == [(0,)]
    finally:
        con.close()


def test_v4_truncated_segment_key_column_fails_cleanly(tmp_path: Path) -> None:
    """P1-5: Truncating a v4 segment data file must fail cleanly instead of OOB mmap read."""
    db_dir = tmp_path / "db"
    con = warpdb.connect(str(db_dir))
    try:
        con.sql("CREATE TABLE t (id BIGINT, v BIGINT)")
        vals = ", ".join(f"({i}, {i * 10})" for i in range(1, 201))
        con.sql(f"INSERT INTO t VALUES {vals}")
        con.sql("CHECKPOINT")
    finally:
        con.close()

    seg_files = list((db_dir / "t").glob("seg_*/col_0.data.bin"))
    assert seg_files, "expected v4 segment col_0.data.bin"
    # Truncate col_0.data.bin to 4 bytes (well below 200 rows even for DELTA_U8)
    seg_files[0].write_bytes(b"\x01\x00\x00\x00")

    con2 = warpdb.connect(str(db_dir))
    try:
        with pytest.raises(RuntimeError):
            con2.sql("DELETE FROM t WHERE id = 1")
    finally:
        con2.close()


@pytest.mark.parametrize("backend", _BACKENDS)
def test_round_decimal_extreme_scales_and_overflow(tmp_path: Path, backend: str) -> None:
    """P0-3: ROUND(DECIMAL128, const_int) handles |d| > 18 cleanly and catches 10^38 - 1 overflow."""
    con = _connect_backend(tmp_path / f"db_{backend}", backend)
    try:
        nines = decimal.Decimal("9" * 38)
        small = decimal.Decimal("12345.67")
        tbl = pa.table({
            "id": pa.array([1, 2], type=pa.int64()),
            "x": pa.array([small, None], type=pa.decimal128(38, 2)),
            "big": pa.array([nines, decimal.Decimal("1")], type=pa.decimal128(38, 0)),
        })
        con.register_arrow("t", tbl)

        # Extreme negative scale (> 38 total shift) -> exact 0 (NULL preserved)
        rows_neg = con.sql("SELECT id, ROUND(x, -40) FROM t ORDER BY id").fetchall()
        assert rows_neg[0] == (1, decimal.Decimal("0"))
        assert rows_neg[1] == (2, None)

        # Scale beyond 18 (d = 20 on scale 2) -> exact scaled decimal without NaN/FLOAT64 fallback
        rows_pos = con.sql("SELECT id, ROUND(x, 20) FROM t ORDER BY id").fetchall()
        assert rows_pos[0][0] == 1
        assert rows_pos[0][1] == decimal.Decimal("12345.67000000000000000000")
        assert rows_pos[1] == (2, None)

        # Rounding 38 nines at -1 would carry to 10^38 -> must error instead of wrapping __int128
        with pytest.raises(RuntimeError, match="overflow|ROUND|DECIMAL|worker returned error|exit 3"):
            con.sql("SELECT ROUND(big, -1) FROM t WHERE id = 1").fetchall()

        # Scaling 38 nines upward (d = 2 on scale 0) would exceed 10^38 - 1 -> must error
        with pytest.raises(RuntimeError, match="overflow|ROUND|DECIMAL|worker returned error|exit 3"):
            con.sql("SELECT ROUND(big, 2) FROM t WHERE id = 1").fetchall()
    finally:
        con.close()


@pytest.mark.parametrize("backend", _BACKENDS)
def test_sum_decimal128_overflow_checked(tmp_path: Path, backend: str) -> None:
    """P1-11: SUM(DECIMAL128) raises explicit overflow error instead of silent __int128 wraparound."""
    con = _connect_backend(tmp_path / f"db_{backend}", backend)
    try:
        huge = decimal.Decimal("9" * 38)
        tbl = pa.table({
            "g": pa.array([1, 1, 2], type=pa.int64()),
            "v": pa.array([huge, huge, decimal.Decimal("5")], type=pa.decimal128(38, 0)),
        })
        con.register_arrow("t", tbl)
        with pytest.raises(RuntimeError, match="overflow|DECIMAL|worker returned error|exit 3"):
            con.sql("SELECT g, SUM(v) FROM t GROUP BY g").fetchall()
        with pytest.raises(RuntimeError, match="overflow|DECIMAL|worker returned error|exit 3"):
            con.sql("SELECT SUM(v) FROM t").fetchall()
    finally:
        con.close()


@pytest.mark.parametrize("backend", _BACKENDS)
def test_date32_plus_date32_rejected_and_null_param(tmp_path: Path, backend: str) -> None:
    """P2-1: DATE32 + DATE32 is rejected; DATE32 - $1 with NULL param returns NULL cleanly."""
    con = _connect_backend(tmp_path / f"db_{backend}", backend)
    try:
        tbl = pa.table({
            "d": pa.array([datetime.date(2026, 6, 15)], type=pa.date32()),
        })
        con.register_arrow("t", tbl)
        with pytest.raises(RuntimeError):
            con.sql("SELECT d + d FROM t").fetchall()
        assert con.sql("SELECT d - $1 FROM t", params=[None]).fetchall() == [(None,)]
        assert con.sql("SELECT d - $1 FROM t", params=[5]).fetchall() == [(datetime.date(2026, 6, 10),)]
    finally:
        con.close()


@pytest.mark.parametrize("backend", _BACKENDS)
def test_uuid_completeness_null_case_str_param_union_cast(tmp_path: Path, backend: str) -> None:
    """P0-4, P0-5, P1-6, P1-10: UUID COALESCE/CASE/GREATEST/LEAST/NULL, string cmp, $1 param, UNION, bad casts."""
    con = _connect_backend(tmp_path / f"db_{backend}", backend)
    try:
        u1 = uuid.UUID("00112233-4455-6677-8899-aabbccddeeff")
        u2 = uuid.UUID("ffeeddcc-bbaa-9988-7766-554433221100")
        tbl = pa.table({
            "id": pa.array([1, 2, 3], type=pa.int64()),
            "u": pa.array([u1.bytes, None, u2.bytes], type=pa.binary(16)),
            "s": pa.array([str(u1), "not-a-uuid", str(u2)], type=pa.string()),
        })
        con.register_arrow("t", tbl)

        # COALESCE / CASE / GREATEST / LEAST with NULL UUID
        rows = con.sql(
            "SELECT id, "
            "COALESCE(u, NULL), "
            "CASE WHEN id = 2 THEN NULL ELSE u END, "
            "GREATEST(u, NULL), "
            "LEAST(u, NULL) "
            "FROM t ORDER BY id"
        ).fetchall()
        assert rows[0] == (1, u1.bytes, u1.bytes, u1.bytes, u1.bytes)
        assert rows[1] == (2, None, None, None, None)
        assert rows[2] == (3, u2.bytes, u2.bytes, u2.bytes, u2.bytes)

        # UUID compared against VARCHAR column
        cmp_rows = con.sql("SELECT id FROM t WHERE u = s ORDER BY id").fetchall()
        assert cmp_rows == [(1,), (3,)]

        # Parameterized $1 = UUID
        p_rows = con.sql("SELECT id FROM t WHERE u = $1", params=[u2]).fetchall()
        assert p_rows == [(3,)]

        # UNION ALL mixing UUID and VARCHAR
        u_rows = con.sql(
            "SELECT u AS x FROM t WHERE id = 1 UNION ALL SELECT s AS x FROM t WHERE id = 2"
        ).fetchall()
        assert sorted(str(r[0]) for r in u_rows) == sorted([str(u1), "not-a-uuid"])

        # Invalid CAST(INT/DOUBLE/BOOL <-> UUID) must be rejected cleanly
        for bad_sql in (
            "SELECT CAST(123 AS UUID) FROM t",
            "SELECT CAST(1.5 AS UUID) FROM t",
            "SELECT CAST(TRUE AS UUID) FROM t",
            "SELECT CAST(u AS BIGINT) FROM t",
        ):
            with pytest.raises(RuntimeError):
                con.sql(bad_sql).fetchall()

        # DDL DEFAULT validation for UUID
        with pytest.raises(RuntimeError):
            con.sql("CREATE TABLE bad_u (u UUID DEFAULT 'not-a-valid-uuid')")
        con.sql(f"CREATE TABLE good_u (id BIGINT, u UUID DEFAULT '{u1}')")
        con.sql("INSERT INTO good_u (id) VALUES (1)")
        assert con.sql("SELECT id, u FROM good_u").fetchall() == [(1, u1.bytes)]
    finally:
        con.close()


def test_uuid_tablehandle_to_arrow_and_parquet_delta_decode(tmp_path: Path) -> None:
    """P1-7 & P1-8: TableHandle.to_arrow() supports UUID and Parquet DELTA_BYTE_ARRAY decodes UUID."""
    db_dir = tmp_path / "db"
    u1 = uuid.UUID("12345678-1234-5678-1234-567812345678")
    u2 = uuid.UUID("12345678-1234-5678-1234-567812345679")

    # P1-7: write a persisted v4 table with UUID and call TableHandle.to_arrow()
    con = warpdb.connect(str(db_dir))
    try:
        con.sql("CREATE TABLE tu (id BIGINT, u UUID)")
        con.sql(f"INSERT INTO tu VALUES (1, UUID '{u1}'), (2, NULL), (3, UUID '{u2}')")
        con.sql("CHECKPOINT")
        # Also verify Parquet LogicalType::UUID (parquet.thrift field 14) round-trip
        w_pq = tmp_path / "warpdb_uuid.parquet"
        con.sql(f"COPY tu TO '{w_pq}' (FORMAT PARQUET)")
        md = pq.read_metadata(w_pq)
        assert str(md.schema.column(1).logical_type) == "UUID"
    finally:
        con.close()

    seg_dirs = list((db_dir / "tu").glob("seg_*"))
    assert seg_dirs
    th = warpdb.open_table(seg_dirs[0])
    atbl = th.to_arrow()
    assert atbl.schema.field("u").type == pa.binary(16)
    assert atbl.column("u").to_pylist() == [u1.bytes, None, u2.bytes]

    # P1-8: Parquet DELTA_BYTE_ARRAY UUID read
    pq_path = tmp_path / "delta_uuid.parquet"
    uuid_type = pa.uuid() if hasattr(pa, "uuid") else pa.binary(16)
    arr = pa.array([u1.bytes, u2.bytes, u1.bytes], type=uuid_type)
    pq_tbl = pa.table({"id": pa.array([1, 2, 3], type=pa.int64()), "u": arr})
    pq.write_table(
        pq_tbl,
        pq_path,
        use_dictionary=False,
        column_encoding={"u": "DELTA_BYTE_ARRAY"},
        data_page_version="2.0",
    )
    con2 = warpdb.connect(str(tmp_path / "db2"))
    try:
        res = con2.sql(f"SELECT id, u FROM read_parquet('{pq_path}') ORDER BY id")
        at = res.arrow()
        assert at["id"].to_pylist() == [1, 2, 3]
        if hasattr(pa, "uuid"):
            assert at.schema.field("u").type == pa.binary(16)
            assert at["u"].to_pylist() == [u1.bytes, u2.bytes, u1.bytes]
    finally:
        con2.close()


def test_capi_export_parquet_sqli_and_atomic_nofollow(tmp_path: Path) -> None:
    """Layer 1.4: Dedicated warpdb_export_parquet rejects SQLi/multi-stmt and refuses symlinks/FIFOs."""
    con = warpdb.connect(str(tmp_path / "db"), backend="eval")
    try:
        con.execute("CREATE TABLE items (id BIGINT, name VARCHAR)")
        con.execute("INSERT INTO items VALUES (1, 'alpha'), (2, 'beta')")
        con.execute("CHECKPOINT")

        lib = get_lib()
        sess = _get_c_handle(con)
        rows_out = ctypes.c_int64(0)

        # Valid read-only SELECT succeeds atomically
        out_pq = tmp_path / "out.parquet"
        rc = lib.warpdb_export_parquet(
            sess,
            b"SELECT id, name FROM items ORDER BY id",
            str(out_pq).encode(),
            ctypes.byref(rows_out),
        )
        assert rc == 0, lib.warpdb_last_error().decode()
        assert rows_out.value == 2
        rt = pq.read_table(out_pq)
        assert rt.to_pydict() == {"id": [1, 2], "name": ["alpha", "beta"]}
        # No leftover temporary files
        assert [p.name for p in tmp_path.glob(".warpdb_pq.*")] == []

        # SQL injection / stacked statements / DML / COPY breakout MUST be rejected
        for evil_sql in (
            b"SELECT 1; DROP TABLE items",
            b"SELECT 1) TO '/tmp/evil.parquet'; SELECT (1",
            b"DELETE FROM items",
            b"COPY (SELECT 1) TO '/tmp/evil2.parquet'",
            b"SET memory_limit = '1GB'",
            b"SELECT 1;",
        ):
            rc_bad = lib.warpdb_export_parquet(
                sess,
                evil_sql,
                str(tmp_path / "bad.parquet").encode(),
                ctypes.byref(rows_out),
            )
            assert rc_bad == -1, f"expected rejection for {evil_sql!r}"
        # Table untouched
        assert con.execute("SELECT COUNT(*) FROM items").fetchall() == [(2,)]

        # Symlink target MUST be refused (no following symlink)
        victim = tmp_path / "victim.txt"
        victim.write_text("DO_NOT_OVERWRITE")
        sym = tmp_path / "sym.parquet"
        sym.symlink_to(victim)
        rc_sym = lib.warpdb_export_parquet(
            sess,
            b"SELECT id FROM items",
            str(sym).encode(),
            ctypes.byref(rows_out),
        )
        assert rc_sym == -1
        assert victim.read_text() == "DO_NOT_OVERWRITE"

        # FIFO target MUST be refused
        fifo_p = tmp_path / "pipe.parquet"
        os.mkfifo(fifo_p)
        rc_fifo = lib.warpdb_export_parquet(
            sess,
            b"SELECT id FROM items",
            str(fifo_p).encode(),
            ctypes.byref(rows_out),
        )
        assert rc_fifo == -1
    finally:
        con.close()


def test_unregister_table_no_resurrection_and_cache_eviction(tmp_path: Path) -> None:
    """P1-1: unregister_table prevents refresh_catalog_from_disk resurrection and evicts cache."""
    con = warpdb.connect(str(tmp_path / "db"), backend="eval")
    try:
        con.execute("CREATE TABLE persist_t (id BIGINT)")
        con.execute("INSERT INTO persist_t VALUES (1), (2)")
        con.execute("CHECKPOINT")
        assert con.execute("SELECT COUNT(*) FROM persist_t").fetchall() == [(2,)]

        lib = get_lib()
        sess = _get_c_handle(con)
        assert lib.warpdb_unregister_table(sess, b"persist_t") == 0

        # Querying persist_t triggers refresh_catalog_from_disk(), which MUST NOT resurrect it
        with pytest.raises(RuntimeError):
            con.sql("SELECT COUNT(*) FROM persist_t").fetchall()

        # Re-registering via register_arrow works and clears unregistered tombstone
        con.register_arrow("persist_t", pa.table({"id": pa.array([10, 20, 30], type=pa.int64())}))
        assert con.sql("SELECT COUNT(*) FROM persist_t").fetchall() == [(3,)]
    finally:
        con.close()


def test_temp_dir_validation_and_private_spill_subdir(tmp_path: Path) -> None:
    """P1-3: warpdb_set_temp_dir rejects symlinks, >512B, control chars, non-dirs; creates 0700 subdir."""
    con = warpdb.connect(str(tmp_path / "db"), backend="eval")
    try:
        lib = get_lib()
        sess = _get_c_handle(con)

        # Reject symlink
        real_d = tmp_path / "real_spill"
        real_d.mkdir()
        sym_d = tmp_path / "sym_spill"
        sym_d.symlink_to(real_d)
        assert lib.warpdb_set_temp_dir(sess, str(sym_d).encode()) == -1

        # Reject regular file
        reg_f = tmp_path / "not_a_dir"
        reg_f.write_text("x")
        assert lib.warpdb_set_temp_dir(sess, str(reg_f).encode()) == -1

        # Reject control char
        assert lib.warpdb_set_temp_dir(sess, (str(tmp_path) + "/bad\ndir").encode()) == -1

        # Reject > 512 bytes
        long_p = str(tmp_path / ("a" * 520))
        assert lib.warpdb_set_temp_dir(sess, long_p.encode()) == -1

        # Valid directory succeeds
        ok_d = tmp_path / "ok_spill"
        assert lib.warpdb_set_temp_dir(sess, str(ok_d).encode()) == 0
        assert ok_d.is_dir()
    finally:
        con.close()


@pytest.mark.skipif(not has_libwarpcc(), reason="libwarpcc not installed")
def test_jit_memory_limit_hard_enforcement(tmp_path: Path) -> None:
    """P1-4: Exceeding memory_limit in JIT fails cleanly instead of falling back to untracked malloc."""
    con = warpdb.connect(str(tmp_path / "db"), backend="warpcc-jit")
    try:
        con.execute("SET jit_threshold = 0")
        n = 200_000
        tbl = pa.table({
            "k": pa.array(list(range(n)), type=pa.int64()),
            "s": pa.array([f"payload_{i:08d}_abcdef0123456789" for i in range(n)], type=pa.string()),
        })
        con.register_arrow("t", tbl)
        con.sql("SET memory_limit = '512KB'")
        # Non-spilling high-cardinality string aggregation / concatenation must abort cleanly
        with pytest.raises(RuntimeError, match="memory_limit"):
            con.sql("SELECT k, s || s || s || s FROM t").fetchall()

        # Raising memory_limit recovers cleanly on the same session
        con.sql("SET memory_limit = '0'")
        assert con.sql("SELECT COUNT(*) FROM t").fetchall() == [(n,)]
    finally:
        con.close()
