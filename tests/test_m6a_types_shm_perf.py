"""Milestone 6a (v0.5.0-a) Verification Suite:
Rich Analytical Types (TIMESTAMP, TIMESTAMPTZ, TIME, DECIMAL64/128),
Zero-Disk Packed Kernel SHM FD + Python Replacement Scans, and
Performance Hunt #1 (3A-3E) Correctness & FTLC --diff-opt UB Verification.
"""

from __future__ import annotations

import datetime as dt
import decimal
import json
from pathlib import Path
from typing import Any, List, Tuple

import duckdb
import numpy as np
import polars as pl
import pyarrow as pa
import pytest

import warpdb
from conftest import default_backend, has_ftlc
from warpdb.compiler import verify_ftlc_diff_opt
from warpdb.storage import write_arrow_table


def _assert_parity(
    expected: List[Tuple[Any, ...]],
    actual: List[Tuple[Any, ...]],
    *,
    ordered: bool = True,
    tol: float = 1e-6,
) -> None:
    assert len(actual) == len(expected), f"Row count mismatch: {len(actual)} != {len(expected)}"
    if not ordered:
        def _key(row):
            out = []
            for v in row:
                if v is None:
                    out.append((0, ""))
                elif isinstance(v, (int, float, decimal.Decimal)):
                    out.append((1, f"{float(v):.6f}"))
                else:
                    out.append((2, str(v)))
            return tuple(out)

        expected = sorted(expected, key=_key)
        actual = sorted(actual, key=_key)

    for i, (r1, r2) in enumerate(zip(expected, actual)):
        assert len(r2) == len(r1), f"Row {i} col count mismatch"
        for j, (a, b) in enumerate(zip(r1, r2)):
            if a is None or b is None:
                assert a is None and b is None, f"Row {i} col {j} NULL mismatch: {a!r} vs {b!r}"
            elif isinstance(a, bool):
                assert bool(b) == a, f"Row {i} col {j} bool mismatch: {a!r} vs {b!r}"
            elif isinstance(a, decimal.Decimal) and isinstance(b, decimal.Decimal):
                assert abs(a - b) <= decimal.Decimal("1e-6") * max(decimal.Decimal(1), abs(a)), (
                    f"Row {i} col {j} Decimal mismatch: {a} vs {b}"
                )
            elif isinstance(a, (int, float, decimal.Decimal)) or hasattr(a, "__float__"):
                fa, fb = float(a), float(b)
                rel = abs(fa - fb) / max(1.0, abs(fa))
                assert rel <= tol, f"Row {i} col {j} numeric mismatch: {fa} vs {fb} (rel={rel:.3e})"
            elif isinstance(a, dt.datetime) and isinstance(b, dt.datetime):
                a_naive = a.astimezone(dt.timezone.utc).replace(tzinfo=None) if a.tzinfo else a
                b_naive = b.astimezone(dt.timezone.utc).replace(tzinfo=None) if b.tzinfo else b
                assert a_naive == b_naive, f"Row {i} col {j} datetime mismatch: {a!r} vs {b!r}"
            else:
                assert str(a) == str(b), f"Row {i} col {j} value mismatch: {a!r} vs {b!r}"


def _make_pair(tmp_path: Path, tables: dict[str, pa.Table], *, compress: bool = True, force_compile: bool = True):
    wcon = warpdb.connect(tmp_path / "db", backend=default_backend())
    if force_compile:
        wcon.sql("SET jit_threshold = 0")
    dcon = duckdb.connect(":memory:")
    for name, tbl in tables.items():
        wcon.register(name, tbl, compress=compress)
        dcon.register(f"_pa_{name}", tbl)
        dcon.execute(f"CREATE TABLE {name} AS SELECT * FROM _pa_{name}")
    return wcon, dcon


# ==============================================================================
# Section A: Rich Temporal Types (TIMESTAMP, TIMESTAMPTZ, TIME)
# ==============================================================================


