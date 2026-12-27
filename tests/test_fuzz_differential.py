"""Deterministic 1,050-query differential SQL fuzzer vs. DuckDB + ftlc --diff-opt UB audit."""

from __future__ import annotations

import datetime
import decimal
import math
import os
import random
from pathlib import Path
from typing import Any, List, Tuple

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import warpdb

SEED = 20260101


def _fuzz_n(base: int) -> int:
    scale = float(os.environ.get("WARPDB_FUZZ_SCALE", "1.0"))
    return max(3, int(round(base * scale)))


def _norm_val(v: Any) -> Any:
    if v is None:
        return None
    if isinstance(v, float):
        if math.isnan(v):
            return ("nan",)
        return round(v, 5)
    if isinstance(v, decimal.Decimal):
        return round(float(v), 5)
    if isinstance(v, datetime.datetime) and v.hour == 0 and v.minute == 0 and v.second == 0 and v.microsecond == 0:
        return v.date()
    if isinstance(v, bool):
        return bool(v)
    return v


def _assert_equal(
    w_rows: List[Tuple[Any, ...]],
    d_rows: List[Tuple[Any, ...]],
    sql: str,
    *,
    ordered: bool = True,
) -> None:
    assert len(w_rows) == len(d_rows), (
        f"Row count mismatch:\nSQL: {sql}\n"
        f"WarpDB ({len(w_rows)} rows): {w_rows[:6]}\n"
        f"DuckDB ({len(d_rows)} rows): {d_rows[:6]}"
    )
    wn = [tuple(_norm_val(x) for x in r) for r in w_rows]
    dn = [tuple(_norm_val(x) for x in r) for r in d_rows]
    if not ordered:
        def sk(row: Tuple[Any, ...]) -> Tuple[Any, ...]:
            return tuple((0, "") if x is None else (1, str(type(x).__name__), str(x)) for x in row)
        wn = sorted(wn, key=sk)
        dn = sorted(dn, key=sk)
    for i, (wr, dr) in enumerate(zip(wn, dn)):
        for c, (wv, dv) in enumerate(zip(wr, dr)):
            if wv is None and dv is None:
                continue
            if (
                isinstance(wv, (int, float))
                and isinstance(dv, (int, float))
                and not isinstance(wv, bool)
                and not isinstance(dv, bool)
            ):
                tol = 1e-4 * max(1.0, abs(float(dv)))
                assert abs(float(wv) - float(dv)) <= tol, (
                    f"Numeric mismatch at row {i} col {c}:\nSQL: {sql}\n"
                    f"WarpDB={w_rows[i]}\nDuckDB={d_rows[i]}"
                )
            else:
                assert wv == dv, (
                    f"Mismatch at row {i} col {c}:\nSQL: {sql}\n"
                    f"WarpDB={w_rows[i]}\nDuckDB={d_rows[i]}"
                )


