"""Tests for WarpDB v1.3.0 Stage 2.1: Nested Columnar Types (LIST, STRUCT, MAP),
Dremel Parquet rep/def reader & writer, nested JSON preservation, STRUCT field
projection pushdown, UNNEST, ARRAY_AGG, and zero-overhead flat codegen.
"""

from __future__ import annotations

import json
import subprocess
from pathlib import Path

import duckdb
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

import warpdb

REPO_ROOT = Path(__file__).resolve().parent.parent
CLI_BIN = REPO_ROOT / "build" / "warpdb"


def _norm_val(v):
    if isinstance(v, list):
        # PyArrow MAP values arrive as list[tuple[k, v]]; normalize to dict for DuckDB comparison
        if v and all(isinstance(x, tuple) and len(x) == 2 for x in v):
            return {k: _norm_val(val) for k, val in v}
        return [_norm_val(x) for x in v]
    if isinstance(v, dict):
        return {k: _norm_val(val) for k, val in v.items()}
    if isinstance(v, tuple):
        return tuple(_norm_val(x) for x in v)
    return v


def _assert_duckdb_parity(wcon: warpdb.Connection, dcon: duckdb.DuckDBPyConnection, sql: str) -> None:
    w_pa = wcon.sql(sql).arrow()
    d_pa = dcon.sql(sql).arrow().read_all()
    assert w_pa.num_rows == d_pa.num_rows, f"Row count mismatch for {sql}: WarpDB={w_pa.num_rows} DuckDB={d_pa.num_rows}"
    w_rows = []
    d_rows = []
    for r in range(w_pa.num_rows):
        w_row = []
        d_row = []
        for c in range(w_pa.num_columns):
            wv = w_pa.column(c)[r].as_py()
            dv = d_pa.column(c)[r].as_py()
            if pa.types.is_map(w_pa.schema.field(c).type) and isinstance(wv, list):
                wv = dict(wv)
            if pa.types.is_map(d_pa.schema.field(c).type) and isinstance(dv, list):
                dv = dict(dv)
            w_row.append(_norm_val(wv))
            d_row.append(_norm_val(dv))
        w_rows.append(tuple(w_row))
        d_rows.append(tuple(d_row))
    assert w_rows == d_rows, f"Mismatch for SQL:\n  {sql}\n  WarpDB: {w_rows}\n  DuckDB: {d_rows}"


def test_nested_literals_constructors_subscripts_and_functions() -> None:
    wcon = warpdb.connect()
    dcon = duckdb.connect()

    queries = [
        "SELECT [10, 20, 30] AS a, ARRAY[1, 2] AS b, LIST_VALUE('x', 'y') AS c",
        "SELECT [10, 20, 30][1] AS f1, [10, 20, 30][3] AS f3, [10, 20, 30][0] AS f0, [10, 20, 30][5] AS f5",
        "SELECT {'a': 42, 'b': 'hello'} AS s, STRUCT_PACK(x := 7, y := 2.5) AS sp",
        "SELECT ({'a': 42, 'b': 'hello'}).a AS sa, ({'a': 42, 'b': 'hello'}).b AS sb",
        "SELECT MAP {'k1': 10, 'k2': 20} AS m",
        "SELECT (MAP {'k1': 10, 'k2': 20})['k1'] AS v1, (MAP {'k1': 10, 'k2': 20})['missing'] AS vm",
        "SELECT MAP_EXTRACT(MAP {'k1': 10, 'k2': 20}, 'k1') AS e1, MAP_EXTRACT(MAP {'k1': 10, 'k2': 20}, 'missing') AS e2",
        "SELECT MAP(['a', 'b'], [100, 200])['b'] AS mb",
        "SELECT LEN([1, 2, 3, 4]) AS l1, ARRAY_LENGTH([]) AS l0, CARDINALITY(MAP {'a': 1, 'b': 2}) AS lm",
        "SELECT LIST_CONTAINS([10, 20, 30], 20) AS c1, LIST_CONTAINS([10, 20, 30], 99) AS c0",
        "SELECT LIST_SUM([10, 20, 30]) AS s, LIST_MIN([30, 10, 20]) AS mn, LIST_MAX([30, 10, 20]) AS mx, LIST_AVG([10, 20, 30]) AS av",
        "SELECT LIST_SORT([30, 10, 20, 10]) AS srt, LIST_SORT(LIST_DISTINCT([30, 10, 20, 10])) AS dst",
        "SELECT LIST_CONCAT([1, 2], [3, 4]) AS cc",
    ]
    for q in queries:
        _assert_duckdb_parity(wcon, dcon, q)
    # Also verify WarpDB accepts LEN(map) as an ergonomic alias for CARDINALITY(map)
    assert wcon.sql("SELECT LEN(MAP {'a': 1, 'b': 2})").fetchall() == [(2,)]