def test_timestamp_extract_trunc_diff_interval(tmp_path: Path) -> None:
    base = dt.datetime(2026, 3, 15, 8, 15, 30, 250000)
    ts_vals = [base + dt.timedelta(hours=i * 5, minutes=i * 7, seconds=i * 11) for i in range(60)]
    ts_vals[5] = None
    tbl = pa.table({
        "id": pa.array(range(60), type=pa.int64()),
        "ts": pa.array(ts_vals, type=pa.timestamp("us")),
        "val": pa.array([float(i * 2.5) for i in range(60)], type=pa.float64()),
    })
    wcon, dcon = _make_pair(tmp_path, {"ev": tbl})

    queries = [
        "SELECT id, EXTRACT(YEAR FROM ts), EXTRACT(MONTH FROM ts), EXTRACT(DAY FROM ts), "
        "EXTRACT(HOUR FROM ts), EXTRACT(MINUTE FROM ts), EXTRACT(SECOND FROM ts) "
        "FROM ev WHERE ts IS NOT NULL ORDER BY id LIMIT 15",
        "SELECT id, DATE_TRUNC('hour', ts), DATE_TRUNC('day', ts), DATE_TRUNC('month', ts) "
        "FROM ev WHERE ts >= TIMESTAMP '2026-03-16 00:00:00' ORDER BY id LIMIT 10",
        "SELECT COUNT(*), MIN(ts), MAX(ts), SUM(val) FROM ev "
        "WHERE ts >= TIMESTAMP '2026-03-15 12:00:00' AND ts < TIMESTAMP '2026-03-20 00:00:00'",
        "SELECT id, ts + INTERVAL '2' HOUR, ts - INTERVAL '30' MINUTE "
        "FROM ev WHERE id < 8 ORDER BY id",
        "SELECT id, DATE_DIFF('hour', TIMESTAMP '2026-03-15 00:00:00', ts), "
        "DATE_DIFF('day', TIMESTAMP '2026-03-15 00:00:00', ts) "
        "FROM ev WHERE ts IS NOT NULL ORDER BY id LIMIT 12",
    ]
    for sql in queries:
        res = wcon.sql(sql)
        assert res.stats.backend != "eval", f"Expected compiled execution for {sql}"
        _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())
    wcon.close()
    dcon.close()


def test_timestamptz_and_time_parquet_roundtrip(tmp_path: Path) -> None:
    tz_vals = [
        dt.datetime(2026, 6, 1, 10, 0, 0, tzinfo=dt.timezone.utc),
        dt.datetime(2026, 6, 1, 14, 30, 15, 500000, tzinfo=dt.timezone.utc),
        None,
        dt.datetime(2026, 12, 31, 23, 59, 59, tzinfo=dt.timezone.utc),
    ]
    tm_vals = [
        dt.time(0, 0, 0),
        dt.time(9, 30, 15, 125000),
        dt.time(16, 0, 0),
        None,
    ]
    tbl = pa.table({
        "id": pa.array([1, 2, 3, 4], type=pa.int32()),
        "tsz": pa.array(tz_vals, type=pa.timestamp("us", tz="UTC")),
        "tm": pa.array(tm_vals, type=pa.time64("us")),
    })
    wcon = warpdb.connect(tmp_path / "db", backend=default_backend())
    wcon.sql("SET jit_threshold = 0")
    wcon.register("t", tbl)

    # Query TIME & TIMESTAMPTZ
    rows = wcon.sql(
        "SELECT id, EXTRACT(HOUR FROM tm), EXTRACT(MINUTE FROM tm), EXTRACT(SECOND FROM tm) "
        "FROM t WHERE tm IS NOT NULL ORDER BY id"
    ).fetchall()
    assert rows == [(1, 0, 0, 0), (2, 9, 30, 15), (3, 16, 0, 0)]

    rows_tz = wcon.sql(
        "SELECT id, tsz FROM t WHERE tsz >= TIMESTAMPTZ '2026-06-01 12:00:00Z' ORDER BY id"
    ).fetchall()
    assert [r[0] for r in rows_tz] == [2, 4]
    assert rows_tz[0][1].tzinfo is not None

    # Parquet export & native re-import round-trip
    pq_path = tmp_path / "temporal.parquet"
    wcon.sql(f"COPY (SELECT id, tsz, tm FROM t ORDER BY id) TO '{pq_path}' (FORMAT PARQUET)")
    rt = wcon.sql(f"SELECT id, tsz, tm FROM read_parquet('{pq_path}') ORDER BY id").arrow()
    assert rt.schema.field("tsz").type == pa.timestamp("us", tz="UTC")
    assert rt.schema.field("tm").type == pa.time64("us")
    assert rt.to_pydict()["id"] == [1, 2, 3, 4]
    assert rt.to_pydict()["tm"] == tm_vals
    wcon.close()


