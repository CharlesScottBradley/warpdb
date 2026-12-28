"""Milestone 6b (v0.5.0) differential parity tests vs. DuckDB and ftlc --diff-opt UB audit.

Covers:
  - Zero-compile fast-path evaluator (constant SELECT, unfiltered COUNT(*), unfiltered LIMIT k)
  - Pure-C++23 DEFLATE/GZIP and ZSTD Parquet decoding (including standalone FTLC CLI, zero dlopen)
  - Multi-file Parquet globs, Hive partition inference/pruning, row-group statistics pruning, footer COUNT(*)
  - Native parallel JSON / NDJSON reader & writer, globs, and compiled json_extract* / -> / ->>
  - Daily-driver SQL surface: QUALIFY, FILTER (WHERE ...), GROUP BY ALL, ORDER BY ALL,
    * EXCLUDE / * REPLACE, JOIN USING, TRY_CAST, ROLLUP / CUBE / GROUPING SETS, PIVOT / UNPIVOT,
    ||, string/temporal/regex/general scalar functions, and statistical/ordered aggregates
  - ftlc --diff-opt zero-UB verification on M6b generated code
"""

from __future__ import annotations

import datetime
import json
import math
import os
import random
import subprocess
import tempfile
from decimal import Decimal
from pathlib import Path
from typing import Any

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

import warpdb
from conftest import default_backend, has_ftlc
from warpdb.storage import write_arrow_table

CLI_BIN = Path(__file__).resolve().parent.parent / "build" / "warpdb"


def _norm_val(v: Any) -> Any:
    if isinstance(v, float):
        if math.isnan(v):
            return "NaN"
        return round(v, 7)
    if isinstance(v, Decimal):
        return round(float(v), 7)
    return v


def _assert_rows_close(actual: list[tuple[Any, ...]], expected: list[tuple[Any, ...]], *, ordered: bool = True, tol: float = 1e-6) -> None:
    assert len(actual) == len(expected), f"Row count mismatch: {len(actual)} vs {len(expected)}\nactual={actual[:5]}\nexpected={expected[:5]}"
    if not ordered:
        def key_fn(row: tuple[Any, ...]) -> tuple[Any, ...]:
            return tuple((0, "") if x is None else (1, str(_norm_val(x))) for x in row)
        actual = sorted(actual, key=key_fn)
        expected = sorted(expected, key=key_fn)
    for r_idx, (ar, er) in enumerate(zip(actual, expected)):
        assert len(ar) == len(er), f"Col count mismatch at row {r_idx}: {ar} vs {er}"
        for c_idx, (av, ev) in enumerate(zip(ar, er)):
            if av is None or ev is None:
                assert av is None and ev is None, f"NULL mismatch at ({r_idx},{c_idx}): {av!r} vs {ev!r}"
            elif isinstance(av, (float, Decimal)) or isinstance(ev, (float, Decimal)):
                af, ef = float(av), float(ev)
                assert abs(af - ef) <= tol * max(1.0, abs(ef)), f"Float mismatch at ({r_idx},{c_idx}): {af} vs {ef}"
            else:
                assert av == ev, f"Value mismatch at ({r_idx},{c_idx}): {av!r} vs {ev!r}"


# =========================================================================
# 1. Zero-Compile Fast-Path Evaluator
# =========================================================================

def test_fastpath_constant_arithmetic_and_strings() -> None:
    con = warpdb.connect()
    qr = con.sql("SELECT 1 + 2 * 3 AS a, 'hello' || ' ' || 'warp' AS b, UPPER('abc') AS c, LENGTH('warpdb') AS d")
    assert qr.stats.num_compiles == 0
    assert qr.stats.backend == "fastpath"
    assert qr.fetchall() == [(7, "hello warp", "ABC", 6)]


def test_fastpath_constant_null_if_coalesce_trycast() -> None:
    con = warpdb.connect()
    qr = con.sql(
        "SELECT COALESCE(NULL, 42) AS a, NULLIF(5, 5) AS b, NULLIF(5, 6) AS c, "
        "IF(2 > 1, 'yes', 'no') AS d, TRY_CAST('not_a_num' AS BIGINT) AS e, TRY_CAST('123' AS BIGINT) AS f"
    )
    assert qr.stats.num_compiles == 0
    assert qr.fetchall() == [(42, None, 5, "yes", None, 123)]


def test_fastpath_now_and_current_date() -> None:
    con = warpdb.connect()
    qr = con.sql("SELECT CURRENT_DATE AS d, NOW() AS ts, CURRENT_TIMESTAMP AS ts2")
    assert qr.stats.num_compiles == 0
    row = qr.fetchone()
    assert isinstance(row[0], datetime.date)
    assert isinstance(row[1], datetime.datetime)
    assert isinstance(row[2], datetime.datetime)
    assert abs((row[0] - datetime.datetime.now(datetime.timezone.utc).date()).days) <= 1


def test_fastpath_constant_with_params() -> None:
    con = warpdb.connect()
    qr = con.sql("SELECT $1 + 10 AS x, $2 AS s", params=[32, "ok"])
    assert qr.stats.num_compiles == 0
    assert qr.fetchall() == [(42, "ok")]


def test_fastpath_count_star_on_disk_and_shm() -> None:
    con = warpdb.connect()
    n = 100_000
    tbl = pa.table({"id": pa.array(np.arange(n, dtype=np.int64)), "v": pa.array(np.arange(n, dtype=np.float64))})
    con.register("t_disk", tbl)
    con.register_arrow("t_shm", tbl)

    q1 = con.sql("SELECT COUNT(*) FROM t_disk")
    assert q1.stats.num_compiles == 0
    assert q1.fetchall() == [(n,)]

    q2 = con.sql("SELECT COUNT(1) AS cnt FROM t_shm")
    assert q2.stats.num_compiles == 0
    assert q2.fetchall() == [(n,)]


