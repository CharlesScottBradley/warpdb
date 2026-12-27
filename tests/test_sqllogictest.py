"""Curated sqllogictest-style differential SQL logic suite (~200 cases) vs. DuckDB."""

from __future__ import annotations

import datetime
import decimal
import math
from pathlib import Path
from typing import Any, List, Tuple

import duckdb
import pyarrow as pa
import pytest

import warpdb
from conftest import has_ftlc


def _norm_val(v: Any) -> Any:
    if v is None:
        return None
    if isinstance(v, float):
        if math.isnan(v):
            return ("nan",)
        return round(v, 5)
    if isinstance(v, decimal.Decimal):
        return round(float(v), 5)
    if isinstance(v, bool):
        return bool(v)
    return v


def _assert_rows_equal(
    w_rows: List[Tuple[Any, ...]],
    d_rows: List[Tuple[Any, ...]],
    sql: str,
    *,
    ordered: bool = True,
) -> None:
    assert len(w_rows) == len(d_rows), f"Row count mismatch for:\n{sql}\nWarpDB({len(w_rows)}): {w_rows[:8]}\nDuckDB({len(d_rows)}): {d_rows[:8]}"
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
            if isinstance(wv, (int, float)) and isinstance(dv, (int, float)) and not isinstance(wv, bool) and not isinstance(dv, bool):
                assert abs(float(wv) - float(dv)) <= 1e-4 * max(1.0, abs(float(dv))), (
                    f"Value mismatch at row {i} col {c} for:\n{sql}\nWarpDB={w_rows[i]}\nDuckDB={d_rows[i]}"
                )
            else:
                assert wv == dv, f"Value mismatch at row {i} col {c} for:\n{sql}\nWarpDB={w_rows[i]}\nDuckDB={d_rows[i]}"


@pytest.fixture(scope="module")
def logic_env(tmp_path_factory: pytest.TempPathFactory):
    root = tmp_path_factory.mktemp("sqllogic")
    wcon = warpdb.connect(db_dir=root / "wdb")
    dcon = duckdb.connect()

    t1 = pa.table(
        {
            "a": pa.array([1, 2, 3, None, 2, -5, 0, 10], type=pa.int64()),
            "b": pa.array([10, 20, None, 40, 20, -5, 0, None], type=pa.int64()),
            "c": pa.array([1.5, -2.5, 0.0, None, 1.5, 3.0, -0.0, 10.25], type=pa.float64()),
            "flag": pa.array([True, False, None, True, False, True, None, False], type=pa.bool_()),
            "s": pa.array(
                ["", "abc", "123456789012", "1234567890123", None, "AbC", "hello_world_long", "abc"],
                type=pa.string(),
            ),
            "d": pa.array(
                [
                    datetime.date(2020, 1, 1),
                    datetime.date(2020, 6, 15),
                    datetime.date(2021, 12, 31),
                    None,
                    datetime.date(2020, 1, 1),
                    datetime.date(1999, 5, 5),
                    datetime.date(2026, 2, 28),
                    datetime.date(2026, 12, 26),
                ],
                type=pa.date32(),
            ),
            "dec": pa.array(
                [
                    decimal.Decimal("10.50"),
                    decimal.Decimal("-3.25"),
                    decimal.Decimal("0.00"),
                    None,
                    decimal.Decimal("10.50"),
                    decimal.Decimal("99.99"),
                    decimal.Decimal("-0.01"),
                    decimal.Decimal("1234.56"),
                ],
                type=pa.decimal128(10, 2),
            ),
        }
    )
    t2 = pa.table(
        {
            "k": pa.array([1, 2, 2, 4, None, -5], type=pa.int64()),
            "v": pa.array([100, 200, 250, 400, 500, -50], type=pa.int64()),
            "lbl": pa.array(["x", "y", "y2", "z", "n", "neg"], type=pa.string()),
        }
    )
    empty_t = pa.table(
        {
            "x": pa.array([], type=pa.int64()),
            "y": pa.array([], type=pa.float64()),
            "s": pa.array([], type=pa.string()),
        }
    )
    all_null_t = pa.table(
        {
            "x": pa.array([None, None, None], type=pa.int64()),
            "y": pa.array([None, None, None], type=pa.float64()),
            "s": pa.array([None, None, None], type=pa.string()),
        }
    )
    t_dup = pa.table(
        {
            "g": pa.array([1, 1, 2, 2, None, None, 3], type=pa.int64()),
            "v": pa.array([10, 20, 30, None, 40, 50, None], type=pa.int64()),
        }
    )

    for nm, tbl in [("t1", t1), ("t2", t2), ("empty_t", empty_t), ("all_null_t", all_null_t), ("t_dup", t_dup)]:
        wcon.register(nm, tbl, string_mode="german")
        dcon.register(nm, tbl)

    yield wcon, dcon
    wcon.close()
    dcon.close()


