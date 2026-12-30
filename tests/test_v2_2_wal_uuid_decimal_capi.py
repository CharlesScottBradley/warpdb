"""Comprehensive v2.2.0 regression suite: WLD1/WLU1 WAL deletes & mmap PK lookup,
native 16-byte WarpType::UUID, exact DECIMAL128 ROUND & SUM, DATE32 arithmetic,
and additive C ABI v2 controls.
"""

from __future__ import annotations

import ctypes
import datetime
import decimal
import json
import os
import struct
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
    # Access underlying NativeSession C handle cleanly
    if hasattr(con, "_sess") and hasattr(con._sess, "_h"):
        return con._sess._h
    if hasattr(con, "_native") and hasattr(con._native, "_h"):
        return con._native._h
    if hasattr(con, "_native") and hasattr(con._native, "_handle"):
        return con._native._handle
    for attr in ("_sess", "_native", "_session", "_handle"):
        obj = getattr(con, attr, None)
        if isinstance(obj, int):
            return ctypes.c_void_p(obj)
        if isinstance(obj, ctypes.c_void_p):
            return obj
        if obj is not None:
            for sub in ("_h", "_handle", "handle", "_ptr"):
                val = getattr(obj, sub, None)
                if isinstance(val, int):
                    return ctypes.c_void_p(val)
                if isinstance(val, ctypes.c_void_p):
                    return val
    raise AssertionError(f"Could not locate C session handle on {con.__dict__.keys()}")


# ---------------------------------------------------------------------------
# 1. Native .warpdb v4 WLD1/WLU1 WAL deletes/updates & mmap PK lookup
# ---------------------------------------------------------------------------


def test_v2_2_wal_wld1_wlu1_sequential_replay_and_checkpoint(tmp_path: Path):
    db_dir = tmp_path / "db"
    con = warpdb.connect(str(db_dir))
    # Bulk insert 10,000 rows so they form a compressed segment (epoch 1)
    n = 10_000
    con.register(
        "src",
        pa.table(
            {
                "id": pa.array(list(range(n)), type=pa.int64()),
                "v": pa.array([i * 10 for i in range(n)], type=pa.int64()),
                "tag": pa.array([f"t{i % 7}" for i in range(n)], type=pa.string()),
            }
        ),
    )
    con.execute("CREATE TABLE items AS SELECT * FROM src")
    tdir = db_dir / "items"
    manifest0 = json.loads((tdir / "manifest.json").read_text())
    epoch0 = manifest0["epoch"]
    assert len(manifest0["segments"]) == 1

    # Micro-batch INSERT (lands in WAL1, epoch unchanged)
    con.execute("INSERT INTO items VALUES (10000, 100000, 'wal'), (10001, 100010, 'wal'), (10002, 100020, 'wal')")
    manifest1 = json.loads((tdir / "manifest.json").read_text())
    assert manifest1["epoch"] == epoch0
    assert (tdir / "wal.bin").exists()

    # Micro-batch DELETE hitting BOTH segment rows (10, 20) and WAL row (10001)
    # 3 deletes << 10,000/64 = 156 -> lands in WLD1 WAL frame without rewriting manifest/tombstone!
    con.register("del_keys", pa.table({"k": pa.array([10, 20, 10001, 999999], type=pa.int64())}))
    con.execute("DELETE FROM items WHERE id IN (SELECT k FROM del_keys)")
    manifest2 = json.loads((tdir / "manifest.json").read_text())
    assert manifest2["epoch"] == epoch0
    wal_bytes = (tdir / "wal.bin").read_bytes()
    assert b"WLD1" in wal_bytes

    # Duplicate DELETE of already-deleted rowids must be idempotent
    con.execute("DELETE FROM items WHERE id IN (10, 10001)")
    assert con.execute("SELECT COUNT(*) FROM items").fetchall() == [(10_000,)]

    # Micro-batch UPDATE hitting BOTH a segment row (30) and a WAL row (10002) -> WLU1 atomic frame
    con.execute("UPDATE items SET v = v + 7, tag = 'upd' WHERE id IN (30, 10002)")
    manifest3 = json.loads((tdir / "manifest.json").read_text())
    assert manifest3["epoch"] == epoch0
    wal_bytes = (tdir / "wal.bin").read_bytes()
    assert b"WLU1" in wal_bytes

    # Delete a row that was JUST updated by WLU1 (sequential replay check!)
    con.execute("DELETE FROM items WHERE id = 30")
    assert con.execute("SELECT COUNT(*) FROM items").fetchall() == [(9_999,)]
    assert con.execute("SELECT id, v, tag FROM items WHERE id IN (10, 20, 30, 10000, 10001, 10002) ORDER BY id").fetchall() == [
        (10000, 100000, "wal"),
        (10002, 100027, "upd"),
    ]

    # Reopen from disk to verify cold WAL1 + WLD1 + WLU1 replay
    con.close()
    con2 = warpdb.connect(str(db_dir))
    assert con2.execute("SELECT COUNT(*) FROM items").fetchall() == [(9_999,)]
    assert con2.execute("SELECT id, v, tag FROM items WHERE id IN (10, 20, 30, 10000, 10001, 10002) ORDER BY id").fetchall() == [
        (10000, 100000, "wal"),
        (10002, 100027, "upd"),
    ]

    # Crash recovery: append a truncated garbage WLD1 / WLU1 tail frame -> must be safely ignored
    with open(tdir / "wal.bin", "ab") as f:
        f.write(b"WLD1" + struct.pack("<II", 64, 0xDEADBEEF) + b"\x01\x02\x03")
    con2.close()

    con3 = warpdb.connect(str(db_dir))
    assert con3.execute("SELECT COUNT(*) FROM items").fetchall() == [(9_999,)]
    assert con3.execute("SELECT id, v, tag FROM items WHERE id = 10002").fetchall() == [(10002, 100027, "upd")]

    # CHECKPOINT folds WAL1 + WLD1 + WLU1 cleanly and truncates wal.bin
    con3.execute("CHECKPOINT")
    assert con3.execute("SELECT COUNT(*) FROM items").fetchall() == [(9_999,)]
    assert con3.execute("SELECT id, v, tag FROM items WHERE id IN (10, 20, 30, 10000, 10001, 10002) ORDER BY id").fetchall() == [
        (10000, 100000, "wal"),
        (10002, 100027, "upd"),
    ]
    assert not (tdir / "wal.bin").exists() or (tdir / "wal.bin").stat().st_size == 0

    # VACUUM preserves exact rows
    con3.execute("VACUUM items")
    assert con3.execute("SELECT COUNT(*) FROM items").fetchall() == [(9_999,)]
    con3.close()


