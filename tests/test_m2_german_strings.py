"""Milestone 2 differential parity tests for Umbra 16-byte German strings vs DuckDB."""

from __future__ import annotations

import math
import platform
from pathlib import Path
from typing import Any, List, Sequence, Tuple

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import warpdb
from warpdb.types import WarpType

from conftest import available_parity_backends, default_backend

FALLBACK_BACKEND = "clang" if platform.system() == "Darwin" else "gcc"
BACKENDS = available_parity_backends()


def _assert_rows_match(got: Sequence[Tuple[Any, ...]], expected: Sequence[Tuple[Any, ...]], tol: float = 1e-6) -> None:
    assert len(got) == len(expected), f"Row count mismatch: got {len(got)} vs expected {len(expected)}"
    for idx, (gr, er) in enumerate(zip(got, expected)):
        assert len(gr) == len(er)
        for ci, (gv, ev) in enumerate(zip(gr, er)):
            if ev is None:
                assert gv is None, f"Row {idx} col {ci}: expected NULL, got {gv!r}"
            elif isinstance(ev, float) or isinstance(gv, float):
                assert gv is not None
                assert math.isclose(float(gv), float(ev), rel_tol=tol, abs_tol=tol), f"{gv} != {ev}"
            else:
                assert gv == ev, f"Row {idx} col {ci}: {gv!r} != {ev!r}"


@pytest.fixture(scope="module")
def gs_env(tmp_path_factory: pytest.TempPathFactory):
    root = tmp_path_factory.mktemp("warpdb_gs")
    rng = np.random.default_rng(20260201)
    n = 6000

    # Mix empty, <=4B, 5-12B inline, >12B heap, UTF-8, and NULL strings
    vocab_short = ["", "a", "ab", "prod", "alpha_1", "beta_123456", "gamma_xy"]
    vocab_long = [
        "prod_category_alpha_0001",
        "prod_category_beta_0002",
        "prod_special_mid_item_99",
        "svc_telemetry_node_0042",
        "svc_mid_cluster_east_99",
        "  padded_MixedCase_LongString_123  ",
        "utf8_caf\u00e9_long_identifier_77",
    ]
    all_v = vocab_short + vocab_long

    skus = [all_v[int(x)] for x in rng.integers(0, len(all_v), size=n)]
    hi_str = [f"prod_{int(k):05d}_item_long" if (k % 3 == 0) else f"item_{int(k):05d}" for k in rng.integers(0, 5000, size=n)]
    opt_str = [None if i % 11 == 0 else skus[i] for i in range(n)]
    val = np.round(rng.uniform(1.0, 100.0, size=n), 2).astype(np.float64)

    items_tbl = pa.table(
        {
            "id": pa.array(np.arange(n, dtype=np.int64)),
            "sku": pa.array(skus, type=pa.string()),
            "hi_str": pa.array(hi_str, type=pa.string()),
            "opt_str": pa.array(opt_str, type=pa.string()),
            "val": pa.array(val, type=pa.float64()),
        }
    )

    dim_tbl = pa.table(
        {
            "sku": pa.array(vocab_short[1:] + vocab_long[:4], type=pa.string()),
            "weight": pa.array(np.linspace(1.0, 2.0, len(vocab_short) - 1 + 4), type=pa.float64()),
        }
    )

    wcon = warpdb.connect(root / "wdb", backend=default_backend())
    h_items = wcon.register("items", items_tbl, string_mode="german")
    h_dim = wcon.register("dim_s", dim_tbl, string_mode="german")
    assert h_items.col("sku").dtype is WarpType.GERMAN_STRING
    assert h_items.col("hi_str").dtype is WarpType.GERMAN_STRING
    assert h_dim.col("sku").dtype is WarpType.GERMAN_STRING

    dcon = duckdb.connect(":memory:")
    dcon.register("items", items_tbl)
    dcon.register("dim_s", dim_tbl)

    yield wcon, dcon, root
    wcon.close()
    dcon.close()


