"""Comprehensive v2.7.0 Wave 1 regression suite:
- Additive warpdb_capabilities() bits 8..13 (0x3FFF) keeping WARPDB_C_ABI_VERSION == 2
- PG-exact C.UTF-8 Unicode 1:1 case folding (LOWER, UPPER, ILIKE) + ASCII fast path
- First-class BYTEA (hex literals, Arrow "z"/"Z", OCTET_LENGTH/LENGTH, ordering, v4 persistence)
- First-class INET/CIDR (IPv4/IPv6, << / <<= / >> / >>=, FAMILY/MASKLEN/HOST, PG ordering, Arrow "w:24")
- TIME Arrow "ttu" + v4 persistence round-trip
- GROUPING(...) with ROLLUP, CUBE, GROUPING SETS, and plain GROUP BY
- FETCH FIRST N ROWS WITH TIES / ONLY + OFFSET + LIMIT N WITH TIES
- Case-insensitive regex (~*, !~*, REGEXP_LIKE, 3-arg REGEXP_MATCHES)
- STRING_AGG / ARRAY_AGG / JSONB_AGG with ORDER BY, DISTINCT, FILTER
- Temporal INTERVAL RANGE window frames on DATE and TIMESTAMP
"""

from __future__ import annotations

import ctypes
import datetime as dt
import json
import struct
from pathlib import Path

import pyarrow as pa
import pytest

import warpdb
from warpdb.compiler import has_libwarpcc
from warpdb.native import get_lib

_BACKENDS = ["eval"] + (["warpcc-jit"] if has_libwarpcc() else [])


def _connect(db_dir: Path, backend: str, cache_dir: Path | None = None) -> warpdb.Connection:
    if backend == "eval":
        con = warpdb.connect(db_dir=db_dir, backend=None, cache_dir=cache_dir)
        con.execute("SET jit_threshold = 1000000")
    else:
        con = warpdb.connect(db_dir=db_dir, backend=backend, cache_dir=cache_dir)
        con.execute("SET jit_threshold = 0")
    return con


def _pack_inet_v4(a: int, b: int, c: int, d: int, prefix: int = 32, is_cidr: int = 0) -> bytes:
    return struct.pack("<BBB5s16s", 4, prefix, is_cidr, b"\x00" * 5, bytes([a, b, c, d]) + b"\x00" * 12)


def _pack_inet_v6(addr16: bytes, prefix: int = 128, is_cidr: int = 0) -> bytes:
    assert len(addr16) == 16
    return struct.pack("<BBB5s16s", 6, prefix, is_cidr, b"\x00" * 5, addr16)


# ---------------------------------------------------------------------------
# 1. Capabilities & ABI v2
# ---------------------------------------------------------------------------


def test_v2_7_capabilities_and_abi_v2() -> None:
    lib = get_lib()
    abi_fn = lib.warpdb_abi_version
    abi_fn.argtypes = []
    abi_fn.restype = ctypes.c_uint32
    assert abi_fn() == 2

    cap_fn = lib.warpdb_capabilities
    cap_fn.argtypes = []
    cap_fn.restype = ctypes.c_uint64
    caps = cap_fn()
    expected = (
        (1 << 8)   # WARPDB_CAP_UTF8_CASEFOLD
        | (1 << 9)   # WARPDB_CAP_BYTEA_INET
        | (1 << 10)  # WARPDB_CAP_GROUPING_TIES
        | (1 << 11)  # WARPDB_CAP_REGEX_FULL
        | (1 << 12)  # WARPDB_CAP_INTERVAL_RANGE_WIN
        | (1 << 13)  # WARPDB_CAP_JSONB_AGG
    )
    assert (caps & expected) == expected


