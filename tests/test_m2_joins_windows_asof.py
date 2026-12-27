"""Milestone 2 differential parity tests for Multi-Way Joins, Window Functions, ASOF JOIN, Subqueries, UNION, and Dates."""

from __future__ import annotations

import datetime
import math
import platform
from typing import Any, List, Sequence, Tuple

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import warpdb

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
                assert math.isclose(float(gv), float(ev), rel_tol=tol, abs_tol=tol), f"Row {idx} col {ci}: {gv} != {ev}"
            else:
                assert gv == ev, f"Row {idx} col {ci}: {gv!r} != {ev!r}"


@pytest.fixture(scope="module")
def m2_env(tmp_path_factory: pytest.TempPathFactory):
    root = tmp_path_factory.mktemp("warpdb_m2")
    rng = np.random.default_rng(20260202)

    # Fact + 3 dimension tables for multi-way star/chain joins
    n_f = 3000
    base_dt = datetime.date(2024, 1, 1)
    fact_tbl = pa.table(
        {
            "id": pa.array(np.arange(n_f, dtype=np.int64)),
            "d1_id": pa.array(rng.integers(0, 60, size=n_f, dtype=np.int32)),
            "d2_id": pa.array(rng.integers(0, 40, size=n_f, dtype=np.int32)),
            "cat": pa.array(rng.integers(0, 8, size=n_f, dtype=np.int32)),
            "ts": pa.array(rng.integers(0, 500, size=n_f, dtype=np.int64)),
            "price": pa.array(np.round(rng.uniform(10.0, 200.0, size=n_f), 2)),
            "qty": pa.array(rng.integers(1, 20, size=n_f, dtype=np.int32)),
            "dt": pa.array([base_dt + datetime.timedelta(days=int(x)) for x in rng.integers(0, 365, size=n_f)], type=pa.date32()),
        }
    )
    dim1_tbl = pa.table(
        {
            "d1_id": pa.array(np.arange(0, 50, dtype=np.int32)),
            "d3_id": pa.array(np.arange(0, 50, dtype=np.int32) % 10, type=pa.int32()),
            "grp": pa.array([f"g_{k % 5}" for k in range(50)], type=pa.string()),
            "m1": pa.array(np.round(1.0 + 0.05 * (np.arange(50) % 6), 2)),
        }
    )
    dim2_tbl = pa.table(
        {
            "d2_id": pa.array(np.arange(0, 35, dtype=np.int32)),
            "tier": pa.array(np.arange(0, 35, dtype=np.int32) % 4, type=pa.int32()),
            "m2": pa.array(np.round(0.8 + 0.1 * (np.arange(35) % 5), 2)),
        }
    )
    dim3_tbl = pa.table(
        {
            "d3_id": pa.array(np.arange(0, 10, dtype=np.int32)),
            "zone": pa.array([f"z_{k}" for k in range(10)], type=pa.string()),
            "m3": pa.array(np.linspace(1.0, 1.9, 10)),
        }
    )

    # Small left/right tables with disjoint keys for RIGHT / FULL / CROSS join tests
    a_tbl = pa.table({"k": pa.array([1, 2, 3, 4], type=pa.int32()), "av": pa.array([10.0, 20.0, 30.0, 40.0])})
    b_tbl = pa.table({"k": pa.array([3, 4, 5, 6], type=pa.int32()), "bv": pa.array([300.0, 400.0, 500.0, 600.0])})

    # Trades & Quotes for ASOF JOIN (unique timestamps per sym so nearest match is unambiguous)
    n_t = 2000
    n_q = 4000
    syms = np.arange(20, dtype=np.int32)
    t_sym = rng.integers(0, 20, size=n_t, dtype=np.int32)
    t_ts = rng.integers(100, 10_000, size=n_t, dtype=np.int64)
    t_px = np.round(100.0 + rng.uniform(-5.0, 5.0, size=n_t), 2)
    t_sstr = [f"SYM_{int(s):03d}" for s in t_sym]
    trades_tbl = pa.table(
        {
            "tid": pa.array(np.arange(n_t, dtype=np.int64)),
            "sym": pa.array(t_sym),
            "sym_s": pa.array(t_sstr, type=pa.string()),
            "ts": pa.array(t_ts),
            "px": pa.array(t_px),
        }
    )
    q_sym_l, q_ts_l, q_bid_l, q_sstr_l = [], [], [], []
    for s in syms:
        ts_vals = np.sort(rng.choice(np.arange(200, 9500, dtype=np.int64), size=n_q // 20, replace=False))
        for tv in ts_vals:
            q_sym_l.append(int(s))
            q_sstr_l.append(f"SYM_{int(s):03d}")
            q_ts_l.append(int(tv))
            q_bid_l.append(round(100.0 + float(rng.uniform(-4.0, 4.0)), 2))
    quotes_tbl = pa.table(
        {
            "sym": pa.array(q_sym_l, type=pa.int32()),
            "sym_s": pa.array(q_sstr_l, type=pa.string()),
            "ts": pa.array(q_ts_l, type=pa.int64()),
            "bid": pa.array(q_bid_l, type=pa.float64()),
        }
    )

    # Compact deterministic table for exact Window Function tests (including ties & NULLs)
    w_tbl = pa.table(
        {
            "id": pa.array(np.arange(1, 25, dtype=np.int64)),
            "dept": pa.array([i % 3 for i in range(24)], type=pa.int32()),
            "score": pa.array([10, 20, 20, 30, 40, 40, 50, 10] * 3, type=pa.int32()),
            "amt": pa.array([None if i % 7 == 0 else float(i * 10 + 5) for i in range(24)], type=pa.float64()),
        }
    )

    wcon = warpdb.connect(root / "wdb", backend=default_backend())
    wcon.register("fact", fact_tbl)
    wcon.register("dim1", dim1_tbl)
    wcon.register("dim2", dim2_tbl)
    wcon.register("dim3", dim3_tbl)
    wcon.register("ta", a_tbl)
    wcon.register("tb", b_tbl)
    wcon.register("trades", trades_tbl, string_mode="german")
    wcon.register("quotes", quotes_tbl, string_mode="german")
    wcon.register("win_t", w_tbl)

    dcon = duckdb.connect(":memory:")
    for nm, tb in [
        ("fact", fact_tbl), ("dim1", dim1_tbl), ("dim2", dim2_tbl), ("dim3", dim3_tbl),
        ("ta", a_tbl), ("tb", b_tbl), ("trades", trades_tbl), ("quotes", quotes_tbl), ("win_t", w_tbl),
    ]:
        dcon.register(nm, tb)

    yield wcon, dcon
    wcon.close()
    dcon.close()


M2_QUERIES: List[Tuple[str, str]] = [
    # Multi-way joins & outer/cross joins
    ("m2_01_star_3way", "SELECT d1.grp, d2.tier, COUNT(*) AS n, SUM(f.price * d1.m1 * d2.m2) AS rev FROM fact f INNER JOIN dim1 d1 ON f.d1_id = d1.d1_id INNER JOIN dim2 d2 ON f.d2_id = d2.d2_id WHERE d2.tier < 3 GROUP BY d1.grp, d2.tier ORDER BY d1.grp ASC, d2.tier ASC"),
    ("m2_02_chain_4way", "SELECT d3.zone, COUNT(*) AS n, SUM(f.price * d1.m1 * d2.m2 * d3.m3) AS tot FROM fact f INNER JOIN dim1 d1 ON f.d1_id = d1.d1_id INNER JOIN dim2 d2 ON f.d2_id = d2.d2_id INNER JOIN dim3 d3 ON d1.d3_id = d3.d3_id GROUP BY d3.zone ORDER BY d3.zone ASC"),
    ("m2_03_mixed_left_inner", "SELECT d2.tier, COUNT(*) AS n, COUNT(d1.m1) AS m_cnt, SUM(COALESCE(d1.m1, 0.0) * f.price) AS s FROM fact f INNER JOIN dim2 d2 ON f.d2_id = d2.d2_id LEFT JOIN dim1 d1 ON f.d1_id = d1.d1_id GROUP BY d2.tier ORDER BY d2.tier ASC"),
    ("m2_04_right_join", "SELECT tb.k, ta.av, tb.bv FROM ta RIGHT JOIN tb ON ta.k = tb.k ORDER BY tb.k ASC"),
    ("m2_05_full_outer_join", "SELECT COALESCE(ta.k, tb.k) AS k, ta.av, tb.bv FROM ta FULL OUTER JOIN tb ON ta.k = tb.k ORDER BY k ASC"),
    ("m2_06_full_outer_agg", "SELECT COUNT(*) AS n, SUM(COALESCE(ta.av, 0.0) + COALESCE(tb.bv, 0.0)) AS s FROM ta FULL OUTER JOIN tb ON ta.k = tb.k"),
    ("m2_07_cross_join", "SELECT COUNT(*) AS n, SUM(ta.av * tb.bv) AS s FROM ta CROSS JOIN tb WHERE ta.k < tb.k"),
    # ASOF JOINs
    ("m2_08_asof_ge", "SELECT COUNT(*) AS n, SUM(t.px - q.bid) AS spread FROM trades t ASOF JOIN quotes q ON t.sym = q.sym AND t.ts >= q.ts"),
    ("m2_09_asof_gt", "SELECT COUNT(*) AS n, SUM(t.px - q.bid) AS spread FROM trades t ASOF JOIN quotes q ON t.sym = q.sym AND t.ts > q.ts"),
    ("m2_10_asof_le", "SELECT COUNT(*) AS n, SUM(t.px - q.bid) AS spread FROM trades t ASOF JOIN quotes q ON t.sym = q.sym AND t.ts <= q.ts"),
    ("m2_11_asof_lt", "SELECT COUNT(*) AS n, SUM(t.px - q.bid) AS spread FROM trades t ASOF JOIN quotes q ON t.sym = q.sym AND t.ts < q.ts"),
    ("m2_12_left_asof", "SELECT COUNT(*) AS tot, COUNT(q.bid) AS matched, SUM(COALESCE(q.bid, 0.0)) AS sb FROM trades t ASOF LEFT JOIN quotes q ON t.sym = q.sym AND t.ts >= q.ts"),
    ("m2_13_asof_german_str", "SELECT COUNT(*) AS n, SUM(t.px - q.bid) AS spread FROM trades t ASOF JOIN quotes q ON t.sym_s = q.sym_s AND t.ts >= q.ts"),
    # Window functions
    ("m2_14_win_row_rank_dense", "SELECT id, dept, score, ROW_NUMBER() OVER (PARTITION BY dept ORDER BY score DESC, id ASC) AS rn, RANK() OVER (PARTITION BY dept ORDER BY score DESC) AS rk, DENSE_RANK() OVER (PARTITION BY dept ORDER BY score DESC) AS drk FROM win_t ORDER BY dept ASC, score DESC, id ASC"),
    ("m2_15_win_lag_lead", "SELECT id, dept, LAG(score, 1) OVER (PARTITION BY dept ORDER BY id ASC) AS prev_s, LEAD(score, 1, -1) OVER (PARTITION BY dept ORDER BY id ASC) AS next_s FROM win_t ORDER BY dept ASC, id ASC"),
    ("m2_16_win_running_sum_avg", "SELECT id, dept, SUM(amt) OVER (PARTITION BY dept ORDER BY id ASC ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS rsum, AVG(amt) OVER (PARTITION BY dept ORDER BY id ASC ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS ravg, COUNT(amt) OVER (PARTITION BY dept ORDER BY id ASC ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS rcnt FROM win_t ORDER BY dept ASC, id ASC"),
    ("m2_17_win_whole_partition", "SELECT id, dept, SUM(score) OVER (PARTITION BY dept) AS psum, MIN(score) OVER (PARTITION BY dept) AS pmin, MAX(score) OVER (PARTITION BY dept) AS pmax FROM win_t ORDER BY id ASC"),
    ("m2_18_win_sliding_frame", "SELECT id, dept, SUM(score) OVER (PARTITION BY dept ORDER BY id ASC ROWS BETWEEN 2 PRECEDING AND CURRENT ROW) AS s3, MAX(score) OVER (PARTITION BY dept ORDER BY id ASC ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING) AS m3 FROM win_t ORDER BY dept ASC, id ASC"),
    ("m2_19_win_unpartitioned", "SELECT id, ROW_NUMBER() OVER (ORDER BY score DESC, id ASC) AS rn, SUM(score) OVER (ORDER BY id ASC ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS csum FROM win_t ORDER BY id ASC"),
    # Set operations & non-correlated subqueries
    ("m2_20_union_all", "SELECT k, av AS v FROM ta WHERE k <= 2 UNION ALL SELECT k, bv AS v FROM tb WHERE k >= 5 ORDER BY k ASC"),
    ("m2_21_union_distinct", "SELECT k FROM ta UNION SELECT k FROM tb ORDER BY k ASC"),
    ("m2_22_derived_from", "SELECT sub.cat, COUNT(*) AS n, SUM(sub.net) AS s FROM (SELECT cat, price * qty AS net FROM fact WHERE qty >= 5) sub GROUP BY sub.cat ORDER BY sub.cat ASC"),
    ("m2_23_scalar_subquery", "SELECT COUNT(*) AS n, SUM(price) AS s FROM fact WHERE price > (SELECT AVG(price) FROM fact)"),
    ("m2_24_in_subquery", "SELECT COUNT(*) AS n FROM fact WHERE d1_id IN (SELECT d1_id FROM dim1 WHERE m1 >= 1.15)"),
    ("m2_25_not_in_subquery", "SELECT COUNT(*) AS n FROM ta WHERE k NOT IN (SELECT k FROM tb)"),
    ("m2_26_exists_subquery", "SELECT COUNT(*) AS n FROM ta WHERE EXISTS (SELECT 1 FROM tb WHERE k = 6) AND NOT EXISTS (SELECT 1 FROM tb WHERE k = 999)"),
    # Dates, EXTRACT, INTERVAL
    ("m2_27_date_extract", "SELECT EXTRACT(YEAR FROM dt) AS yr, EXTRACT(MONTH FROM dt) AS mo, COUNT(*) AS n FROM fact GROUP BY EXTRACT(YEAR FROM dt), EXTRACT(MONTH FROM dt) ORDER BY yr ASC, mo ASC"),
    ("m2_28_date_interval", "SELECT COUNT(*) AS n FROM fact WHERE dt >= DATE '2024-01-01' + INTERVAL '60' DAY AND dt < DATE '2024-01-01' + INTERVAL '6' MONTH"),
]


@pytest.mark.parametrize("backend", BACKENDS)
@pytest.mark.parametrize("name,sql", M2_QUERIES, ids=[q[0] for q in M2_QUERIES])
def test_m2_operators_parity_vs_duckdb(m2_env, backend: str, name: str, sql: str) -> None:
    wcon, dcon = m2_env
    res = wcon.sql(sql, backend=backend)
    expected = dcon.execute(sql).fetchall()
    _assert_rows_match(res.fetchall(), expected)