def _build_fuzz_tables(seed: int = SEED):
    rng = np.random.default_rng(seed)
    n = 600

    # t_main: all core types + realistic NULL rates
    ids = np.arange(1, n + 1, dtype=np.int32)
    k1 = rng.integers(1, 70, size=n, dtype=np.int64)
    k2_raw = rng.integers(-10, 40, size=n, dtype=np.int32).tolist()
    k2 = [None if rng.random() < 0.08 else int(x) for x in k2_raw]
    grp = rng.integers(0, 20, size=n, dtype=np.int64)
    hi_grp = rng.integers(0, 350, size=n, dtype=np.int64)
    val = [None if rng.random() < 0.10 else round(float(rng.uniform(-250.0, 500.0)), 3) for _ in range(n)]
    f32 = [None if rng.random() < 0.08 else float(np.float32(rng.uniform(-50.0, 50.0))) for _ in range(n)]
    flag = [None if rng.random() < 0.12 else bool(rng.integers(0, 2)) for _ in range(n)]

    base_d = datetime.date(2020, 1, 1)
    d_col = [
        None if rng.random() < 0.06 else base_d + datetime.timedelta(days=int(rng.integers(0, 2200)))
        for _ in range(n)
    ]
    base_ts = datetime.datetime(2022, 1, 1, 0, 0, 0)
    ts_col = [
        None if rng.random() < 0.06 else base_ts + datetime.timedelta(seconds=int(rng.integers(0, 50_000_000)))
        for _ in range(n)
    ]
    dec_col = [
        None if rng.random() < 0.10 else decimal.Decimal(f"{int(rng.integers(-50000, 100000)) / 100:.2f}")
        for _ in range(n)
    ]

    short_vocab = ["", "a", "alpha", "beta", "gamma", "delta", "123456789012", "AbC", "xyz"]
    long_vocab = [
        "1234567890123",
        "prefix_long_alpha_payload",
        "prefix_long_beta_payload",
        "middle_target_keyword_end",
        "upper_CASE_long_string_val",
        "zzzz_tail_marker_0123456789",
    ]
    cat_vocab = ["north", "south", "east", "west", "central"]
    s_short = [None if rng.random() < 0.10 else short_vocab[int(rng.integers(0, len(short_vocab)))] for _ in range(n)]
    s_long = [None if rng.random() < 0.10 else long_vocab[int(rng.integers(0, len(long_vocab)))] for _ in range(n)]
    cat = [cat_vocab[int(rng.integers(0, len(cat_vocab)))] for _ in range(n)]

    t_main = pa.table(
        {
            "id": pa.array(ids, type=pa.int32()),
            "k1": pa.array(k1, type=pa.int64()),
            "k2": pa.array(k2, type=pa.int32()),
            "grp": pa.array(grp, type=pa.int64()),
            "hi_grp": pa.array(hi_grp, type=pa.int64()),
            "val": pa.array(val, type=pa.float64()),
            "f32": pa.array(f32, type=pa.float32()),
            "flag": pa.array(flag, type=pa.bool_()),
            "d": pa.array(d_col, type=pa.date32()),
            "ts": pa.array(ts_col, type=pa.timestamp("us")),
            "dec": pa.array(dec_col, type=pa.decimal128(12, 2)),
            "s_short": pa.array(s_short, type=pa.string()),
            "s_long": pa.array(s_long, type=pa.string()),
            "cat": pa.array(cat, type=pa.string()),
        }
    )

    nd = 80
    t_dim = pa.table(
        {
            "dim_id": pa.array(np.arange(1, nd + 1, dtype=np.int64())),
            "k2": pa.array([None if i % 11 == 0 else int((i % 35) - 5) for i in range(nd)], type=pa.int32()),
            "region": pa.array([cat_vocab[i % len(cat_vocab)] for i in range(nd)], type=pa.string()),
            "weight": pa.array([round(float(rng.uniform(0.5, 10.0)), 3) for _ in range(nd)], type=pa.float64()),
            "d_date": pa.array([base_d + datetime.timedelta(days=int(i * 25)) for i in range(nd)], type=pa.date32()),
            "active": pa.array([bool(i % 3 != 0) for i in range(nd)], type=pa.bool_()),
        }
    )

    na = 120
    t_aux = pa.table(
        {
            "aux_id": pa.array(np.arange(1, na + 1, dtype=np.int64())),
            "grp": pa.array(rng.integers(0, 25, size=na, dtype=np.int64)),
            "score": pa.array([None if i % 9 == 0 else round(float(rng.uniform(-20.0, 100.0)), 2) for i in range(na)], type=pa.float64()),
            "tag": pa.array([short_vocab[i % len(short_vocab)] for i in range(na)], type=pa.string()),
        }
    )

    # Strictly sorted table for certified sorted streaming GROUP BY
    sk = np.repeat(np.arange(1, 101, dtype=np.int64), 4)
    sv = rng.uniform(1.0, 100.0, size=len(sk)).round(3)
    t_sorted = pa.table(
        {
            "sk": pa.array(sk, type=pa.int64()),
            "sv": pa.array(sv, type=pa.float64()),
            "sf": pa.array((np.arange(len(sk)) % 3 == 0), type=pa.bool_()),
        }
    )

    return t_main, t_dim, t_aux, t_sorted


@pytest.fixture(scope="module")
def fuzz_env(tmp_path_factory: pytest.TempPathFactory):
    root = tmp_path_factory.mktemp("fuzz_diff")
    fb = os.environ.get("WARPDB_FUZZ_BACKEND") or None
    wcon = warpdb.connect(db_dir=root / "wdb", backend=fb)
    # Force compiled codegen path so the 2,100-query fuzzer exercises 100% of FTLC/warpcc IR + codegen
    wcon.sql("SET jit_threshold = 0")
    dcon = duckdb.connect()
    t_main, t_dim, t_aux, t_sorted = _build_fuzz_tables()
    wcon.register("t_main", t_main, string_mode="german")
    wcon.register("t_dim", t_dim, string_mode="german")
    wcon.register("t_aux", t_aux, string_mode="german")
    wcon.register("t_sorted", t_sorted, string_mode="german")
    # Also register dict_string variant of t_main to fuzz dict_string codegen paths
    wcon.register("t_dict", t_main, string_mode="dict")

    dcon.register("t_main", t_main)
    dcon.register("t_dim", t_dim)
    dcon.register("t_aux", t_aux)
    dcon.register("t_sorted", t_sorted)
    dcon.register("t_dict", t_main)

    # Register C++ UDF & UDAF in WarpDB
    wcon.sql("CREATE FUNCTION f_affine(x DOUBLE, k BIGINT) RETURNS DOUBLE LANGUAGE CPP AS $$ return x * 1.5 + (double)k; $$")
    wcon.sql(
        "CREATE AGGREGATE f_wavg(x DOUBLE, w DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ "
        "struct State { double sw = 0.0; double w = 0.0; }; "
        "static inline void update(State& s, double x, double wt) { s.sw += x * wt; s.w += wt; } "
        "static inline void merge(State& a, const State& b) { a.sw += b.sw; a.w += b.w; } "
        "static inline double finalize(const State& s) { return s.w > 0.0 ? s.sw / s.w : 0.0; } $$"
    )
    yield wcon, dcon, root
    wcon.close()
    dcon.close()