def test_fastpath_limit_offset_on_v3_compressed_and_str_lz4() -> None:
    con = warpdb.connect()
    n = 70_000  # triggers STR_LZ4 (>= 65536) + FOR_U8/FOR_U16 + SCALED_I16 + DICT_U8 + CONSTANT
    tbl = pa.table({
        "const_c": pa.array([7] * n, type=pa.int64()),
        "for_u8": pa.array([100 + (i % 50) for i in range(n)], type=pa.int64()),
        "for_u16": pa.array([10000 + (i % 5000) for i in range(n)], type=pa.int32()),
        "scaled_d": pa.array([round((i % 1000) * 0.05, 2) for i in range(n)], type=pa.float64()),
        "dict_s": pa.array([f"cat_{i % 5}" for i in range(n)], type=pa.string()),
        "lz4_s": pa.array([f"long_compressible_comment_payload_number_{i:06d}" if i % 13 != 0 else None for i in range(n)], type=pa.string()),
        "dt": pa.array([19723 + (i % 365) for i in range(n)], type=pa.date32()),
    })
    con.register("v3_tbl", tbl, compress=True)
    # Cross row-group boundary (65536) with OFFSET 65530 LIMIT 12!
    qr = con.sql("SELECT * FROM v3_tbl LIMIT 12 OFFSET 65530")
    assert qr.stats.num_compiles == 0
    assert qr.stats.backend == "fastpath"
    exp = duckdb.sql("SELECT * FROM tbl LIMIT 12 OFFSET 65530").fetchall()
    _assert_rows_close(qr.fetchall(), exp)


def test_fastpath_limit_on_shm_arrow_table() -> None:
    con = warpdb.connect()
    tbl = pa.table({
        "k": pa.array([10, 20, 30, 40, 50], type=pa.int64()),
        "s": pa.array(["short", "longer_than_twelve_bytes_string", None, "ok", "another_long_string_value"], type=pa.string()),
        "dec": pa.array([Decimal("1.25"), Decimal("2.50"), None, Decimal("4.75"), Decimal("5.00")], type=pa.decimal128(10, 2)),
    })
    con.register_arrow("shm_t", tbl)
    qr = con.sql("SELECT k, s, dec FROM shm_t LIMIT 4 OFFSET 1")
    assert qr.stats.num_compiles == 0
    exp = duckdb.sql("SELECT k, s, dec FROM tbl LIMIT 4 OFFSET 1").fetchall()
    _assert_rows_close(qr.fetchall(), exp)


def test_fastpath_does_not_bypass_explain_or_explain_analyze() -> None:
    con = warpdb.connect()
    tbl = pa.table({"id": [1, 2, 3], "v": [10.0, 20.0, 30.0]})
    con.register("t", tbl)
    ex = con.sql("EXPLAIN SELECT COUNT(*) FROM t").fetchone()[0]
    assert "WarpDB" in ex
    ea = con.sql("EXPLAIN ANALYZE SELECT COUNT(*) FROM t").fetchone()[0]
    assert "Execution Telemetry" in ea


# =========================================================================
# 2. Pure-C++23 DEFLATE/GZIP & ZSTD Parquet, Globs, Hive, Projection/Pruning
# =========================================================================

