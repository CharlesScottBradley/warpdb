"""Comprehensive v2.5.0 Track C regression suite:
- Additive warpdb_capabilities() keeping WARPDB_C_ABI_VERSION == 2
- Zero-dependency UTF-8 codepoint string primitives (GERMAN_STRING, DICT_STRING, STR_FSST)
- First-class 16-byte WarpType::INTERVAL (+ Arrow "tin", v4 WAL, Parquet export, overflow checks)
- Native SELECT DISTINCT ON (e1, ...)
- Semi-naive WITH RECURSIVE CTEs
- Two-tier decorrelated LATERAL subqueries (Tier 1A/1B/1C + Tier 2 fallback)
- Extended JSONB (?, @>, <@, -> int, ->> int, json_array_length, json_typeof)
- Exact PostgreSQL 3VL ARRAY (ANY/ALL, @>, <@, &&)
"""

from __future__ import annotations

import ctypes
import datetime as dt
import json
from pathlib import Path

import pyarrow as pa
import pytest

import warpdb
from warpdb.compiler import has_libwarpcc
from warpdb.native import get_lib
from warpdb.storage import write_arrow_table

_BACKENDS = ["eval"] + (["warpcc-jit"] if has_libwarpcc() else [])


def _connect(db_dir: Path, backend: str, cache_dir: Path | None = None) -> warpdb.Connection:
    if backend == "eval":
        con = warpdb.connect(db_dir=db_dir, backend=None, cache_dir=cache_dir)
        con.execute("SET jit_threshold = 1000000")
    else:
        con = warpdb.connect(db_dir=db_dir, backend=backend, cache_dir=cache_dir)
        con.execute("SET jit_threshold = 0")
    return con


# ---------------------------------------------------------------------------
# 1. Additive warpdb_capabilities() & C ABI v2 preservation
# ---------------------------------------------------------------------------


def test_v2_5_capabilities_and_abi_v2() -> None:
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
        (1 << 0)  # WARPDB_CAP_UTF8_STR
        | (1 << 1)  # WARPDB_CAP_INTERVAL
        | (1 << 2)  # WARPDB_CAP_DISTINCT_ON
        | (1 << 3)  # WARPDB_CAP_RECURSIVE_CTE
        | (1 << 4)  # WARPDB_CAP_LATERAL
        | (1 << 5)  # WARPDB_CAP_JSONB_EXT
        | (1 << 6)  # WARPDB_CAP_ARRAY_EXT
    )
    assert (caps & expected) == expected