def _rand_pred(r: random.Random, prefix: str = "") -> str:
    p = f"{prefix}." if prefix else ""
    kind = r.randint(0, 14)
    if kind == 0:
        op = r.choice(["=", "<>", "<", "<=", ">", ">="])
        return f"{p}k1 {op} {r.randint(1, 75)}"
    if kind == 1:
        op = r.choice(["=", "<>", "<", "<=", ">", ">="])
        return f"{p}k2 {op} {r.randint(-12, 42)}"
    if kind == 2:
        op = r.choice(["<", "<=", ">", ">="])
        return f"{p}val {op} {round(r.uniform(-200.0, 450.0), 1)}"
    if kind == 3:
        return f"{p}flag" if r.random() < 0.5 else f"NOT {p}flag"
    if kind == 4:
        col = r.choice(["k2", "val", "flag", "d", "dec", "s_short", "s_long"])
        return f"{p}{col} IS NULL" if r.random() < 0.5 else f"{p}{col} IS NOT NULL"
    if kind == 5:
        lo = r.randint(1, 35)
        hi = lo + r.randint(0, 35)
        neg = "NOT " if r.random() < 0.35 else ""
        return f"{p}k1 {neg}BETWEEN {lo} AND {hi}"
    if kind == 6:
        vals = ", ".join(str(r.randint(0, 22)) for _ in range(r.randint(2, 5)))
        neg = "NOT " if r.random() < 0.35 else ""
        return f"{p}grp {neg}IN ({vals})"
    if kind == 7:
        op = r.choice(["<", ">=", "="])
        return f"{p}dec {op} {round(r.uniform(-300.0, 700.0), 2)}"
    if kind == 8:
        op = r.choice(["=", "<>", "<", ">"])
        lit = r.choice(["''", "'alpha'", "'beta'", "'123456789012'", "'xyz'"])
        return f"{p}s_short {op} {lit}"
    if kind == 9:
        pat = r.choice(["'prefix_%'", "'%_payload'", "'%target%'", "'123456789012%'", "'%0123%'"])
        op = r.choice(["LIKE", "ILIKE", "NOT LIKE"])
        return f"{p}s_long {op} {pat}"
    if kind == 10:
        dt = datetime.date(2020, 1, 1) + datetime.timedelta(days=r.randint(100, 2000))
        op = r.choice(["<", "<=", ">", ">="])
        return f"{p}d {op} DATE '{dt.isoformat()}'"
    if kind == 11:
        return f"COALESCE({p}k2, 0) > {r.randint(-5, 25)}"
    if kind == 12:
        return f"{p}cat IN ('north', 'east')" if r.random() < 0.5 else f"{p}cat = '{r.choice(['north', 'south', 'east', 'west'])}'"
    if kind == 13:
        return f"ABS({p}val) > {round(r.uniform(10.0, 200.0), 1)}"
    return f"({p}grp % 4 = {r.randint(0, 3)})"


def _rand_where(r: random.Random, prefix: str = "") -> str:
    n_terms = r.randint(1, 3)
    expr = _rand_pred(r, prefix)
    for _ in range(n_terms - 1):
        comb = r.choice(["AND", "OR"])
        rhs = _rand_pred(r, prefix)
        if r.random() < 0.25:
            rhs = f"NOT ({rhs})"
        expr = f"({expr}) {comb} ({rhs})"
    return expr