def test_arrow_roundtrip_list_struct_map_with_nulls() -> None:
    tbl = pa.table(
        {
            "id": pa.array([1, 2, 3, 4], type=pa.int64()),
            "nums": pa.array([[10, 20, 30], [], None, [5, None, 15]], type=pa.list_(pa.int64())),
            "tags": pa.array([["red", "blue"], ["green"], None, []], type=pa.list_(pa.string())),
            "matrix": pa.array([[[1, 2], [3]], [[]], None, [[4, 5]]], type=pa.list_(pa.list_(pa.int64()))),
            "meta": pa.array(
                [
                    {"name": "alpha", "score": 9.5},
                    {"name": "beta", "score": None},
                    None,
                    {"name": None, "score": 1.25},
                ],
                type=pa.struct([("name", pa.string()), ("score", pa.float64())]),
            ),
            "kv": pa.array(
                [
                    [("a", 1), ("b", 2)],
                    [],
                    None,
                    [("a", 10), ("c", None)],
                ],
                type=pa.map_(pa.string(), pa.int64()),
            ),
        }
    )

    wcon = warpdb.connect()
    dcon = duckdb.connect()
    wcon.register_arrow("t", tbl)
    dcon.register("t", tbl)

    # Full Arrow C Data Interface round-trip
    out_pa = wcon.sql("SELECT id, nums, tags, matrix, meta, kv FROM t ORDER BY id").arrow()
    assert out_pa.num_rows == 4
    assert out_pa["nums"].to_pylist() == [[10, 20, 30], [], None, [5, None, 15]]
    assert out_pa["tags"].to_pylist() == [["red", "blue"], ["green"], None, []]
    assert out_pa["matrix"].to_pylist() == [[[1, 2], [3]], [[]], None, [[4, 5]]]
    assert out_pa["meta"].to_pylist() == [
        {"name": "alpha", "score": 9.5},
        {"name": "beta", "score": None},
        None,
        {"name": None, "score": 1.25},
    ]
    assert out_pa["kv"].to_pylist() == [[("a", 1), ("b", 2)], [], None, [("a", 10), ("c", None)]]

    # Differential queries against DuckDB
    queries = [
        "SELECT id, LEN(nums) AS ln, nums[1] AS n1, nums[2] AS n2, LIST_SUM(nums) AS sm, LIST_MIN(nums) AS mn, LIST_MAX(nums) AS mx FROM t ORDER BY id",
        "SELECT id, LIST_CONTAINS(tags, 'blue') AS has_blue, tags[1] AS t1 FROM t ORDER BY id",
        "SELECT id, meta.name AS mn, meta.score AS ms FROM t ORDER BY id",
        "SELECT id, kv['a'] AS ka, kv['z'] AS kz, CARDINALITY(kv) AS kl FROM t ORDER BY id",
        "SELECT id, MAP_EXTRACT(kv, 'a') AS ea FROM t ORDER BY id",
        "SELECT id, matrix[1][2] AS m12 FROM t ORDER BY id",
    ]
    for q in queries:
        _assert_duckdb_parity(wcon, dcon, q)
    # Also verify WarpDB accepts LEN(map) as an ergonomic alias for CARDINALITY(map)
    assert wcon.sql("SELECT id, LEN(kv) FROM t ORDER BY id").fetchall() == [(1, 2), (2, 0), (3, None), (4, 2)]


def test_array_agg_and_unnest_select_and_from() -> None:
    tbl = pa.table(
        {
            "grp": pa.array(["a", "a", "a", "b", "b"], type=pa.string()),
            "v": pa.array([30, 10, 20, 5, None], type=pa.int64()),
        }
    )
    wcon = warpdb.connect()
    dcon = duckdb.connect()
    wcon.register("items", tbl)
    dcon.register("items", tbl)

    _assert_duckdb_parity(
        wcon,
        dcon,
        "SELECT grp, LIST_SORT(ARRAY_AGG(v)) AS vals, LIST_SUM(LIST(v)) AS s FROM items GROUP BY grp ORDER BY grp",
    )

    # Standalone FROM UNNEST(...) and SELECT UNNEST(...)
    _assert_duckdb_parity(wcon, dcon, "SELECT x FROM UNNEST([10, 20, 30]) AS u(x) ORDER BY x")
    _assert_duckdb_parity(wcon, dcon, "SELECT UNNEST([100, 200, 300]) AS x ORDER BY x")

    # Table UNNEST in SELECT and lateral FROM ..., UNNEST(...)
    ntbl = pa.table(
        {
            "id": pa.array([1, 2, 3, 4], type=pa.int64()),
            "tags": pa.array([["x", "y"], [], None, ["z"]], type=pa.list_(pa.string())),
        }
    )
    wcon.register("nt", ntbl)
    dcon.register("nt", ntbl)

    _assert_duckdb_parity(wcon, dcon, "SELECT id, UNNEST(tags) AS tag FROM nt ORDER BY id, tag")
    _assert_duckdb_parity(
        wcon,
        dcon,
        "SELECT nt.id, u.tag FROM nt, UNNEST(nt.tags) AS u(tag) WHERE u.tag != 'y' ORDER BY nt.id, u.tag",
    )