def test_asof_join_on_timestamp(tmp_path: Path) -> None:
    t0 = dt.datetime(2026, 1, 2, 9, 30, 0)
    quotes = pa.table({
        "sym": pa.array(["AAPL"] * 5 + ["MSFT"] * 5, type=pa.string()),
        "qts": pa.array(
            [t0 + dt.timedelta(seconds=s) for s in [0, 10, 20, 30, 40]] * 2,
            type=pa.timestamp("us"),
        ),
        "bid": pa.array([100.0, 101.0, 102.0, 103.0, 104.0, 200.0, 201.0, 202.0, 203.0, 204.0]),
    })
    trades = pa.table({
        "tid": pa.array(range(6), type=pa.int32()),
        "sym": pa.array(["AAPL", "AAPL", "AAPL", "MSFT", "MSFT", "GOOG"], type=pa.string()),
        "tts": pa.array(
            [
                t0 + dt.timedelta(seconds=5),
                t0 + dt.timedelta(seconds=20),
                t0 + dt.timedelta(seconds=45),
                t0 + dt.timedelta(seconds=12),
                t0 - dt.timedelta(seconds=5),
                t0 + dt.timedelta(seconds=10),
            ],
            type=pa.timestamp("us"),
        ),
    })
    wcon, dcon = _make_pair(tmp_path, {"trades": trades, "quotes": quotes})
    sql_inner = (
        "SELECT t.tid, t.sym, q.bid FROM trades t "
        "ASOF JOIN quotes q ON t.sym = q.sym AND t.tts >= q.qts ORDER BY t.tid"
    )
    sql_left = (
        "SELECT t.tid, t.sym, q.bid FROM trades t "
        "ASOF LEFT JOIN quotes q ON t.sym = q.sym AND t.tts >= q.qts ORDER BY t.tid"
    )
    _assert_parity(dcon.execute(sql_inner).fetchall(), wcon.sql(sql_inner).fetchall())
    _assert_parity(dcon.execute(sql_left).fetchall(), wcon.sql(sql_left).fetchall())
    wcon.close()
    dcon.close()


# ==============================================================================
# Section B: Exact Fixed-Point DECIMAL64 & DECIMAL128
# ==============================================================================


def test_decimal64_and_decimal128_arithmetic_and_aggs(tmp_path: Path) -> None:
    prices = [decimal.Decimal(f"{(i % 97) + 1}.{i % 100:02d}") for i in range(500)]
    qtys = [decimal.Decimal(f"{(i % 15) + 1}.{(i * 7) % 1000:03d}") for i in range(500)]
    bigs = [decimal.Decimal(f"{10**18 + i * 123456}.{i % 10000:04d}") for i in range(500)]
    prices[7] = None
    tbl = pa.table({
        "grp": pa.array([i % 5 for i in range(500)], type=pa.int32()),
        "price": pa.array(prices, type=pa.decimal128(10, 2)),
        "qty": pa.array(qtys, type=pa.decimal128(12, 3)),
        "big": pa.array(bigs, type=pa.decimal128(28, 4)),
    })
    wcon, dcon = _make_pair(tmp_path, {"sales": tbl}, compress=True)

    # Check DECIMAL64 compression on disk for price (precision <= 18) and DECIMAL128 for big (precision > 18)
    meta = json.loads((Path(wcon.tables["sales"].path) / "table.meta.json").read_text())
    dtypes = {c["name"]: (c["dtype"], c["decimal_precision"], c["decimal_scale"]) for c in meta["columns"]}
    assert dtypes["price"] == ("decimal64", 10, 2)
    assert dtypes["qty"] == ("decimal64", 12, 3)
    assert dtypes["big"] == ("decimal128", 28, 4)

    queries = [
        "SELECT grp, COUNT(price), SUM(price), AVG(price), MIN(price), MAX(price) "
        "FROM sales GROUP BY grp ORDER BY grp",
        "SELECT grp, SUM(price * qty) AS rev, SUM(big) AS big_tot "
        "FROM sales WHERE price >= CAST('25.00' AS DECIMAL(10, 2)) GROUP BY grp ORDER BY grp",
        "SELECT grp, SUM(CASE WHEN price > CAST('50.00' AS DECIMAL(10, 2)) THEN price ELSE CAST('0.00' AS DECIMAL(10, 2)) END) "
        "FROM sales WHERE price IS NOT NULL GROUP BY grp ORDER BY grp",
        "SELECT SUM(price + qty), SUM(price - qty) FROM sales WHERE price IS NOT NULL",
    ]
    for sql in queries:
        res = wcon.sql(sql)
        assert res.stats.backend != "eval", f"Expected compiled execution for {sql}"
        _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())

    # Verify SUM(decimal64) returns exact Python Decimal (DECIMAL128 arrow output)
    tot_res = wcon.sql("SELECT SUM(price) FROM sales WHERE price IS NOT NULL")
    tot_tbl = tot_res.arrow()
    assert pa.types.is_decimal(tot_tbl.schema.field(0).type)
    exact_py = sum(p for p in prices if p is not None)
    assert tot_res.fetchall()[0][0] == exact_py

    # Verify Parquet round-trip for DECIMAL64 & DECIMAL128
    pq_path = tmp_path / "dec.parquet"
    wcon.sql(f"COPY (SELECT grp, price, big FROM sales WHERE price IS NOT NULL ORDER BY grp, price LIMIT 20) TO '{pq_path}' (FORMAT PARQUET)")
    rt_rows = wcon.sql(f"SELECT grp, price, big FROM read_parquet('{pq_path}') ORDER BY grp, price").fetchall()
    exp_rows = dcon.execute("SELECT grp, price, big FROM sales WHERE price IS NOT NULL ORDER BY grp, price LIMIT 20").fetchall()
    _assert_parity(exp_rows, rt_rows)
    wcon.close()
    dcon.close()