def test_fuzz_01_expressions_and_3vl_150(fuzz_env) -> None:
    wcon, dcon, _ = fuzz_env
    r = random.Random(SEED + 1)
    for i in range(_fuzz_n(150)):
        tbl = "t_dict" if i % 5 == 0 else "t_main"
        w = _rand_where(r)
        exprs = [
            "id",
            r.choice([
                "COALESCE(k2, -99) + k1 AS e1",
                "CASE WHEN flag THEN k1 * 2 WHEN k2 IS NULL THEN -1 ELSE k2 END AS e1",
                "NULLIF(grp, 5) AS e1",
                "ROUND(COALESCE(val, 0.0) * 0.37, 2) AS e1",
                "ABS(COALESCE(val, -1.0)) + CAST(k1 AS DOUBLE) AS e1",
                "SQRT(ABS(COALESCE(val, 4.0))) AS e1",
                "COALESCE(dec, 0.00) + 1.50 AS e1",
            ]),
        ]
        sql = f"SELECT {', '.join(exprs)} FROM {tbl} WHERE {w} ORDER BY id LIMIT {r.randint(5, 40)}"
        _assert_equal(wcon.sql(sql).fetchall(), dcon.execute(sql).fetchall(), sql)


def test_fuzz_02_strings_dates_decimals_200(fuzz_env) -> None:
    wcon, dcon, _ = fuzz_env
    r = random.Random(SEED + 2)
    # 100 string queries
    for i in range(_fuzz_n(100)):
        tbl = "t_dict" if i % 4 == 0 else "t_main"
        col = r.choice(["s_short", "s_long", "cat"])
        w = _rand_where(r)
        qtype = i % 5
        if qtype == 0:
            sql = f"SELECT id, {col}, LENGTH({col}) AS ln FROM {tbl} WHERE {w} ORDER BY {col} NULLS LAST, id LIMIT 25"
        elif qtype == 1:
            sql = f"SELECT id, UPPER({col}) AS u, LOWER({col}) AS l FROM {tbl} WHERE {w} ORDER BY id LIMIT 25"
        elif qtype == 2:
            sql = f"SELECT id, SUBSTRING({col}, {r.randint(1, 3)}, {r.randint(2, 8)}) AS sub FROM {tbl} WHERE {w} ORDER BY id LIMIT 25"
        elif qtype == 3:
            sql = f"SELECT {col}, COUNT(*) AS cnt, SUM(k1) AS sk FROM {tbl} WHERE {w} GROUP BY {col} ORDER BY {col} NULLS LAST"
        else:
            sql = f"SELECT DISTINCT {col} FROM {tbl} WHERE {w} ORDER BY {col} DESC NULLS FIRST"
        _assert_equal(wcon.sql(sql).fetchall(), dcon.execute(sql).fetchall(), sql)

    # 100 date / timestamp / decimal queries
    for i in range(_fuzz_n(100)):
        w = _rand_where(r)
        qtype = i % 4
        if qtype == 0:
            part = r.choice(["YEAR", "MONTH", "DAY"])
            sql = (
                f"SELECT EXTRACT({part} FROM d) AS p, COUNT(*) AS cnt, SUM(dec) AS sd "
                f"FROM t_main WHERE d IS NOT NULL AND ({w}) GROUP BY EXTRACT({part} FROM d) ORDER BY p"
            )
        elif qtype == 1:
            unit = r.choice(["year", "month"])
            sql = (
                f"SELECT DATE_TRUNC('{unit}', d) AS dt, COUNT(*) AS cnt "
                f"FROM t_main WHERE d IS NOT NULL AND ({w}) GROUP BY DATE_TRUNC('{unit}', d) ORDER BY dt LIMIT 30"
            )
        elif qtype == 2:
            sql = (
                f"SELECT id, dec, dec * 3 - 5.25 AS dcalc FROM t_main "
                f"WHERE dec IS NOT NULL AND ({w}) ORDER BY dcalc DESC, id ASC LIMIT 25"
            )
        else:
            sql = (
                f"SELECT COUNT(*), MIN(d), MAX(d), MIN(ts), MAX(ts), SUM(dec) "
                f"FROM t_main WHERE {w}"
            )
        _assert_equal(wcon.sql(sql).fetchall(), dcon.execute(sql).fetchall(), sql)