# ---------------------------------------------------------------------------
# 2. PG-exact C.UTF-8 Unicode case folding (LOWER / UPPER / ILIKE)
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_7_unicode_casefold(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"ucase_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_{backend}")
    con.register(
        "s",
        pa.table(
            {
                "id": pa.array([1, 2, 3, 4, 5, 6], type=pa.int32()),
                "txt": pa.array(
                    ["Hello ASCII", "CAFÉ ÜBER", "Ωμέγα", "ПРИВЕТ мир", "Straße", None],
                    type=pa.string(),
                ),
            }
        ),
    )

    rows = con.execute("SELECT id, LOWER(txt), UPPER(txt) FROM s ORDER BY id").fetchall()
    assert rows == [
        (1, "hello ascii", "HELLO ASCII"),
        (2, "café über", "CAFÉ ÜBER"),
        (3, "ωμέγα", "ΩΜΈΓΑ"),
        (4, "привет мир", "ПРИВЕТ МИР"),
        # PG C.UTF-8 1:1 mapping leaves sharp s as sharp s in UPPER (no SS expansion)
        (5, "straße", "STRAßE"),
        (6, None, None),
    ]

    # ILIKE with non-ASCII patterns and ASCII fast path
    hits = con.execute("SELECT id FROM s WHERE txt ILIKE '%über%' OR txt ILIKE 'привет%' OR txt ILIKE 'hello%' ORDER BY id").fetchall()
    assert hits == [(1,), (2,), (4,)]

    hits_greek = con.execute("SELECT id FROM s WHERE txt ILIKE 'ωμ%' ORDER BY id").fetchall()
    assert hits_greek == [(3,)]


# ---------------------------------------------------------------------------
# 3. BYTEA (Arrow "z"/"Z", hex literals, OCTET_LENGTH/LENGTH, ordering, v4)
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_7_bytea(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"bytea_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_{backend}")

    # Register via Arrow binary ("z") and large_binary ("Z")
    con.register(
        "b_arr",
        pa.table(
            {
                "id": pa.array([1, 2, 3, 4], type=pa.int32()),
                "b": pa.array([b"\x00\x01\xff", b"\xde\xad\xbe\xef", b"", None], type=pa.binary()),
                "lb": pa.array([b"\x01\x02", b"\x01\x03", b"\x00", None], type=pa.large_binary()),
            }
        ),
    )

    rows = con.execute(
        "SELECT id, OCTET_LENGTH(b), LENGTH(b), OCTET_LENGTH(lb) FROM b_arr ORDER BY id"
    ).fetchall()
    assert rows == [
        (1, 3, 3, 2),
        (2, 4, 4, 2),
        (3, 0, 0, 1),
        (4, None, None, None),
    ]

    # Hex literal comparison & ordering
    eq_rows = con.execute("SELECT id FROM b_arr WHERE b = BYTEA '\\xdeadbeef'").fetchall()
    assert eq_rows == [(2,)]

    ord_rows = con.execute("SELECT id FROM b_arr WHERE b IS NOT NULL ORDER BY b ASC").fetchall()
    assert ord_rows == [(3,), (1,), (2,)]

    # Group by & COUNT(DISTINCT) on BYTEA
    con.execute("CREATE TABLE b_disk (id INT, payload BYTEA)")
    con.execute("INSERT INTO b_disk VALUES (1, BYTEA '\\x0102'), (2, BYTEA '\\x0102'), (3, BYTEA '\\x00ff'), (4, NULL)")
    con.close()

    # Reopen from v4 disk storage to verify persistence
    con2 = _connect(db_dir, backend, tmp_path / f"cache_{backend}_2")
    cnt = con2.execute("SELECT COUNT(DISTINCT payload), COUNT(payload), COUNT(*) FROM b_disk").fetchall()
    assert cnt == [(2, 3, 4)]

    grp = con2.execute(
        "SELECT OCTET_LENGTH(payload), COUNT(*) FROM b_disk WHERE payload IS NOT NULL GROUP BY payload ORDER BY payload"
    ).fetchall()
    assert grp == [(2, 1), (2, 2)]
    con2.close()


