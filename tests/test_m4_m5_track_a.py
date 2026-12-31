"""Milestone 4 + Milestone 5 (v0.4.0 Track A Complete) Verification Suite.

Covers:
  - .warpdb v3 Direct-on-Compressed storage (CONSTANT, DICT_U8/U16, FOR_U8/U16/U32,
    SCALED_U8/I16/I32, pure-C++23 STR_LZ4, is_sorted certification) and v2 backward compat.
  - Direct-on-compressed constant-folded predicates, IEEE-754 boundary parity, and late mat.
  - Single-binary multi-stage in-RAM fusion (num_compiles == 1, temp_dirs_used == 0)
    across CTEs, multi-ref CTEs, derived tables, scalar subqueries, correlated scalar aggs,
    IN / NOT IN, persistent --serve workers, and standalone static binary export.
  - Four algebraic optimizer upgrades: OR-disjunction pushdown, equivalence-class transitive
    closure, certified sorted streaming GROUP BY, and fused probe-first witness SEMI/ANTI.
  - FTLC-native PRFM prefetching, ftlc --diff-opt UB verification, and ftlc --facts audit.
"""

from __future__ import annotations

import json
import math
import subprocess
import sys
from pathlib import Path
from typing import Any, List, Tuple

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import warpdb
from conftest import default_backend, has_ftlc
from warpdb.compiler import verify_ftlc_diff_opt
from warpdb.storage import open_table, write_arrow_table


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
                elif isinstance(v, (int, float)):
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
            elif isinstance(a, (int, float)) or hasattr(a, "__float__"):
                fa, fb = float(a), float(b)
                rel = abs(fa - fb) / max(1.0, abs(fa))
                assert rel <= tol, f"Row {i} col {j} numeric mismatch: {fa} vs {fb} (rel={rel:.3e})"
            else:
                assert str(a) == str(b), f"Row {i} col {j} str mismatch: {a!r} vs {b!r}"


def _make_pair(tmp_path: Path, tables: dict[str, pa.Table], *, compress: bool = True):
    wcon = warpdb.connect(tmp_path / "db", backend=default_backend())
    dcon = duckdb.connect(":memory:")
    for name, tbl in tables.items():
        wcon.register(name, tbl, compress=compress)
        dcon.register(f"_pa_{name}", tbl)
        dcon.execute(f"CREATE TABLE {name} AS SELECT * FROM _pa_{name}")
    return wcon, dcon


# ==============================================================================
# Section A: .warpdb v3 Direct-on-Compressed Storage & Direct Codegen (16 tests)
# ==============================================================================


def test_v3_encoding_constant(tmp_path: Path) -> None:
    n = 10_000
    tbl = pa.table({
        "k": pa.array(np.arange(n, dtype=np.int64)),
        "c_int": pa.array(np.full(n, 42, dtype=np.int64)),
        "c_flt": pa.array(np.full(n, 3.25, dtype=np.float64)),
        "c_str": pa.array(["FIXED"] * n, type=pa.string()),
    })
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    meta = json.loads((Path(wcon.tables["t"].path) / "table.meta.json").read_text())
    assert meta["version"] == 3
    encs = {c["name"]: c["phys_encoding"] for c in meta["columns"]}
    assert encs["c_int"] == "CONSTANT"
    assert encs["c_flt"] == "CONSTANT"
    assert encs["c_str"] == "CONSTANT"
    assert (Path(wcon.tables["t"].path) / "col_1.data.bin").stat().st_size <= 64

    for sql in [
        "SELECT COUNT(*), SUM(c_int), SUM(c_flt) FROM t WHERE c_int = 42 AND c_str = 'FIXED'",
        "SELECT COUNT(*) FROM t WHERE c_int != 42",
        "SELECT c_str, COUNT(*), AVG(c_flt) FROM t GROUP BY c_str",
    ]:
        _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    assert wcon.tables["t"].to_arrow().to_pydict()["c_int"][:5] == [42] * 5
    wcon.close(); dcon.close()


def test_v3_encoding_dict_u8_and_u16(tmp_path: Path) -> None:
    rng = np.random.default_rng(101)
    n = 40_000
    v8 = [f"cat_{i}" for i in range(12)]
    v16 = [f"sku_{i:04d}" for i in range(400)]
    tbl = pa.table({
        "c8": pa.array([v8[i] for i in rng.integers(0, len(v8), n)], type=pa.string()),
        "c16": pa.array([v16[i] for i in rng.integers(0, len(v16), n)], type=pa.string()),
        "v": pa.array(rng.integers(1, 50, n, dtype=np.int64)),
    })
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    meta = json.loads((Path(wcon.tables["t"].path) / "table.meta.json").read_text())
    encs = {c["name"]: c["phys_encoding"] for c in meta["columns"]}
    assert encs["c8"] == "DICT_U8"
    assert encs["c16"] == "DICT_U16"
    assert (Path(wcon.tables["t"].path) / "col_0.data.bin").stat().st_size == n
    assert (Path(wcon.tables["t"].path) / "col_1.data.bin").stat().st_size == n * 2

    for sql in [
        "SELECT c8, COUNT(*), SUM(v) FROM t WHERE c16 LIKE 'sku_00%' GROUP BY c8 ORDER BY c8",
        "SELECT COUNT(*) FROM t WHERE c8 IN ('cat_1', 'cat_5') AND c16 = 'sku_0123'",
    ]:
        _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_v3_encoding_for_u8_u16_u32(tmp_path: Path) -> None:
    rng = np.random.default_rng(102)
    n = 50_000
    tbl = pa.table({
        "f8": pa.array(10_000_000_000 + rng.integers(0, 200, n, dtype=np.int64)),
        "f16": pa.array(-50_000 + rng.integers(0, 40_000, n, dtype=np.int64)),
        "f32": pa.array(rng.integers(1, 5_000_000, n, dtype=np.int64)),
        "d16": pa.array(rng.integers(8000, 10500, n, dtype=np.int32), type=pa.date32()),
    })
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    meta = json.loads((Path(wcon.tables["t"].path) / "table.meta.json").read_text())
    encs = {c["name"]: c["phys_encoding"] for c in meta["columns"]}
    assert encs["f8"] == "FOR_U8"
    assert encs["f16"] == "FOR_U16"
    assert encs["f32"] == "FOR_U32"
    assert encs["d16"] == "FOR_U16"

    sql = (
        "SELECT COUNT(*), SUM(f8), SUM(f16), MIN(f32), MAX(f32) "
        "FROM t WHERE f8 >= 10000000050 AND f16 < -25000 AND d16 >= DATE '1994-01-01'"
    )
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    assert wcon.tables["t"].to_arrow().to_pydict()["f8"][:10] == tbl.to_pydict()["f8"][:10]
    wcon.close(); dcon.close()