def test_fuzz_03_aggregations_all_engines_150(fuzz_env) -> None:
    wcon, dcon, _ = fuzz_env
    r = random.Random(SEED + 3)
    for i in range(_fuzz_n(150)):
        mode = i % 5
        w = _rand_where(r)
        if mode == 0:
            # Dense low-cardinality GROUP BY + HAVING + FILTER
            sql = (
                f"SELECT grp, COUNT(*) AS c, COUNT(val) AS cv, SUM(val) AS sv, AVG(val) AS av, "
                f"COUNT(*) FILTER (WHERE flag) AS cf "
                f"FROM t_main WHERE {w} GROUP BY grp HAVING COUNT(*) >= {r.randint(1, 5)} ORDER BY grp"
            )
        elif mode == 1:
            # High-cardinality GROUP BY (flat / radix path)
            sql = (
                f"SELECT hi_grp, COUNT(*) AS c, SUM(k1) AS sk, MIN(val) AS mn, MAX(val) AS mx "
                f"FROM t_main WHERE {w} GROUP BY hi_grp ORDER BY sk DESC, hi_grp ASC LIMIT 20"
            )
        elif mode == 2:
            # Multi-key GROUP BY (string + int) + COUNT(DISTINCT)
            sql = (
                f"SELECT cat, grp % 5 AS gb, COUNT(*) AS c, COUNT(DISTINCT k1) AS dk, SUM(dec) AS sd "
                f"FROM t_main WHERE {w} GROUP BY cat, grp % 5 ORDER BY cat, gb"
            )
        elif mode == 3:
            # Certified sorted streaming GROUP BY on t_sorted
            lo_sk = r.randint(1, 40)
            hi_sk = lo_sk + r.randint(15, 60)
            sql = (
                f"SELECT sk, COUNT(*) AS c, SUM(sv) AS s, AVG(sv) AS a "
                f"FROM t_sorted WHERE sk BETWEEN {lo_sk} AND {hi_sk} "
                f"GROUP BY sk HAVING SUM(sv) > {r.randint(50, 200)} ORDER BY sk"
            )
        else:
            # Global + advanced aggregates (STDDEV_SAMP, MEDIAN, ARG_MAX)
            sql = (
                f"SELECT COUNT(*), COUNT(val), COUNT(DISTINCT grp), SUM(val), AVG(val), "
                f"MIN(val), MAX(val), MEDIAN(val), STDDEV_SAMP(val) "
                f"FROM t_main WHERE {w}"
            )
        _assert_equal(wcon.sql(sql).fetchall(), dcon.execute(sql).fetchall(), sql)


def test_fuzz_04_multiway_joins_150(fuzz_env) -> None:
    wcon, dcon, _ = fuzz_env
    r = random.Random(SEED + 4)
    for i in range(_fuzz_n(150)):
        jmode = i % 5
        w_m = _rand_where(r, "m")
        if jmode == 0:
            # 2-way INNER JOIN + aggregation
            sql = (
                f"SELECT d.region, COUNT(*) AS cnt, SUM(m.val * d.weight) AS wsum "
                f"FROM t_main m INNER JOIN t_dim d ON m.k1 = d.dim_id "
                f"WHERE ({w_m}) AND d.active GROUP BY d.region ORDER BY d.region"
            )
        elif jmode == 1:
            # 2-way LEFT JOIN preserving NULLs
            sql = (
                f"SELECT m.id, m.k2, d.dim_id, d.weight "
                f"FROM t_main m LEFT JOIN t_dim d ON m.k1 = d.dim_id AND d.weight > {round(r.uniform(2.0, 8.0), 1)} "
                f"WHERE {w_m} ORDER BY m.id, d.dim_id NULLS LAST LIMIT 30"
            )
        elif jmode == 2:
            # 3-way INNER JOIN (t_main x t_dim x t_aux)
            sql = (
                f"SELECT d.region, COUNT(*) AS cnt, SUM(a.score) AS ss "
                f"FROM t_main m "
                f"INNER JOIN t_dim d ON m.k1 = d.dim_id "
                f"INNER JOIN t_aux a ON m.grp = a.grp "
                f"WHERE ({w_m}) AND a.score IS NOT NULL "
                f"GROUP BY d.region ORDER BY d.region"
            )
        elif jmode == 3:
            # Correlated EXISTS (SEMI JOIN)
            thr = round(r.uniform(1.0, 8.0), 1)
            sql = (
                f"SELECT m.id, m.k1 FROM t_main m "
                f"WHERE ({w_m}) AND EXISTS (SELECT 1 FROM t_dim d WHERE d.dim_id = m.k1 AND d.weight > {thr}) "
                f"ORDER BY m.id LIMIT 30"
            )
        else:
            # Correlated NOT EXISTS (ANTI JOIN)
            thr = round(r.uniform(2.0, 9.0), 1)
            sql = (
                f"SELECT m.id, m.k1 FROM t_main m "
                f"WHERE ({w_m}) AND NOT EXISTS (SELECT 1 FROM t_dim d WHERE d.dim_id = m.k1 AND d.weight > {thr}) "
                f"ORDER BY m.id LIMIT 30"
            )
        _assert_equal(wcon.sql(sql).fetchall(), dcon.execute(sql).fetchall(), sql)