# ~200 curated SQL logic cases organized by semantic category
SQLLOGIC_CASES: List[Tuple[str, bool]] = [
    # --- 1. 3-Valued Logic (3VL) Truth Tables & Predicates (40 cases) ---
    ("SELECT a, b FROM t1 WHERE a = b ORDER BY a, b", True),
    ("SELECT a, b FROM t1 WHERE a <> b ORDER BY a, b", True),
    ("SELECT a, b FROM t1 WHERE a < b ORDER BY a, b", True),
    ("SELECT a, b FROM t1 WHERE a <= b ORDER BY a, b", True),
    ("SELECT a, b FROM t1 WHERE a > b ORDER BY a, b", True),
    ("SELECT a, b FROM t1 WHERE a >= b ORDER BY a, b", True),
    ("SELECT a FROM t1 WHERE NOT (a = 2) ORDER BY a", True),
    ("SELECT a FROM t1 WHERE NOT (a <> 2) ORDER BY a", True),
    ("SELECT a FROM t1 WHERE a IS NULL ORDER BY b", True),
    ("SELECT a FROM t1 WHERE a IS NOT NULL ORDER BY a, b NULLS LAST", True),
    ("SELECT a, flag FROM t1 WHERE flag AND a > 0 ORDER BY a", True),
    ("SELECT a, flag FROM t1 WHERE flag OR a = 2 ORDER BY a NULLS LAST, flag NULLS LAST", True),
    ("SELECT a, flag FROM t1 WHERE NOT flag ORDER BY a NULLS LAST, b NULLS LAST", True),
    ("SELECT a, flag FROM t1 WHERE flag IS NULL ORDER BY a NULLS LAST", True),
    ("SELECT a, flag FROM t1 WHERE flag IS NOT NULL ORDER BY a NULLS LAST, b NULLS LAST", True),
    ("SELECT a FROM t1 WHERE (flag OR NOT flag) ORDER BY a NULLS LAST, b NULLS LAST", True),
    ("SELECT a FROM t1 WHERE NOT (flag AND NOT flag) ORDER BY a NULLS LAST, b NULLS LAST", True),
    ("SELECT a FROM t1 WHERE a BETWEEN 0 AND 3 ORDER BY a, b NULLS LAST", True),
    ("SELECT a FROM t1 WHERE a NOT BETWEEN 0 AND 3 ORDER BY a, b NULLS LAST", True),
    ("SELECT a FROM t1 WHERE a IN (1, 2, 10) ORDER BY a, b NULLS LAST", True),
    ("SELECT a FROM t1 WHERE a NOT IN (1, 2, 10) ORDER BY a, b NULLS LAST", True),
    ("SELECT a FROM t1 WHERE a IN (1, NULL) ORDER BY a", True),
    ("SELECT a FROM t1 WHERE a NOT IN (1, NULL) ORDER BY a", True),
    ("SELECT a FROM t1 WHERE a IN (NULL) ORDER BY a", True),
    ("SELECT a FROM t1 WHERE a NOT IN (NULL) ORDER BY a", True),
    ("SELECT COALESCE(a, b, -99) AS r FROM t1 ORDER BY r NULLS LAST", True),
    ("SELECT COALESCE(a, -1) + COALESCE(b, -2) AS r FROM t1 ORDER BY r", True),
    ("SELECT NULLIF(a, 2) AS r FROM t1 ORDER BY r NULLS LAST", True),
    ("SELECT NULLIF(a, b) AS r FROM t1 ORDER BY r NULLS LAST", True),
    ("SELECT CASE WHEN a IS NULL THEN -100 WHEN a < 0 THEN -1 WHEN a = 0 THEN 0 ELSE a * 2 END AS r FROM t1 ORDER BY r", True),
    ("SELECT CASE WHEN a > 2 THEN a END AS r FROM t1 ORDER BY r NULLS LAST", True),
    ("SELECT CASE WHEN flag THEN 1 ELSE 0 END AS r FROM t1 ORDER BY r", True),
    ("SELECT a + b AS r FROM t1 ORDER BY r NULLS LAST", True),
    ("SELECT a - b AS r FROM t1 ORDER BY r NULLS LAST", True),
    ("SELECT a * b AS r FROM t1 ORDER BY r NULLS LAST", True),
    ("SELECT a, b FROM t1 WHERE a = 1 OR b = 40 ORDER BY a NULLS LAST, b NULLS LAST", True),
    ("SELECT a, b FROM t1 WHERE (a = 2 AND b = 20) OR (a = -5 AND b = -5) ORDER BY a, b", True),
    ("SELECT a, c FROM t1 WHERE c = 0.0 ORDER BY a, c", True),
    ("SELECT a, c FROM t1 WHERE c < 0.0 OR c > 2.0 ORDER BY a NULLS LAST, c", True),
    ("SELECT COUNT(*) FROM t1 WHERE a = a", True),

    # --- 2. Empty-Table & All-NULL Aggregates (25 cases) ---
    ("SELECT COUNT(*) FROM empty_t", True),
    ("SELECT COUNT(x) FROM empty_t", True),
    ("SELECT SUM(x) FROM empty_t", True),
    ("SELECT AVG(x) FROM empty_t", True),
    ("SELECT MIN(x) FROM empty_t", True),
    ("SELECT MAX(x) FROM empty_t", True),
    ("SELECT COUNT(*), COUNT(x), SUM(x), AVG(y), MIN(x), MAX(x) FROM empty_t", True),
    ("SELECT x, COUNT(*) FROM empty_t GROUP BY x", True),
    ("SELECT x, SUM(y) FROM empty_t GROUP BY x HAVING SUM(y) > 0", True),
    ("SELECT DISTINCT x FROM empty_t", True),
    ("SELECT x FROM empty_t ORDER BY x LIMIT 5", True),
    ("SELECT COUNT(*) FROM all_null_t", True),
    ("SELECT COUNT(x) FROM all_null_t", True),
    ("SELECT COUNT(DISTINCT x) FROM all_null_t", True),
    ("SELECT SUM(x), AVG(y), MIN(x), MAX(x) FROM all_null_t", True),
    ("SELECT x, COUNT(*), COUNT(y), SUM(y) FROM all_null_t GROUP BY x", True),
    ("SELECT DISTINCT x FROM all_null_t", True),
    ("SELECT COUNT(*) FROM t1 WHERE 1 = 0", True),
    ("SELECT SUM(a), AVG(c), MIN(a), MAX(a) FROM t1 WHERE a > 99999", True),
    ("SELECT a, COUNT(*) FROM t1 WHERE a > 99999 GROUP BY a", True),
    ("SELECT g, COUNT(*), COUNT(v), SUM(v), AVG(v), MIN(v), MAX(v) FROM t_dup GROUP BY g ORDER BY g NULLS LAST", True),
    ("SELECT COUNT(*), COUNT(v), COUNT(DISTINCT g), COUNT(DISTINCT v) FROM t_dup", True),
    ("SELECT g, SUM(v) FROM t_dup GROUP BY g HAVING SUM(v) > 25 ORDER BY g NULLS LAST", True),
    ("SELECT g, COUNT(*) FILTER (WHERE v IS NOT NULL) AS cn, SUM(v) FILTER (WHERE v >= 20) AS sv FROM t_dup GROUP BY g ORDER BY g NULLS LAST", True),
    ("SELECT SUM(a) FILTER (WHERE a > 0), COUNT(*) FILTER (WHERE flag) FROM t1", True),

    # --- 3. String Edge Cases: Empty, 12B/13B German Boundary, LIKE/ILIKE, Case (25 cases) ---
    ("SELECT s FROM t1 WHERE s = '' ORDER BY s", True),
    ("SELECT s FROM t1 WHERE s = '123456789012' ORDER BY s", True),
    ("SELECT s FROM t1 WHERE s = '1234567890123' ORDER BY s", True),
    ("SELECT s FROM t1 WHERE s <> 'abc' ORDER BY s", True),
    ("SELECT s FROM t1 WHERE s < '1234567890123' ORDER BY s", True),
    ("SELECT s FROM t1 WHERE s > '123456789012' ORDER BY s", True),
    ("SELECT s, LENGTH(s) AS ln FROM t1 ORDER BY s NULLS LAST, ln NULLS LAST", True),
    ("SELECT UPPER(s) AS u FROM t1 WHERE s IS NOT NULL ORDER BY u", True),
    ("SELECT LOWER(s) AS l FROM t1 WHERE s IS NOT NULL ORDER BY l", True),
    ("SELECT SUBSTRING(s FROM 1 FOR 4) AS p FROM t1 WHERE s IS NOT NULL ORDER BY p", True),
    ("SELECT SUBSTRING(s, 2, 5) AS p FROM t1 WHERE s IS NOT NULL ORDER BY p", True),
    ("SELECT s FROM t1 WHERE s LIKE '1234%' ORDER BY s", True),
    ("SELECT s FROM t1 WHERE s LIKE '%long' ORDER BY s", True),
    ("SELECT s FROM t1 WHERE s LIKE '%world%' ORDER BY s", True),
    ("SELECT s FROM t1 WHERE s LIKE 'a_c' ORDER BY s", True),
    ("SELECT s FROM t1 WHERE s ILIKE 'abc' ORDER BY s", True),
    ("SELECT s FROM t1 WHERE s NOT LIKE '123%' ORDER BY s", True),
    ("SELECT s, COUNT(*) AS cnt FROM t1 GROUP BY s ORDER BY s NULLS LAST", True),
    ("SELECT DISTINCT s FROM t1 ORDER BY s NULLS LAST", True),
    ("SELECT DISTINCT s FROM t1 ORDER BY s DESC NULLS FIRST", True),
    ("SELECT s FROM t1 WHERE s IN ('', 'abc', '1234567890123') ORDER BY s", True),
    ("SELECT s FROM t1 WHERE s NOT IN ('abc', 'AbC') ORDER BY s", True),
    ("SELECT MIN(s), MAX(s) FROM t1", True),
    ("SELECT COALESCE(s, 'MISSING') AS rs FROM t1 ORDER BY rs", True),
    ("SELECT COUNT(DISTINCT s) FROM t1", True),

    # --- 4. Dates & Decimals (20 cases) ---
    ("SELECT d FROM t1 WHERE d >= DATE '2020-06-15' ORDER BY d", True),
    ("SELECT d FROM t1 WHERE d BETWEEN DATE '2020-01-01' AND DATE '2021-12-31' ORDER BY d", True),
    ("SELECT EXTRACT(YEAR FROM d) AS y, COUNT(*) AS cnt FROM t1 WHERE d IS NOT NULL GROUP BY EXTRACT(YEAR FROM d) ORDER BY y", True),
    ("SELECT EXTRACT(MONTH FROM d) AS m FROM t1 WHERE d IS NOT NULL ORDER BY m", True),
    ("SELECT EXTRACT(DAY FROM d) AS dy FROM t1 WHERE d IS NOT NULL ORDER BY dy", True),
    ("SELECT MIN(d), MAX(d) FROM t1", True),
    ("SELECT d, COUNT(*) FROM t1 GROUP BY d ORDER BY d NULLS LAST", True),
    ("SELECT dec FROM t1 WHERE dec > 0 ORDER BY dec", True),
    ("SELECT dec FROM t1 WHERE dec < 0 ORDER BY dec", True),
    ("SELECT dec FROM t1 WHERE dec = 0 ORDER BY dec", True),
    ("SELECT SUM(dec), MIN(dec), MAX(dec) FROM t1", True),
    ("SELECT dec * 2 AS d2 FROM t1 WHERE dec IS NOT NULL ORDER BY d2", True),
    ("SELECT dec + 1.25 AS dp FROM t1 WHERE dec IS NOT NULL ORDER BY dp", True),
    ("SELECT flag, SUM(dec) AS sd FROM t1 GROUP BY flag ORDER BY flag NULLS LAST", True),
    ("SELECT CAST(a AS DOUBLE) + c AS r FROM t1 WHERE a IS NOT NULL AND c IS NOT NULL ORDER BY r", True),
    ("SELECT CAST(c AS BIGINT) AS ci FROM t1 WHERE c IS NOT NULL ORDER BY ci", True),
    ("SELECT ROUND(c, 1) AS rc FROM t1 WHERE c IS NOT NULL ORDER BY rc", True),
    ("SELECT ABS(a) AS aa, ABS(c) AS ac FROM t1 WHERE a IS NOT NULL AND c IS NOT NULL ORDER BY aa, ac", True),
    ("SELECT a, b FROM t1 WHERE a IS NOT NULL AND b IS NOT NULL AND (a % 2 = 0) ORDER BY a, b", True),
    ("SELECT COUNT(*) FROM t1 WHERE d IS NULL", True),

    # --- 5. Joins: INNER, LEFT, RIGHT, FULL, SEMI, ANTI, CROSS + NULL Keys (30 cases) ---
    ("SELECT t1.a, t2.v FROM t1 INNER JOIN t2 ON t1.a = t2.k ORDER BY t1.a, t2.v", True),
    ("SELECT t1.a, t2.v FROM t1 LEFT JOIN t2 ON t1.a = t2.k ORDER BY t1.a NULLS LAST, t2.v NULLS LAST", True),
    ("SELECT t1.a, t2.k, t2.v FROM t1 RIGHT JOIN t2 ON t1.a = t2.k ORDER BY t2.k NULLS LAST, t2.v, t1.a NULLS LAST", True),
    ("SELECT t1.a, t2.k, t2.v FROM t1 FULL OUTER JOIN t2 ON t1.a = t2.k ORDER BY t1.a NULLS LAST, t2.k NULLS LAST, t2.v NULLS LAST", True),
    ("SELECT COUNT(*) FROM t1 INNER JOIN t2 ON t1.a = t2.k", True),
    ("SELECT COUNT(*) FROM t1 LEFT JOIN t2 ON t1.a = t2.k", True),
    ("SELECT COUNT(*) FROM t1 RIGHT JOIN t2 ON t1.a = t2.k", True),
    ("SELECT COUNT(*) FROM t1 FULL OUTER JOIN t2 ON t1.a = t2.k", True),
    ("SELECT t1.a FROM t1 WHERE EXISTS (SELECT 1 FROM t2 WHERE t2.k = t1.a) ORDER BY t1.a", True),
    ("SELECT t1.a FROM t1 WHERE NOT EXISTS (SELECT 1 FROM t2 WHERE t2.k = t1.a) ORDER BY t1.a NULLS LAST, t1.b NULLS LAST", True),
    ("SELECT t1.a FROM t1 WHERE EXISTS (SELECT 1 FROM t2 WHERE t2.k = t1.a AND t2.v > 200) ORDER BY t1.a", True),
    ("SELECT t1.a FROM t1 WHERE NOT EXISTS (SELECT 1 FROM t2 WHERE t2.k = t1.a AND t2.v > 200) ORDER BY t1.a NULLS LAST, t1.b NULLS LAST", True),
    ("SELECT t1.a, SUM(t2.v) AS sv FROM t1 INNER JOIN t2 ON t1.a = t2.k GROUP BY t1.a ORDER BY t1.a", True),
    ("SELECT t1.a, COUNT(t2.v) AS cv, SUM(t2.v) AS sv FROM t1 LEFT JOIN t2 ON t1.a = t2.k GROUP BY t1.a ORDER BY t1.a NULLS LAST", True),
    ("SELECT t1.a, t2.v FROM t1 LEFT JOIN t2 ON t1.a = t2.k WHERE t2.k IS NULL ORDER BY t1.a NULLS LAST, t1.b NULLS LAST", True),
    ("SELECT t1.a, t2.v FROM t1 INNER JOIN t2 ON t1.a = t2.k WHERE t2.v >= 200 ORDER BY t1.a, t2.v", True),
    ("SELECT t1.a, t2.lbl FROM t1 INNER JOIN t2 ON t1.a = t2.k AND t1.b > 0 ORDER BY t1.a, t2.lbl", True),
    ("SELECT t1.a, t2.lbl FROM t1 LEFT JOIN t2 ON t1.a = t2.k AND t2.v > 220 ORDER BY t1.a NULLS LAST, t2.lbl NULLS LAST", True),
    ("SELECT COUNT(*) FROM t1 CROSS JOIN t2", True),
    ("SELECT COUNT(*) FROM t1 INNER JOIN empty_t ON t1.a = empty_t.x", True),
    ("SELECT COUNT(*) FROM t1 LEFT JOIN empty_t ON t1.a = empty_t.x", True),
    ("SELECT COUNT(*) FROM empty_t LEFT JOIN t1 ON empty_t.x = t1.a", True),
    ("SELECT t1.a FROM t1 WHERE t1.a IN (SELECT k FROM t2 WHERE k IS NOT NULL) ORDER BY t1.a", True),
    ("SELECT t1.a FROM t1 WHERE t1.a NOT IN (SELECT k FROM t2 WHERE k IS NOT NULL) ORDER BY t1.a", True),
    ("SELECT t1.a FROM t1 WHERE t1.a IN (SELECT k FROM t2) ORDER BY t1.a", True),
    ("SELECT t1.a FROM t1 WHERE t1.a NOT IN (SELECT k FROM t2) ORDER BY t1.a", True),
    ("SELECT t1.a FROM t1 WHERE t1.a IN (SELECT x FROM empty_t) ORDER BY t1.a", True),
    ("SELECT t1.a FROM t1 WHERE t1.a NOT IN (SELECT x FROM empty_t) ORDER BY t1.a NULLS LAST, t1.b NULLS LAST", True),
    ("SELECT a.a, b.a FROM t1 a INNER JOIN t1 b ON a.a = b.a WHERE a.a IS NOT NULL ORDER BY a.a, b.a", True),
    ("SELECT t_dup.g, SUM(t2.v) AS sv FROM t_dup INNER JOIN t2 ON t_dup.g = t2.k GROUP BY t_dup.g ORDER BY t_dup.g", True),

    # --- 6. ORDER BY, NULLS FIRST/LAST, LIMIT/OFFSET, DISTINCT (20 cases) ---
    ("SELECT a FROM t1 ORDER BY a ASC NULLS FIRST", True),
    ("SELECT a FROM t1 ORDER BY a ASC NULLS LAST", True),
    ("SELECT a FROM t1 ORDER BY a DESC NULLS FIRST", True),
    ("SELECT a FROM t1 ORDER BY a DESC NULLS LAST", True),
    ("SELECT a, b FROM t1 ORDER BY a ASC NULLS LAST, b DESC NULLS FIRST", True),
    ("SELECT a FROM t1 ORDER BY a ASC NULLS LAST LIMIT 0", True),
    ("SELECT a FROM t1 ORDER BY a ASC NULLS LAST LIMIT 3", True),
    ("SELECT a FROM t1 ORDER BY a ASC NULLS LAST LIMIT 3 OFFSET 2", True),
    ("SELECT a FROM t1 ORDER BY a ASC NULLS LAST LIMIT 10 OFFSET 100", True),
    ("SELECT a FROM t1 ORDER BY a DESC NULLS LAST LIMIT 1", True),
    ("SELECT DISTINCT a FROM t1 ORDER BY a ASC NULLS LAST", True),
    ("SELECT DISTINCT a FROM t1 ORDER BY a DESC NULLS FIRST", True),
    ("SELECT DISTINCT a, b FROM t1 ORDER BY a NULLS LAST, b NULLS LAST", True),
    ("SELECT DISTINCT flag FROM t1 ORDER BY flag NULLS LAST", True),
    ("SELECT a FROM t1 LIMIT 0", True),
    ("SELECT a, COUNT(*) AS cnt FROM t1 GROUP BY a ORDER BY cnt DESC, a ASC NULLS LAST LIMIT 4", True),
    ("SELECT k, SUM(v) AS sv FROM t2 GROUP BY k ORDER BY sv DESC NULLS LAST, k ASC NULLS LAST", True),
    ("SELECT g, SUM(v) AS sv FROM t_dup GROUP BY g ORDER BY sv ASC NULLS FIRST, g ASC NULLS LAST", True),
    ("SELECT g, SUM(v) AS sv FROM t_dup GROUP BY g ORDER BY sv DESC NULLS LAST, g ASC NULLS LAST", True),
    ("SELECT s FROM t1 ORDER BY s ASC NULLS FIRST LIMIT 4", True),

    # --- 7. Windows, QUALIFY, CTEs, Set Ops, Subqueries (40 cases) ---
    ("SELECT k, v, ROW_NUMBER() OVER (PARTITION BY k ORDER BY v ASC) AS rn FROM t2 ORDER BY k NULLS LAST, v", True),
    ("SELECT k, v, RANK() OVER (PARTITION BY k ORDER BY v DESC) AS rk FROM t2 ORDER BY k NULLS LAST, v DESC", True),
    ("SELECT k, v, DENSE_RANK() OVER (ORDER BY k ASC NULLS LAST) AS dr FROM t2 ORDER BY k NULLS LAST, v", True),
    ("SELECT k, v, SUM(v) OVER (PARTITION BY k) AS ps FROM t2 ORDER BY k NULLS LAST, v", True),
    ("SELECT k, v, SUM(v) OVER (PARTITION BY k ORDER BY v ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) AS rs FROM t2 ORDER BY k NULLS LAST, v", True),
    ("SELECT k, v, LAG(v, 1, -1) OVER (PARTITION BY k ORDER BY v) AS pv FROM t2 ORDER BY k NULLS LAST, v", True),
    ("SELECT k, v, LEAD(v, 1, -1) OVER (PARTITION BY k ORDER BY v) AS nv FROM t2 ORDER BY k NULLS LAST, v", True),
    ("SELECT k, v, AVG(v) OVER (PARTITION BY k) AS av FROM t2 ORDER BY k NULLS LAST, v", True),
    ("SELECT k, v, MIN(v) OVER (PARTITION BY k) AS mn, MAX(v) OVER (PARTITION BY k) AS mx FROM t2 ORDER BY k NULLS LAST, v", True),
    ("SELECT k, v FROM t2 QUALIFY ROW_NUMBER() OVER (PARTITION BY k ORDER BY v DESC) = 1 ORDER BY k NULLS LAST", True),
    ("SELECT g, v, COUNT(v) OVER (PARTITION BY g) AS cv FROM t_dup ORDER BY g NULLS LAST, v NULLS LAST", True),
    ("WITH cte AS (SELECT a, b FROM t1 WHERE a IS NOT NULL) SELECT a, SUM(b) FROM cte GROUP BY a ORDER BY a", True),
    ("WITH c1 AS (SELECT k, SUM(v) AS sv FROM t2 GROUP BY k), c2 AS (SELECT k, sv * 2 AS dsv FROM c1 WHERE sv > 0) SELECT k, dsv FROM c2 ORDER BY k NULLS LAST", True),
    ("WITH base AS (SELECT a FROM t1 WHERE a IS NOT NULL) SELECT COUNT(*) FROM base WHERE a > (SELECT AVG(a) FROM base)", True),
    ("SELECT a FROM t1 WHERE a IS NOT NULL AND a > (SELECT AVG(a) FROM t1) ORDER BY a", True),
    ("SELECT a FROM t1 WHERE a = (SELECT MAX(k) FROM t2) ORDER BY a", True),
    ("SELECT a FROM t1 WHERE a = (SELECT MAX(x) FROM empty_t) ORDER BY a", True),
    ("SELECT (SELECT COUNT(*) FROM t2) AS n2, COUNT(*) AS n1 FROM t1", True),
    ("SELECT a FROM t1 WHERE a IS NOT NULL UNION SELECT k FROM t2 WHERE k IS NOT NULL ORDER BY a", True),
    ("SELECT a FROM t1 WHERE a IS NOT NULL UNION ALL SELECT k FROM t2 WHERE k IS NOT NULL ORDER BY a", True),
    ("SELECT a FROM t1 UNION SELECT k FROM t2 ORDER BY a NULLS LAST", True),
    ("SELECT a FROM t1 WHERE a IS NOT NULL INTERSECT SELECT k FROM t2 WHERE k IS NOT NULL ORDER BY a", True),
    ("SELECT a FROM t1 WHERE a IS NOT NULL EXCEPT SELECT k FROM t2 WHERE k IS NOT NULL ORDER BY a", True),
    ("SELECT k FROM t2 WHERE k IS NOT NULL EXCEPT SELECT a FROM t1 WHERE a IS NOT NULL ORDER BY k", True),
    ("SELECT x FROM (SELECT a AS x, b AS y FROM t1 WHERE a IS NOT NULL) AS sub WHERE x >= 2 ORDER BY x, y NULLS LAST", True),
    ("SELECT g, tot FROM (SELECT g, SUM(v) AS tot FROM t_dup GROUP BY g) AS sub WHERE tot IS NOT NULL ORDER BY g NULLS LAST", True),
    ("SELECT t1.a FROM t1 WHERE t1.a IS NOT NULL AND t1.b > (SELECT AVG(t2.v) / 10.0 FROM t2 WHERE t2.k = t1.a) ORDER BY t1.a", True),
    ("SELECT g, MEDIAN(v) AS med FROM t_dup WHERE v IS NOT NULL GROUP BY g ORDER BY g NULLS LAST", True),
    ("SELECT g, ARG_MAX(v, v) AS amx, ARG_MIN(v, v) AS amn FROM t_dup WHERE v IS NOT NULL GROUP BY g ORDER BY g NULLS LAST", True),
    ("SELECT COUNT(*) FROM (SELECT DISTINCT a FROM t1) AS d", True),
    ("SELECT 1 + 2 * 3 AS x, (1 + 2) * 3 AS y, -5 + 2 AS z", True),
    ("SELECT CAST('42' AS BIGINT) + 8 AS v", True),
    ("SELECT COALESCE(NULL, NULL, 7) AS v", True),
    ("SELECT CASE WHEN 1 = 2 THEN 'a' WHEN 2 = 2 THEN 'b' ELSE 'c' END AS v", True),
    ("SELECT CASE WHEN NULL THEN 1 ELSE 2 END AS v", True),
    ("SELECT CASE WHEN 1 = 1 THEN NULL ELSE 5 END AS v", True),
    ("SELECT a FROM t1 WHERE a IS NOT NULL GROUP BY a HAVING COUNT(*) > 1 ORDER BY a", True),
    ("SELECT k FROM t2 GROUP BY k HAVING SUM(v) > (SELECT AVG(v) FROM t2) ORDER BY k NULLS LAST", True),
    ("SELECT a, COUNT(*) AS cnt FROM t1 GROUP BY a HAVING COUNT(*) >= 1 ORDER BY a NULLS LAST", True),
    ("SELECT COUNT(*) FROM (SELECT a FROM t1 UNION ALL SELECT k FROM t2) AS u", True),
]