# ==============================================================================
# Section C: Zero-Disk Packed Kernel SHM FD & Python Replacement Scans
# ==============================================================================


def test_zero_disk_shm_arrow_and_replacement_scans(tmp_path: Path) -> None:
    db_dir = tmp_path / "shm_db"
    wcon = warpdb.connect(db_dir, backend=default_backend())

    # 1. PyArrow direct zero-disk register_arrow (with NULLs, Decimal, Timestamp, German strings > 12 bytes)
    t0 = dt.datetime(2026, 4, 1, 12, 0, 0)
    pa_tbl = pa.table({
        "k": pa.array([1, 2, 3, 4, 5], type=pa.int64()),
        "tag": pa.array(
            ["short", "very_long_german_string_01", None, "short", "very_long_german_string_01"],
            type=pa.string(),
        ),
        "amt": pa.array(
            [decimal.Decimal("10.25"), decimal.Decimal("20.50"), decimal.Decimal("30.00"), None, decimal.Decimal("5.25")],
            type=pa.decimal128(10, 2),
        ),
        "ts": pa.array([t0 + dt.timedelta(hours=i) for i in range(5)], type=pa.timestamp("us")),
    })
    wcon.register_arrow("mem_t", pa_tbl)

    # Zero table files written to db_dir!
    table_files = [p for p in db_dir.rglob("*") if p.is_file()]
    assert table_files == [], f"Expected 0 files on disk for SHM table, found {table_files}"

    res = wcon.sql(
        "SELECT tag, COUNT(*), SUM(amt), MAX(EXTRACT(HOUR FROM ts)) "
        "FROM mem_t WHERE tag IS NOT NULL GROUP BY tag ORDER BY tag"
    )
    assert res.fetchall() == [
        ("short", 2, decimal.Decimal("10.25"), 15),
        ("very_long_german_string_01", 2, decimal.Decimal("25.75"), 16),
    ]

    # 2. DuckDB-style Python replacement scan: Polars DataFrame, PyArrow Table, NumPy dict
    my_pl_df = pl.DataFrame({
        "id": [1, 2, 3, 4],
        "cat": ["alpha", "beta_long_category_name", "alpha", "gamma"],
        "v": [10.5, 20.0, 30.5, 40.0],
    })
    my_pa_ref = pa.table({"id": pa.array([1, 2, 3, 4], type=pa.int64()), "mult": pa.array([2, 3, 4, 5], type=pa.int64())})
    my_np_dict = {"x": np.array([10, 20, 30, 40], dtype=np.int64), "y": np.array([1.5, 2.5, 3.5, 4.5], dtype=np.float64)}

    r_pl = wcon.sql("SELECT cat, SUM(v) FROM my_pl_df GROUP BY cat ORDER BY cat").fetchall()
    assert r_pl == [("alpha", 41.0), ("beta_long_category_name", 20.0), ("gamma", 40.0)]

    r_join = wcon.sql(
        "SELECT a.cat, SUM(a.v * b.mult) FROM my_pl_df a JOIN my_pa_ref b ON a.id = b.id GROUP BY a.cat ORDER BY a.cat"
    ).fetchall()
    assert r_join == [("alpha", 143.0), ("beta_long_category_name", 60.0), ("gamma", 200.0)]

    r_np = wcon.sql("SELECT COUNT(*), SUM(x), SUM(y) FROM my_np_dict WHERE x >= 20").fetchall()
    assert r_np == [(3, 90, 10.5)]

    # 3. Module-level warpdb.sql(...) replacement scan
    r_mod = warpdb.sql("SELECT SUM(v) FROM my_pl_df WHERE cat = 'alpha'").fetchall()
    assert r_mod == [(41.0,)]

    # 4. Join between zero-disk SHM table and disk-backed .warpdb table
    disk_dim = pa.table({"k": pa.array([1, 2, 5], type=pa.int64()), "label": pa.array(["d1", "d2", "d5"])})
    wcon.register("disk_dim", disk_dim)
    r_mix = wcon.sql(
        "SELECT d.label, m.amt FROM mem_t m JOIN disk_dim d ON m.k = d.k ORDER BY d.label"
    ).fetchall()
    assert r_mix == [("d1", decimal.Decimal("10.25")), ("d2", decimal.Decimal("20.50")), ("d5", decimal.Decimal("5.25"))]

    # 5. Cache reuse across different SHM tables with identical schema + overwrite/DROP FD cleanup
    wcon.sql("SET jit_threshold = 0")
    t_a = pa.table({"a": pa.array(np.arange(100, dtype=np.int64)), "b": pa.array(np.arange(100, dtype=np.float64))})
    t_b = pa.table({"a": pa.array(np.arange(100, 200, dtype=np.int64)), "b": pa.array(np.ones(100, dtype=np.float64))})
    wcon.register_arrow("reuse_t", t_a)
    r1 = wcon.sql("SELECT SUM(a), SUM(b) FROM reuse_t WHERE a >= 50", use_cache=True)
    assert r1.stats.backend != "eval"
    assert r1.stats.cache_hit is False
    assert r1.fetchall() == [(sum(range(50, 100)), float(sum(range(50, 100))))]

    for rep in range(15):
        t_rep = pa.table({
            "a": pa.array(np.arange(rep, rep + 100, dtype=np.int64)),
            "b": pa.array(np.full(100, 2.0, dtype=np.float64)),
        })
        wcon.register_arrow("reuse_t", t_rep)
    wcon.register_arrow("reuse_t", t_b)
    r2 = wcon.sql("SELECT SUM(a), SUM(b) FROM reuse_t WHERE a >= 50", use_cache=True)
    assert r2.stats.backend != "eval"
    assert r2.fetchall() == [(sum(range(100, 200)), 100.0)]
    assert r2.stats.cache_hit is True
    assert r2.stats.compile_ms == 0.0

    wcon.sql("DROP TABLE reuse_t")
    with pytest.raises(Exception):
        wcon.sql("SELECT COUNT(*) FROM reuse_t")
    wcon.close()