def test_v2_2_wal_delete_rollback(tmp_path: Path):
    db_dir = tmp_path / "db_rb"
    con = warpdb.connect(str(db_dir))
    con.register("s", pa.table({"id": pa.array(list(range(5_000)), type=pa.int32()), "x": pa.array(list(range(5_000)), type=pa.int64())}))
    con.execute("CREATE TABLE t AS SELECT * FROM s")
    con.execute("BEGIN")
    con.execute("DELETE FROM t WHERE id IN (1, 2, 3, 4, 5)")
    con.execute("UPDATE t SET x = -1 WHERE id = 10")
    assert con.execute("SELECT COUNT(*) FROM t").fetchall() == [(4_995,)]
    assert con.execute("SELECT x FROM t WHERE id = 10").fetchall() == [(-1,)]
    con.execute("ROLLBACK")
    assert con.execute("SELECT COUNT(*) FROM t").fetchall() == [(5_000,)]
    assert con.execute("SELECT x FROM t WHERE id = 10").fetchall() == [(10,)]
    con.close()


def test_v2_2_fast_mmap_pk_delete_shapes_and_types(tmp_path: Path):
    db_dir = tmp_path / "db_pk"
    con = warpdb.connect(str(db_dir))
    u_list = [uuid.UUID(int=(0x1000_0000_0000_0000 << 64) | i) for i in range(6_000)]
    con.register(
        "raw",
        pa.table(
            {
                "k32": pa.array(list(range(6_000)), type=pa.int32()),
                "k64": pa.array([i * 100 for i in range(6_000)], type=pa.int64()),
                "kstr": pa.array([f"key_{i:05d}" for i in range(6_000)], type=pa.string()),
                "ku": pa.array([u.bytes for u in u_list], type=pa.binary(16)),
                "k2": pa.array([i % 13 for i in range(6_000)], type=pa.int32()),
            }
        ),
    )
    con.execute("CREATE TABLE pk_tbl AS SELECT * FROM raw")
    # Add one WAL row to verify fast path scans both segments and WAL
    wal_u = uuid.UUID("ffffffff-ffff-4fff-8fff-ffffffffffff")
    con.execute(f"INSERT INTO pk_tbl VALUES (99999, 9999900, 'key_wal', UUID '{wal_u}', 7)")

    # Shape A: IN (SELECT ...) on INT32
    con.register("d32", pa.table({"k": pa.array([5, 50, 99999, None], type=pa.int32())}))
    con.execute("DELETE FROM pk_tbl WHERE k32 IN (SELECT k FROM d32)")
    assert con.execute("SELECT COUNT(*) FROM pk_tbl").fetchall() == [(5_998,)]

    # Shape A: IN (SELECT ...) on VARCHAR (STR_LZ4 / GermanString)
    con.register("ds", pa.table({"k": pa.array(["key_00001", "key_05999", "missing"], type=pa.string())}))
    con.execute("DELETE FROM pk_tbl WHERE kstr IN (SELECT k FROM ds)")
    assert con.execute("SELECT COUNT(*) FROM pk_tbl").fetchall() == [(5_996,)]

    # Shape A: IN (SELECT ...) on UUID
    con.register("du", pa.table({"k": pa.array([u_list[2].bytes, u_list[3].bytes], type=pa.binary(16))}))
    con.execute("DELETE FROM pk_tbl WHERE ku IN (SELECT k FROM du)")
    assert con.execute("SELECT COUNT(*) FROM pk_tbl").fetchall() == [(5_994,)]

    # Shape B: Composite EXISTS (exact pg_warp_sync.c shape)
    con.register(
        "dcomp",
        pa.table(
            {
                "_k0": pa.array([100, 101, 102], type=pa.int32()),
                "_k1": pa.array([100 % 13, (101 % 13) + 1, 102 % 13], type=pa.int32()),
            }
        ),
    )
    con.execute(
        "DELETE FROM pk_tbl WHERE EXISTS ("
        "SELECT 1 FROM dcomp d WHERE d._k0 = pk_tbl.k32 AND d._k1 = pk_tbl.k2)"
    )
    # 100 and 102 match; 101 does not match k2
    assert con.execute("SELECT COUNT(*) FROM pk_tbl").fetchall() == [(5_992,)]
    assert con.execute("SELECT k32 FROM pk_tbl WHERE k32 IN (100, 101, 102) ORDER BY k32").fetchall() == [(101,)]

    # Shape C: Point '=' and IN (...) literals, plus mixed-type fallback (k32 = 101.5 matches 0 rows safely)
    con.execute("DELETE FROM pk_tbl WHERE k32 = 101.5")
    assert con.execute("SELECT COUNT(*) FROM pk_tbl").fetchall() == [(5_992,)]
    con.execute("DELETE FROM pk_tbl WHERE k32 = 101")
    assert con.execute("SELECT COUNT(*) FROM pk_tbl").fetchall() == [(5_991,)]
    con.execute("DELETE FROM pk_tbl WHERE k64 IN (20000, 20100)")
    assert con.execute("SELECT COUNT(*) FROM pk_tbl").fetchall() == [(5_989,)]
    con.close()