def test_sqllogictest_count_at_least_200() -> None:
    assert len(SQLLOGIC_CASES) == 200


@pytest.mark.parametrize("case_idx", range(len(SQLLOGIC_CASES)))
def test_sqllogictest_case(logic_env, case_idx: int) -> None:
    wcon, dcon = logic_env
    sql, ordered = SQLLOGIC_CASES[case_idx]
    w_rows = wcon.sql(sql).fetchall()
    d_rows = dcon.execute(sql).fetchall()
    _assert_rows_equal(w_rows, d_rows, sql, ordered=ordered)


def test_sqllogictest_compiled_single_table_parity(logic_env) -> None:
    """Verify single-table sqllogictest cases execute identically when compiled (jit_threshold = 0)."""
    wcon, dcon = logic_env
    # Representative 24-query slice spanning 3VL, NULLs, empty/all-null aggs, German strings, dates, decimals;
    # run all 200 cases compiled when fast FTLC is present.
    sample_indices = (
        list(range(len(SQLLOGIC_CASES)))
        if has_ftlc()
        else [0, 6, 11, 17, 20, 22, 26, 30, 40, 46, 51, 56, 65, 70, 74, 82, 87, 90, 96, 102, 108, 114, 185, 195]
    )
    wcon.sql("SET jit_threshold = 0")
    try:
        for idx in sample_indices:
            sql, ordered = SQLLOGIC_CASES[idx]
            res = wcon.sql(sql)
            # Constant-only queries or O(1) COUNT(*) may still take zero-compile evaluator; regular scans must compile.
            if " FROM " in sql and not sql.startswith("SELECT COUNT(*) FROM empty_t") and not sql.startswith("SELECT COUNT(*) FROM all_null_t"):
                assert res.stats.backend != "eval", f"Expected compiled execution for case {idx}: {sql}"
            _assert_rows_equal(res.fetchall(), dcon.execute(sql).fetchall(), sql, ordered=ordered)
    finally:
        wcon.sql("SET jit_threshold = 8192")