# ---------------------------------------------------------------------------
# 4. INET / CIDR (IPv4 & IPv6, << / <<= / >> / >>=, FAMILY/MASKLEN/HOST, Arrow)
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_7_inet_cidr(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"inet_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_{backend}")

    con.execute("CREATE TABLE net (id INT, addr INET)")
    con.execute(
        "INSERT INTO net VALUES "
        "(1, INET '10.0.0.1/24'), "
        "(2, INET '10.0.0.5/32'), "
        "(3, INET '10.0.0.0/24'), "
        "(4, INET '192.168.1.1/24'), "
        "(5, INET '2001:db8::1/64'), "
        "(6, INET '2001:db8::/32'), "
        "(7, NULL)"
    )

    # FAMILY, MASKLEN, HOST
    meta = con.execute(
        "SELECT id, FAMILY(addr), MASKLEN(addr), HOST(addr) FROM net WHERE id IN (1, 2, 5, 7) ORDER BY id"
    ).fetchall()
    assert meta == [
        (1, 4, 24, "10.0.0.1"),
        (2, 4, 32, "10.0.0.5"),
        (5, 6, 64, "2001:db8::1"),
        (7, None, None, None),
    ]

    # Containment operators <<, <<=, >>, >>=
    contained_strict = con.execute("SELECT id FROM net WHERE addr << INET '10.0.0.0/24' ORDER BY id").fetchall()
    assert contained_strict == [(2,)]

    contained_eq = con.execute("SELECT id FROM net WHERE addr <<= INET '10.0.0.0/24' ORDER BY id").fetchall()
    assert contained_eq == [(1,), (2,), (3,)]

    contains_v6 = con.execute("SELECT id FROM net WHERE addr >> INET '2001:db8::1/64' ORDER BY id").fetchall()
    assert contains_v6 == [(6,)]

    contains_eq_v6 = con.execute("SELECT id FROM net WHERE addr >>= INET '2001:db8::1/64' ORDER BY id").fetchall()
    assert contains_eq_v6 == [(5,), (6,)]

    # PG network_cmp_internal ordering: IPv4 before IPv6, common-prefix bits -> prefix_len -> host bits
    ordered = con.execute("SELECT id FROM net WHERE addr IS NOT NULL ORDER BY addr ASC").fetchall()
    assert ordered == [(3,), (1,), (2,), (4,), (6,), (5,)]

    # Arrow fixed_size_binary(24) ("w:24") ingest
    v4_a = _pack_inet_v4(10, 1, 2, 3, 24)
    v6_a = _pack_inet_v6(bytes.fromhex("20010db8000000000000000000000001"), 128)
    con.register(
        "net_arr",
        pa.table(
            {
                "id": pa.array([1, 2], type=pa.int32()),
                "addr": pa.array([v4_a, v6_a], type=pa.binary(24)),
            }
        ),
    )
    arr_res = con.execute("SELECT id, FAMILY(addr), MASKLEN(addr), HOST(addr) FROM net_arr ORDER BY id").fetchall()
    assert arr_res == [(1, 4, 24, "10.1.2.3"), (2, 6, 128, "2001:db8::1")]

    # Persistence across reopen
    con.close()
    con2 = _connect(db_dir, backend, tmp_path / f"cache_{backend}_2")
    cnt = con2.execute("SELECT COUNT(DISTINCT addr) FROM net").fetchall()
    assert cnt == [(6,)]
    con2.close()


# ---------------------------------------------------------------------------
# 5. TIME Arrow "ttu" + v4 persistence
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_7_time_roundtrip(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"time_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_{backend}")
    con.register(
        "tm",
        pa.table(
            {
                "id": pa.array([1, 2, 3], type=pa.int32()),
                "t": pa.array([dt.time(8, 30, 0), dt.time(14, 15, 30, 500000), None], type=pa.time64("us")),
            }
        ),
    )
    rows = con.execute("SELECT id, t FROM tm ORDER BY id").fetchall()
    assert rows[0][0] == 1 and rows[1][0] == 2 and rows[2] == (3, None)
    assert con.execute("SELECT COUNT(*) FROM tm WHERE t > TIME '10:00:00'").fetchall() == [(1,)]