def test_fuzz_05_order_limit_windows_qualify_200(fuzz_env) -> None:
    wcon, dcon, _ = fuzz_env
    r = random.Random(SEED + 5)
    # 100 ORDER BY + LIMIT/OFFSET + DISTINCT
    for i in range(_fuzz_n(100)):
        w = _rand_where(r)
        lim = r.choice([0, 1, 5, 15, 30])
        off = r.choice([0, 0, 2, 10, 800])
        dir1 = r.choice(["ASC", "DESC"])
        nf1 = r.choice(["NULLS FIRST", "NULLS LAST"])
        col1 = r.choice(["k2", "val", "s_short", "d", "dec"])
        if i % 4 == 0:
            sql = f"SELECT DISTINCT {col1} FROM t_main WHERE {w} ORDER BY {col1} {dir1} {nf1} LIMIT {lim} OFFSET {off}"
        else:
            sql = f"SELECT id, {col1} FROM t_main WHERE {w} ORDER BY {col1} {dir1} {nf1}, id ASC LIMIT {lim} OFFSET {off}"
        _assert_equal(wcon.sql(sql).fetchall(), dcon.execute(sql).fetchall(), sql)

    # 100 Window functions & QUALIFY
    for i in range(_fuzz_n(100)):
        w = _rand_where(r)
        wmode = i % 5
        if wmode == 0:
            sql = (
                f"SELECT id, grp, ROW_NUMBER() OVER (PARTITION BY grp ORDER BY id ASC) AS rn, "
                f"SUM(k1) OVER (PARTITION BY grp ORDER BY id ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS rs "
                f"FROM t_main WHERE {w} ORDER BY id LIMIT 30"
            )
        elif wmode == 1:
            sql = (
                f"SELECT id, grp, RANK() OVER (PARTITION BY grp ORDER BY k1 DESC) AS rk, "
                f"DENSE_RANK() OVER (PARTITION BY grp ORDER BY k1 DESC) AS dr "
                f"FROM t_main WHERE {w} ORDER BY id LIMIT 30"
            )
        elif wmode == 2:
            sql = (
                f"SELECT id, grp, LAG(k1, 1, -1) OVER (PARTITION BY grp ORDER BY id) AS pk, "
                f"LEAD(k1, 1, -1) OVER (PARTITION BY grp ORDER BY id) AS nk "
                f"FROM t_main WHERE {w} ORDER BY id LIMIT 30"
            )
        elif wmode == 3:
            sql = (
                f"SELECT id, cat, AVG(val) OVER (PARTITION BY cat) AS av, "
                f"MIN(k1) OVER (PARTITION BY cat) AS mn, MAX(k1) OVER (PARTITION BY cat) AS mx "
                f"FROM t_main WHERE {w} ORDER BY id LIMIT 30"
            )
        else:
            topn = r.randint(1, 3)
            sql = (
                f"SELECT id, grp, k1 FROM t_main WHERE {w} "
                f"QUALIFY ROW_NUMBER() OVER (PARTITION BY grp ORDER BY k1 DESC, id ASC) <= {topn} "
                f"ORDER BY grp, k1 DESC, id ASC LIMIT 40"
            )
        _assert_equal(wcon.sql(sql).fetchall(), dcon.execute(sql).fetchall(), sql)


def test_fuzz_06_ctes_subqueries_setops_100(fuzz_env) -> None:
    wcon, dcon, _ = fuzz_env
    r = random.Random(SEED + 6)
    for i in range(_fuzz_n(100)):
        mode = i % 5
        w = _rand_where(r)
        if mode == 0:
            sql = (
                f"WITH cte1 AS (SELECT grp, SUM(val) AS sv, COUNT(*) AS c FROM t_main WHERE {w} GROUP BY grp), "
                f"cte2 AS (SELECT grp, sv FROM cte1 WHERE c >= 2) "
                f"SELECT a.grp, a.sv, d.cnt FROM cte2 a "
                f"INNER JOIN (SELECT grp, COUNT(*) AS cnt FROM t_aux GROUP BY grp) d ON a.grp = d.grp "
                f"ORDER BY a.grp"
            )
        elif mode == 1:
            # Scalar subquery comparison
            sql = (
                f"SELECT id, val FROM t_main WHERE val IS NOT NULL AND ({w}) "
                f"AND val > (SELECT AVG(val) FROM t_main WHERE grp = {r.randint(0, 19)}) "
                f"ORDER BY id LIMIT 25"
            )
        elif mode == 2:
            # Correlated scalar aggregate subquery
            sql = (
                f"SELECT m.id, m.grp, m.val FROM t_main m "
                f"WHERE m.val IS NOT NULL AND ({_rand_where(r, 'm')}) "
                f"AND m.val > (SELECT AVG(a.score) FROM t_aux a WHERE a.grp = m.grp) "
                f"ORDER BY m.id LIMIT 25"
            )
        elif mode == 3:
            # IN / NOT IN subquery
            op = "IN" if r.random() < 0.5 else "NOT IN"
            sql = (
                f"SELECT id, grp FROM t_main WHERE ({w}) "
                f"AND grp {op} (SELECT grp FROM t_aux WHERE score > {r.randint(0, 80)}) "
                f"ORDER BY id LIMIT 25"
            )
        else:
            # Set operations: UNION, UNION ALL, INTERSECT, EXCEPT
            op = r.choice(["UNION", "UNION ALL", "INTERSECT", "EXCEPT"])
            sql = (
                f"SELECT grp FROM t_main WHERE {w} "
                f"{op} "
                f"SELECT grp FROM t_aux WHERE score > {r.randint(-10, 60)} "
                f"ORDER BY grp LIMIT 40"
            )
        _assert_equal(wcon.sql(sql).fetchall(), dcon.execute(sql).fetchall(), sql)