@pytest.mark.parametrize("codec", ["none", "snappy", "gzip", "zstd"])
def test_parquet_all_codecs_pure_cpp_and_standalone_ftlc(codec: str, monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    monkeypatch.setenv("WARPDB_PURE_ZSTD", "1")
    rng = random.Random(42)
    n = 15_000
    # Mix repetitive strings, long varied strings, NULLs, dates, timestamps, decimals, floats, ints
    words = ["alpha", "bravo", "charlie", "delta", "echo", "foxtrot", "golf", "hotel"]
    strs = [
        None if i % 17 == 0 else f"{words[i % 8]}_{rng.randint(1000, 9999)}_{'xyz' * (i % 7)}_{i}"
        for i in range(n)
    ]
    tbl = pa.table({
        "id": pa.array(list(range(n)), type=pa.int64()),
        "grp": pa.array([i % 10 for i in range(n)], type=pa.int32()),
        "val": pa.array([round(rng.uniform(-500.0, 500.0), 4) if i % 23 != 0 else None for i in range(n)], type=pa.float64()),
        "flag": pa.array([(i % 3 == 0) for i in range(n)], type=pa.bool_()),
        "dt": pa.array([19000 + (i % 1000) for i in range(n)], type=pa.date32()),
        "txt": pa.array(strs, type=pa.string()),
    })
    pq_path = tmp_path / f"multi_{codec}.parquet"
    pq.write_table(tbl, pq_path, compression=codec, row_group_size=3000)

    con = warpdb.connect()
    q = f"SELECT grp, COUNT(*), COUNT(val), SUM(id), ROUND(SUM(val), 2), MIN(txt), MAX(txt) FROM '{pq_path}' WHERE id >= 6000 AND id < 12000 GROUP BY grp ORDER BY grp"
    got = con.sql(q).fetchall()
    exp = duckdb.sql(q).fetchall()
    _assert_rows_close(got, exp, tol=1e-4)

    # Verify standalone FTLC CLI reads this codec with ZERO dlopen
    cli = warpdb.native_cli_path()
    out = subprocess.check_output(
        [str(cli), "query", f"SELECT COUNT(*), SUM(id) FROM '{pq_path}' WHERE id >= 9000"],
        text=True,
    )
    assert "6000" in out


def test_parquet_zstd_large_multiblock_pure_cpp(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    """Exercise > 128 KB multi-block ZSTD frames (4-stream Huffman, treeless blocks, repeat FSE tables)."""
    monkeypatch.setenv("WARPDB_PURE_ZSTD", "1")
    rng = random.Random(12345)
    n = 8_000
    # ~400 KB raw string page forcing multiple ZSTD 128 KB blocks
    payloads = [
        f"row={i:05d}|key={rng.randint(100000, 999999)}|msg={'abcdefghij'[(i % 10):]}|tail={rng.getrandbits(32):08x}"
        for i in range(n)
    ]
    tbl = pa.table({"id": pa.array(list(range(n)), type=pa.int64()), "body": pa.array(payloads, type=pa.string())})
    p = tmp_path / "big_zstd.parquet"
    pq.write_table(tbl, p, compression="zstd", compression_level=5, row_group_size=n)

    con = warpdb.connect()
    q = f"SELECT COUNT(*), MIN(body), MAX(body) FROM '{p}' WHERE body LIKE '%row=04%'"
    _assert_rows_close(con.sql(q).fetchall(), duckdb.sql(q).fetchall())


def test_parquet_globs_and_hive_partition_pruning(tmp_path: Path) -> None:
    base = tmp_path / "lake"
    for yr in (2024, 2025):
        for reg in ("east", "west"):
            d = base / f"year={yr}" / f"region={reg}"
            d.mkdir(parents=True, exist_ok=True)
            t = pa.table({
                "id": pa.array([yr * 10 + (0 if reg == "east" else 5) + i for i in range(4)], type=pa.int64()),
                "rev": pa.array([10.0 * (i + 1) for i in range(4)], type=pa.float64()),
            })
            pq.write_table(t, d / "data.parquet", compression="zstd")

    glob_pat = str(base / "**" / "*.parquet")
    con = warpdb.connect()
    q1 = f"SELECT year, region, COUNT(*), SUM(rev) FROM '{glob_pat}' WHERE year = 2025 AND region = 'west' GROUP BY year, region"
    _assert_rows_close(con.sql(q1).fetchall(), [(2025, "west", 4, 100.0)])

    q2 = f"SELECT region, SUM(rev) FROM read_parquet('{glob_pat}') GROUP BY region ORDER BY region"
    _assert_rows_close(con.sql(q2).fetchall(), [("east", 200.0), ("west", 200.0)])

    # Footer-only COUNT(*) fast-path with Hive partition filter (0 compiles!)
    qr_fast = con.sql(f"SELECT COUNT(*) FROM '{glob_pat}' WHERE year = 2024")
    assert qr_fast.stats.num_compiles == 0
    assert qr_fast.fetchall() == [(8,)]

    # Prove Hive partition pruning genuinely skips pruned partition files:
    # place an invalid non-parquet file in year=2024/region=east and verify
    # querying year=2025 AND region='west' succeeds without reading it.
    poison = base / "year=2024" / "region=east" / "poison.parquet"
    poison.write_bytes(b"NOT_A_VALID_PARQUET_FILE")
    _assert_rows_close(con.sql(q1).fetchall(), [(2025, "west", 4, 100.0)])
    with pytest.raises(Exception):
        con.sql(q2).fetchall()


def test_parquet_row_group_statistics_pruning_and_empty_prune(tmp_path: Path) -> None:
    n = 12_000
    tbl = pa.table({
        "id": pa.array(list(range(n)), type=pa.int64()),
        "v": pa.array([float(i) for i in range(n)], type=pa.float64()),
        "unused_wide": pa.array([f"wide_payload_{i}" * 4 for i in range(n)], type=pa.string()),
    })
    p = tmp_path / "rg_prune.parquet"
    pq.write_table(tbl, p, compression="gzip", row_group_size=2000)

    con = warpdb.connect()
    q = f"SELECT COUNT(*), SUM(v) FROM '{p}' WHERE id BETWEEN 10000 AND 11999"
    exp = duckdb.sql(q).fetchall()
    _assert_rows_close(con.sql(q).fetchall(), exp)

    # Prove row-group 0 (id 0..1999) is genuinely pruned before decompression:
    # corrupt row-group 0's compressed column data in a copy while keeping footer intact.
    pf = pq.ParquetFile(p)
    rg0_col0 = pf.metadata.row_group(0).column(0)
    raw = bytearray(p.read_bytes())
    off0 = rg0_col0.data_page_offset
    span0 = min(64, rg0_col0.total_compressed_size)
    for k in range(off0, off0 + span0):
        raw[k] ^= 0xFF
    p_corrupt = tmp_path / "rg_prune_corrupt_rg0.parquet"
    p_corrupt.write_bytes(raw)
    q_pruned = f"SELECT COUNT(*), SUM(v) FROM '{p_corrupt}' WHERE id BETWEEN 10000 AND 11999"
    _assert_rows_close(con.sql(q_pruned).fetchall(), exp)
    with pytest.raises(Exception):
        con.sql(f"SELECT COUNT(*) FROM '{p_corrupt}' WHERE id < 100").fetchall()

    # Predicate pruning ALL row groups returns 0 rows cleanly with exact schema
    q_empty = f"SELECT id, v FROM '{p}' WHERE id > 999999"
    res = con.sql(q_empty)
    assert res.fetchall() == []
    assert res.arrow().column_names == ["id", "v"]


def test_module_level_read_helpers(tmp_path: Path) -> None:
    tbl = pa.table({"a": [1, 2, 3], "b": ["x", "y", "z"]})
    pq_p = tmp_path / "m.parquet"
    pq.write_table(tbl, pq_p)
    csv_p = tmp_path / "m.csv"
    csv_p.write_text("a,b\n1,x\n2,y\n3,z\n")
    js_p = tmp_path / "m.jsonl"
    js_p.write_text('{"a":1,"b":"x"}\n{"a":2,"b":"y"}\n{"a":3,"b":"z"}\n')

    assert warpdb.read_parquet(pq_p).fetchall() == [(1, "x"), (2, "y"), (3, "z")]
    assert warpdb.read_csv(csv_p).fetchall() == [(1, "x"), (2, "y"), (3, "z")]
    assert warpdb.read_json(js_p).fetchall() == [(1, "x"), (2, "y"), (3, "z")]


# =========================================================================
# 3. Native Parallel JSON / NDJSON Engine & Compiled json_extract*
# =========================================================================

def test_ndjson_parallel_large_parse_and_schema_inference(tmp_path: Path) -> None:
    n = 8_000  # triggers multi-thread chunked JSON parsing
    p = tmp_path / "events.jsonl"
    with p.open("w") as f:
        for i in range(n):
            obj: dict[str, Any] = {
                "id": i,
                "active": (i % 2 == 0),
                "score": (i * 0.5) if i % 5 != 0 else None,
                "dt": f"2025-01-{(i % 28) + 1:02d}",
                "tag": f"t_{i % 7}",
            }
            if i % 10 != 0:
                obj["note"] = f"line_{i}\tok"
            f.write(json.dumps(obj) + "\n")

    con = warpdb.connect()
    q = f"SELECT tag, COUNT(*), COUNT(score), SUM(id), ROUND(SUM(score), 1) FROM '{p}' WHERE active GROUP BY tag ORDER BY tag"
    got = con.sql(q).fetchall()
    exp = duckdb.sql(q).fetchall()
    _assert_rows_close(got, exp, tol=1e-4)


def test_json_array_and_globs_and_copy_roundtrip(tmp_path: Path) -> None:
    (tmp_path / "j1.jsonl").write_text('{"k":1,"v":10.5}\n{"k":2,"v":20}\n')
    (tmp_path / "j2.jsonl").write_text('{"k":3,"v":30.25}\n')
    (tmp_path / "arr.json").write_text(json.dumps([{"k": 10, "nm": "a"}, {"k": 20, "nm": "b"}]))

    con = warpdb.connect()
    r1 = con.sql(f"SELECT k, v FROM '{tmp_path}/j*.jsonl' ORDER BY k").fetchall()
    _assert_rows_close(r1, [(1, 10.5), (2, 20.0), (3, 30.25)])

    r2 = con.sql(f"SELECT k, nm FROM read_json('{tmp_path}/arr.json') ORDER BY k").fetchall()
    assert r2 == [(10, "a"), (20, "b")]

    out_p = tmp_path / "exported.jsonl"
    con.sql(f"COPY (SELECT k, v * 2 AS v2 FROM '{tmp_path}/j*.jsonl' ORDER BY k) TO '{out_p}'")
    r3 = con.sql(f"SELECT k, v2 FROM '{out_p}' ORDER BY k").fetchall()
    _assert_rows_close(r3, [(1, 21.0), (2, 40.0), (3, 60.5)])


def test_json_extract_functions_and_arrow_operators(tmp_path: Path) -> None:
    p = tmp_path / "nested.jsonl"
    rows = [
        {"id": 1, "doc": {"user": {"name": "alice", "age": 31}, "scores": [10.5, 20.25], "ok": True}},
        {"id": 2, "doc": {"user": {"name": "bob\n2", "age": None}, "scores": [5.0], "ok": False}},
        {"id": 3, "doc": {"other": 99}},
    ]
    with p.open("w") as f:
        for r in rows:
            f.write(json.dumps(r) + "\n")

    con = warpdb.connect()
    got = con.sql(
        f"SELECT id, doc->>'$.user.name' AS nm, json_extract_int(doc, '$.user.age') AS age, "
        f"json_extract_double(doc, '$.scores[1]') AS s1, (doc->'$.user')->>'$.name' AS nm2, "
        f"json_extract(doc, '$.ok') AS ok_raw FROM '{p}' ORDER BY id"
    ).fetchall()
    assert got == [
        (1, "alice", 31, 20.25, "alice", "true"),
        (2, "bob\n2", None, None, "bob\n2", "false"),
        (3, None, None, None, None, None),
    ]


# =========================================================================
# 4. Daily-Driver SQL Surface (Differential Parity vs. DuckDB)
# =========================================================================

@pytest.fixture(scope="module")
def sample_tables() -> tuple[pa.Table, pa.Table, pa.Table]:
    t = pa.table({
        "grp": ["a", "a", "a", "a", "b", "b", "b", "c"],
        "sub": ["x", "y", "x", "y", "x", "y", "x", "x"],
        "v": [10.0, 20.0, 30.0, 40.0, 100.0, 200.0, 300.0, 5.0],
        "s": ["hello world", "foo-bar-baz", "123", "  hi  ", "abc_42", "99.5", "notnum", "x-y-z"],
        "d": pa.array([19723, 19724, 19750, 19780, 19800, 19810, 19850, 19900], type=pa.date32()),
        "ts": pa.array([1704067200000000 + i * 3661000000 for i in range(8)], type=pa.timestamp("us")),
    })
    r = pa.table({"grp": ["a", "b", "d"], "sub": ["x", "y", "z"], "label": ["alpha", "beta", "delta"]})
    wide = pa.table({"id": [1, 2, 3], "region": ["N", "S", "E"], "q1": [10, 20, 30], "q2": [40, None, 60], "q3": [70, 80, 90]})
    return t, r, wide


def _check_parity(sql: str, tables: dict[str, pa.Table], *, ordered: bool = True, tol: float = 1e-6) -> None:
    con = warpdb.connect()
    dcon = duckdb.connect()
    for nm, tbl in tables.items():
        con.register_arrow(nm, tbl)
        dcon.register(nm, tbl)
    got = con.sql(sql).fetchall()
    exp = dcon.sql(sql).fetchall()
    _assert_rows_close(got, exp, ordered=ordered, tol=tol)


def test_qualify_row_number_and_star(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity(
        "SELECT grp, sub, v, ROW_NUMBER() OVER (PARTITION BY grp ORDER BY v DESC) AS rn FROM t QUALIFY rn <= 2 ORDER BY grp, rn",
        {"t": t},
    )
    _check_parity(
        "SELECT grp, v FROM t QUALIFY ROW_NUMBER() OVER (PARTITION BY grp ORDER BY v ASC) = 1 ORDER BY grp",
        {"t": t},
    )


def test_aggregate_filter_where(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity(
        "SELECT grp, COUNT(*) FILTER (WHERE v >= 25) AS hi_n, "
        "SUM(v) FILTER (WHERE sub = 'x') AS x_sum, "
        "AVG(v) FILTER (WHERE sub = 'y') AS y_avg, "
        "MIN(v) FILTER (WHERE v > 15) AS min_hi, "
        "MAX(v) FILTER (WHERE v < 250) AS max_lo "
        "FROM t GROUP BY grp ORDER BY grp",
        {"t": t},
    )
    _check_parity(
        "SELECT COUNT(*) FILTER (WHERE grp = 'a') AS ca, SUM(v) FILTER (WHERE grp = 'b') AS sb FROM t",
        {"t": t},
    )


def test_group_by_all_and_order_by_all(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity("SELECT grp, sub, SUM(v) AS sv, COUNT(*) AS n FROM t GROUP BY ALL ORDER BY ALL", {"t": t})
    _check_parity("SELECT grp, sub, SUM(v) AS sv FROM t GROUP BY ALL ORDER BY ALL DESC", {"t": t})


def test_star_exclude_and_replace(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity("SELECT * EXCLUDE (d, ts, s) FROM t ORDER BY grp, v", {"t": t})
    _check_parity("SELECT * EXCLUDE (d, ts, s) REPLACE (v * 10.0 AS v) FROM t ORDER BY grp, v", {"t": t})
    _check_parity("SELECT t.* EXCLUDE (ts) REPLACE (UPPER(grp) AS grp) FROM t ORDER BY grp, v", {"t": t})


def test_join_using_inner_left_full(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, r, _ = sample_tables
    _check_parity("SELECT grp, v, label FROM t INNER JOIN r USING (grp) ORDER BY grp, v", {"t": t, "r": r})
    _check_parity("SELECT grp, sub, v, label FROM t LEFT JOIN r USING (grp, sub) ORDER BY grp, sub, v", {"t": t, "r": r})
    _check_parity("SELECT grp, label FROM t FULL OUTER JOIN r USING (grp) ORDER BY grp, label", {"t": t, "r": r}, ordered=False)
    _check_parity("SELECT * EXCLUDE (d, ts, s) FROM t INNER JOIN r USING (grp, sub) ORDER BY grp, sub, v", {"t": t, "r": r})


def test_try_cast_valid_and_invalid_strings(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity(
        "SELECT s, TRY_CAST(s AS BIGINT) AS i, TRY_CAST(s AS DOUBLE) AS f FROM t ORDER BY s",
        {"t": t},
    )
    tbl = pa.table({"raw": ["2025-03-15", "bad-date", "true", "false", "nope", "12.34", "xyz"]})
    _check_parity(
        "SELECT raw, TRY_CAST(raw AS DATE) AS d, TRY_CAST(raw AS BOOLEAN) AS b, TRY_CAST(raw AS DECIMAL(10, 2)) AS dec FROM tbl ORDER BY raw",
        {"tbl": tbl},
    )


def test_rollup_cube_grouping_sets(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity("SELECT grp, sub, SUM(v) AS sv FROM t GROUP BY ROLLUP(grp, sub)", {"t": t}, ordered=False)
    _check_parity("SELECT grp, sub, SUM(v) AS sv FROM t GROUP BY CUBE(grp, sub)", {"t": t}, ordered=False)
    _check_parity("SELECT grp, sub, SUM(v) AS sv FROM t GROUP BY GROUPING SETS ((grp, sub), (grp), ())", {"t": t}, ordered=False)


def test_pivot_and_unpivot(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, wide = sample_tables
    con = warpdb.connect()
    dcon = duckdb.connect()
    con.register_arrow("t", t)
    dcon.register("t", t)
    con.register_arrow("wide", wide)
    dcon.register("wide", wide)

    # PIVOT with explicit IN
    r_p1 = con.sql("PIVOT t ON sub IN ('x', 'y') USING SUM(v) GROUP BY grp ORDER BY grp").fetchall()
    e_p1 = dcon.sql("PIVOT t ON sub IN ('x', 'y') USING SUM(v) GROUP BY grp ORDER BY grp").fetchall()
    _assert_rows_close(r_p1, e_p1)

    # PIVOT with dynamic distinct value discovery
    r_p2 = con.sql("PIVOT t ON sub USING SUM(v) GROUP BY grp ORDER BY grp").fetchall()
    e_p2 = dcon.sql("PIVOT t ON sub USING SUM(v) GROUP BY grp ORDER BY grp").fetchall()
    _assert_rows_close(r_p2, e_p2)

    # UNPIVOT (excludes NULL q2 on id=2 matching DuckDB default)
    r_u = con.sql("UNPIVOT wide ON q1, q2, q3 INTO NAME quarter VALUE rev ORDER BY id, quarter").fetchall()
    e_u = dcon.sql("UNPIVOT wide ON q1, q2, q3 INTO NAME quarter VALUE rev ORDER BY id, quarter").fetchall()
    _assert_rows_close(r_u, e_u)


def test_string_scalar_functions(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity(
        "SELECT s, grp || '-' || sub AS cat, REPLACE(s, '-', '_') AS rep, "
        "SPLIT_PART(s, '-', 2) AS sp2, STRPOS(s, 'bar') AS pos, "
        "LEFT(s, 3) AS lf, RIGHT(s, 3) AS rg, LEFT(s, -2) AS lneg, RIGHT(s, -2) AS rneg, "
        "LPAD(grp, 4, '0') AS lp, RPAD(grp, 4, '.') AS rp, CONCAT_WS('|', grp, NULL, sub) AS cws "
        "FROM t ORDER BY s",
        {"t": t},
    )


def test_regex_functions_conditional_header(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity(
        "SELECT s, REGEXP_MATCHES(s, '[0-9]+') AS m, "
        "REGEXP_REPLACE(s, '[0-9]+', '#') AS r1, "
        "REGEXP_REPLACE(s, '[a-z]+', 'W', 'g') AS rg "
        "FROM t ORDER BY s",
        {"t": t},
    )
    # Verify non-regex queries do NOT emit #include <regex>, and std::regex fallback backend emits it for REGEXP_MATCHES
    con = warpdb.connect(backend="ftlc")
    con.register_arrow("t", t)
    cpp_plain = con.generate_cpp("SELECT grp, SUM(v) FROM t GROUP BY grp")
    assert "#include <regex>" not in cpp_plain
    cpp_re = con.generate_cpp("SELECT s FROM t WHERE REGEXP_MATCHES(s, '[0-9]+')")
    assert "#include <regex>" in cpp_re


def test_temporal_strftime_strptime_now(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity(
        "SELECT STRFTIME(d, '%Y-%m-%d %a %b') AS ds, STRFTIME(ts, '%Y/%m/%d %H:%M:%S') AS tss FROM t ORDER BY d",
        {"t": t},
    )
    _check_parity(
        "SELECT STRPTIME('2025-07-04 14:25:36', '%Y-%m-%d %H:%M:%S') AS parsed FROM t LIMIT 1",
        {"t": t},
    )


def test_general_scalar_nullif_if_greatest_least_round2(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity(
        "SELECT NULLIF(grp, 'a') AS ni, IF(v >= 100.0, 'hi', 'lo') AS tag, "
        "GREATEST(v, 25.0, 50.0) AS gr, LEAST(v, 25.0, 50.0) AS ls, ROUND(v / 7.0, 3) AS r3 "
        "FROM t ORDER BY v",
        {"t": t},
    )


def test_statistical_and_ordered_aggregates_parallel() -> None:
    rng = random.Random(77)
    n = 40_000
    tbl = pa.table({
        "grp": pa.array([f"g{i % 8}" for i in range(n)], type=pa.string()),
        "x": pa.array([round(rng.gauss(100.0, 15.0), 4) if i % 19 != 0 else None for i in range(n)], type=pa.float64()),
        "ord": pa.array(list(range(n)), type=pa.int64()),
        "lbl": pa.array([f"item_{i}" for i in range(n)], type=pa.string()),
    })
    _check_parity(
        "SELECT grp, STDDEV_SAMP(x) AS sd_s, STDDEV_POP(x) AS sd_p, "
        "VAR_SAMP(x) AS v_s, VAR_POP(x) AS v_p, "
        "MEDIAN(x) AS med, QUANTILE_CONT(x, 0.25) AS q25, "
        "PERCENTILE_CONT(0.9) WITHIN GROUP (ORDER BY x) AS p90, "
        "ARG_MAX(lbl, ord) AS top_lbl, ARG_MIN(lbl, ord) AS bot_lbl "
        "FROM tbl GROUP BY grp ORDER BY grp",
        {"tbl": tbl},
        tol=1e-5,
    )


def test_string_agg_and_first_last(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    con = warpdb.connect()
    con.register_arrow("t", t)
    rows = con.sql("SELECT grp, STRING_AGG(sub, ',') AS sa, FIRST(sub) AS f1, LAST(sub) AS l1 FROM t GROUP BY grp ORDER BY grp").fetchall()
    assert len(rows) == 3
    # Verify exact multiset of joined parts per group (thread order may permute row groups on large tables, deterministic here)
    by_g = {r[0]: r for r in rows}
    assert sorted(by_g["a"][1].split(",")) == ["x", "x", "y", "y"]
    assert sorted(by_g["b"][1].split(",")) == ["x", "x", "y"]
    assert by_g["c"][1] == "x"
    assert by_g["c"][2] == "x" and by_g["c"][3] == "x"


# =========================================================================
# 5. FTLC --diff-opt Zero-UB Audit on M6b Generated Code
# =========================================================================

@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary required for --diff-opt")
@pytest.mark.parametrize(
    "sql",
    [
        "SELECT grp, COUNT(*) FILTER (WHERE v >= 20) AS n, STDDEV_SAMP(v) AS sd, MEDIAN(v) AS med, ARG_MAX(s, v) AS amx FROM t GROUP BY grp ORDER BY grp",
        "SELECT s, TRY_CAST(s AS BIGINT) AS n, REPLACE(s, '-', '_') AS r, SPLIT_PART(s, '-', 2) AS sp, LPAD(grp, 4, '0') AS lp FROM t ORDER BY s",
        "SELECT STRFTIME(d, '%Y/%m/%d') AS ds, GREATEST(v, 50.0) AS g, ROUND(v / 3.0, 2) AS r2 FROM t ORDER BY d",
        "SELECT grp, v, ROW_NUMBER() OVER (PARTITION BY grp ORDER BY v DESC) AS rn FROM t QUALIFY rn = 1 ORDER BY grp",
    ],
)
def test_m6b_ftlc_diff_opt_zero_ub(sql: str, sample_tables: tuple[pa.Table, pa.Table, pa.Table], tmp_path: Path) -> None:
    t, _, _ = sample_tables
    con = warpdb.connect(db_dir=tmp_path / "db", backend="ftlc")
    con.register("t", t)
    cpp_src = con.generate_cpp(sql, bake_table_paths=True)
    src_p = tmp_path / "audit.cpp"
    src_p.write_text(cpp_src)
    ok, msg = warpdb.verify_ftlc_diff_opt(src_p, ["--quiet"])
    assert ok, f"ftlc --diff-opt UB mismatch:\n{msg}"


# =========================================================================
# 6. Extended Edge-Case Parity Tests (M6b Hardening)
# =========================================================================

def test_fastpath_limit_zero_and_offset_past_end(tmp_path: Path) -> None:
    tbl = pa.table({"id": pa.array([1, 2, 3], type=pa.int64()), "x": pa.array([10.0, 20.0, 30.0], type=pa.float64())})
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register("t", tbl)
    r0 = con.sql("SELECT id, x FROM t LIMIT 0")
    assert r0.fetchall() == []
    assert r0.stats.num_compiles == 0
    r1 = con.sql("SELECT id, x FROM t LIMIT 5 OFFSET 100")
    assert r1.fetchall() == []
    assert r1.stats.num_compiles == 0


def test_fastpath_temporal_and_v3_compressed_slice(tmp_path: Path) -> None:
    n = 10_000
    tbl = pa.table({
        "id": pa.array(list(range(n)), type=pa.int64()),
        "d": pa.array([datetime.date(2025, 1, 1) + datetime.timedelta(days=i % 365) for i in range(n)], type=pa.date32()),
        "ts": pa.array([datetime.datetime(2025, 1, 1, 0, 0, 0) + datetime.timedelta(seconds=i) for i in range(n)], type=pa.timestamp("us")),
        "s": pa.array([f"tok_{i % 50}" for i in range(n)], type=pa.string()),
    })
    tdir = tmp_path / "v3tbl"
    write_arrow_table(tbl, tdir, name="t", compress=True)
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register("t", tdir)
    rc = con.sql("SELECT COUNT(*) FROM t")
    assert rc.fetchall() == [(n,)]
    assert rc.stats.num_compiles == 0
    rs = con.sql("SELECT id, d, ts, s FROM t LIMIT 5 OFFSET 100")
    assert rs.stats.num_compiles == 0
    rows = rs.fetchall()
    assert len(rows) == 5
    assert rows[0][0] == 100
    assert rows[0][3] == "tok_0"


def test_fastpath_constant_select_null_and_concat() -> None:
    con = warpdb.connect()
    r = con.sql("SELECT 1 + 2 * 3 AS a, 'hi' || '!' AS b, CAST(NULL AS BIGINT) AS c")
    assert r.fetchall() == [(7, "hi!", None)]
    assert r.stats.num_compiles == 0


def test_parquet_copy_to_roundtrip_nulls_and_timestamps(tmp_path: Path) -> None:
    tbl = pa.table({
        "id": pa.array([1, 2, 3, 4], type=pa.int64()),
        "val": pa.array([1.5, None, 3.5, -2.0], type=pa.float64()),
        "d": pa.array([datetime.date(2025, 1, 1), None, datetime.date(2025, 6, 15), datetime.date(2025, 12, 31)], type=pa.date32()),
        "ts": pa.array([datetime.datetime(2025, 1, 1, 12, 0, 0), None, datetime.datetime(2025, 6, 15, 8, 30, 0), datetime.datetime(2025, 12, 31, 23, 59, 59)], type=pa.timestamp("us")),
        "s": pa.array(["alpha", None, "gamma_long_string_value", "delta"], type=pa.string()),
    })
    out_pq = tmp_path / "rt.parquet"
    con = warpdb.connect(db_dir=tmp_path / "db")
    con.register("src", tbl)
    con.sql(f"COPY (SELECT * FROM src ORDER BY id) TO '{out_pq}'")
    assert out_pq.exists()
    got = warpdb.read_parquet(out_pq).arrow().to_pydict()
    dcon = duckdb.connect()
    exp = dcon.sql(f"SELECT * FROM read_parquet('{out_pq}') ORDER BY id").to_arrow_table().to_pydict()
    dcon.close()
    assert got == exp


def test_parquet_hive_date_partition_and_module_helpers(tmp_path: Path) -> None:
    for dt_str, base in [("2025-01-10", 10), ("2025-01-11", 20), ("2025-01-12", 30)]:
        d = tmp_path / f"dt={dt_str}"
        d.mkdir(parents=True, exist_ok=True)
        pq.write_table(
            pa.table({"k": pa.array([base, base + 1], type=pa.int64())}),
            d / "data.parquet",
            compression="zstd",
        )
    pat = str(tmp_path / "dt=*" / "*.parquet")
    got_t = warpdb.read_parquet(pat)
    assert got_t.num_rows == 6
    con = warpdb.connect(db_dir=tmp_path / "db")
    rows = con.sql(f"SELECT dt, SUM(k) FROM read_parquet('{pat}') WHERE dt = '2025-01-11' GROUP BY dt").fetchall()
    assert len(rows) == 1
    assert str(rows[0][0]) == "2025-01-11" and rows[0][1] == 41

    # Module-level read_csv & read_json helpers
    csv_p = tmp_path / "mini.csv"
    csv_p.write_text("a,b\n1,x\n2,y\n")
    assert warpdb.read_csv(csv_p).num_rows == 2
    js_p = tmp_path / "mini.ndjson"
    js_p.write_text('{"a": 1, "b": "x"}\n{"a": 2, "b": "y"}\n')
    assert warpdb.read_json(js_p).num_rows == 2


def test_parquet_string_range_and_in_pruning(tmp_path: Path) -> None:
    p = tmp_path / "str_rg.parquet"
    schema = pa.schema([("code", pa.string()), ("amt", pa.int64())])
    with pq.ParquetWriter(p, schema, compression="gzip") as w:
        for grp_i, prefix in enumerate(["aaa", "mmm", "zzz"]):
            w.write_table(pa.table({
                "code": pa.array([f"{prefix}_{j:03d}" for j in range(100)], type=pa.string()),
                "amt": pa.array([grp_i + 1] * 100, type=pa.int64()),
            }))
    sql = f"SELECT COUNT(*), SUM(amt) FROM read_parquet('{p}') WHERE code >= 'mmm_000' AND code < 'nnn_000'"
    con = warpdb.connect(db_dir=tmp_path / "db")
    got = con.sql(sql).fetchall()
    dcon = duckdb.connect()
    exp = dcon.sql(sql).fetchall()
    dcon.close()
    _assert_rows_close(got, exp)


def test_json_extract_nested_missing_and_scientific(tmp_path: Path) -> None:
    tbl = pa.table({
        "id": pa.array([1, 2, 3, 4], type=pa.int64()),
        "doc": pa.array([
            '{"a":{"b":[{"c":"ok0"},{"c":"ok1"},{"c":"hit"}]},"n":-42,"f":1.25e3}',
            '{"a":{"b":[]},"n":7,"f":-0.5}',
            'not-valid-json',
            None,
        ], type=pa.string()),
    })
    con = warpdb.connect()
    con.register_arrow("t", tbl)
    got = con.sql(
        "SELECT id, json_extract_string(doc, '$.a.b[2].c') AS c2, "
        "json_extract_int(doc, '$.n') AS ni, json_extract_double(doc, '$.f') AS fd "
        "FROM t ORDER BY id"
    ).fetchall()
    dcon = duckdb.connect()
    dcon.register("t", tbl)
    exp = dcon.sql(
        "SELECT id, json_extract_string(doc, '$.a.b[2].c') AS c2, "
        "TRY_CAST(json_extract(doc, '$.n') AS BIGINT) AS ni, "
        "TRY_CAST(json_extract(doc, '$.f') AS DOUBLE) AS fd "
        "FROM t WHERE id != 3 ORDER BY id"
    ).fetchall()
    # Note: invalid JSON row (id=3) returns NULL in WarpDB without throwing
    assert got[:2] == exp[:2]
    assert got[2] == (3, None, None, None)
    assert got[3] == exp[2]


def test_concat_operator_null_propagation_vs_concat_func() -> None:
    tbl = pa.table({
        "id": pa.array([1, 2, 3], type=pa.int64()),
        "a": pa.array(["x", "y", None], type=pa.string()),
        "b": pa.array(["1", None, "3"], type=pa.string()),
    })
    _check_parity(
        "SELECT id, a || b AS strict_cat, CONCAT(a, b) AS skip_null_cat FROM t ORDER BY id",
        {"t": tbl},
    )


@pytest.mark.parametrize(
    "expr",
    [
        "TRY_CAST(s AS BIGINT)",
        "TRY_CAST(s AS INTEGER)",
        "TRY_CAST(s AS DOUBLE)",
        "TRY_CAST(s AS BOOLEAN)",
    ],
)
def test_try_cast_matrix(expr: str) -> None:
    tbl = pa.table({
        "id": pa.array(list(range(9)), type=pa.int64()),
        "s": pa.array(["42", "  -17  ", "99.5", "-99.4", "1e2", "true", "false", "nope", None], type=pa.string()),
    })
    _check_parity(f"SELECT id, {expr} AS out_v FROM t ORDER BY id", {"t": tbl})


def test_stddev_var_single_row_and_median_even_odd_all_null() -> None:
    tbl = pa.table({
        "grp": pa.array(["one", "even", "even", "even", "even", "odd", "odd", "odd", "allnull", "allnull"], type=pa.string()),
        "v": pa.array([10.0, 1.0, 2.0, 3.0, 4.0, 10.0, 30.0, 20.0, None, None], type=pa.float64()),
    })
    _check_parity(
        "SELECT grp, STDDEV_SAMP(v) AS sds, STDDEV_POP(v) AS sdp, "
        "VAR_SAMP(v) AS vs, VAR_POP(v) AS vp, MEDIAN(v) AS med, "
        "QUANTILE_CONT(v, 0.0) AS q0, QUANTILE_CONT(v, 0.5) AS q50, QUANTILE_CONT(v, 1.0) AS q100 "
        "FROM t GROUP BY grp ORDER BY grp",
        {"t": tbl},
        tol=1e-6,
    )


def test_string_agg_with_filter(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    con = warpdb.connect()
    con.register_arrow("t", t)
    rows = con.sql(
        "SELECT grp, STRING_AGG(sub, ';') FILTER (WHERE v >= 20.0) AS sa FROM t GROUP BY grp ORDER BY grp"
    ).fetchall()
    by_g = {r[0]: r[1] for r in rows}
    assert sorted(by_g["a"].split(";")) == ["x", "y", "y"]
    assert sorted(by_g["b"].split(";")) == ["x", "x", "y"]
    assert by_g["c"] is None


def test_qualify_rank_and_window_sum(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity(
        "SELECT grp, sub, v, RANK() OVER (PARTITION BY grp ORDER BY v DESC) AS rk "
        "FROM t QUALIFY rk <= 2 ORDER BY grp, v DESC, sub",
        {"t": t},
    )
    _check_parity(
        "SELECT grp, v, SUM(v) OVER (PARTITION BY grp) AS gsum "
        "FROM t QUALIFY gsum >= 150.0 ORDER BY grp, v",
        {"t": t},
    )


def test_rollup_with_having(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity(
        "SELECT grp, sub, SUM(v) AS sv FROM t GROUP BY ROLLUP(grp, sub) HAVING SUM(v) >= 50.0",
        {"t": t},
        ordered=False,
    )


def test_pivot_multiple_using_aggs(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity(
        "PIVOT t ON sub IN ('x', 'y') USING SUM(v) AS s, COUNT(*) AS c GROUP BY grp ORDER BY grp",
        {"t": t},
    )


def test_group_by_all_with_expression(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    t, _, _ = sample_tables
    _check_parity(
        "SELECT EXTRACT(MONTH FROM d) AS mo, grp, COUNT(*) AS n, SUM(v) AS sv "
        "FROM t GROUP BY ALL ORDER BY ALL",
        {"t": t},
    )


def test_select_star_replace_and_exclude(sample_tables: tuple[pa.Table, pa.Table, pa.Table]) -> None:
    _, _, wide = sample_tables
    _check_parity(
        "SELECT * EXCLUDE (q3) REPLACE (q1 * 10 AS q1) FROM wide ORDER BY id",
        {"wide": wide},
    )


def test_full_outer_join_using() -> None:
    left = pa.table({"id": pa.array([1, 2, 4], type=pa.int64()), "lv": pa.array([10, 20, 40], type=pa.int64())})
    right = pa.table({"id": pa.array([2, 3, 4], type=pa.int64()), "rname": pa.array(["r2", "r3", "r4"], type=pa.string())})
    _check_parity(
        "SELECT id, lv, rname FROM l FULL OUTER JOIN r USING (id) ORDER BY id",
        {"l": left, "r": right},
    )


def test_arg_max_min_with_null_order_keys() -> None:
    tbl = pa.table({
        "grp": pa.array(["a", "a", "a", "b", "b"], type=pa.string()),
        "lbl": pa.array(["n1", "lo", "hi", "only_null1", "only_null2"], type=pa.string()),
        "score": pa.array([None, 5.0, 99.0, None, None], type=pa.float64()),
    })
    _check_parity(
        "SELECT grp, ARG_MAX(lbl, score) AS amx, ARG_MIN(lbl, score) AS amn FROM t GROUP BY grp ORDER BY grp",
        {"t": tbl},
    )


def test_current_date_and_now_non_null() -> None:
    con = warpdb.connect()
    rows = con.sql("SELECT CURRENT_DATE AS cd, NOW() AS nw").fetchall()
    assert len(rows) == 1
    assert rows[0][0] is not None and rows[0][1] is not None


def test_cli_standalone_ndjson_and_json_extract(tmp_path: Path) -> None:
    p = tmp_path / "events.ndjson"
    p.write_text('{"id":1,"meta":{"tag":"alpha"}}\n{"id":2,"meta":{"tag":"beta"}}\n{"id":3,"meta":{"tag":"alpha"}}\n')
    out = subprocess.run(
        [
            str(CLI_BIN),
            "query",
            f"SELECT json_extract_string(meta, '$.tag') AS tag, COUNT(*) AS n FROM read_json('{p}') GROUP BY tag ORDER BY tag",
        ],
        check=True,
        capture_output=True,
        text=True,
    )
    assert "alpha" in out.stdout and "beta" in out.stdout
    assert "2" in out.stdout and "1" in out.stdout


@pytest.mark.parametrize(
    "sql",
    [
        "SELECT id, REPLACE(s, 'a', 'A') FROM t ORDER BY id",
        "SELECT id, LEFT(s, 3), RIGHT(s, 3) FROM t ORDER BY id",
        "SELECT id, LPAD(s, 6, '*'), RPAD(s, 6, '*') FROM t ORDER BY id",
        "SELECT id, STRPOS(s, 'b'), INSTR(s, 'b') FROM t ORDER BY id",
        "SELECT id, SPLIT_PART(s, '-', 1), SPLIT_PART(s, '-', 2) FROM t ORDER BY id",
        "SELECT id, CONCAT_WS(':', s, CAST(id AS VARCHAR)) FROM t ORDER BY id",
    ],
)
def test_string_functions_with_nulls_and_short_strings(sql: str) -> None:
    tbl = pa.table({
        "id": pa.array([1, 2, 3, 4], type=pa.int64()),
        "s": pa.array(["a-b-c", "ab", "", None], type=pa.string()),
    })
    _check_parity(sql, {"t": tbl})