# ---------------------------------------------------------------------------
# 2. First-class 16-byte WarpType::UUID across eval, warpcc, ftlc, Parquet
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_2_uuid_end_to_end_all_backends(tmp_path: Path, backend: str):
    u_lo = uuid.UUID("00000000-0000-0000-0000-000000000001")
    u_mid = uuid.UUID("7fffffff-ffff-ffff-ffff-ffffffffffff")
    u_hi = uuid.UUID("80000000-0000-0000-0000-000000000000")
    u_max = uuid.UUID("ffffffff-ffff-4fff-8fff-ffffffffffff")

    t1 = pa.table(
        {
            "id": pa.array([1, 2, 3, 4, 5, 6], type=pa.int32()),
            "u": pa.array([u_hi.bytes, u_lo.bytes, u_max.bytes, u_mid.bytes, u_hi.bytes, None], type=pa.binary(16)),
            "amt": pa.array([10, 20, 30, 40, 50, 60], type=pa.int64()),
        }
    )
    t2 = pa.table(
        {
            "u": pa.array([u_hi.bytes, u_lo.bytes, u_mid.bytes], type=pa.binary(16)),
            "lbl": pa.array(["hi", "lo", "mid"], type=pa.string()),
        }
    )

    con = _connect_backend(tmp_path / f"db_{backend}", backend)
    con.register("t1", t1)
    con.register("t2", t2)

    # Unsigned big-endian ordering: u_lo < u_mid < u_hi < u_max (crucial signed-bit check: 0x80 > 0x7f!)
    ord_res = con.execute("SELECT u FROM t1 WHERE u IS NOT NULL ORDER BY u ASC").arrow()
    assert ord_res.schema.field("u").type == pa.binary(16)
    assert ord_res["u"].to_pylist() == [u_lo.bytes, u_mid.bytes, u_hi.bytes, u_hi.bytes, u_max.bytes]

    # MIN, MAX, COUNT(DISTINCT)
    agg = con.execute("SELECT MIN(u) AS mn, MAX(u) AS mx, COUNT(DISTINCT u) AS cd FROM t1").arrow()
    assert agg["mn"].to_pylist() == [u_lo.bytes]
    assert agg["mx"].to_pylist() == [u_max.bytes]
    assert agg["cd"].to_pylist() == [4]

    # UUID literal, string literal coercion, IN, CAST both ways, TRY_CAST
    filt = con.execute(
        f"SELECT id, CAST(u AS VARCHAR) AS us, TRY_CAST('not-a-uuid' AS UUID) AS bad "
        f"FROM t1 WHERE u >= UUID '{u_hi}' OR u = '{u_lo}' ORDER BY id"
    ).fetchall()
    assert filt == [
        (1, str(u_hi), None),
        (2, str(u_lo), None),
        (3, str(u_max), None),
        (5, str(u_hi), None),
    ]

    # IN list and CAST(VARCHAR AS UUID)
    in_res = con.execute(
        f"SELECT id FROM t1 WHERE u IN (UUID '{u_mid}', CAST('{u_max}' AS UUID)) ORDER BY id"
    ).fetchall()
    assert in_res == [(3,), (4,)]

    # Parameterized $1 uuid.UUID bind
    p_res = con.execute("SELECT id FROM t1 WHERE u = $1 ORDER BY id", [u_hi]).fetchall()
    assert p_res == [(1,), (5,)]

    # JOIN + GROUP BY on UUID (compiled backends; eval engine is single-table only)
    if backend != "eval":
        j_res = con.execute(
            "SELECT t2.lbl, SUM(t1.amt) AS s FROM t1 JOIN t2 ON t1.u = t2.u GROUP BY t2.lbl ORDER BY t2.lbl"
        ).fetchall()
        assert j_res == [("hi", 60), ("lo", 20), ("mid", 40)]

    # Persistent table + zone-map pruning
    con.execute("CREATE TABLE ut AS SELECT * FROM t1")
    z_res = con.execute(f"SELECT COUNT(*) FROM ut WHERE u > UUID '{u_mid}'").fetchall()
    assert z_res == [(3,)]

    con.close()