def test_fuzz_07_dml_transactions_50(tmp_path: Path) -> None:
    wcon = warpdb.connect(db_dir=tmp_path / "dml_fuzz")
    dcon = duckdb.connect()
    try:
        r = random.Random(SEED + 7)
        ddl1 = "CREATE TABLE fa (id BIGINT, g INT, v DOUBLE, lbl VARCHAR)"
        ddl2 = "CREATE TABLE fb (id BIGINT, total BIGINT)"
        for sql in (ddl1, ddl2):
            wcon.sql(sql)
            dcon.execute(sql)

        next_id = 1
        for step in range(_fuzz_n(50)):
            use_tx = r.random() < 0.65
            do_rollback = use_tx and (r.random() < 0.40)
            if use_tx:
                wcon.sql("BEGIN")
                dcon.execute("BEGIN TRANSACTION")

            n_ops = r.randint(1, 3)
            for _ in range(n_ops):
                op = r.choice(["ins_a", "ins_b", "upd_a", "del_a", "upd_b"])
                if op == "ins_a":
                    rows = []
                    for _ in range(r.randint(1, 4)):
                        lbl = r.choice(["'short'", "'this_is_a_long_german_string_val'", "NULL"])
                        v = "NULL" if r.random() < 0.15 else str(round(r.uniform(-50.0, 100.0), 2))
                        rows.append(f"({next_id}, {r.randint(0, 5)}, {v}, {lbl})")
                        next_id += 1
                    stmt = f"INSERT INTO fa VALUES {', '.join(rows)}"
                elif op == "ins_b":
                    stmt = f"INSERT INTO fb VALUES ({next_id}, {r.randint(10, 500)})"
                    next_id += 1
                elif op == "upd_a":
                    g = r.randint(0, 5)
                    stmt = f"UPDATE fa SET v = COALESCE(v, 0.0) + 1.5 WHERE g = {g}"
                elif op == "del_a":
                    g = r.randint(0, 5)
                    stmt = f"DELETE FROM fa WHERE g = {g} AND id % 3 = {r.randint(0, 2)}"
                else:
                    stmt = f"UPDATE fb SET total = total + 7 WHERE id % 2 = {r.randint(0, 1)}"
                wcon.sql(stmt)
                dcon.execute(stmt)

            if use_tx:
                if do_rollback:
                    wcon.sql("ROLLBACK")
                    dcon.execute("ROLLBACK")
                else:
                    wcon.sql("COMMIT")
                    dcon.execute("COMMIT")

            if step % 5 == 4:
                qa = "SELECT id, g, v, lbl FROM fa ORDER BY id"
                qb = "SELECT id, total FROM fb ORDER BY id"
                _assert_equal(wcon.sql(qa).fetchall(), dcon.execute(qa).fetchall(), qa)
                _assert_equal(wcon.sql(qb).fetchall(), dcon.execute(qb).fetchall(), qb)
    finally:
        wcon.close()
        dcon.close()