GS_QUERIES: List[Tuple[str, str]] = [
    ("gs01_eq_inline", "SELECT COUNT(*) AS n, SUM(val) AS s FROM items WHERE sku = 'alpha_1'"),
    ("gs02_eq_heap", "SELECT COUNT(*) AS n, SUM(val) AS s FROM items WHERE sku = 'prod_category_alpha_0001'"),
    ("gs03_eq_empty", "SELECT COUNT(*) AS n FROM items WHERE sku = ''"),
    ("gs04_neq_lt_gt", "SELECT COUNT(*) AS n FROM items WHERE sku >= 'beta_123456' AND sku < 'svc_telemetry_node_0042'"),
    ("gs05_in_list", "SELECT COUNT(*) AS n FROM items WHERE sku IN ('a', 'prod_category_alpha_0001', 'utf8_caf\u00e9_long_identifier_77')"),
    ("gs06_like_prefix_fast", "SELECT COUNT(*) AS n, SUM(val) AS s FROM items WHERE sku LIKE 'prod_%'"),
    ("gs07_like_suffix_sub", "SELECT COUNT(*) AS n FROM items WHERE sku LIKE '%_99' OR sku LIKE '%_mid_%'"),
    ("gs08_ilike_not", "SELECT COUNT(*) AS n FROM items WHERE sku NOT ILIKE '%MIXEDCASE%' AND sku ILIKE 'PROD%'"),
    ("gs09_string_funcs", "SELECT LENGTH(sku) AS l, LOWER(TRIM(sku)) AS lo, UPPER(SUBSTRING(sku, 1, 5)) AS sub FROM items WHERE id < 25 ORDER BY id ASC"),
    ("gs10_concat_pipe", "SELECT CONCAT(sku, ':', 'ok') AS c1, sku || '_end' AS c2 FROM items WHERE id < 15 ORDER BY id ASC"),
    ("gs11_groupby_sort", "SELECT sku, COUNT(*) AS n, SUM(val) AS s FROM items GROUP BY sku ORDER BY sku ASC"),
    ("gs12_groupby_highcard", "SELECT hi_str, COUNT(*) AS n, SUM(val) AS s FROM items WHERE hi_str LIKE 'prod_%' GROUP BY hi_str ORDER BY s DESC, hi_str ASC LIMIT 15"),
    ("gs13_nullable_groupby", "SELECT opt_str, COUNT(*) AS n, MIN(sku) AS mn, MAX(sku) AS mx FROM items GROUP BY opt_str ORDER BY opt_str ASC NULLS LAST"),
    ("gs14_count_distinct", "SELECT COUNT(DISTINCT sku) AS ds, COUNT(DISTINCT hi_str) AS dh FROM items WHERE id < 1000"),
    ("gs15_hash_join_gs", "SELECT d.sku, COUNT(*) AS n, SUM(i.val * d.weight) AS s FROM items i INNER JOIN dim_s d ON i.sku = d.sku GROUP BY d.sku ORDER BY d.sku ASC"),
    ("gs16_left_join_gs", "SELECT COUNT(*) AS tot, COUNT(d.weight) AS matched FROM items i LEFT JOIN dim_s d ON i.sku = d.sku"),
]


@pytest.mark.parametrize("backend", BACKENDS)
@pytest.mark.parametrize("name,sql", GS_QUERIES, ids=[q[0] for q in GS_QUERIES])
def test_german_string_parity(gs_env, backend: str, name: str, sql: str) -> None:
    wcon, dcon, _ = gs_env
    res = wcon.sql(sql, backend=backend)
    expected = dcon.execute(sql).fetchall()
    _assert_rows_match(res.fetchall(), expected)


def test_german_string_prefix_zone_map_pruning_and_auto_mode(tmp_path: Path) -> None:
    # 200,000 sorted high-cardinality strings -> auto selects GERMAN_STRING + prunes 3 of 4 row groups!
    n = 200_000
    prefixes = ["aaa_", "mmm_", "ppp_", "zzz_"]
    strs = [f"{prefixes[i // 65_536]}{i:06d}_long_payload_value" for i in range(n)]
    tbl = pa.table({"k": pa.array(strs, type=pa.string()), "v": pa.array(np.ones(n, dtype=np.float64))})

    dcon = duckdb.connect(":memory:")
    dcon.register("s_tbl", tbl)

    with warpdb.connect(tmp_path / "gs_zm", backend=default_backend()) as con:
        h = con.register("s_tbl", tbl)  # string_mode="auto"
        assert h.col("k").dtype is WarpType.GERMAN_STRING

        q_eq = "SELECT COUNT(*) AS n, SUM(v) AS s FROM s_tbl WHERE k = 'zzz_199000_long_payload_value'"
        r_eq = con.sql(q_eq)
        assert r_eq.stats.row_groups_total == 4
        assert r_eq.stats.row_groups_scanned == 1
        assert r_eq.stats.row_groups_pruned == 3
        _assert_rows_match(r_eq.fetchall(), dcon.execute(q_eq).fetchall())

        q_like = "SELECT COUNT(*) AS n FROM s_tbl WHERE k LIKE 'zzz_%'"
        r_like = con.sql(q_like)
        assert r_like.stats.row_groups_pruned >= 2
        _assert_rows_match(r_like.fetchall(), dcon.execute(q_like).fetchall())

    dcon.close()