def test_v2_2_uuid_parquet_roundtrip(tmp_path: Path):
    con = warpdb.connect(str(tmp_path / "db_pq"))
    us = [uuid.uuid4() for _ in range(10)]
    con.register("u_src", pa.table({"id": pa.array(list(range(10)), type=pa.int32()), "u": pa.array([x.bytes for x in us], type=pa.binary(16))}))
    pq_path = tmp_path / "uuids.parquet"
    con.execute(f"COPY (SELECT id, u FROM u_src ORDER BY id) TO '{pq_path}' (FORMAT PARQUET)")
    # PyArrow reads Parquet UUID logical type back as fixed_size_binary(16) or uuid extension
    pa_tbl = pq.read_table(pq_path)
    assert len(pa_tbl) == 10
    # WarpDB reads it back as native UUID
    back = con.execute(f"SELECT id, u FROM read_parquet('{pq_path}') ORDER BY id").arrow()
    assert back.schema.field("u").type == pa.binary(16)
    assert back["u"].to_pylist() == [x.bytes for x in us]
    con.close()


# ---------------------------------------------------------------------------
# 3. Exact DECIMAL128 ROUND, SUM(CAST(int8 AS DECIMAL(20,0))), DATE32 arith
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_2_exact_decimal_round_sum_and_date_arith(tmp_path: Path, backend: str):
    tbl = pa.table(
        {
            "x": pa.array(
                [
                    decimal.Decimal("1.2350"),
                    decimal.Decimal("-1.2350"),
                    decimal.Decimal("-2.5000"),
                    decimal.Decimal("2.5000"),
                    decimal.Decimal("1250.0000"),
                    decimal.Decimal("-1250.0000"),
                    decimal.Decimal("99.9900"),
                    None,
                ],
                type=pa.decimal128(18, 4),
            ),
            "big": pa.array(
                [
                    5_000_000_000_000_000_000,
                    5_000_000_000_000_000_000,
                    5_000_000_000_000_000_000,
                    4_000_000_000_000_000_000,
                    123456789,
                    -123456789,
                    1,
                    None,
                ],
                type=pa.int64(),
            ),
            "d1": pa.array(
                [
                    datetime.date(2026, 1, 1),
                    datetime.date(2024, 2, 28),
                    datetime.date(1970, 1, 1),
                    datetime.date(2000, 3, 1),
                    datetime.date(2026, 12, 31),
                    datetime.date(2026, 6, 15),
                    datetime.date(1969, 12, 31),
                    None,
                ],
                type=pa.date32(),
            ),
            "d2": pa.array(
                [
                    datetime.date(2025, 12, 25),
                    datetime.date(2024, 3, 1),
                    datetime.date(1969, 12, 31),
                    datetime.date(2000, 2, 28),
                    datetime.date(2026, 12, 31),
                    datetime.date(2026, 6, 20),
                    datetime.date(1970, 1, 1),
                    datetime.date(2026, 1, 1),
                ],
                type=pa.date32(),
            ),
            "off": pa.array([7, 1, -1, -2, 0, 10, 1, 5], type=pa.int32()),
        }
    )

    con = _connect_backend(tmp_path / f"db_{backend}", backend)
    con.register("t", tbl)

    r = con.execute(
        """
        SELECT
            ROUND(x, 2) AS r2,
            ROUND(x, 0) AS r0,
            ROUND(x) AS r1,
            ROUND(x, -2) AS rm2,
            ROUND(x, 6) AS r6,
            ROUND(x, NULL) AS rnull,
            d1 + off AS dp,
            off + d1 AS pd,
            d1 - off AS dm,
            d1 - d2 AS dd
        FROM t
        """
    ).arrow()

    assert r.schema.field("r2").type == pa.decimal128(38, 2)
    assert r.schema.field("r0").type == pa.decimal128(38, 0)
    assert r.schema.field("rm2").type == pa.decimal128(38, 0)
    assert r.schema.field("r6").type == pa.decimal128(38, 6)
    assert r.schema.field("dp").type == pa.date32()
    assert r.schema.field("dd").type == pa.int32()

    assert r["r2"].to_pylist() == [
        decimal.Decimal("1.24"),
        decimal.Decimal("-1.24"),
        decimal.Decimal("-2.50"),
        decimal.Decimal("2.50"),
        decimal.Decimal("1250.00"),
        decimal.Decimal("-1250.00"),
        decimal.Decimal("99.99"),
        None,
    ]
    assert r["r0"].to_pylist() == [
        decimal.Decimal("1"),
        decimal.Decimal("-1"),
        decimal.Decimal("-3"),
        decimal.Decimal("3"),
        decimal.Decimal("1250"),
        decimal.Decimal("-1250"),
        decimal.Decimal("100"),
        None,
    ]
    assert r["r1"].to_pylist() == r["r0"].to_pylist()
    assert r["rm2"].to_pylist() == [
        decimal.Decimal("0"),
        decimal.Decimal("0"),
        decimal.Decimal("0"),
        decimal.Decimal("0"),
        decimal.Decimal("1300"),
        decimal.Decimal("-1300"),
        decimal.Decimal("100"),
        None,
    ]
    assert r["r6"].to_pylist() == [
        decimal.Decimal("1.235000"),
        decimal.Decimal("-1.235000"),
        decimal.Decimal("-2.500000"),
        decimal.Decimal("2.500000"),
        decimal.Decimal("1250.000000"),
        decimal.Decimal("-1250.000000"),
        decimal.Decimal("99.990000"),
        None,
    ]
    assert r["rnull"].to_pylist() == [None] * 8
    assert r["dp"].to_pylist() == [
        datetime.date(2026, 1, 8),
        datetime.date(2024, 2, 29),
        datetime.date(1969, 12, 31),
        datetime.date(2000, 2, 28),
        datetime.date(2026, 12, 31),
        datetime.date(2026, 6, 25),
        datetime.date(1970, 1, 1),
        None,
    ]
    assert r["pd"].to_pylist() == r["dp"].to_pylist()
    assert r["dm"].to_pylist() == [
        datetime.date(2025, 12, 25),
        datetime.date(2024, 2, 27),
        datetime.date(1970, 1, 2),
        datetime.date(2000, 3, 3),
        datetime.date(2026, 12, 31),
        datetime.date(2026, 6, 5),
        datetime.date(1969, 12, 30),
        None,
    ]
    assert r["dd"].to_pylist() == [7, -2, 1, 2, 0, -5, -1, None]

    # Exact SUM(CAST(int8 AS DECIMAL(20, 0))) > INT64_MAX (9.22e18 -> 19e18 + 1)
    s = con.execute("SELECT SUM(CAST(big AS DECIMAL(20, 0))) AS s FROM t").arrow()
    assert s.schema.field("s").type == pa.decimal128(38, 0)
    assert s["s"].to_pylist() == [decimal.Decimal(19_000_000_000_000_000_001)]

    # Constant folding DATE literal +/- int
    cf = con.execute("SELECT DATE '2026-01-01' + 31 AS a, 10 + DATE '2026-01-01' AS b, DATE '2026-02-01' - DATE '2026-01-01' AS c").fetchall()
    assert cf == [(datetime.date(2026, 2, 1), datetime.date(2026, 1, 11), 31)]
    con.close()