# ==============================================================================
# Section D: Performance Hunt #1 (3A-3E) Correctness & FTLC --diff-opt UB Audit
# ==============================================================================


def test_perf_3a_scaled_i128_accumulation(tmp_path: Path) -> None:
    rng = np.random.default_rng(601)
    n = 25_000
    price = np.round(rng.uniform(1.0, 9999.99, n), 2)
    disc = np.round(rng.integers(0, 11, n) / 100.0, 2)
    tax = np.round(rng.integers(0, 9, n) / 100.0, 2)
    flag = rng.integers(0, 4, n, dtype=np.int32)
    tbl = pa.table({
        "flag": pa.array(flag),
        "price": pa.array(price, type=pa.float64()),
        "disc": pa.array(disc, type=pa.float64()),
        "tax": pa.array(tax, type=pa.float64()),
    })
    wcon, dcon = _make_pair(tmp_path, {"t": tbl}, compress=True)
    meta = json.loads((Path(wcon.tables["t"].path) / "table.meta.json").read_text())
    encs = {c["name"]: c["phys_encoding"] for c in meta["columns"]}
    assert encs["price"] == "SCALED_I32"
    assert encs["disc"] == "SCALED_U8"
    assert encs["tax"] == "SCALED_U8"

    queries = [
        "SELECT SUM(price * (1 - disc)), SUM(price * (1 - disc) * (1 + tax)), AVG(price), AVG(disc) FROM t",
        "SELECT flag, SUM(price * (1 - disc)), SUM(CASE WHEN flag = 1 THEN price * (1 - disc) ELSE 0.0 END), AVG(price) "
        "FROM t GROUP BY flag ORDER BY flag",
    ]
    for sql in queries:
        _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall(), tol=1e-9)
    wcon.close()
    dcon.close()