# ---------------------------------------------------------------------------
# 2. UTF-8 Codepoint String Primitives (GERMAN_STRING, DICT_STRING, STR_FSST)
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_5_utf8_string_primitives(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"utf8_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_{backend}")

    rows = [
        (1, "hello"),
        (2, "café"),
        (3, "🚀東京ab"),
        (4, "αβγδε"),
        (5, ""),
        (6, None),
    ]
    con.register(
        "u",
        pa.table(
            {
                "id": pa.array([r[0] for r in rows], type=pa.int32()),
                "s": pa.array([r[1] for r in rows], type=pa.string()),
            }
        ),
    )

    # LENGTH / CHAR_LENGTH / CHARACTER_LENGTH
    got_len = con.sql(
        "SELECT id, LENGTH(s), CHAR_LENGTH(s), CHARACTER_LENGTH(s) FROM u ORDER BY id"
    ).fetchall()
    assert got_len == [
        (1, 5, 5, 5),
        (2, 4, 4, 4),
        (3, 5, 5, 5),
        (4, 5, 5, 5),
        (5, 0, 0, 0),
        (6, None, None, None),
    ]

    # SUBSTR / SUBSTRING (1-based codepoint, negative start clamping, negative len)
    got_sub = con.sql(
        "SELECT id, SUBSTR(s, 2, 2), SUBSTR(s, 4, 1), SUBSTR(s, -1, 3), "
        "SUBSTR(s, 2, -1), SUBSTRING(s FROM 2 FOR 2) FROM u WHERE id <= 4 ORDER BY id"
    ).fetchall()
    assert got_sub == [
        (1, "el", "l", "h", "", "el"),
        (2, "af", "é", "c", "", "af"),
        (3, "東京", "a", "🚀", "", "東京"),
        (4, "βγ", "δ", "α", "", "βγ"),
    ]

    # ANSI SUBSTRING(s FROM pos FOR negative_len) must raise an error matching PostgreSQL
    with pytest.raises(Exception):
        con.sql("SELECT SUBSTRING(s FROM 2 FOR -1) FROM u WHERE id = 2").fetchall()

    # LEFT / RIGHT including negative n
    got_lr = con.sql(
        "SELECT id, LEFT(s, 2), RIGHT(s, 2), LEFT(s, -1), RIGHT(s, -1), LEFT(s, 0), RIGHT(s, 0) "
        "FROM u WHERE id <= 4 ORDER BY id"
    ).fetchall()
    assert got_lr == [
        (1, "he", "lo", "hell", "ello", "", ""),
        (2, "ca", "fé", "caf", "afé", "", ""),
        (3, "🚀東", "ab", "🚀東京a", "東京ab", "", ""),
        (4, "αβ", "δε", "αβγδ", "βγδε", "", ""),
    ]

    # STRPOS & POSITION(needle IN haystack)
    got_pos = con.sql(
        "SELECT id, STRPOS(s, 'é'), POSITION('京' IN s), POSITION('' IN s), STRPOS(s, 'zzz') "
        "FROM u WHERE id <= 5 ORDER BY id"
    ).fetchall()
    assert got_pos == [
        (1, 0, 0, 1, 0),
        (2, 4, 0, 1, 0),
        (3, 0, 3, 1, 0),
        (4, 0, 0, 1, 0),
        (5, 0, 0, 1, 0),
    ]

    # LIKE '_' matches exactly 1 UTF-8 codepoint (1..4 bytes)
    got_like = con.sql(
        "SELECT id, s LIKE 'caf_', s LIKE 'caf__', s LIKE '_____', s LIKE '_東京__', s LIKE 'α%ε' "
        "FROM u WHERE id <= 4 ORDER BY id"
    ).fetchall()
    assert got_like == [
        (1, False, False, True, False, False),
        (2, True, False, False, False, False),
        (3, False, False, True, True, False),
        (4, False, False, True, False, True),
    ]
    con.close()


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_5_utf8_fsst_and_dict_encodings(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"utf8_enc_{backend}"
    db_dir.mkdir()
    n = 12_000
    # High-cardinality UTF-8 strings compress to STR_FSST; low-cardinality compress to DICT_U8
    fsst_vals = [
        f"order_café_🚀東京_{i:05d}_αβγδ_suffix_{i % 997:03d}"
        for i in range(n)
    ]
    dict_vals = ["café", "🚀東京", "αβγ", "plain"][:]
    dict_col = [dict_vals[i % len(dict_vals)] for i in range(n)]

    tbl = pa.table(
        {
            "id": pa.array(list(range(n)), type=pa.int32()),
            "txt": pa.array(fsst_vals, type=pa.string()),
            "tag": pa.array(dict_col, type=pa.string()),
        }
    )
    write_arrow_table(tbl, db_dir / "t", "t", row_group_size=4096)
    meta = json.loads((db_dir / "t" / "table.meta.json").read_text())
    enc = {c["name"]: c.get("phys_encoding", "RAW") for c in meta["columns"]}
    assert enc["txt"] == "STR_FSST", f"Expected STR_FSST on txt, got {enc['txt']}"
    assert enc["tag"].startswith("DICT_"), f"Expected DICT_* on tag, got {enc['tag']}"

    con = _connect(db_dir, backend, tmp_path / f"cache_enc_{backend}")
    # Verify codepoint substr, length, strpos, and LIKE '_' over STR_FSST + DICT_U8
    row0 = con.sql(
        "SELECT LENGTH(txt), SUBSTR(txt, 7, 8), POSITION('東京' IN txt), LEFT(txt, 14) "
        "FROM t WHERE id = 42"
    ).fetchone()
    expected_s = fsst_vals[42]
    assert row0 == (
        len(expected_s),
        expected_s[6:14],
        expected_s.index("東京") + 1,
        expected_s[:14],
    )

    cnt_dict_like = con.sql("SELECT COUNT(*) FROM t WHERE tag LIKE 'caf_'").fetchone()[0]
    assert cnt_dict_like == n // 4
    cnt_dict_3 = con.sql("SELECT COUNT(*) FROM t WHERE tag LIKE '___'").fetchone()[0]
    assert cnt_dict_3 == (n // 4) * 2  # '🚀東京' (3 cp) and 'αβγ' (3 cp)
    cnt_fsst_like = con.sql("SELECT COUNT(*) FROM t WHERE txt LIKE 'order_caf__🚀東_%'").fetchone()[0]
    assert cnt_fsst_like == n
    con.close()


# ---------------------------------------------------------------------------
# 3. First-Class 16-Byte WarpType::INTERVAL
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_5_interval_arithmetic_extract_arrow_and_persistence(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"iv_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_iv_{backend}")

    # Multi-part & ISO parsing + leap-year / month-end clamping + classic TPC-H DATE32 fast path
    row = con.sql(
        "SELECT "
        "DATE '2024-01-31' + INTERVAL '1 month', "
        "DATE '2023-01-31' + INTERVAL '1 month', "
        "DATE '2024-03-31' - INTERVAL '1 month', "
        "DATE '2024-01-31' + CAST('1 month' AS INTERVAL), "
        "TIMESTAMP '2024-01-31 12:30:00' + INTERVAL '1 month 2 days 01:15:00', "
        "INTERVAL '1 day 02:00:00' + DATE '2024-01-01', "
        "DATE '1998-12-01' - INTERVAL '90' DAY, "
        "EXTRACT(YEAR FROM INTERVAL '2 years 3 mons 4 days 05:06:07.5'), "
        "EXTRACT(MONTH FROM INTERVAL '2 years 3 mons 4 days 05:06:07.5'), "
        "EXTRACT(DAY FROM INTERVAL '2 years 3 mons 4 days 05:06:07.5'), "
        "EXTRACT(HOUR FROM INTERVAL '2 years 3 mons 4 days 05:06:07.5'), "
        "EXTRACT(MINUTE FROM INTERVAL '2 years 3 mons 4 days 05:06:07.5'), "
        "EXTRACT(SECOND FROM INTERVAL '2 years 3 mons 4 days 05:06:07.5'), "
        "EXTRACT(EPOCH FROM INTERVAL '1 day 01:00:00')"
    ).fetchone()
    assert row[0] == dt.date(2024, 2, 29)
    assert row[1] == dt.date(2023, 2, 28)
    assert row[2] == dt.date(2024, 2, 29)
    assert row[3] == dt.datetime(2024, 2, 29, 0, 0, 0)
    assert row[4] == dt.datetime(2024, 3, 2, 13, 45, 0)
    assert row[5] == dt.datetime(2024, 1, 2, 2, 0, 0)
    assert row[6] == dt.date(1998, 9, 2)
    assert row[7] == 2
    assert row[8] == 3
    assert row[9] == 4
    assert row[10] == 5
    assert row[11] == 6
    assert abs(float(row[12]) - 7.5) < 1e-6
    assert abs(float(row[13]) - 90000.0) < 1e-6

    # Arrow "tin" (MonthDayNano) round-trip + normalized GROUP BY (1 mon == 30 days)
    iv_arr = pa.array(
        [
            pa.MonthDayNano([1, 0, 0]),
            pa.MonthDayNano([0, 30, 0]),
            pa.MonthDayNano([0, 1, 3_600_000_000_000]),
            pa.MonthDayNano([-2, -3, -500_000_000]),
            None,
        ],
        type=pa.month_day_nano_interval(),
    )
    con.register(
        "ivs",
        pa.table(
            {
                "id": pa.array([1, 2, 3, 4, 5], type=pa.int32()),
                "d": iv_arr,
            }
        ),
    )

    out_arrow = con.sql("SELECT id, d FROM ivs ORDER BY id").to_arrow()
    assert out_arrow.schema.field("d").type == pa.month_day_nano_interval()
    assert out_arrow["d"].to_pylist() == [
        pa.MonthDayNano([1, 0, 0]),
        pa.MonthDayNano([0, 30, 0]),
        pa.MonthDayNano([0, 1, 3_600_000_000_000]),
        pa.MonthDayNano([-2, -3, -500_000_000]),
        None,
    ]

    # Exact PG normalized equality & GROUP BY: 1 mon == 30 days
    eq_check = con.sql("SELECT INTERVAL '1 month' = INTERVAL '30 days'").fetchone()[0]
    assert eq_check is True
    grp = con.sql(
        "SELECT COUNT(*) AS c FROM ivs WHERE d IS NOT NULL GROUP BY d ORDER BY c DESC"
    ).fetchall()
    assert grp == [(2,), (1,), (1,)]

    # Arithmetic on table INTERVAL column: +, -, unary -, *, /, ISO cast, TS - TS
    arith = con.sql(
        "SELECT "
        "d + INTERVAL 'P1DT30M', "
        "-d, "
        "d * 2.5, "
        "CAST('1 year 2 mons 3 days 04:05:06' AS INTERVAL), "
        "TIMESTAMP '2024-05-10 15:30:00' - TIMESTAMP '2024-05-08 12:00:00' "
        "FROM ivs WHERE id = 3"
    ).to_arrow()
    assert arith.column(0).to_pylist() == [pa.MonthDayNano([0, 2, 5_400_000_000_000])]
    assert arith.column(1).to_pylist() == [pa.MonthDayNano([0, -1, -3_600_000_000_000])]
    assert arith.column(2).to_pylist() == [pa.MonthDayNano([0, 2, 52_200_000_000_000])]
    assert arith.column(3).to_pylist() == [pa.MonthDayNano([14, 3, 14_706_000_000_000])]
    assert arith.column(4).to_pylist() == [pa.MonthDayNano([0, 2, 12_600_000_000_000])]

    # v4 persistence + WAL1/WLD1/WLU1 DML + reopen + Parquet export
    con.execute("CREATE TABLE iv_store AS SELECT id, d FROM ivs")
    con.execute("INSERT INTO iv_store VALUES (6, INTERVAL '10 days 00:00:01')")
    con.execute("UPDATE iv_store SET d = INTERVAL '2 months' WHERE id = 1")
    con.execute("DELETE FROM iv_store WHERE id = 5")
    pq_path = tmp_path / f"iv_export_{backend}.parquet"
    con.execute(f"COPY (SELECT id, d FROM iv_store ORDER BY id) TO '{pq_path}' (FORMAT PARQUET)")
    assert pq_path.exists() and pq_path.stat().st_size > 0
    con.close()

    con2 = _connect(db_dir, backend, tmp_path / f"cache_iv2_{backend}")
    reopened = con2.sql("SELECT id, d FROM iv_store ORDER BY id").to_arrow()
    assert reopened["id"].to_pylist() == [1, 2, 3, 4, 6]
    assert reopened["d"].to_pylist()[0] == pa.MonthDayNano([2, 0, 0])
    assert reopened["d"].to_pylist()[-1] == pa.MonthDayNano([0, 10, 1_000_000_000])
    con2.close()


def test_v2_5_interval_arrow_overflow_guard(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "iv_ovf", backend=None)
    con.execute("SET jit_threshold = 1000000")
    # 3,000,000,000 hours = 1.08e19 microseconds > INT64_MAX / 1000 (~9.22e15 us)
    with pytest.raises(Exception) as ei:
        con.sql("SELECT INTERVAL '3000000000 hours'").to_arrow()
    assert "overflow" in str(ei.value).lower() or "range" in str(ei.value).lower()
    con.close()


# ---------------------------------------------------------------------------
# 4. Native SELECT DISTINCT ON (e1, ...)
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_5_distinct_on(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"don_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_don_{backend}")
    con.register(
        "emp",
        pa.table(
            {
                "id": pa.array([1, 2, 3, 4, 5, 6, 7], type=pa.int32()),
                "dept": pa.array(["eng", "eng", "sales", "sales", "hr", None, None], type=pa.string()),
                "sal": pa.array([100, 150, 90, 120, 80, 50, 75], type=pa.int32()),
            }
        ),
    )

    # Sort first, then dedup keeping first row per dept (including NULL group), then OFFSET/LIMIT
    res = con.sql(
        "SELECT DISTINCT ON (dept) dept, id, sal FROM emp ORDER BY dept ASC, sal DESC, id ASC"
    ).fetchall()
    assert res == [("eng", 2, 150), ("hr", 5, 80), ("sales", 4, 120), (None, 7, 75)]

    # OFFSET/LIMIT must apply AFTER DISTINCT ON dedup
    res_lim = con.sql(
        "SELECT DISTINCT ON (dept) dept, id, sal FROM emp "
        "ORDER BY dept ASC, sal DESC, id ASC LIMIT 2 OFFSET 1"
    ).fetchall()
    assert res_lim == [("hr", 5, 80), ("sales", 4, 120)]

    # Hidden DISTINCT ON column (not projected in SELECT list)
    res_hidden = con.sql(
        "SELECT DISTINCT ON (dept) id, sal FROM emp WHERE dept IS NOT NULL ORDER BY dept ASC, sal DESC"
    ).fetchall()
    assert res_hidden == [(2, 150), (5, 80), (4, 120)]
    con.close()


# ---------------------------------------------------------------------------
# 5. Semi-Naive WITH RECURSIVE CTEs
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_5_with_recursive(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"rec_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_rec_{backend}")

    # 5A: Counter 1..10 (UNION ALL)
    cnt = con.sql(
        "WITH RECURSIVE t(n) AS ("
        "  SELECT 1 "
        "  UNION ALL "
        "  SELECT n + 1 FROM t WHERE n < 10"
        ") SELECT n FROM t ORDER BY n"
    ).fetchall()
    assert cnt == [(i,) for i in range(1, 11)]

    # 5B: Hierarchical org tree traversal
    con.register(
        "org",
        pa.table(
            {
                "id": pa.array([1, 2, 3, 4, 5], type=pa.int32()),
                "mgr": pa.array([None, 1, 1, 2, 4], type=pa.int32()),
                "name": pa.array(["CEO", "VP_Eng", "VP_Sales", "Dir", "IC"], type=pa.string()),
            }
        ),
    )
    tree = con.sql(
        "WITH RECURSIVE chain(id, name, depth) AS ("
        "  SELECT id, name, 0 FROM org WHERE mgr IS NULL "
        "  UNION ALL "
        "  SELECT o.id, o.name, c.depth + 1 FROM org o JOIN chain c ON o.mgr = c.id"
        ") SELECT id, name, depth FROM chain ORDER BY depth, id"
    ).fetchall()
    assert tree == [(1, "CEO", 0), (2, "VP_Eng", 1), (3, "VP_Sales", 1), (4, "Dir", 2), (5, "IC", 3)]

    # 5C: Cyclic graph termination via UNION dedup
    con.register(
        "edges",
        pa.table(
            {
                "src": pa.array([1, 2, 3, 3], type=pa.int32()),
                "dst": pa.array([2, 3, 1, 4], type=pa.int32()),
            }
        ),
    )
    reach = con.sql(
        "WITH RECURSIVE r(node) AS ("
        "  SELECT 1 "
        "  UNION "
        "  SELECT e.dst FROM edges e JOIN r ON e.src = r.node"
        ") SELECT node FROM r ORDER BY node"
    ).fetchall()
    assert reach == [(1,), (2,), (3,), (4,)]

    # 5D: Empty anchor returns 0 rows cleanly with valid schema
    empty = con.sql(
        "WITH RECURSIVE e(id, depth) AS ("
        "  SELECT id, 0 FROM org WHERE id = 999 "
        "  UNION ALL "
        "  SELECT o.id, e.depth + 1 FROM org o JOIN e ON o.mgr = e.id"
        ") SELECT id, depth FROM e"
    ).fetchall()
    assert empty == []

    # 5E: Unbounded UNION ALL cycle trips max_recursion_depth cleanly
    with pytest.raises(Exception) as ei:
        con.sql(
            "WITH RECURSIVE inf(n) AS ("
            "  SELECT 1 UNION ALL SELECT n + 1 FROM inf"
            ") SELECT COUNT(*) FROM inf"
        ).fetchall()
    assert "recursion" in str(ei.value).lower() or "depth" in str(ei.value).lower()
    con.close()


# ---------------------------------------------------------------------------
# 6. Two-Tier Decorrelated LATERAL Subqueries
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_5_lateral_subqueries(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"lat_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_lat_{backend}")

    con.register(
        "cust",
        pa.table(
            {
                "id": pa.array([1, 2, 3], type=pa.int32()),
                "name": pa.array(["Alice", "Bob", "Carol"], type=pa.string()),
                "thresh": pa.array([20, 50, 10], type=pa.int32()),
            }
        ),
    )
    con.register(
        "ord",
        pa.table(
            {
                "oid": pa.array([101, 102, 103, 104, 105], type=pa.int32()),
                "cid": pa.array([1, 1, 1, 2, 2], type=pa.int32()),
                "amt": pa.array([10, 40, 30, 60, 25], type=pa.int32()),
            }
        ),
    )

    # Tier 1A: Top-2 orders per customer (LEFT JOIN LATERAL preserves Carol with NULLs)
    topk = con.sql(
        "SELECT c.id, c.name, s.oid, s.amt "
        "FROM cust c "
        "LEFT JOIN LATERAL ("
        "  SELECT o.oid, o.amt FROM ord o WHERE o.cid = c.id ORDER BY o.amt DESC, o.oid ASC LIMIT 2"
        ") s ON TRUE "
        "ORDER BY c.id, s.amt DESC"
    ).fetchall()
    assert topk == [
        (1, "Alice", 102, 40),
        (1, "Alice", 103, 30),
        (2, "Bob", 104, 60),
        (2, "Bob", 105, 25),
        (3, "Carol", None, None),
    ]

    # Tier 1B: Correlated aggregate with COUNT-bug protection (Carol must get cnt=0, tot=NULL)
    agg = con.sql(
        "SELECT c.id, s.cnt, s.tot "
        "FROM cust c "
        "LEFT JOIN LATERAL ("
        "  SELECT COUNT(*) AS cnt, SUM(o.amt) AS tot FROM ord o WHERE o.cid = c.id"
        ") s ON TRUE "
        "ORDER BY c.id"
    ).fetchall()
    assert agg == [(1, 3, 80), (2, 2, 85), (3, 0, None)]

    # Tier 1C: Equi-filter & projection
    eqf = con.sql(
        "SELECT c.id, s.oid FROM cust c "
        "INNER JOIN LATERAL (SELECT o.oid FROM ord o WHERE o.cid = c.id AND o.amt >= 30) s ON TRUE "
        "ORDER BY c.id, s.oid"
    ).fetchall()
    assert eqf == [(1, 102), (1, 103), (2, 104)]

    # Tier 2: Non-equi correlation (o.amt > c.thresh) + LEFT JOIN NULL padding
    nonequi = con.sql(
        "SELECT c.id, s.oid, s.amt "
        "FROM cust c "
        "LEFT JOIN LATERAL ("
        "  SELECT o.oid, o.amt FROM ord o WHERE o.cid = c.id AND o.amt > c.thresh ORDER BY o.oid"
        ") s ON TRUE "
        "ORDER BY c.id, s.oid"
    ).fetchall()
    assert nonequi == [
        (1, 102, 40),
        (1, 103, 30),
        (2, 104, 60),
        (3, None, None),
    ]

    # Tier 2: LATERAL GENERATE_SERIES
    con.register("counts", pa.table({"k": pa.array([1, 2, 3], type=pa.int32()), "n": pa.array([2, 0, 1], type=pa.int32())}))
    gs = con.sql(
        "SELECT c.k, g.v FROM counts c LEFT JOIN LATERAL GENERATE_SERIES(1, c.n) g(v) ON TRUE ORDER BY c.k, g.v"
    ).fetchall()
    assert gs == [(1, 1), (1, 2), (2, None), (3, 1)]
    con.close()


# ---------------------------------------------------------------------------
# 7. Extended JSONB & Exact PostgreSQL 3VL ARRAY Operators
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_5_jsonb_extended(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"jb_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_jb_{backend}")

    con.execute("CREATE TABLE docs (id INT, j JSONB)")
    con.execute(
        """INSERT INTO docs VALUES
        (1, '{"a": 1, "b": {"x": 10, "y": [100, 200, 300]}, "a.b": "dotval", "tags": ["fast", "sql"]}'),
        (2, '["alpha", "beta", 42]'),
        (3, '{"n": 1.0, "flag": true, "empty": null}'),
        (4, NULL)
        """
    )

    # ?, @>, <@, -> int, ->> int (including negative indices & chained), json_array_length, json_typeof, dot key
    q1 = con.sql(
        "SELECT id, j ? 'a', j ? 'alpha', j ? '42', j ->> 'a.b', "
        "j -> 'b' -> 'y' ->> -1, j -> 'b' -> 'y' ->> 0, j -> 'b' -> 'y' ->> 99, "
        "JSON_ARRAY_LENGTH(j -> 'b' -> 'y'), JSON_TYPEOF(j) "
        "FROM docs ORDER BY id"
    ).fetchall()
    assert q1 == [
        (1, True, False, False, "dotval", "300", "100", None, 3, "object"),
        (2, False, True, False, None, None, None, None, None, "array"),
        (3, False, False, False, None, None, None, None, None, "object"),
        (4, None, None, None, None, None, None, None, None, None),
    ]

    # Negative indexing directly on top-level array + @> / <@ recursive containment & numeric equality
    q2 = con.sql(
        "SELECT id, j ->> -1, j ->> -2, "
        "j @> '{\"a\": 1.0, \"b\": {\"y\": [200]}}', "
        "'{\"n\": 1, \"flag\": true}' <@ j, "
        "j @> '[\"beta\"]', "
        "j @> '{\"a\": 2}' "
        "FROM docs ORDER BY id"
    ).fetchall()
    assert q2 == [
        (1, None, None, True, False, False, False),
        (2, "42", "beta", False, False, True, False),
        (3, None, None, False, True, False, False),
        (4, None, None, None, None, None, None),
    ]
    con.close()


@pytest.mark.parametrize("backend", _BACKENDS)
def test_v2_5_array_3vl_and_set_ops(tmp_path: Path, backend: str) -> None:
    db_dir = tmp_path / f"arr_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"cache_arr_{backend}")

    con.register(
        "arrs",
        pa.table(
            {
                "id": pa.array([1, 2, 3, 4], type=pa.int32()),
                "lhs": pa.array([1, 2, None, 1], type=pa.int32()),
                "a": pa.array([[1, 2, 3], [1, None, 3], [], None], type=pa.list_(pa.int32())),
                "b": pa.array([[2, 3], [None], [], [1]], type=pa.list_(pa.int32())),
                "sa": pa.array([["café", "🚀"], ["a", None], [], None], type=pa.list_(pa.string())),
            }
        ),
    )

    # Exact PostgreSQL 3VL for ANY and ALL (including empty array + NULL LHS + NULL elements)
    res_any_all = con.sql(
        "SELECT id, "
        "lhs = ANY(a), "
        "lhs != ALL(a), "
        "2 = ANY(a), "
        "2 != ALL(a), "
        "1 = ANY(a), "
        "1 != ALL(a), "
        "NULL = ANY(a), "
        "NULL = ALL(a) "
        "FROM arrs ORDER BY id"
    ).fetchall()
    assert res_any_all == [
        # row 1: lhs=1, a=[1,2,3]
        (1, True, False, True, False, True, False, None, None),
        # row 2: lhs=2, a=[1,NULL,3] -> 2=ANY is NULL, 2!=ALL is NULL, 1=ANY is True, 1!=ALL is False
        (2, None, None, None, None, True, False, None, None),
        # row 3: lhs=NULL, a=[] -> empty array: ANY is ALWAYS False, ALL is ALWAYS True (even for NULL LHS!)
        (3, False, True, False, True, False, True, False, True),
        # row 4: a=NULL -> NULL
        (4, None, None, None, None, None, None, None, None),
    ]

    # Ordering comparisons (<, >=) + string array = ANY
    res_cmp = con.sql(
        "SELECT id, 2 < ANY(a), 0 < ALL(a), '🚀' = ANY(sa) FROM arrs ORDER BY id"
    ).fetchall()
    assert res_cmp == [
        (1, True, True, True),
        (2, True, None, None),
        (3, False, True, False),
        (4, None, None, None),
    ]

    # @>, <@, && with exact PG NULL-element rules ([1, NULL] @> [NULL] is FALSE; [1, NULL] && [NULL] is FALSE)
    res_ops = con.sql(
        "SELECT id, a @> b, b <@ a, a && b, a @> a FROM arrs ORDER BY id"
    ).fetchall()
    assert res_ops == [
        (1, True, True, True, True),
        (2, False, False, False, False),  # [1, NULL, 3] @> [1, NULL, 3] is False in PG because NULL elem != NULL elem!
        (3, True, True, False, True),     # [] @> [] is True; [] && [] is False
        (4, None, None, None, None),
    ]
    con.close()