def test_struct_field_projection_pushdown_and_zero_flat_regression(tmp_path: Path) -> None:
    """Verify .warpdb v5 STRUCT field projection pushdown never opens sibling field files
    and emits zero WarpNested runtime lines on flat or pushed-down scalar queries.
    """
    tbl = pa.table(
        {
            "id": pa.array([1, 2, 3, 4], type=pa.int64()),
            "info": pa.array(
                [
                    {"a": 100, "unused_heavy": "should_never_be_opened_1"},
                    {"a": 200, "unused_heavy": "should_never_be_opened_2"},
                    None,
                    {"a": 400, "unused_heavy": "should_never_be_opened_4"},
                ],
                type=pa.struct([("a", pa.int64()), ("unused_heavy", pa.string())]),
            ),
        }
    )
    db_dir = tmp_path / "db"
    wcon = warpdb.connect(db_dir)
    wcon.register("s_tbl", tbl)

    # Locate the persisted .warpdb v5 table directory and verify version == 5
    tdir = db_dir / "s_tbl"
    meta_path = tdir / "table.meta.json"
    if not meta_path.exists():
        # Check v4 segment directory if managed via CREATE TABLE
        seg_metas = list(tdir.rglob("table.meta.json"))
        assert seg_metas, f"Expected table.meta.json under {tdir}"
        meta_path = seg_metas[0]
        tdir = meta_path.parent
    meta = json.loads(meta_path.read_text(encoding="utf-8"))
    assert meta["version"] == 5

    # Remove the sibling field `unused_heavy` file completely!
    info_col = [c for c in meta["columns"] if c["name"] == "info"][0]
    unused_child = [ch for ch in info_col["children"] if ch["name"] == "unused_heavy"][0]
    unused_file = tdir / unused_child["data_file"]
    assert unused_file.exists()
    unused_file.unlink()
    if unused_child.get("blob_file"):
        (tdir / unused_child["blob_file"]).unlink(missing_ok=True)

    # SELECT id, info.a must still succeed with exact NULL propagation for row 3 (parent NULL struct)!
    got = wcon.sql("SELECT id, info.a AS ia FROM s_tbl ORDER BY id").fetchall()
    assert got == [(1, 100), (2, 200), (3, None), (4, 400)]

    # Verify emitted C++ for pushed-down scalar struct field AND flat query contains ZERO WarpNested references!
    flat_tbl = pa.table({"k": [1, 2, 3], "v": [10.0, 20.0, 30.0]})
    wcon.register("flat_t", flat_tbl)
    c_push = tmp_path / "cache_push"
    c_flat = tmp_path / "cache_flat"
    from conftest import fallback_backend, has_ftlc
    sub_be = "ftlc" if has_ftlc() else fallback_backend()
    w_push = warpdb.connect(db_dir, cache_dir=c_push)
    w_push.sql("SET jit_threshold = 0")
    assert w_push.sql("SELECT id, info.a FROM s_tbl ORDER BY id", backend=sub_be).fetchall() == [(1, 100), (2, 200), (3, None), (4, 400)]
    push_cpps = list(c_push.glob("q_*.cpp"))
    assert len(push_cpps) == 1
    push_src = push_cpps[0].read_text(encoding="utf-8")
    assert "WarpNested" not in push_src
    assert unused_child["data_file"] not in push_src

    w_flat = warpdb.connect(db_dir, cache_dir=c_flat)
    w_flat.sql("SET jit_threshold = 0")
    assert w_flat.sql("SELECT SUM(v) FROM flat_t WHERE k > 1", backend=sub_be).fetchall() == [(50.0,)]
    flat_cpps = list(c_flat.glob("q_*.cpp"))
    assert len(flat_cpps) == 1
    assert "WarpNested" not in flat_cpps[0].read_text(encoding="utf-8")


