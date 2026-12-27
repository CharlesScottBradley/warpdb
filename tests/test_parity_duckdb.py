"""Exhaustive differential parity suite against DuckDB across both FTLC and Clang/GCC backends."""

from __future__ import annotations

import datetime
import math
import platform
from pathlib import Path
from typing import Any, List, Sequence, Tuple

import duckdb
import numpy as np
import polars as pl
import pyarrow as pa
import pyarrow.csv as pa_csv
import pyarrow.parquet as pa_parquet
import pytest

import warpdb

from conftest import available_parity_backends, default_backend

FALLBACK_BACKEND = "clang" if platform.system() == "Darwin" else "gcc"
BACKENDS = available_parity_backends()


def _assert_rows_match(
    got: Sequence[Tuple[Any, ...]],
    expected: Sequence[Tuple[Any, ...]],
    *,
    ordered: bool = True,
    tol: float = 1e-6,
) -> None:
    assert len(got) == len(expected), f"Row count mismatch: got {len(got)} vs expected {len(expected)}"
    if not ordered:
        def _sort_key(row: Tuple[Any, ...]) -> Tuple[Any, ...]:
            out = []
            for v in row:
                if v is None:
                    out.append((1, ""))
                elif isinstance(v, float):
                    out.append((0, round(v, 5)))
                else:
                    out.append((0, str(v)))
            return tuple(out)
        got = sorted(got, key=_sort_key)
        expected = sorted(expected, key=_sort_key)

    for idx, (gr, er) in enumerate(zip(got, expected)):
        assert len(gr) == len(er), f"Row {idx} width mismatch: {gr} vs {er}"
        for ci, (gv, ev) in enumerate(zip(gr, er)):
            if ev is None:
                assert gv is None, f"Row {idx} col {ci}: expected NULL, got {gv!r}"
            elif isinstance(ev, float) or isinstance(gv, float):
                assert gv is not None, f"Row {idx} col {ci}: expected {ev}, got NULL"
                gf, ef = float(gv), float(ev)
                assert math.isclose(gf, ef, rel_tol=tol, abs_tol=tol), (
                    f"Row {idx} col {ci}: float mismatch {gf} vs {ef}"
                )
            else:
                assert gv == ev, f"Row {idx} col {ci}: value mismatch {gv!r} vs {ev!r}"


@pytest.fixture(scope="module")
def parity_env(tmp_path_factory: pytest.TempPathFactory):
    root = tmp_path_factory.mktemp("warpdb_parity")
    rng = np.random.default_rng(20261225)
    n = 4000
    base_date = datetime.date(2024, 1, 1)

    ids = np.arange(n, dtype=np.int64)
    cat = rng.integers(0, 12, size=n, dtype=np.int32)
    dim_id = rng.integers(0, 200, size=n, dtype=np.int32)
    qty = rng.integers(1, 50, size=n, dtype=np.int32)
    price = np.round(rng.uniform(5.0, 200.0, size=n), 2).astype(np.float64)
    disc = np.round(rng.uniform(0.0, 0.25, size=n), 2).astype(np.float64)
    flag = (rng.random(n) < 0.35)
    dates = [base_date + datetime.timedelta(days=int(x)) for x in rng.integers(0, 365, size=n)]
    regions_vocab = ["north", "south", "east", "west", "central", "northeast"]
    region_list = [regions_vocab[int(x)] for x in rng.integers(0, len(regions_vocab), size=n)]

    # Nullable columns
    opt_val = [None if i % 7 == 0 else float(round(price[i] * 0.5, 2)) for i in range(n)]
    opt_grp = [None if i % 11 == 0 else int(cat[i] % 4) for i in range(n)]
    opt_str = [None if i % 9 == 0 else region_list[i] for i in range(n)]

    sales_tbl = pa.table(
        {
            "id": pa.array(ids, type=pa.int64()),
            "cat": pa.array(cat, type=pa.int32()),
            "dim_id": pa.array(dim_id, type=pa.int32()),
            "qty": pa.array(qty, type=pa.int32()),
            "price": pa.array(price, type=pa.float64()),
            "disc": pa.array(disc, type=pa.float64()),
            "flag": pa.array(flag, type=pa.bool_()),
            "dt": pa.array(dates, type=pa.date32()),
            "region": pa.array(region_list, type=pa.string()),
            "opt_val": pa.array(opt_val, type=pa.float64()),
            "opt_grp": pa.array(opt_grp, type=pa.int32()),
            "opt_str": pa.array(opt_str, type=pa.string()),
        }
    )

    # Dimension table (150 keys, some missing for LEFT/ANTI, some duplicated for 1-to-many INNER)
    d_keys = list(range(0, 150)) + [10, 20, 30]
    d_tier = [int(k % 5) for k in d_keys]
    d_mult = [round(1.0 + 0.1 * (k % 7), 2) for k in d_keys]
    d_label = [f"tier_{k % 5}" for k in d_keys]
    dim_tbl = pa.table(
        {
            "dim_id": pa.array(d_keys, type=pa.int32()),
            "tier": pa.array(d_tier, type=pa.int32()),
            "mult": pa.array(d_mult, type=pa.float64()),
            "label": pa.array(d_label, type=pa.string()),
        }
    )

    empty_tbl = pa.table(
        {
            "id": pa.array([], type=pa.int64()),
            "val": pa.array([], type=pa.float64()),
        }
    )

    # High-cardinality SPARSE table (span > 262,144 -> triggers 2-pass radix aggregation)
    n_hi = 120_000
    sparse_keys = rng.integers(0, 25_000, size=n_hi, dtype=np.int32) * np.int32(400)
    hi_tbl = pa.table(
        {
            "k": pa.array(sparse_keys, type=pa.int32()),
            "v": pa.array(rng.uniform(1.0, 100.0, size=n_hi).astype(np.float64), type=pa.float64()),
        }
    )

    wcon = warpdb.connect(root / "wdb", backend=default_backend())
    wcon.register("sales", sales_tbl)
    wcon.register("dim", dim_tbl)
    wcon.register("empty_t", empty_tbl)
    wcon.register("hi", hi_tbl)

    dcon = duckdb.connect(":memory:")
    dcon.register("sales", sales_tbl)
    dcon.register("dim", dim_tbl)
    dcon.register("empty_t", empty_tbl)
    dcon.register("hi", hi_tbl)

    yield wcon, dcon, root, sales_tbl
    wcon.close()
    dcon.close()