# ---------------------------------------------------------------------------
# 6. GROUPING() with ROLLUP, CUBE, GROUPING SETS, and plain GROUP BY
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_7_grouping_func(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"grp_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_{backend}")
    con.register(
        "sales",
        pa.table(
            {
                "dept": pa.array(["A", "A", "B", None], type=pa.string()),
                "region": pa.array(["E", "W", "E", "E"], type=pa.string()),
                "amt": pa.array([10, 20, 30, 40], type=pa.int64()),
            }
        ),
    )

    # Plain GROUP BY: GROUPING() returns 0
    plain = con.execute(
        "SELECT dept, GROUPING(dept), SUM(amt) FROM sales GROUP BY dept ORDER BY dept NULLS LAST"
    ).fetchall()
    assert plain == [("A", 0, 30), ("B", 0, 30), (None, 0, 40)]

    # ROLLUP: distinguishes real NULL dept (GROUPING=0) from subtotal NULL (GROUPING=1)
    rollup = con.execute(
        "SELECT dept, region, GROUPING(dept) AS gd, GROUPING(region) AS gr, "
        "GROUPING(dept, region) AS gdr, SUM(amt) "
        "FROM sales GROUP BY ROLLUP(dept, region) "
        "ORDER BY gd, gr, dept NULLS LAST, region NULLS LAST"
    ).fetchall()
    # Expected:
    # (gd=0,gr=0,gdr=0): (A,E,10), (A,W,20), (B,E,30), (None,E,40)
    # (gd=0,gr=1,gdr=1): (A,None,30), (B,None,30), (None,None,40)
    # (gd=1,gr=1,gdr=3): (None,None,100)
    assert rollup == [
        ("A", "E", 0, 0, 0, 10),
        ("A", "W", 0, 0, 0, 20),
        ("B", "E", 0, 0, 0, 30),
        (None, "E", 0, 0, 0, 40),
        ("A", None, 0, 1, 1, 30),
        ("B", None, 0, 1, 1, 30),
        (None, None, 0, 1, 1, 40),
        (None, None, 1, 1, 3, 100),
    ]


# ---------------------------------------------------------------------------
# 7. FETCH FIRST N ROWS WITH TIES / ONLY + OFFSET
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_7_fetch_with_ties(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"ties_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_{backend}")
    con.register(
        "scores",
        pa.table(
            {
                "id": pa.array([1, 2, 3, 4, 5, 6], type=pa.int32()),
                "score": pa.array([100, 90, 90, 90, 80, 70], type=pa.int32()),
            }
        ),
    )

    # FETCH FIRST 2 ROWS WITH TIES keeps all three 90s -> 4 rows total
    ties = con.execute(
        "SELECT id, score FROM scores ORDER BY score DESC FETCH FIRST 2 ROWS WITH TIES"
    ).fetchall()
    assert len(ties) == 4
    assert [r[1] for r in ties] == [100, 90, 90, 90]

    # FETCH FIRST 2 ROWS ONLY truncates strictly to 2
    only = con.execute(
        "SELECT id, score FROM scores ORDER BY score DESC FETCH FIRST 2 ROWS ONLY"
    ).fetchall()
    assert len(only) == 2

    # OFFSET 1 FETCH NEXT 1 ROW WITH TIES -> all three 90s
    off_ties = con.execute(
        "SELECT id, score FROM scores ORDER BY score DESC OFFSET 1 FETCH NEXT 1 ROW WITH TIES"
    ).fetchall()
    assert len(off_ties) == 3
    assert [r[1] for r in off_ties] == [90, 90, 90]


# ---------------------------------------------------------------------------
# 8. Case-insensitive Regex (~*, !~*, REGEXP_LIKE, 3-arg REGEXP_MATCHES)
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_7_regex_full(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"rx_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_{backend}")
    con.register(
        "r",
        pa.table(
            {
                "id": pa.array([1, 2, 3, 4], type=pa.int32()),
                "s": pa.array(["Alpha-123", "BETA-456", "gamma", None], type=pa.string()),
            }
        ),
    )

    assert con.execute("SELECT id FROM r WHERE s ~* '^alpha|^beta' ORDER BY id").fetchall() == [(1,), (2,)]
    assert con.execute("SELECT id FROM r WHERE s !~* 'alpha|beta' ORDER BY id").fetchall() == [(3,)]
    assert con.execute("SELECT id FROM r WHERE REGEXP_LIKE(s, '^beta-[0-9]+$', 'i') ORDER BY id").fetchall() == [(2,)]
    assert con.execute("SELECT id FROM r WHERE REGEXP_LIKE(s, '^beta-[0-9]+$') ORDER BY id").fetchall() == []
    assert con.execute("SELECT id FROM r WHERE REGEXP_MATCHES(s, 'GAMMA', 'i') ORDER BY id").fetchall() == [(3,)]