def test_perf_3b_swar_u8_u16_exhaustive_boundaries(tmp_path: Path) -> None:
    # Include EVERY u8 boundary (0, 1, 126, 127, 128, 129, 254, 255) and u16 boundary (0, 1, 32766..32769, 65534, 65535)
    # plus non-multiple-of-8 tail (n = 1003)!
    n = 1003
    u8_vals = np.array([i % 256 for i in range(n)], dtype=np.int64)
    u16_special = [0, 1, 2, 127, 128, 255, 256, 32766, 32767, 32768, 32769, 65533, 65534, 65535]
    u16_vals = np.array(
        [u16_special[i] if i < len(u16_special) else ((i * 73) % 65536) for i in range(n)],
        dtype=np.int64,
    )
    sc8_vals = np.array([(i % 101) / 100.0 for i in range(n)], dtype=np.float64)
    dict_vals = [f"d{i % 12}" for i in range(n)]
    payload = np.arange(1, n + 1, dtype=np.float64)

    tbl = pa.table({
        "f8": pa.array(1000 + u8_vals),
        "f16": pa.array(-10000 + u16_vals),
        "sc8": pa.array(sc8_vals, type=pa.float64()),
        "dc8": pa.array(dict_vals, type=pa.string()),
        "pay": pa.array(payload, type=pa.float64()),
    })
    wcon, dcon = _make_pair(tmp_path, {"sw": tbl}, compress=True)
    meta = json.loads((Path(wcon.tables["sw"].path) / "table.meta.json").read_text())
    encs = {c["name"]: c["phys_encoding"] for c in meta["columns"]}
    assert encs["f8"] == "FOR_U8"
    assert encs["f16"] == "FOR_U16"
    assert encs["sc8"] == "SCALED_U8"
    assert encs["dc8"] == "DICT_U8"

    boundary_queries = [
        # u8 boundaries across 0, 1, 126, 127, 128, 129, 254, 255
        "SELECT COUNT(*), SUM(pay) FROM sw WHERE f8 >= 1001 AND f8 <= 1126 AND sc8 >= 0.05 AND sc8 <= 0.70",
        "SELECT COUNT(*), SUM(pay) FROM sw WHERE f8 >= 1127 AND f8 <= 1128 AND f16 >= -10000 AND f16 <= 22767",
        "SELECT COUNT(*), SUM(pay) FROM sw WHERE f8 >= 1128 AND f8 <= 1254 AND f16 >= 22768 AND f16 <= 55534",
        "SELECT COUNT(*), SUM(pay) FROM sw WHERE f8 >= 1129 AND f8 <= 1255 AND f16 >= 22769 AND f16 <= 55535",
        "SELECT COUNT(*), SUM(pay) FROM sw WHERE f8 = 1000 AND f16 = -10000 AND dc8 = 'd0'",
        "SELECT COUNT(*), SUM(pay) FROM sw WHERE f8 = 1127 AND sc8 <= 0.50 AND f16 >= 0",
        "SELECT COUNT(*), SUM(pay) FROM sw WHERE f8 = 1128 AND f16 = 22768 AND sc8 >= 0.00",
        "SELECT COUNT(*), SUM(pay) FROM sw WHERE f8 = 1255 AND f16 = 55535 AND sc8 <= 1.00",
        # Contradiction (lo > hi) & tautology
        "SELECT COUNT(*), SUM(pay) FROM sw WHERE f8 >= 1200 AND f8 <= 1050 AND sc8 >= 0.10",
        "SELECT COUNT(*), SUM(pay) FROM sw WHERE f8 >= 1000 AND f8 <= 1255 AND f16 >= -10000 AND f16 <= 55535",
        # Combined SWAR + residual predicate (pay > 500) + GROUP BY
        "SELECT dc8, COUNT(*), SUM(pay) FROM sw "
        "WHERE f8 >= 1010 AND f8 <= 1240 AND f16 >= -9000 AND f16 <= 50000 AND pay > 500.0 "
        "GROUP BY dc8 ORDER BY dc8",
    ]
    for sql in boundary_queries:
        res = wcon.sql(sql)
        assert res.stats.backend != "eval", f"Expected compiled SWAR execution for {sql}"
        _assert_parity(dcon.execute(sql).fetchall(), res.fetchall(), tol=1e-9)
    wcon.close()
    dcon.close()