def test_v3_encoding_scaled_u8_i16_i32(tmp_path: Path) -> None:
    rng = np.random.default_rng(103)
    n = 60_000
    disc = np.round(rng.integers(0, 11, n) * 0.01, 2).astype(np.float64)
    delta = np.round(rng.integers(-5000, 5000, n) * 0.01, 2).astype(np.float64)
    price = np.round(rng.integers(90_000, 9_999_999, n) * 0.01, 2).astype(np.float64)
    tbl = pa.table({"disc": disc, "delta": delta, "price": price})
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    meta = json.loads((Path(wcon.tables["t"].path) / "table.meta.json").read_text())
    encs = {c["name"]: c["phys_encoding"] for c in meta["columns"]}
    assert encs["disc"] == "SCALED_U8"
    assert encs["delta"] == "SCALED_I16"
    assert encs["price"] == "SCALED_I32"

    # Exact TPC-H Q06 decimal and IEEE-754 double boundary parity!
    for sql in [
        "SELECT COUNT(*), SUM(price * disc) FROM t WHERE disc BETWEEN 0.05 AND 0.07",
        "SELECT COUNT(*), SUM(price * disc) FROM t WHERE disc BETWEEN CAST(0.06 AS DOUBLE) - CAST(0.01 AS DOUBLE) AND CAST(0.06 AS DOUBLE) + CAST(0.01 AS DOUBLE)",
        "SELECT COUNT(*), SUM(delta) FROM t WHERE delta >= -12.34 AND delta <= 12.34 AND price > 50000.00",
    ]:
        _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall(), tol=1e-9)

    rt = wcon.tables["t"].to_arrow().to_pydict()
    assert np.max(np.abs(np.array(rt["disc"]) - disc)) <= 1e-12
    assert np.max(np.abs(np.array(rt["price"]) - price)) <= 1e-12
    wcon.close(); dcon.close()


def test_v3_lossy_floats_stay_raw(tmp_path: Path) -> None:
    n = 5_000
    x = np.sin(np.linspace(0.1, 100.0, n)).astype(np.float64)
    big = (1e15 + np.arange(n, dtype=np.float64) * 0.123456789).astype(np.float64)
    tbl = pa.table({"x": x, "big": big})
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    meta = json.loads((Path(wcon.tables["t"].path) / "table.meta.json").read_text())
    encs = {c["name"]: c["phys_encoding"] for c in meta["columns"]}
    assert encs["x"] == "RAW"
    assert encs["big"] == "RAW"
    sql = "SELECT SUM(x), SUM(big - 1000000000000000.0) FROM t WHERE x > 0.25"
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall(), tol=1e-9)
    wcon.close(); dcon.close()


def test_v3_str_lz4_encoding_streaming_and_build(tmp_path: Path) -> None:
    rng = np.random.default_rng(104)
    n = 80_000
    prefixes = ["alpha_special_comment_", "beta_regular_comment_", "gamma_customer_complaint_", "delta_note_"]
    # Long repetitive strings where LZ4 beats FSST by >1.35x -> auto STR_LZ4!
    pad_lz4 = "_lz4_repetitive_block_segment_0123456789" * 3
    comments = [f"{prefixes[i % 4]}order_{i % 15000:05d}_details_verified{pad_lz4}" for i in range(n)]
    keys = rng.integers(0, 500, n, dtype=np.int64)
    vals = np.round(rng.uniform(1.0, 100.0, n), 2)
    dim_tbl = pa.table({
        "k": pa.array(np.arange(500, dtype=np.int64)),
        "tag": pa.array([f"tag_long_descriptor_{i:04d}_v3" for i in range(500)], type=pa.string()),
    })
    fact_tbl = pa.table({
        "k": pa.array(keys),
        "comment": pa.array(comments, type=pa.string()),
        "val": pa.array(vals),
    })
    wcon, dcon = _make_pair(tmp_path, {"fact": fact_tbl, "dim": dim_tbl})
    meta = json.loads((Path(wcon.tables["fact"].path) / "table.meta.json").read_text())
    encs = {c["name"]: c["phys_encoding"] for c in meta["columns"]}
    assert encs["comment"] == "STR_LZ4"
    raw_est = sum(len(s) + 16 for s in comments)
    lz4_sz = (Path(wcon.tables["fact"].path) / "col_1.data.bin").stat().st_size
    assert raw_est / lz4_sz >= 2.0

    # Streaming probe path (non-escaping comment)
    sql_stream = "SELECT COUNT(*), SUM(val) FROM fact WHERE comment LIKE '%customer%complaint%'"
    _assert_parity(dcon.execute(sql_stream).fetchall(), wcon.sql(sql_stream).fetchall())

    # Escaping / materialized path (comment in SELECT + ORDER BY + JOIN)
    sql_esc = (
        "SELECT f.k, f.comment, d.tag "
        "FROM fact f INNER JOIN dim d ON f.k = d.k "
        "WHERE f.comment LIKE 'gamma_%00010%' "
        "ORDER BY f.k ASC, f.comment ASC LIMIT 10"
    )
    _assert_parity(dcon.execute(sql_esc).fetchall(), wcon.sql(sql_esc).fetchall())
    # Verify Arrow round-trip of STR_LZ4
    rt_comments = wcon.tables["fact"].to_arrow().column("comment").to_pylist()
    assert rt_comments[:20] == comments[:20]
    assert rt_comments[-20:] == comments[-20:]
    wcon.close(); dcon.close()