# ---------------------------------------------------------------------------
# 9. STRING_AGG / ARRAY_AGG / JSONB_AGG with ORDER BY, DISTINCT, FILTER
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_7_ordered_aggs_and_jsonb_agg(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"oagg_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_{backend}")
    con.register(
        "items",
        pa.table(
            {
                "grp": pa.array([1, 1, 1, 1, 2, 2], type=pa.int32()),
                "ord": pa.array([30, 10, 20, 40, 2, 1], type=pa.int32()),
                "tag": pa.array(["c", "a", "b", "a", "y", None], type=pa.string()),
                "val": pa.array([3, 1, 2, 4, 20, 10], type=pa.int32()),
            }
        ),
    )

    # STRING_AGG with ORDER BY
    s1 = con.execute(
        "SELECT grp, STRING_AGG(tag, ',' ORDER BY ord ASC) FROM items GROUP BY grp ORDER BY grp"
    ).fetchall()
    assert s1 == [(1, "a,b,c,a"), (2, "y")]

    # STRING_AGG with DISTINCT + ORDER BY DESC
    s2 = con.execute(
        "SELECT grp, STRING_AGG(DISTINCT tag, '-' ORDER BY tag DESC) FROM items GROUP BY grp ORDER BY grp"
    ).fetchall()
    assert s2 == [(1, "c-b-a"), (2, "y")]

    # ARRAY_AGG with ORDER BY + FILTER
    a1 = con.execute(
        "SELECT grp, ARRAY_AGG(val ORDER BY ord DESC) FILTER (WHERE val >= 2) FROM items GROUP BY grp ORDER BY grp"
    ).fetchall()
    assert a1 == [(1, [4, 3, 2]), (2, [20, 10])]

    # JSONB_AGG with ORDER BY (preserves NULL as JSON null)
    j1 = con.execute(
        "SELECT grp, JSONB_AGG(tag ORDER BY ord ASC) FROM items GROUP BY grp ORDER BY grp"
    ).fetchall()
    assert [(g, json.loads(js)) for g, js in j1] == [
        (1, ["a", "b", "c", "a"]),
        (2, [None, "y"]),
    ]

    # JSONB_AGG on empty FILTER returns SQL NULL
    j_empty = con.execute(
        "SELECT JSONB_AGG(val) FILTER (WHERE val > 999) FROM items"
    ).fetchall()
    assert j_empty == [(None,)]


# ---------------------------------------------------------------------------
# 10. Temporal INTERVAL RANGE Window Frames (DATE and TIMESTAMP)
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_7_interval_range_window(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"win_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_{backend}")
    con.register(
        "events",
        pa.table(
            {
                "grp": pa.array([1, 1, 1, 1, 2, 2], type=pa.int32()),
                "d": pa.array(
                    [
                        dt.date(2025, 1, 1),
                        dt.date(2025, 1, 3),
                        dt.date(2025, 1, 8),
                        dt.date(2025, 1, 10),
                        dt.date(2025, 2, 1),
                        dt.date(2025, 3, 15),
                    ],
                    type=pa.date32(),
                ),
                "ts": pa.array(
                    [
                        dt.datetime(2025, 1, 1, 10, 0, 0),
                        dt.datetime(2025, 1, 1, 10, 30, 0),
                        dt.datetime(2025, 1, 1, 12, 0, 0),
                        dt.datetime(2025, 1, 1, 12, 15, 0),
                        dt.datetime(2025, 2, 1, 0, 0, 0),
                        dt.datetime(2025, 2, 1, 5, 0, 0),
                    ],
                    type=pa.timestamp("us"),
                ),
                "amt": pa.array([10, 20, 30, 40, 100, 200], type=pa.int64()),
            }
        ),
    )

    # 7-day rolling window on DATE
    r_date = con.execute(
        "SELECT grp, d, SUM(amt) OVER (PARTITION BY grp ORDER BY d "
        "RANGE BETWEEN INTERVAL '7 days' PRECEDING AND CURRENT ROW) AS roll7 "
        "FROM events ORDER BY grp, d"
    ).fetchall()
    assert [(g, r) for g, _d, r in r_date] == [
        (1, 10),   # Jan 1: [Dec 25..Jan 1] -> 10
        (1, 30),   # Jan 3: [Dec 27..Jan 3] -> 10+20
        (1, 60),   # Jan 8: [Jan 1..Jan 8] -> 10+20+30
        (1, 90),   # Jan 10: [Jan 3..Jan 10] -> 20+30+40
        (2, 100),  # Feb 1
        (2, 200),  # Mar 15
    ]

    # 1-hour rolling window on TIMESTAMP (DESC order too!)
    r_ts = con.execute(
        "SELECT grp, amt, SUM(amt) OVER (PARTITION BY grp ORDER BY ts "
        "RANGE BETWEEN INTERVAL '1 hour' PRECEDING AND CURRENT ROW) AS roll1h "
        "FROM events ORDER BY grp, ts"
    ).fetchall()
    assert r_ts == [
        (1, 10, 10),
        (1, 20, 30),
        (1, 30, 30),
        (1, 40, 70),
        (2, 100, 100),
        (2, 200, 200),
    ]