PARITY_QUERIES: List[Tuple[str, str, bool]] = [
    # 1-8: Global aggregates, math, predicates
    ("q01_global_count", "SELECT COUNT(*) AS n FROM sales", True),
    ("q02_global_tpch_q6", "SELECT SUM(price * disc) AS rev, COUNT(*) AS cnt FROM sales WHERE qty < 24 AND disc >= 0.05 AND disc <= 0.15", True),
    ("q03_global_all_aggs", "SELECT COUNT(*) AS n, COUNT(opt_val) AS nv, SUM(opt_val) AS sv, AVG(opt_val) AS av, MIN(qty) AS mn, MAX(qty) AS mx FROM sales", True),
    ("q04_math_exprs", "SELECT SUM(SQRT(price) + ABS(price - 100.0) + FLOOR(disc * 10.0) + CEIL(disc * 10.0) + ROUND(price)) AS m FROM sales WHERE id < 500", True),
    ("q05_exp_log_pow", "SELECT SUM(EXP(disc) + LN(price) + POW(disc + 1.0, 2.0)) AS s FROM sales WHERE id < 300", True),
    ("q06_between_in", "SELECT COUNT(*) AS c, SUM(price) AS s FROM sales WHERE qty BETWEEN 10 AND 20 AND cat IN (1, 3, 5, 7)", True),
    ("q07_not_in_or", "SELECT COUNT(*) AS c FROM sales WHERE cat NOT IN (0, 1, 2) OR (flag AND qty > 45)", True),
    ("q08_date_filter", "SELECT COUNT(*) AS c, SUM(price) AS s FROM sales WHERE dt >= CAST('2024-03-01' AS DATE) AND dt < CAST('2024-09-01' AS DATE)", True),
    # 9-14: NULL 3-valued logic, COALESCE, CASE, empty results
    ("q09_is_null", "SELECT COUNT(*) AS n_null FROM sales WHERE opt_val IS NULL", True),
    ("q10_is_not_null", "SELECT COUNT(*) AS n_nn, SUM(opt_val) AS s FROM sales WHERE opt_val IS NOT NULL AND opt_val > 30.0", True),
    ("q11_null_3vl_and_or", "SELECT COUNT(*) AS c FROM sales WHERE (opt_val > 50.0 OR qty < 5) AND NOT (opt_val < 10.0)", True),
    ("q12_coalesce", "SELECT SUM(COALESCE(opt_val, price * 0.25)) AS s FROM sales", True),
    ("q13_case_when", "SELECT SUM(CASE WHEN qty < 10 THEN price * 1.0 WHEN qty < 30 THEN price * 0.9 ELSE price * 0.8 END) AS s FROM sales", True),
    ("q14_case_nullable", "SELECT COUNT(CASE WHEN opt_val > 40.0 THEN opt_val ELSE NULL END) AS c, SUM(CASE WHEN opt_val > 40.0 THEN opt_val ELSE NULL END) AS s FROM sales", True),
    ("q15_empty_table_agg", "SELECT COUNT(*) AS c, SUM(val) AS s, AVG(val) AS a, MIN(val) AS mn, MAX(val) AS mx FROM empty_t", True),
    ("q16_filtered_empty_agg", "SELECT COUNT(*) AS c, SUM(price) AS s, MIN(qty) AS mn FROM sales WHERE qty > 9999", True),
    # 17-24: GROUP BY, HAVING, COUNT(DISTINCT), dict_string, nullable group keys, ORDER BY + LIMIT
    ("q17_groupby_int", "SELECT cat, COUNT(*) AS n, SUM(price) AS rev, AVG(disc) AS avg_d FROM sales GROUP BY cat ORDER BY cat ASC", True),
    ("q18_groupby_string", "SELECT region, COUNT(*) AS n, SUM(price * (1.0 - disc)) AS net FROM sales GROUP BY region ORDER BY region ASC", True),
    ("q19_groupby_composite", "SELECT region, cat, COUNT(*) AS n, MAX(price) AS mx FROM sales WHERE qty >= 15 GROUP BY region, cat HAVING COUNT(*) >= 10 ORDER BY n DESC, region ASC, cat ASC LIMIT 15", True),
    ("q20_groupby_nullable_key", "SELECT opt_grp, COUNT(*) AS n, SUM(price) AS s FROM sales GROUP BY opt_grp ORDER BY opt_grp ASC NULLS LAST", True),
    ("q21_groupby_nullable_first", "SELECT opt_grp, COUNT(*) AS n FROM sales GROUP BY opt_grp ORDER BY opt_grp ASC NULLS FIRST", True),
    ("q22_groupby_having_expr", "SELECT cat, SUM(price) / COUNT(*) AS mean_p FROM sales GROUP BY cat HAVING SUM(price) > 25000.0 ORDER BY mean_p DESC LIMIT 5", True),
    ("q23_count_distinct_global", "SELECT COUNT(DISTINCT cat) AS dc, COUNT(DISTINCT dim_id) AS dd FROM sales WHERE qty < 30", True),
    ("q24_count_distinct_grouped", "SELECT region, COUNT(DISTINCT cat) AS dc, COUNT(*) AS n FROM sales GROUP BY region ORDER BY region ASC", True),
    # 25-29: LIKE / ILIKE, DISTINCT, unaggregated projection + ORDER BY + LIMIT + OFFSET
    ("q25_like_prefix", "SELECT region, COUNT(*) AS n FROM sales WHERE region LIKE 'north%' GROUP BY region ORDER BY region ASC", True),
    ("q26_ilike_not", "SELECT COUNT(*) AS n FROM sales WHERE region NOT ILIKE '%EAST%'", True),
    ("q27_distinct_ordered", "SELECT DISTINCT region, flag FROM sales ORDER BY region ASC, flag ASC", True),
    ("q28_topn_limit_offset", "SELECT id, price, qty FROM sales WHERE cat = 2 ORDER BY price DESC, id ASC LIMIT 10 OFFSET 5", True),
    ("q29_cast_mod_arith", "SELECT CAST(cat AS BIGINT) % 5 AS b, SUM(CAST(qty AS DOUBLE) * price) AS tot FROM sales GROUP BY CAST(cat AS BIGINT) % 5 ORDER BY b ASC", True),
    # 30-37: Joins (INNER, swapped INNER, LEFT, SEMI, ANTI, multi-key, bloom pushdown + GROUP BY)
    ("q30_inner_join_agg", "SELECT d.tier, COUNT(*) AS n, SUM(s.price * d.mult) AS rev FROM sales s INNER JOIN dim d ON s.dim_id = d.dim_id WHERE d.tier >= 1 GROUP BY d.tier ORDER BY d.tier ASC", True),
    ("q31_inner_join_swapped", "SELECT d.label, COUNT(*) AS n, SUM(s.price) AS rev FROM dim d INNER JOIN sales s ON d.dim_id = s.dim_id WHERE s.qty < 20 GROUP BY d.label ORDER BY d.label ASC", True),
    ("q32_left_join_nulls", "SELECT COUNT(*) AS tot, COUNT(d.tier) AS matched, SUM(COALESCE(d.mult, 0.0)) AS sm FROM sales s LEFT JOIN dim d ON s.dim_id = d.dim_id", True),
    ("q33_left_join_groupby", "SELECT d.label, COUNT(*) AS n FROM sales s LEFT JOIN dim d ON s.dim_id = d.dim_id GROUP BY d.label ORDER BY d.label ASC NULLS LAST", True),
    ("q34_semi_join", "SELECT COUNT(*) AS n, SUM(s.price) AS rev FROM sales s SEMI JOIN dim d ON s.dim_id = d.dim_id AND d.tier = 2", True),
    ("q35_anti_join", "SELECT COUNT(*) AS n, SUM(s.price) AS rev FROM sales s ANTI JOIN dim d ON s.dim_id = d.dim_id", True),
    ("q36_join_post_filter", "SELECT COUNT(*) AS n FROM sales s INNER JOIN dim d ON s.dim_id = d.dim_id WHERE s.price * d.mult > 150.0", True),
    ("q37_join_topn", "SELECT s.id, d.label, s.price * d.mult AS adj FROM sales s INNER JOIN dim d ON s.dim_id = d.dim_id WHERE s.cat = 1 ORDER BY adj DESC, s.id ASC LIMIT 12", True),
    # 38-41: Single & chained CTEs, High-cardinality 2-pass Radix Hash Aggregation
    ("q38_cte_single", "WITH hi_sales AS (SELECT cat, region, price * (1.0 - disc) AS net FROM sales WHERE qty >= 20) SELECT region, COUNT(*) AS n, SUM(net) AS s FROM hi_sales GROUP BY region ORDER BY region ASC", True),
    ("q39_cte_chained_join", "WITH agg AS (SELECT dim_id, SUM(price) AS tot FROM sales GROUP BY dim_id), joined AS (SELECT d.tier, a.tot FROM agg a INNER JOIN dim d ON a.dim_id = d.dim_id) SELECT tier, COUNT(*) AS n, SUM(tot) AS s FROM joined GROUP BY tier ORDER BY tier ASC", True),
    ("q40_radix_high_card", "SELECT k, COUNT(*) AS n, SUM(v) AS sv, AVG(v) AS av FROM hi GROUP BY k HAVING COUNT(*) >= 3 ORDER BY sv DESC, k ASC LIMIT 25", True),
]