# ---------------------------------------------------------------------------
# 4. Additive C ABI v2 controls
# ---------------------------------------------------------------------------


def test_v2_2_c_abi_v2_controls(tmp_path: Path):
    lib = get_lib()
    assert lib.warpdb_abi_version() == 2

    db_dir = tmp_path / "db_cabi"
    spill_dir = tmp_path / "custom_spill"
    con = warpdb.connect(str(db_dir))
    sess = _get_c_handle(con)

    # Persistent table survives ephemeral unregister
    con.execute("CREATE TABLE keep_me AS SELECT 1 AS a")
    con.register_arrow("ephem", pa.table({"x": pa.array([10, 20, 30], type=pa.int64())}))
    assert con.execute("SELECT SUM(x) FROM ephem").fetchall() == [(60,)]

    # Configure memory limit and custom temp spill directory via C ABI
    assert lib.warpdb_set_memory_limit(sess, 64 * 1024 * 1024) == 0
    assert lib.warpdb_set_temp_dir(sess, str(spill_dir).encode()) == 0
    assert spill_dir.is_dir()

    # Reset temp dir to empty cleanly
    assert lib.warpdb_set_temp_dir(sess, b"") == 0
    assert lib.warpdb_set_memory_limit(sess, 0) == 0

    # Unregister ephemeral table (idempotent)
    assert lib.warpdb_unregister_table(sess, b"ephem") == 0
    assert lib.warpdb_unregister_table(sess, b"ephem") == 0
    with pytest.raises(Exception):
        con.execute("SELECT COUNT(*) FROM ephem")

    # Persistent table untouched
    assert con.execute("SELECT a FROM keep_me").fetchall() == [(1,)]

    # Null/invalid guards return -1 cleanly
    assert lib.warpdb_set_memory_limit(None, 1024) == -1
    assert lib.warpdb_set_temp_dir(None, b"/tmp") == -1
    assert lib.warpdb_unregister_table(None, b"ephem") == -1
    assert lib.warpdb_unregister_table(sess, b"") == -1
    con.close()