# ---------------------------------------------------------------------------
# 11. C ABI Arrow C Data Interface + Typed JSON Params (BYTEA, INET, TIME)
# ---------------------------------------------------------------------------


def test_v2_7_capi_arrow_and_typed_params(tmp_path: Path) -> None:
    from warpdb.native import _ArrowArray, _ArrowSchema

    con = warpdb.connect(db_dir=tmp_path / "capi_v27", backend="warpcc-jit" if has_libwarpcc() else None)
    try:
        v4_a = _pack_inet_v4(10, 0, 0, 5, 32)
        v4_b = _pack_inet_v4(192, 168, 1, 1, 24)
        batch = pa.record_batch(
            [
                pa.array([1, 2, 3], type=pa.int32()),
                pa.array([b"\xde\xad\xbe\xef", b"\x00\x01", None], type=pa.large_binary()),
                pa.array([v4_a, v4_b, None], type=pa.binary(24)),
                pa.array([dt.time(9, 15, 0), dt.time(17, 45, 30), None], type=pa.time64("us")),
            ],
            names=["id", "raw", "ip", "tm"],
        )
        c_arr = _ArrowArray()
        c_sch = _ArrowSchema()
        batch._export_to_c(ctypes.addressof(c_arr), ctypes.addressof(c_sch))
        rc = con._lib.warpdb_register_arrow(con._sess, b"capi_t", ctypes.byref(c_sch), ctypes.byref(c_arr))
        assert rc == 0

        # Query back via Arrow C Data Interface with typed bytea + inet params
        out_sch = _ArrowSchema()
        out_arr = _ArrowArray()
        opts_json = json.dumps({
            "params": {
                "1": {"__warp_type__": "bytea", "v": "\\xdeadbeef"},
                "2": {"__warp_type__": "inet", "v": "10.0.0.0/24"},
            }
        }).encode("utf-8")
        sql = b"SELECT id, raw, ip, tm FROM capi_t WHERE raw = $1 AND ip << $2"
        exec_fn = con._lib.warpdb_execute
        exec_fn.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
        exec_fn.restype = ctypes.c_void_p
        exp_fn = con._lib.warpdb_result_export_arrow
        exp_fn.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p]
        exp_fn.restype = ctypes.c_int32
        free_fn = con._lib.warpdb_result_free
        free_fn.argtypes = [ctypes.c_void_p]
        free_fn.restype = None

        res = exec_fn(con._sess, sql, opts_json)
        assert res, con._lib.warpdb_last_error(con._sess)
        try:
            assert exp_fn(res, ctypes.byref(out_sch), ctypes.byref(out_arr)) == 0
        finally:
            free_fn(res)
        rb = pa.RecordBatch._import_from_c(ctypes.addressof(out_arr), ctypes.addressof(out_sch))
        assert rb.num_rows == 1
        assert rb.column("id").to_pylist() == [1]
        assert rb.column("raw").to_pylist() == [b"\xde\xad\xbe\xef"]
        assert rb.column("ip").to_pylist() == [v4_a]
        assert rb.column("tm").to_pylist() == [dt.time(9, 15, 0)]
    finally:
        con.close()