def test_parquet_dremel_3level_2level_and_copy_roundtrip(tmp_path: Path) -> None:
    tbl = pa.table(
        {
            "id": pa.array([1, 2, 3, 4], type=pa.int64()),
            "nums": pa.array([[10, 20], [], None, [7, None, 9]], type=pa.list_(pa.int64())),
            "nested_nums": pa.array([[[1, 2], [3]], [[]], None, [[4]]], type=pa.list_(pa.list_(pa.int64()))),
            "rec": pa.array(
                [
                    {"k": "a", "v": 100},
                    {"k": "b", "v": None},
                    None,
                    {"k": "d", "v": 400},
                ],
                type=pa.struct([("k", pa.string()), ("v", pa.int64())]),
            ),
            "items": pa.array(
                [
                    [{"sku": "s1", "qty": 2}, {"sku": "s2", "qty": 5}],
                    [],
                    None,
                    [{"sku": "s3", "qty": 1}],
                ],
                type=pa.list_(pa.struct([("sku", pa.string()), ("qty", pa.int64())])),
            ),
            "props": pa.array(
                [
                    [("env", "prod"), ("tier", "1")],
                    [],
                    None,
                    [("env", "dev")],
                ],
                type=pa.map_(pa.string(), pa.string()),
            ),
        }
    )

    # 1. Standard 3-level Parquet (PyArrow default)
    pq3 = tmp_path / "nested_3level.parquet"
    pq.write_table(tbl, pq3, use_compliant_nested_type=True)

    # 2. Legacy 2-level / non-compliant Parquet
    pq2 = tmp_path / "nested_2level.parquet"
    pq.write_table(
        pa.table({"id": [1, 2, 3], "nums": [[1, 2, 3], [], [9]]}),
        pq2,
        use_compliant_nested_type=False,
    )

    wcon = warpdb.connect()
    dcon = duckdb.connect()

    _assert_duckdb_parity(wcon, dcon, f"SELECT id, nums, nested_nums, rec, items, props FROM '{pq3}' ORDER BY id")
    _assert_duckdb_parity(wcon, dcon, f"SELECT id, rec.k AS rk, rec.v AS rv, LEN(nums) AS ln, props['env'] AS env FROM '{pq3}' ORDER BY id")
    _assert_duckdb_parity(wcon, dcon, f"SELECT id, nums, LIST_SUM(nums) AS sm FROM '{pq2}' ORDER BY id")

    # 3. WarpDB native COPY TO PARQUET with nested columns -> read back by PyArrow, DuckDB, and WarpDB!
    out_pq = tmp_path / "warp_out_nested.parquet"
    wcon.sql(f"COPY (SELECT id, nums, rec, props FROM '{pq3}' ORDER BY id) TO '{out_pq}'")
    pa_back = pq.read_table(out_pq)
    assert pa_back["id"].to_pylist() == [1, 2, 3, 4]
    assert pa_back["nums"].to_pylist() == [[10, 20], [], None, [7, None, 9]]
    assert pa_back["rec"].to_pylist() == [
        {"k": "a", "v": 100},
        {"k": "b", "v": None},
        None,
        {"k": "d", "v": 400},
    ]
    assert pa_back["props"].to_pylist() == [[("env", "prod"), ("tier", "1")], [], None, [("env", "dev")]]
    _assert_duckdb_parity(wcon, dcon, f"SELECT id, nums, rec, props FROM '{out_pq}' ORDER BY id")


def test_nested_json_preservation_and_export(tmp_path: Path) -> None:
    p = tmp_path / "events_nested.jsonl"
    rows = [
        {"id": 1, "user": {"name": "alice", "age": 31}, "tags": ["rust", "cpp"]},
        {"id": 2, "user": {"name": "bob", "age": 27}, "tags": ["sql"]},
        {"id": 3, "user": None, "tags": []},
    ]
    p.write_text("\n".join(json.dumps(r) for r in rows) + "\n", encoding="utf-8")

    wcon = warpdb.connect()
    dcon = duckdb.connect()

    # Native structured field access & list ops
    _assert_duckdb_parity(
        wcon,
        dcon,
        f"SELECT id, user.name AS uname, user.age AS uage, tags[1] AS t1, LEN(tags) AS nt FROM read_json('{p}') ORDER BY id",
    )
    # UNNEST on JSON array
    _assert_duckdb_parity(
        wcon,
        dcon,
        f"SELECT id, UNNEST(tags) AS tag FROM read_json('{p}') ORDER BY id, tag",
    )
    # Legacy JSONPath extraction still works seamlessly on nested JSON columns!
    got_jp = wcon.sql(
        f"SELECT id, user->>'$.name' AS uname, json_extract_int(user, '$.age') AS uage FROM read_json('{p}') ORDER BY id"
    ).fetchall()
    assert got_jp == [(1, "alice", 31), (2, "bob", 27), (3, None, None)]

    # Export nested columns back to JSONL
    out_js = tmp_path / "exported_nested.jsonl"
    wcon.sql(f"COPY (SELECT id, user, tags FROM read_json('{p}') ORDER BY id) TO '{out_js}'")
    parsed = [json.loads(line) for line in out_js.read_text(encoding="utf-8").strip().splitlines()]
    assert parsed == rows