def test_v3_str_lz4_with_nulls(tmp_path: Path) -> None:
    n = 70_000
    pad_lz4 = "_lz4_repetitive_block_segment_0123456789" * 3
    vals = [None if (i % 7 == 0) else f"long_nullable_comment_record_{i % 10000:05d}_payload{pad_lz4}" for i in range(n)]
    tbl = pa.table({
        "id": pa.array(np.arange(n, dtype=np.int64)),
        "note": pa.array(vals, type=pa.string()),
    })
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    meta = json.loads((Path(wcon.tables["t"].path) / "table.meta.json").read_text())
    assert meta["columns"][1]["phys_encoding"] == "STR_LZ4"
    for sql in [
        "SELECT COUNT(*), COUNT(note) FROM t",
        "SELECT COUNT(*) FROM t WHERE note IS NULL",
        "SELECT COUNT(*) FROM t WHERE note LIKE '%00123%'",
    ]:
        _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_v3_nullable_compressed_numeric_cols(tmp_path: Path) -> None:
    n = 10_000
    f8 = [None if i % 9 == 0 else (1000 + (i % 100)) for i in range(n)]
    sc = [None if i % 11 == 0 else round((i % 20) * 0.05, 2) for i in range(n)]
    ct = [None if i % 5 == 0 else 77 for i in range(n)]
    tbl = pa.table({
        "f8": pa.array(f8, type=pa.int64()),
        "sc": pa.array(sc, type=pa.float64()),
        "ct": pa.array(ct, type=pa.int64()),
    })
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    for sql in [
        "SELECT COUNT(*), COUNT(f8), SUM(f8), AVG(sc), MIN(ct), MAX(ct) FROM t",
        "SELECT COUNT(*) FROM t WHERE f8 >= 1050 AND sc <= 0.50",
        "SELECT COUNT(*) FROM t WHERE f8 IS NULL OR sc IS NULL",
    ]:
        _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_v3_v2_backward_compatibility(tmp_path: Path) -> None:
    t_v2 = pa.table({"k": np.arange(1000, dtype=np.int64), "v2": np.arange(1000, dtype=np.float64) * 0.5})
    t_v3 = pa.table({"k": np.arange(1000, dtype=np.int64), "v3": np.round(np.arange(1000) * 0.01, 2)})
    wcon = warpdb.connect(tmp_path / "db", backend=default_backend())
    dcon = duckdb.connect(":memory:")
    wcon.register("tv2", t_v2, compress=False)
    wcon.register("tv3", t_v3, compress=True)
    dcon.register("_v2", t_v2); dcon.execute("CREATE TABLE tv2 AS SELECT * FROM _v2")
    dcon.register("_v3", t_v3); dcon.execute("CREATE TABLE tv3 AS SELECT * FROM _v3")

    m2 = json.loads((Path(wcon.tables["tv2"].path) / "table.meta.json").read_text())
    m3 = json.loads((Path(wcon.tables["tv3"].path) / "table.meta.json").read_text())
    assert m2["version"] == 2
    assert all(c.get("phys_encoding", "RAW") == "RAW" for c in m2["columns"])
    assert m3["version"] == 3
    sql = "SELECT COUNT(*), SUM(a.v2 + b.v3) FROM tv2 a INNER JOIN tv3 b ON a.k = b.k WHERE b.v3 >= 2.50"
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_v3_compressed_constant_fold_all_ops(tmp_path: Path) -> None:
    tbl = pa.table({
        "a": pa.array(np.arange(100, 300, dtype=np.int64)),
        "b": pa.array(np.round(np.arange(0, 200) * 0.01, 2)),
    })
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    wcon.sql("SET jit_threshold = 0")
    for sql in [
        "SELECT COUNT(*) FROM t WHERE a = 150",
        "SELECT COUNT(*) FROM t WHERE a = 50",
        "SELECT COUNT(*) FROM t WHERE a = 500",
        "SELECT COUNT(*) FROM t WHERE a != 150",
        "SELECT COUNT(*) FROM t WHERE a < 100",
        "SELECT COUNT(*) FROM t WHERE a <= 100",
        "SELECT COUNT(*) FROM t WHERE a > 299",
        "SELECT COUNT(*) FROM t WHERE a >= 299",
        "SELECT COUNT(*) FROM t WHERE b = 0.55",
        "SELECT COUNT(*) FROM t WHERE b = 0.555",
        "SELECT COUNT(*) FROM t WHERE b <= 0.555",
        "SELECT COUNT(*) FROM t WHERE b < 0.555",
        "SELECT COUNT(*) FROM t WHERE b >= 0.555",
        "SELECT COUNT(*) FROM t WHERE b > 0.555",
        "SELECT COUNT(*) FROM t WHERE b BETWEEN 0.10 AND 1.90",
    ]:
        res = wcon.sql(sql)
        assert res.stats.backend != "eval", f"Expected compiled constant-fold for {sql}"
        _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_v3_compressed_zone_maps_still_prune(tmp_path: Path) -> None:
    n = 200_000
    tbl = pa.table({
        "k": pa.array(np.arange(n, dtype=np.int64)),
        "d": pa.array(np.arange(n, dtype=np.int32) // 100 + 8000, type=pa.date32()),
        "p": pa.array(np.round((np.arange(n) // 1000) * 0.5, 2)),
    })
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    res = wcon.sql("SELECT COUNT(*), SUM(p) FROM t WHERE k >= 180000")
    assert res.stats.row_groups_total == 4
    assert res.stats.row_groups_pruned >= 2
    _assert_parity(dcon.execute("SELECT COUNT(*), SUM(p) FROM t WHERE k >= 180000").fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_v3_late_materialization_multi_predicate(tmp_path: Path) -> None:
    rng = np.random.default_rng(105)
    n = 100_000
    tbl = pa.table({
        "a": pa.array(rng.integers(1, 50, n, dtype=np.int64)),
        "b": pa.array(rng.integers(1, 50, n, dtype=np.int64)),
        "c": pa.array(np.round(rng.integers(0, 11, n) * 0.01, 2)),
        "p": pa.array(np.round(rng.integers(100, 10000, n) * 0.01, 2)),
    })
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    for sql in [
        "SELECT SUM(p * c), COUNT(*) FROM t WHERE a >= 10 AND a <= 15 AND b = 7 AND c BETWEEN 0.02 AND 0.05",
        "SELECT SUM(p) FROM t WHERE a = 999 AND b = 999 AND c = 0.01",
    ]:
        _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_v3_is_sorted_certification_positive_and_negative(tmp_path: Path) -> None:
    n = 140_000
    sorted_k = np.repeat(np.arange(n // 2, dtype=np.int64), 2)
    unsorted_k = sorted_k.copy()
    unsorted_k[100_000] = 0
    null_sorted = [None if i == 5 else int(i) for i in range(n)]
    tbl = pa.table({
        "sk": pa.array(sorted_k),
        "uk": pa.array(unsorted_k),
        "nk": pa.array(null_sorted, type=pa.int64()),
    })
    wcon, _ = _make_pair(tmp_path, {"t": tbl})
    meta = json.loads((Path(wcon.tables["t"].path) / "table.meta.json").read_text())
    smap = {c["name"]: c.get("is_sorted", False) for c in meta["columns"]}
    assert smap["sk"] is True
    assert smap["uk"] is False
    assert smap["nk"] is False
    wcon.close()


def test_v3_compressed_join_keys_and_group_keys(tmp_path: Path) -> None:
    rng = np.random.default_rng(106)
    n = 50_000
    dim = pa.table({
        "dk": pa.array(np.arange(1000, 1500, dtype=np.int64)),
        "grp": pa.array([f"g{i % 10}" for i in range(500)], type=pa.string()),
    })
    fact = pa.table({
        "dk": pa.array(rng.integers(1000, 1500, n, dtype=np.int64)),
        "rate": pa.array(np.round(rng.integers(1, 6, n) * 0.05, 2)),
        "amt": pa.array(np.round(rng.integers(10, 5000, n) * 0.01, 2)),
    })
    wcon, dcon = _make_pair(tmp_path, {"dim": dim, "fact": fact})
    sql = (
        "SELECT d.grp, f.rate, COUNT(*) AS n, SUM(f.amt) AS s "
        "FROM fact f INNER JOIN dim d ON f.dk = d.dk "
        "GROUP BY d.grp, f.rate ORDER BY d.grp, f.rate"
    )
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_v3_parquet_csv_native_ingest_writes_v3(tmp_path: Path) -> None:
    import pyarrow.parquet as pq
    n = 5_000
    tbl = pa.table({
        "k": pa.array(np.arange(n, dtype=np.int64)),
        "p": pa.array(np.round((np.arange(n) % 200) * 0.05, 2)),
        "tag": pa.array([f"t{i % 5}" for i in range(n)], type=pa.string()),
    })
    pq_path = tmp_path / "sample.parquet"
    pq.write_table(tbl, pq_path)

    wcon = warpdb.connect(tmp_path / "db", backend=default_backend())
    dcon = duckdb.connect(":memory:")
    dcon.register("_t", tbl); dcon.execute("CREATE TABLE t AS SELECT * FROM _t")
    sql = f"SELECT tag, COUNT(*), SUM(p) FROM '{pq_path}' WHERE k >= 1000 GROUP BY tag ORDER BY tag"
    res = wcon.sql(sql)
    _assert_parity(dcon.execute("SELECT tag, COUNT(*), SUM(p) FROM t WHERE k >= 1000 GROUP BY tag ORDER BY tag").fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_v3_float32_and_bool_compressed(tmp_path: Path) -> None:
    n = 10_000
    tbl = pa.table({
        "b_const": pa.array(np.ones(n, dtype=bool)),
        "b_mix": pa.array((np.arange(n) % 3 == 0), type=pa.bool_()),
        "f32": pa.array((np.arange(n) % 50).astype(np.float32) * np.float32(0.25)),
    })
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    sql = "SELECT b_mix, COUNT(*), SUM(f32) FROM t WHERE b_const = true AND f32 >= 2.0 GROUP BY b_mix ORDER BY b_mix"
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall(), tol=1e-5)
    wcon.close(); dcon.close()


# ==============================================================================
# Section B: Single-Binary Multi-Stage In-RAM Fusion (12 tests)
# ==============================================================================


def test_fused_single_cte(tmp_path: Path) -> None:
    tbl = pa.table({"k": np.arange(5000, dtype=np.int64) % 50, "v": np.arange(5000, dtype=np.float64)})
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    sql = "WITH agg AS (SELECT k, SUM(v) AS sv FROM t GROUP BY k) SELECT COUNT(*), SUM(sv) FROM agg WHERE sv > 100000"
    res = wcon.sql(sql)
    assert res.stats.num_stages == 2
    assert res.stats.num_compiles == 1
    assert res.stats.temp_dirs_used == 0
    _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_fused_multi_ref_cte_q15_pattern(tmp_path: Path) -> None:
    sup = pa.table({"sk": np.arange(100, dtype=np.int64), "sname": [f"S{i}" for i in range(100)]})
    li = pa.table({"sk": np.arange(20_000, dtype=np.int64) % 100, "rev": np.round((np.arange(20_000) % 73) * 1.25, 2)})
    wcon, dcon = _make_pair(tmp_path, {"sup": sup, "li": li})
    sql = (
        "WITH revenue (supplier_no, total_revenue) AS ("
        "  SELECT sk, SUM(rev) FROM li GROUP BY sk"
        ") "
        "SELECT s.sk, s.sname, r.total_revenue "
        "FROM sup s, revenue r "
        "WHERE s.sk = r.supplier_no AND r.total_revenue = (SELECT MAX(total_revenue) FROM revenue) "
        "ORDER BY s.sk"
    )
    res = wcon.sql(sql)
    assert res.stats.num_stages == 3
    assert res.stats.num_compiles == 1
    assert res.stats.temp_dirs_used == 0
    _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_fused_chained_ctes_3_levels(tmp_path: Path) -> None:
    tbl = pa.table({"g": np.arange(4000, dtype=np.int64) % 40, "v": np.arange(4000, dtype=np.float64)})
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    sql = (
        "WITH a AS (SELECT g, SUM(v) AS s1 FROM t GROUP BY g), "
        "b AS (SELECT g % 5 AS bkt, SUM(s1) AS s2 FROM a GROUP BY g % 5), "
        "c AS (SELECT bkt, s2 * 2.0 AS s3 FROM b WHERE s2 > 0) "
        "SELECT bkt, s3 FROM c ORDER BY bkt"
    )
    res = wcon.sql(sql)
    assert res.stats.num_stages == 4
    assert res.stats.num_compiles == 1
    assert res.stats.temp_dirs_used == 0
    _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_fused_derived_table_grouped_with_col_aliases(tmp_path: Path) -> None:
    cust = pa.table({"ck": np.arange(1, 501, dtype=np.int64)})
    ords = pa.table({"ok": np.arange(1, 2001, dtype=np.int64), "ck": (np.arange(2000, dtype=np.int64) % 400) + 1})
    wcon, dcon = _make_pair(tmp_path, {"cust": cust, "ords": ords})
    sql = (
        "SELECT c_count, COUNT(*) AS custdist FROM ("
        "  SELECT c.ck, COUNT(o.ok) FROM cust c LEFT OUTER JOIN ords o ON c.ck = o.ck GROUP BY c.ck"
        ") AS c_orders (c_custkey, c_count) "
        "GROUP BY c_count ORDER BY custdist DESC, c_count DESC"
    )
    res = wcon.sql(sql)
    assert res.stats.num_stages == 2
    assert res.stats.num_compiles == 1
    assert res.stats.temp_dirs_used == 0
    _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_fused_scalar_subquery_in_having_and_where(tmp_path: Path) -> None:
    tbl = pa.table({"k": np.arange(5000, dtype=np.int64) % 50, "v": np.arange(5000, dtype=np.float64) * 0.1})
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    sql_having = (
        "SELECT k, SUM(v) AS sv FROM t GROUP BY k "
        "HAVING SUM(v) > (SELECT SUM(v) * 0.021 FROM t) ORDER BY sv DESC, k ASC"
    )
    r1 = wcon.sql(sql_having)
    assert r1.stats.num_stages == 2
    assert r1.stats.num_compiles == 1
    assert r1.stats.temp_dirs_used == 0
    _assert_parity(dcon.execute(sql_having).fetchall(), r1.fetchall())

    # Empty scalar subquery returns NULL -> WHERE v > NULL filters all rows
    sql_empty = "SELECT COUNT(*) FROM t WHERE v > (SELECT AVG(v) FROM t WHERE k < 0)"
    r2 = wcon.sql(sql_empty)
    assert r2.stats.num_compiles == 1 and r2.stats.temp_dirs_used == 0
    _assert_parity(dcon.execute(sql_empty).fetchall(), r2.fetchall())
    wcon.close(); dcon.close()


def test_fused_non_correlated_exists_and_not_exists(tmp_path: Path) -> None:
    t1 = pa.table({"k": np.arange(100, dtype=np.int64)})
    t2 = pa.table({"x": np.arange(10, dtype=np.int64)})
    wcon, dcon = _make_pair(tmp_path, {"t1": t1, "t2": t2})
    for sql in [
        "SELECT COUNT(*) FROM t1 WHERE EXISTS (SELECT x FROM t2 WHERE x = 5)",
        "SELECT COUNT(*) FROM t1 WHERE EXISTS (SELECT x FROM t2 WHERE x = 999)",
        "SELECT COUNT(*) FROM t1 WHERE NOT EXISTS (SELECT x FROM t2 WHERE x = 999)",
        "SELECT COUNT(*) FROM t1 WHERE NOT EXISTS (SELECT x FROM t2 WHERE x = 5)",
    ]:
        res = wcon.sql(sql)
        assert res.stats.num_stages == 2
        assert res.stats.num_compiles == 1
        assert res.stats.temp_dirs_used == 0
        _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_fused_correlated_scalar_agg_q02_q17_pattern(tmp_path: Path) -> None:
    part = pa.table({"pk": np.arange(1, 201, dtype=np.int64), "brand": [f"B{i % 5}" for i in range(200)]})
    li = pa.table({
        "pk": (np.arange(10_000, dtype=np.int64) % 200) + 1,
        "qty": ((np.arange(10_000, dtype=np.int64) * 17) % 50 + 1).astype(np.float64),
        "price": np.round(((np.arange(10_000) % 97) + 1) * 10.5, 2),
    })
    wcon, dcon = _make_pair(tmp_path, {"part": part, "li": li})
    sql = (
        "SELECT SUM(l.price) / 7.0 AS avg_yearly "
        "FROM li l, part p "
        "WHERE p.pk = l.pk AND p.brand = 'B2' "
        "AND l.qty < (SELECT 0.2 * AVG(qty) FROM li WHERE pk = p.pk)"
    )
    res = wcon.sql(sql)
    assert res.stats.num_stages == 2
    assert res.stats.num_compiles == 1
    assert res.stats.temp_dirs_used == 0
    _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_fused_in_and_not_in_non_null(tmp_path: Path) -> None:
    a = pa.table({"k": np.arange(10_000, dtype=np.int64) % 500, "v": np.arange(10_000, dtype=np.float64)})
    b = pa.table({"k": np.arange(500, dtype=np.int64), "flag": (np.arange(500, dtype=np.int64) % 4)})
    wcon, dcon = _make_pair(tmp_path, {"a": a, "b": b})
    for sql in [
        "SELECT COUNT(*), SUM(v) FROM a WHERE k IN (SELECT k FROM b WHERE flag = 1)",
        "SELECT COUNT(*), SUM(v) FROM a WHERE k NOT IN (SELECT k FROM b WHERE flag = 1)",
    ]:
        res = wcon.sql(sql)
        assert res.stats.num_stages == 2
        assert res.stats.num_compiles == 1
        assert res.stats.temp_dirs_used == 0
        _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_not_in_nullable_3vl_exact_fallback(tmp_path: Path) -> None:
    a = pa.table({"k": pa.array([1, 2, 3, None, 5], type=pa.int64())})
    b_with_null = pa.table({"k": pa.array([1, None, 2], type=pa.int64())})
    b_no_null = pa.table({"k": pa.array([1, 2], type=pa.int64())})
    wcon, dcon = _make_pair(tmp_path, {"a": a, "bn": b_with_null, "b": b_no_null})
    for sql in [
        "SELECT COUNT(*) FROM a WHERE k NOT IN (SELECT k FROM bn)",
        "SELECT COUNT(*) FROM a WHERE k NOT IN (SELECT k FROM b)",
        "SELECT COUNT(*) FROM a WHERE k NOT IN (SELECT k FROM b WHERE k < 0)",
    ]:
        _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_fused_nested_3_level_q20_pattern(tmp_path: Path) -> None:
    part = pa.table({"pk": np.arange(1, 101, dtype=np.int64), "pname": [f"forest_{i}" if i % 3 == 0 else f"plain_{i}" for i in range(100)]})
    ps = pa.table({
        "pk": (np.arange(500, dtype=np.int64) % 100) + 1,
        "sk": (np.arange(500, dtype=np.int64) % 25) + 1,
        "qty": (np.arange(500, dtype=np.int64) % 40) + 5,
    })
    li = pa.table({
        "pk": (np.arange(5000, dtype=np.int64) % 100) + 1,
        "sk": (np.arange(5000, dtype=np.int64) % 25) + 1,
        "lqty": ((np.arange(5000, dtype=np.int64) % 10) + 1).astype(np.float64),
    })
    sup = pa.table({"sk": np.arange(1, 26, dtype=np.int64), "sname": [f"SUP_{i:02d}" for i in range(1, 26)]})
    wcon, dcon = _make_pair(tmp_path, {"part": part, "ps": ps, "li": li, "sup": sup})
    sql = (
        "SELECT s.sname FROM sup s WHERE s.sk IN ("
        "  SELECT ps.sk FROM ps WHERE ps.pk IN (SELECT p.pk FROM part p WHERE p.pname LIKE 'forest%')"
        "  AND ps.qty > (SELECT 0.5 * SUM(l.lqty) FROM li l WHERE l.pk = ps.pk AND l.sk = ps.sk)"
        ") ORDER BY s.sname"
    )
    res = wcon.sql(sql)
    assert res.stats.num_stages == 4
    assert res.stats.num_compiles == 1
    assert res.stats.temp_dirs_used == 0
    _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_fused_persistent_worker_reexecution_and_params(tmp_path: Path) -> None:
    tbl = pa.table({"k": np.arange(10_000, dtype=np.int64) % 100, "v": np.arange(10_000, dtype=np.float64)})
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    sql = (
        "WITH agg AS (SELECT k, SUM(v) AS sv FROM t WHERE k >= $1 GROUP BY k) "
        "SELECT COUNT(*), SUM(sv) FROM agg WHERE sv > (SELECT AVG(sv) * $2 FROM agg)"
    )
    for k_min, mult in [(10, 1.0), (50, 1.05), (20, 0.95)]:
        res = wcon.sql(sql, params=[k_min, mult], use_cache=True, use_worker=True)
        assert res.stats.num_stages == 3
        assert res.stats.num_compiles == 1
        assert res.stats.temp_dirs_used == 0
        dsql = sql.replace("$1", str(k_min)).replace("$2", str(mult))
        _assert_parity(dcon.execute(dsql).fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_fused_standalone_binary_export_and_explain(tmp_path: Path) -> None:
    tbl = pa.table({"k": np.arange(2000, dtype=np.int64) % 20, "v": np.arange(2000, dtype=np.float64)})
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    sql = (
        "WITH agg AS (SELECT k, SUM(v) AS sv FROM t GROUP BY k) "
        "SELECT k, sv FROM agg WHERE sv = (SELECT MAX(sv) FROM agg) ORDER BY k"
    )
    exp_txt = wcon.sql("EXPLAIN " + sql).fetchall()[0][0]
    assert "Fused Multi-Stage Physical Plan" in exp_txt
    assert "stages=3" in exp_txt

    ea_txt = wcon.sql("EXPLAIN ANALYZE " + sql).fetchall()[0][0]
    assert "Stages: 3" in ea_txt and "Compiles: 1" in ea_txt and "TempDirs: 0" in ea_txt

    bin_out = tmp_path / "fused_standalone"
    art, _ = wcon.compile_standalone(sql, bin_out, backend=default_backend(), bake_table_paths=True)
    assert art.binary_bytes > 0
    proc = subprocess.run([str(bin_out), "--quiet"], capture_output=True, text=True, check=True)
    lines = [ln.strip() for ln in proc.stdout.strip().splitlines() if ln.strip()]
    assert lines[0] == "k,sv"
    exp_rows = dcon.execute(sql).fetchall()
    assert len(lines) == 1 + len(exp_rows)
    got_k, got_sv = lines[1].split(",")
    assert int(got_k) == int(exp_rows[0][0])
    assert abs(float(got_sv) - float(exp_rows[0][1])) <= 1e-4
    wcon.close(); dcon.close()


# ==============================================================================
# Section C: Four General Algebraic Optimizer Upgrades (10 tests)
# ==============================================================================


def test_alg_or_disjunction_single_table_pushdown(tmp_path: Path) -> None:
    nations = [f"NATION_{i:02d}" for i in range(25)]
    nat = pa.table({"nk": np.arange(25, dtype=np.int64), "nname": pa.array(nations, type=pa.string())})
    fact = pa.table({
        "nk1": np.arange(50_000, dtype=np.int64) % 25,
        "nk2": (np.arange(50_000, dtype=np.int64) * 7) % 25,
        "val": np.round((np.arange(50_000) % 100) * 1.5, 2),
    })
    wcon, dcon = _make_pair(tmp_path, {"nat": nat, "fact": fact})
    # Symmetric 2-branch OR (Q07 pattern)
    sql1 = (
        "SELECT n1.nname, n2.nname, SUM(f.val) "
        "FROM fact f, nat n1, nat n2 "
        "WHERE f.nk1 = n1.nk AND f.nk2 = n2.nk "
        "AND ((n1.nname = 'NATION_03' AND n2.nname = 'NATION_07') "
        "  OR (n1.nname = 'NATION_07' AND n2.nname = 'NATION_03')) "
        "GROUP BY n1.nname, n2.nname ORDER BY n1.nname, n2.nname"
    )
    _assert_parity(dcon.execute(sql1).fetchall(), wcon.sql(sql1).fetchall())

    # Asymmetric OR where one branch does NOT constrain n2 -> must NOT over-prune n2!
    sql2 = (
        "SELECT COUNT(*), SUM(f.val) "
        "FROM fact f, nat n1, nat n2 "
        "WHERE f.nk1 = n1.nk AND f.nk2 = n2.nk "
        "AND ((n1.nname = 'NATION_03' AND n2.nname = 'NATION_07') OR (n1.nname = 'NATION_05'))"
    )
    _assert_parity(dcon.execute(sql2).fetchall(), wcon.sql(sql2).fetchall())
    wcon.close(); dcon.close()


def test_alg_equiv_class_transitive_closure_cyclic_join(tmp_path: Path) -> None:
    nat = pa.table({"nk": np.arange(25, dtype=np.int64), "rk": np.arange(25, dtype=np.int64) % 5})
    sup = pa.table({"sk": np.arange(500, dtype=np.int64), "nk": np.arange(500, dtype=np.int64) % 25})
    cust = pa.table({"ck": np.arange(2000, dtype=np.int64), "nk": np.arange(2000, dtype=np.int64) % 25})
    li = pa.table({
        "sk": np.arange(40_000, dtype=np.int64) % 500,
        "ck": (np.arange(40_000, dtype=np.int64) * 3) % 2000,
        "rev": np.round((np.arange(40_000) % 50) * 2.5, 2),
    })
    wcon, dcon = _make_pair(tmp_path, {"nat": nat, "sup": sup, "cust": cust, "li": li})
    # Cyclic Q05 pattern: cust.nk = sup.nk AND sup.nk = nat.nk AND nat.rk = 2
    sql = (
        "SELECT n.nk, SUM(l.rev) AS s "
        "FROM cust c, li l, sup s, nat n "
        "WHERE l.ck = c.ck AND l.sk = s.sk AND c.nk = s.nk AND s.nk = n.nk AND n.rk = 2 "
        "GROUP BY n.nk ORDER BY n.nk"
    )
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_alg_equiv_class_in_semi_propagation(tmp_path: Path) -> None:
    ords = pa.table({"ok": np.arange(1, 5001, dtype=np.int64), "ck": (np.arange(5000, dtype=np.int64) % 200) + 1})
    li = pa.table({
        "ok": np.repeat(np.arange(1, 5001, dtype=np.int64), 6),
        "qty": ((np.arange(30_000, dtype=np.int64) * 13) % 100).astype(np.float64),
    })
    wcon, dcon = _make_pair(tmp_path, {"ords": ords, "li": li})
    sql = (
        "SELECT o.ok, SUM(l.qty) AS sq "
        "FROM ords o, li l "
        "WHERE o.ok = l.ok AND o.ok IN (SELECT ok FROM li GROUP BY ok HAVING SUM(qty) > 450) "
        "GROUP BY o.ok ORDER BY sq DESC, o.ok ASC LIMIT 20"
    )
    res = wcon.sql(sql)
    assert res.stats.num_stages == 2 and res.stats.num_compiles == 1 and res.stats.temp_dirs_used == 0
    _assert_parity(dcon.execute(sql).fetchall(), res.fetchall())
    wcon.close(); dcon.close()


def test_alg_sorted_streaming_agg_multi_morsel_boundary(tmp_path: Path) -> None:
    # 220,000 rows spanning 4 RGs:
    #   - RG 0..1 boundary splits key 10000
    #   - Mega-group key 50000 spans across RG 1, RG 2, and into RG 3 (3 consecutive morsels!)
    part1 = np.repeat(np.arange(1, 15_001, dtype=np.int64), 5)        # 75,000 rows (crosses 65,536!)
    mega = np.full(100_000, 50_000, dtype=np.int64)                    # spans RG 1 -> RG 2 -> RG 3
    part3 = np.repeat(np.arange(60_000, 75_000, dtype=np.int64), 3)    # 45,000 rows
    k = np.concatenate([part1, mega, part3])
    v = ((np.arange(len(k), dtype=np.int64) % 97) + 1).astype(np.float64)
    tbl = pa.table({"k": k, "v": v})
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})

    sql = (
        "SELECT k, COUNT(*) AS n, SUM(v) AS sv, AVG(v) AS av, MIN(v) AS mn, MAX(v) AS mx "
        "FROM t GROUP BY k HAVING SUM(v) > 280 ORDER BY sv DESC, k ASC LIMIT 25"
    )
    exp = wcon.sql("EXPLAIN " + sql).fetchall()[0][0]
    assert "Certified Sorted Streaming Agg" in exp
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_alg_sorted_streaming_agg_negative_unsorted(tmp_path: Path) -> None:
    rng = np.random.default_rng(107)
    k = rng.integers(1, 50_000, 100_000, dtype=np.int64)
    v = rng.uniform(1.0, 50.0, 100_000)
    tbl = pa.table({"k": k, "v": v})
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    sql = "SELECT k, SUM(v) AS sv FROM t GROUP BY k HAVING SUM(v) > 120 ORDER BY sv DESC, k ASC LIMIT 20"
    exp = wcon.sql("EXPLAIN " + sql).fetchall()[0][0]
    assert "Certified Sorted Streaming Agg" not in exp
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_alg_sorted_streaming_agg_empty_filter_result(tmp_path: Path) -> None:
    k = np.repeat(np.arange(1, 50_001, dtype=np.int64), 2)
    v = np.ones(len(k), dtype=np.float64)
    tbl = pa.table({"k": k, "v": v})
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    sql = "SELECT k, SUM(v) FROM t WHERE v > 100.0 GROUP BY k HAVING SUM(v) > 0"
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_alg_witness_semi_anti_q21_pattern(tmp_path: Path) -> None:
    rng = np.random.default_rng(108)
    n_ord = 30_000
    n_li = 120_000
    sup = pa.table({"sk": np.arange(1, 101, dtype=np.int64), "sname": [f"S_{i:03d}" for i in range(1, 101)], "nat": np.arange(100, dtype=np.int64) % 5})
    ords = pa.table({"ok": np.arange(1, n_ord + 1, dtype=np.int64), "status": pa.array(["F" if i % 2 == 0 else "O" for i in range(n_ord)], type=pa.string())})
    li = pa.table({
        "ok": rng.integers(1, n_ord + 1, n_li, dtype=np.int64),
        "sk": rng.integers(1, 101, n_li, dtype=np.int64),
        "late": rng.integers(0, 2, n_li, dtype=np.int32),
    })
    wcon, dcon = _make_pair(tmp_path, {"sup": sup, "ords": ords, "li": li})
    sql = (
        "SELECT s.sname, COUNT(*) AS numwait "
        "FROM sup s, li l1, ords o "
        "WHERE s.sk = l1.sk AND o.ok = l1.ok AND o.status = 'F' AND l1.late = 1 AND s.nat = 2 "
        "AND EXISTS (SELECT * FROM li l2 WHERE l2.ok = l1.ok AND l2.sk <> l1.sk) "
        "AND NOT EXISTS (SELECT * FROM li l3 WHERE l3.ok = l1.ok AND l3.sk <> l1.sk AND l3.late = 1) "
        "GROUP BY s.sname ORDER BY numwait DESC, s.sname ASC LIMIT 20"
    )
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_alg_witness_edge_cases_ties_dups_empty(tmp_path: Path) -> None:
    # Carefully engineered edge cases on 80K+ rows to trigger WitnessPlan:
    # ok=1: single supplier (10) -> EXISTS(other) is FALSE
    # ok=2: duplicate same supplier (10, 10) -> min==max==10 -> EXISTS(other) is FALSE
    # ok=3: two distinct suppliers (10 late=1, 20 late=0) -> EXISTS(other)=TRUE, NOT EXISTS(other late=1)=TRUE
    # ok=4: two distinct suppliers both late=1 -> EXISTS(other)=TRUE, NOT EXISTS(other late=1)=FALSE
    # plus 80,000 padding rows to cross witness threshold cleanly
    pad_n = 80_000
    ok_list = [1, 2, 2, 3, 3, 4, 4] + list(range(100, 100 + pad_n))
    sk_list = [10, 10, 10, 10, 20, 10, 20] + [(i % 3) + 10 for i in range(pad_n)]
    lt_list = [1, 1, 1, 1, 0, 1, 1] + [0] * pad_n
    li = pa.table({
        "ok": pa.array(ok_list, type=pa.int64()),
        "sk": pa.array(sk_list, type=pa.int64()),
        "late": pa.array(lt_list, type=pa.int32()),
    })
    ords = pa.table({"ok": pa.array([1, 2, 3, 4], type=pa.int64()), "flag": pa.array([1, 1, 1, 1], type=pa.int32())})
    wcon, dcon = _make_pair(tmp_path, {"li": li, "ords": ords})
    sql = (
        "SELECT l1.ok, l1.sk "
        "FROM li l1, ords o "
        "WHERE o.ok = l1.ok AND o.flag = 1 AND l1.late = 1 "
        "AND EXISTS (SELECT * FROM li l2 WHERE l2.ok = l1.ok AND l2.sk <> l1.sk) "
        "AND NOT EXISTS (SELECT * FROM li l3 WHERE l3.ok = l1.ok AND l3.sk <> l1.sk AND l3.late = 1) "
        "ORDER BY l1.ok, l1.sk"
    )
    res = wcon.sql(sql).fetchall()
    assert res == [(3, 10)]
    _assert_parity(dcon.execute(sql).fetchall(), res)

    # Empty candidate case
    sql_empty = (
        "SELECT COUNT(*) FROM li l1, ords o "
        "WHERE o.ok = l1.ok AND o.flag = 999 AND l1.late = 1 "
        "AND EXISTS (SELECT * FROM li l2 WHERE l2.ok = l1.ok AND l2.sk <> l1.sk)"
    )
    _assert_parity(dcon.execute(sql_empty).fetchall(), wcon.sql(sql_empty).fetchall())
    wcon.close(); dcon.close()


def test_alg_witness_non_neq_fallback(tmp_path: Path) -> None:
    # Residual `<` (not `<>`) must cleanly use standard hash SEMI/ANTI with exact parity
    n = 70_000
    li = pa.table({
        "ok": np.arange(n, dtype=np.int64) % 10_000,
        "sk": (np.arange(n, dtype=np.int64) * 5) % 20,
    })
    wcon, dcon = _make_pair(tmp_path, {"li": li})
    sql = (
        "SELECT COUNT(*) FROM li l1 "
        "WHERE l1.ok < 500 AND EXISTS (SELECT * FROM li l2 WHERE l2.ok = l1.ok AND l2.sk < l1.sk)"
    )
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def test_alg_all_22_tpch_fused_single_binary_gate(tmp_path: Path) -> None:
    dcon = duckdb.connect(":memory:")
    dcon.execute("LOAD tpch; CALL dbgen(sf=0.01);")
    wcon = warpdb.connect(tmp_path / "db", backend=default_backend())
    wcon.sql("SET jit_threshold = 0")
    for t in ["region", "nation", "supplier", "part", "partsupp", "customer", "orders", "lineitem"]:
        wcon.register(t, dcon.sql(f"SELECT * FROM {t}").to_arrow_table(), compress=True)
    queries = dict(dcon.execute("SELECT query_nr, query FROM tpch_queries() ORDER BY query_nr").fetchall())
    for qnr in range(1, 23):
        exp = dcon.execute(queries[qnr]).fetchall()
        res = wcon.sql(queries[qnr], backend=default_backend(), use_cache=True, use_worker=True)
        assert res.stats.backend != "eval"
        assert res.stats.num_compiles == 1, f"Q{qnr:02d} num_compiles={res.stats.num_compiles}"
        assert res.stats.temp_dirs_used == 0, f"Q{qnr:02d} temp_dirs_used={res.stats.temp_dirs_used}"
        _assert_parity(exp, res.fetchall(), tol=1e-6)
    wcon.close(); dcon.close()


# ==============================================================================
# Section D: FTLC PRFM Prefetch, --diff-opt UB Audit, & --facts Audit (8 tests)
# ==============================================================================


def test_prfm_prefetch_macro_and_batch_probe_parity(tmp_path: Path) -> None:
    rng = np.random.default_rng(109)
    n_build = 80_000
    n_probe = 120_000
    dim = pa.table({
        "k": np.arange(n_build, dtype=np.int64),
        "flag": rng.integers(0, 4, n_build, dtype=np.int32),
        "w": np.round(rng.uniform(1.0, 10.0, n_build), 2),
    })
    fact = pa.table({
        "k": rng.integers(0, n_build * 2, n_probe, dtype=np.int64),
        "v": np.round(rng.uniform(1.0, 50.0, n_probe), 2),
    })
    wcon, dcon = _make_pair(tmp_path, {"dim": dim, "fact": fact})
    sql = "SELECT d.flag, COUNT(*), SUM(f.v * d.w) FROM fact f INNER JOIN dim d ON f.k = d.k WHERE f.v > 10.0 GROUP BY d.flag ORDER BY d.flag"
    cpp = wcon.generate_cpp(sql, bake_table_paths=True)
    assert "__builtin_ftl_vprefetch" in cpp
    assert "WARP_PREFETCH" in cpp
    _assert_parity(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close(); dcon.close()


def _run_diff_opt_check(wcon: warpdb.Connection, tmp_path: Path, name: str, sql: str) -> None:
    cpp = wcon.generate_cpp(sql, bake_table_paths=True)
    src = tmp_path / f"{name}.cpp"
    src.write_text(cpp)
    ok, log = verify_ftlc_diff_opt(src, ["--threads", "1", "--quiet"])
    assert ok, f"ftlc --diff-opt FAILED for {name}:\n{log}"


@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary required for --diff-opt")
def test_ftlc_diff_opt_compressed_q06_and_q01(tmp_path: Path) -> None:
    dcon = duckdb.connect(":memory:")
    dcon.execute("LOAD tpch; CALL dbgen(sf=0.01);")
    wcon = warpdb.connect(tmp_path / "db", backend="ftlc")
    wcon.register("lineitem", dcon.sql("SELECT * FROM lineitem").to_arrow_table(), compress=True)
    qs = dict(dcon.execute("SELECT query_nr, query FROM tpch_queries() ORDER BY query_nr").fetchall())
    _run_diff_opt_check(wcon, tmp_path, "tpch_q01", qs[1])
    _run_diff_opt_check(wcon, tmp_path, "tpch_q06", qs[6])
    wcon.close(); dcon.close()


@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary required for --diff-opt")
def test_ftlc_diff_opt_fused_multistage_q15_and_q18(tmp_path: Path) -> None:
    dcon = duckdb.connect(":memory:")
    dcon.execute("LOAD tpch; CALL dbgen(sf=0.01);")
    wcon = warpdb.connect(tmp_path / "db", backend="ftlc")
    for t in ["supplier", "customer", "orders", "lineitem"]:
        wcon.register(t, dcon.sql(f"SELECT * FROM {t}").to_arrow_table(), compress=True)
    qs = dict(dcon.execute("SELECT query_nr, query FROM tpch_queries() ORDER BY query_nr").fetchall())
    _run_diff_opt_check(wcon, tmp_path, "tpch_q15", qs[15])
    _run_diff_opt_check(wcon, tmp_path, "tpch_q18", qs[18])
    wcon.close(); dcon.close()


@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary required for --diff-opt")
def test_ftlc_diff_opt_witness_and_or_pushdown_q07_q21(tmp_path: Path) -> None:
    dcon = duckdb.connect(":memory:")
    dcon.execute("LOAD tpch; CALL dbgen(sf=0.01);")
    wcon = warpdb.connect(tmp_path / "db", backend="ftlc")
    for t in ["nation", "supplier", "customer", "orders", "lineitem"]:
        wcon.register(t, dcon.sql(f"SELECT * FROM {t}").to_arrow_table(), compress=True)
    qs = dict(dcon.execute("SELECT query_nr, query FROM tpch_queries() ORDER BY query_nr").fetchall())
    _run_diff_opt_check(wcon, tmp_path, "tpch_q07", qs[7])
    _run_diff_opt_check(wcon, tmp_path, "tpch_q21", qs[21])
    wcon.close(); dcon.close()


@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary required for --diff-opt")
def test_ftlc_diff_opt_str_lz4_and_window(tmp_path: Path) -> None:
    n = 70_000
    tbl = pa.table({
        "cat": np.arange(n, dtype=np.int64) % 16,
        "ts": (np.arange(n, dtype=np.int64) * 31) % 100_000,
        "val": np.round((np.arange(n) % 100) * 0.75, 2),
        "note": pa.array([f"long_lz4_diffopt_comment_item_{i % 12000:05d}_verified" for i in range(n)], type=pa.string()),
    })
    wcon, _ = _make_pair(tmp_path, {"t": tbl})
    _run_diff_opt_check(wcon, tmp_path, "str_lz4_q", "SELECT cat, COUNT(*), SUM(val) FROM t WHERE note LIKE '%005%' GROUP BY cat ORDER BY cat")
    _run_diff_opt_check(
        wcon, tmp_path, "win_q",
        "SELECT cat, ts, ROW_NUMBER() OVER (PARTITION BY cat ORDER BY ts ASC) AS rn, "
        "SUM(val) OVER (PARTITION BY cat ORDER BY ts ASC ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS rs "
        "FROM t ORDER BY rs DESC, cat ASC, ts ASC LIMIT 10"
    )
    wcon.close()


@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary required for --facts")
def test_ftlc_facts_register_spill_audit(tmp_path: Path) -> None:
    dcon = duckdb.connect(":memory:")
    dcon.execute("LOAD tpch; CALL dbgen(sf=0.01);")
    wcon = warpdb.connect(tmp_path / "db", backend="ftlc")
    for t in ["region", "nation", "supplier", "part", "partsupp", "customer", "orders", "lineitem"]:
        wcon.register(t, dcon.sql(f"SELECT * FROM {t}").to_arrow_table(), compress=True)
    qs = dict(dcon.execute("SELECT query_nr, query FROM tpch_queries() ORDER BY query_nr").fetchall())
    for qnr in [1, 6, 7, 15, 18, 21]:
        res = wcon.sql(qs[qnr], backend="ftlc", use_cache=False, emit_facts=True)
        assert res.stats.facts, f"Empty facts on Q{qnr:02d}"
        fj = res.stats.facts
        fns = [f for f in fj.get("functions", []) if not f.get("runtime", False)]
        assert len(fns) > 0
        total_code = sum(int(f.get("code_bytes", 0)) for f in fns)
        assert total_code > 0
    wcon.close(); dcon.close()


def test_compressed_q5_q7_pattern_parity(tmp_path: Path) -> None:
    rng = np.random.default_rng(110)
    n = 100_000
    vocab = [f"prod_{k:04d}_long_item_name" if k % 4 == 0 else f"item_{k:04d}" for k in range(5000)]
    gs_tbl = pa.table({
        "sku": pa.array([vocab[i] for i in rng.integers(0, len(vocab), n)], type=pa.string()),
        "val": np.round(rng.uniform(1.0, 500.0, n), 2),
    })
    win_tbl = pa.table({
        "cat": rng.integers(0, 32, n, dtype=np.int64),
        "ts": rng.integers(0, 1_000_000, n, dtype=np.int64),
        "price": np.round(rng.uniform(1.0, 100.0, n), 2),
    })
    wcon, dcon = _make_pair(tmp_path, {"gs": gs_tbl, "win": win_tbl})
    q5 = "SELECT sku, COUNT(*) AS n, SUM(val) AS s FROM gs WHERE sku LIKE 'prod_%' GROUP BY sku ORDER BY s DESC, sku ASC LIMIT 20"
    q7 = (
        "SELECT cat, ts, ROW_NUMBER() OVER (PARTITION BY cat ORDER BY ts ASC) AS rn, "
        "SUM(price) OVER (PARTITION BY cat ORDER BY ts ASC ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS rsum "
        "FROM win ORDER BY rsum DESC, cat ASC, ts ASC LIMIT 20"
    )
    _assert_parity(dcon.execute(q5).fetchall(), wcon.sql(q5).fetchall())
    _assert_parity(dcon.execute(q7).fetchall(), wcon.sql(q7).fetchall())
    wcon.close(); dcon.close()


def test_fused_cpp_udf_inside_multistage_cte(tmp_path: Path) -> None:
    tbl = pa.table({"k": np.arange(5000, dtype=np.int64) % 25, "x": np.round(np.arange(5000) * 0.01, 2)})
    wcon, dcon = _make_pair(tmp_path, {"t": tbl})
    wcon.register_cpp_udf("quad_score", [("a", "float64")], "float64", "return a * a + 2.0 * a + 1.0;")
    sql_w = (
        "WITH s AS (SELECT k, SUM(quad_score(x)) AS qs FROM t GROUP BY k) "
        "SELECT k, qs FROM s WHERE qs > (SELECT AVG(qs) FROM s) ORDER BY k"
    )
    sql_d = (
        "WITH s AS (SELECT k, SUM(x * x + 2.0 * x + 1.0) AS qs FROM t GROUP BY k) "
        "SELECT k, qs FROM s WHERE qs > (SELECT AVG(qs) FROM s) ORDER BY k"
    )
    res = wcon.sql(sql_w)
    assert res.stats.num_stages == 3
    assert res.stats.num_compiles == 1
    assert res.stats.temp_dirs_used == 0
    _assert_parity(dcon.execute(sql_d).fetchall(), res.fetchall())
    wcon.close(); dcon.close()