@pytest.mark.parametrize("backend", BACKENDS)
@pytest.mark.parametrize("name,sql,ordered", PARITY_QUERIES, ids=[q[0] for q in PARITY_QUERIES])
def test_sql_parity_vs_duckdb(parity_env, backend: str, name: str, sql: str, ordered: bool) -> None:
    wcon, dcon, _, _ = parity_env
    res = wcon.sql(sql, backend=backend)
    expected = dcon.execute(sql).fetchall()
    _assert_rows_match(res.fetchall(), expected, ordered=ordered)
    if name == "q40_radix_high_card":
        assert res.plan is not None and res.plan.use_radix_agg


def test_ingestion_formats_and_return_types(parity_env, tmp_path: Path) -> None:
    _, dcon, _, sales_tbl = parity_env
    pq_path = tmp_path / "sales.parquet"
    csv_path = tmp_path / "sales.csv"
    pa_parquet.write_table(sales_tbl.slice(0, 200), pq_path)
    pa_csv.write_csv(sales_tbl.select(["id", "cat", "qty", "price", "region"]).slice(0, 200), csv_path)

    with warpdb.connect(tmp_path / "ingest_db", backend=default_backend()) as con:
        con.register("from_pq", pq_path)
        con.register("from_csv", csv_path)
        con.register("from_pl", pl.from_arrow(sales_tbl.slice(0, 200)))
        con.register("from_np", {"x": np.arange(100, dtype=np.int64), "y": np.linspace(0.0, 1.0, 100, dtype=np.float64)})

        r_pq = con.sql("SELECT COUNT(*) AS n, SUM(price) AS s FROM from_pq")
        r_csv = con.sql("SELECT COUNT(*) AS n, SUM(price) AS s FROM from_csv")
        r_pl = con.sql("SELECT COUNT(*) AS n, SUM(price) AS s FROM from_pl")
        r_np = con.sql("SELECT COUNT(*) AS n, SUM(y) AS s FROM from_np WHERE x >= 50")

        exp_200 = dcon.execute("SELECT COUNT(*), SUM(price) FROM sales WHERE id < 200").fetchall()
        _assert_rows_match(r_pq.fetchall(), exp_200)
        _assert_rows_match(r_csv.fetchall(), exp_200)
        _assert_rows_match(r_pl.fetchall(), exp_200)
        assert r_np.fetchone()[0] == 50
        assert isinstance(r_pq.arrow(), pa.Table)
        assert isinstance(r_pq.pl(), pl.DataFrame)