def test_perf_3c_late_build_bushy_join_inversion(tmp_path: Path) -> None:
    rng = np.random.default_rng(602)
    n_big = 520_000
    n_fact = 1_200_000
    n_dim = 10_000

    # Big unfiltered right table with span > 2M (non-perfect-hash) AND duplicate keys (N:M join!)
    big_k = np.arange(1, n_big + 1, dtype=np.int64) * 10
    big_k[100:200] = big_k[0:100]  # introduce deliberate duplicates
    big_tbl = pa.table({
        "ok": pa.array(big_k),
        "yr": pa.array(1992 + ((big_k // 10) % 7), type=pa.int32()),
    })
    dim_tbl = pa.table({
        "dk": pa.array(np.arange(1, n_dim + 1, dtype=np.int64)),
        "tag": pa.array([f"cat_{i % 50}" for i in range(n_dim)], type=pa.string()),
    })
    fact_tbl = pa.table({
        "ok": pa.array(rng.integers(1, n_big + 1, n_fact, dtype=np.int64) * 10),
        "dk": pa.array(rng.integers(1, n_dim + 1, n_fact, dtype=np.int64)),
        "amt": pa.array(np.round(rng.uniform(1.0, 100.0, n_fact), 2), type=pa.float64()),
    })

    wcon = warpdb.connect(tmp_path / "db", backend=default_backend())
    dcon = duckdb.connect(":memory:")
    for name, tbl in [("big_orders", big_tbl), ("dim", dim_tbl), ("fact", fact_tbl)]:
        wcon.register_arrow(name, tbl)
        dcon.register(f"_pa_{name}", tbl)
        dcon.execute(f"CREATE TABLE {name} AS SELECT * FROM _pa_{name}")

    sql = (
        "SELECT b.yr, COUNT(*), SUM(f.amt) "
        "FROM fact f, dim d, big_orders b "
        "WHERE f.dk = d.dk AND f.ok = b.ok AND d.tag = 'cat_7' "
        "GROUP BY b.yr ORDER BY b.yr"
    )
    plan_txt = wcon.sql("EXPLAIN " + sql).fetchall()[0][0]
    assert "LATE-BUILD INVERTED HASH JOIN" in plan_txt, plan_txt
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall(), tol=1e-7)

    # Also test unaggregated scan + post_join_filter with late-build inversion
    sql_scan = (
        "SELECT f.ok, b.yr, f.amt "
        "FROM fact f, dim d, big_orders b "
        "WHERE f.dk = d.dk AND f.ok = b.ok AND d.tag = 'cat_7' AND f.amt > 99.5 "
        "ORDER BY f.ok, b.yr, f.amt LIMIT 50"
    )
    _assert_parity(dcon.execute(sql_scan).fetchall(), wcon.sql(sql_scan).fetchall(), tol=1e-7)
    wcon.close()
    dcon.close()


def test_perf_3d_3e_str_lz4_parallel_decode_and_adversarial_like(tmp_path: Path) -> None:
    # 150K rows = 3 RGs, including:
    # - row-boundary crossing ("...spec" followed immediately by "ial..." in next row)
    # - Mycroft borrow edge cases ("ab", "aa", "ac")
    # - strings > 255 bytes (forces uint32 offs path in STR_LZ4 alongside u8 lengths path)
    # - 6 concurrent LIKEs on the same column (tests 4-slot LikeCache + direct fallback)
    n = 140_000
    short_strs = []
    long_strs = []
    lz_pad = "_lz4_repeat_chunk_0123456789abcdef" * 3
    for i in range(n):
        if i % 1000 == 0:
            short_strs.append(f"prefix_{i}_spec")
        elif i % 1000 == 1:
            short_strs.append(f"ial_next_row_{i}_requests")
        elif i % 500 == 17:
            short_strs.append(f"order_{i}_special_middle_requests_end{lz_pad}")
        elif i % 250 == 9:
            short_strs.append(f"ab_ac_aa_special_{i}_note{lz_pad}")
        else:
            short_strs.append(f"plain_comment_number_{i}_regular_text_value{lz_pad}")
        if i == 500:
            long_strs.append("LONG_" + ("x" * 300) + f"_tail_{i}")
        else:
            long_strs.append(f"addr_{i:06d}_street_avenue_city_{i % 997}{lz_pad}")

    tbl = pa.table({
        "k": pa.array(np.arange(n, dtype=np.int64)),
        "score": pa.array(((np.arange(n, dtype=np.int64) * 37) % 100000), type=pa.int64()),
        "c_short": pa.array(short_strs, type=pa.string()),
        "c_long": pa.array(long_strs, type=pa.string()),
    })
    wcon, dcon = _make_pair(tmp_path, {"s": tbl}, compress=True)
    meta = json.loads((Path(wcon.tables["s"].path) / "table.meta.json").read_text())
    encs = {c["name"]: c["phys_encoding"] for c in meta["columns"]}
    assert encs["c_short"] == "STR_LZ4"
    assert encs["c_long"] == "STR_LZ4"

    queries = [
        # Row-boundary crossing MUST NOT false-match 'special' across row k / k+1
        "SELECT COUNT(*), SUM(k) FROM s WHERE c_short LIKE '%special%'",
        "SELECT COUNT(*), SUM(k) FROM s WHERE c_short LIKE '%special%requests%'",
        "SELECT COUNT(*), SUM(k) FROM s WHERE c_short NOT LIKE '%special%requests%'",
        # 2-byte SWAR exactness
        "SELECT COUNT(*) FROM s WHERE c_short LIKE '%ab%' AND c_short LIKE '%ac%'",
        # 6 simultaneous LIKEs on the same STR_LZ4 column (exceeds 4-slot LikeCache -> direct fallback)
        "SELECT COUNT(*) FROM s WHERE c_short LIKE '%order%' AND c_short LIKE '%special%' "
        "AND c_short LIKE '%middle%' AND c_short LIKE '%requests%' AND c_short LIKE '%end%' AND c_short LIKE '%_17_%'",
        # 3D: Parallel partial-prefix lazy STR_LZ4 output decode across all 3 RGs (both u8 and u32 length encodings!)
        "SELECT k, score, c_short, c_long FROM s ORDER BY score DESC, k ASC LIMIT 40",
        "SELECT k, c_long FROM s WHERE k = 500 OR k = 139999 ORDER BY k LIMIT 10",
    ]
    for sql in queries:
        res = wcon.sql(sql)
        assert res.stats.backend != "eval", f"Expected compiled execution for {sql}"
        _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())
    wcon.close()
    dcon.close()


@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary not installed")
def test_m6a_ftlc_diff_opt_ub_audit(tmp_path: Path) -> None:
    """Verify 0 UB across M6a generated code paths via `ftlc --diff-opt` (-O0 vs -O3)."""
    rng = np.random.default_rng(603)
    n = 4096
    t0 = dt.datetime(2026, 5, 1, 0, 0, 0)
    tbl = pa.table({
        "f8": pa.array(rng.integers(0, 256, n, dtype=np.int64)),
        "f16": pa.array(rng.integers(0, 65536, n, dtype=np.int64)),
        "sc8": pa.array(rng.integers(0, 100, n) / 100.0, type=pa.float64()),
        "price": pa.array(np.round(rng.uniform(1.0, 500.0, n), 2), type=pa.float64()),
        "dec": pa.array([decimal.Decimal(f"{i % 99}.{i % 100:02d}") for i in range(n)], type=pa.decimal128(10, 2)),
        "ts": pa.array([t0 + dt.timedelta(minutes=i) for i in range(n)], type=pa.timestamp("us")),
        "txt": pa.array([f"row_{i}_special_val_{i % 7}_requests" if i % 11 == 0 else f"plain_row_{i}_data_xyz" for i in range(n)], type=pa.string()),
    })
    wcon = warpdb.connect(tmp_path / "db", backend=default_backend())
    wcon.register("ub", tbl, compress=True)
    # Audit SWAR + __int128 scaled agg + DECIMAL128 + TIMESTAMP + wild-copy STR_LZ4 + SWAR memmem!
    for idx, sql in enumerate([
        "SELECT COUNT(*), SUM(price * (1 - sc8)), SUM(dec) FROM ub WHERE f8 >= 10 AND f8 <= 200 AND f16 >= 1000 AND f16 <= 50000 AND sc8 <= 0.50",
        "SELECT COUNT(*), MAX(EXTRACT(HOUR FROM ts)) FROM ub WHERE txt LIKE '%special%requests%' AND ts >= TIMESTAMP '2026-05-01 01:00:00'",
    ]):
        cpp = wcon.generate_cpp(sql, bake_table_paths=True)
        src_p = tmp_path / f"m6a_ub_{idx}.cpp"
        src_p.write_text(cpp, encoding="utf-8")
        ok, msg = verify_ftlc_diff_opt(src_p, ["--quiet"])
        assert ok is True, f"ftlc --diff-opt failed: {msg}"
    wcon.close()