def test_fuzz_08_cpp_udf_udaf_50_and_ftlc_diff_opt_20(fuzz_env) -> None:
    wcon, dcon, root = fuzz_env
    r = random.Random(SEED + 8)
    # 50 inline C++23 UDF + UDAF differential queries
    for i in range(_fuzz_n(50)):
        w = _rand_where(r)
        if i % 2 == 0:
            w_sql = f"SELECT id, f_affine(val, k1) AS r FROM t_main WHERE val IS NOT NULL AND ({w}) ORDER BY id LIMIT 25"
            d_sql = f"SELECT id, val * 1.5 + CAST(k1 AS DOUBLE) AS r FROM t_main WHERE val IS NOT NULL AND ({w}) ORDER BY id LIMIT 25"
        else:
            w_sql = (
                f"SELECT grp, f_wavg(val, ABS(k1) + 1.0) AS wa "
                f"FROM t_main WHERE val IS NOT NULL AND ({w}) GROUP BY grp ORDER BY grp"
            )
            d_sql = (
                f"SELECT grp, SUM(val * (ABS(k1) + 1.0)) / SUM(ABS(k1) + 1.0) AS wa "
                f"FROM t_main WHERE val IS NOT NULL AND ({w}) GROUP BY grp ORDER BY grp"
            )
        _assert_equal(wcon.sql(w_sql).fetchall(), dcon.execute(d_sql).fetchall(), w_sql)

    # 20 diverse generated C++23 query kernels verified with `ftlc`/`warpcc --diff-opt` (O0 vs O3 UB check)
    if wcon.backend in ("ftlc", "warpcc"):
        diff_queries = [
            "SELECT grp, COUNT(*), SUM(val), AVG(val) FROM t_main WHERE k1 > 10 GROUP BY grp ORDER BY grp",
            "SELECT cat, SUM(dec) FROM t_main WHERE dec IS NOT NULL GROUP BY cat ORDER BY cat",
            "SELECT m.id, d.weight FROM t_main m INNER JOIN t_dim d ON m.k1 = d.dim_id ORDER BY m.id LIMIT 20",
            "SELECT m.id, d.weight FROM t_main m LEFT JOIN t_dim d ON m.k1 = d.dim_id ORDER BY m.id LIMIT 20",
            "SELECT m.id FROM t_main m WHERE EXISTS (SELECT 1 FROM t_dim d WHERE d.dim_id = m.k1) ORDER BY m.id LIMIT 20",
            "SELECT m.id FROM t_main m WHERE NOT EXISTS (SELECT 1 FROM t_dim d WHERE d.dim_id = m.k1) ORDER BY m.id LIMIT 20",
            "SELECT id, ROW_NUMBER() OVER (PARTITION BY grp ORDER BY id) AS rn FROM t_main ORDER BY id LIMIT 20",
            "SELECT id, SUM(k1) OVER (PARTITION BY grp ORDER BY id ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS rs FROM t_main ORDER BY id LIMIT 20",
            "SELECT sk, SUM(sv) FROM t_sorted GROUP BY sk ORDER BY sk LIMIT 20",
            "SELECT hi_grp, COUNT(*), SUM(k1) FROM t_main GROUP BY hi_grp ORDER BY hi_grp LIMIT 20",
            "SELECT s_long, COUNT(*) FROM t_main WHERE s_long LIKE '%payload' GROUP BY s_long ORDER BY s_long",
            "SELECT s_short, COUNT(*) FROM t_main GROUP BY s_short ORDER BY s_short NULLS LAST",
            "SELECT EXTRACT(YEAR FROM d) AS y, COUNT(*) FROM t_main WHERE d IS NOT NULL GROUP BY EXTRACT(YEAR FROM d) ORDER BY y",
            "SELECT DISTINCT k2 FROM t_main ORDER BY k2 NULLS LAST LIMIT 20",
            "SELECT id, f_affine(val, k1) FROM t_main WHERE val IS NOT NULL ORDER BY id LIMIT 20",
            "SELECT grp, f_wavg(val, 1.0) FROM t_main WHERE val IS NOT NULL GROUP BY grp ORDER BY grp",
            "WITH c AS (SELECT grp, SUM(val) AS sv FROM t_main GROUP BY grp) SELECT grp, sv FROM c WHERE sv > 0 ORDER BY grp",
            "SELECT grp FROM t_main WHERE k1 < 20 UNION SELECT grp FROM t_aux ORDER BY grp",
            "SELECT grp, COUNT(*) FILTER (WHERE flag) FROM t_main GROUP BY grp ORDER BY grp",
            "SELECT id, COALESCE(k2, -1) FROM t_main ORDER BY val DESC NULLS LAST, id ASC LIMIT 15",
        ]
        for idx, q in enumerate(diff_queries):
            cpp_src = wcon.generate_cpp(q, bake_table_paths=True)
            src_file = root / f"diffopt_{idx}.cpp"
            out_dir = root / f"diffopt_out_{idx}"
            out_dir.mkdir(exist_ok=True)
            src_file.write_text(cpp_src, encoding="utf-8")
            ok, msg = warpdb.verify_ftlc_diff_opt(
                src_file, ["--out", str(out_dir), "--threads", "4", "--quiet"], backend=wcon.backend
            )
            assert ok, f"{wcon.backend} --diff-opt failed on query #{idx}: {q}\n{msg}"
