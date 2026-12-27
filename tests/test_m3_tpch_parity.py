"""Milestone 3 differential parity tests: all 22 official TPC-H queries, set ops, DATE_TRUNC, and UB verification."""

from __future__ import annotations

import datetime
import platform
import tempfile
from pathlib import Path
from typing import Any, List, Tuple

import duckdb
import pytest

import warpdb
from conftest import default_backend, has_ftlc
from warpdb.compiler import verify_ftlc_diff_opt


def _fallback_backend() -> str:
    return "clang" if platform.system() == "Darwin" else "gcc"


def _assert_rows_match(expected: List[Tuple[Any, ...]], actual: List[Tuple[Any, ...]], tol: float = 1e-7) -> float:
    assert len(actual) == len(expected), f"Row count mismatch: {len(actual)} != {len(expected)}"
    max_rel = 0.0
    for i, (r1, r2) in enumerate(zip(expected, actual)):
        assert len(r2) == len(r1), f"Row {i} col count mismatch: {len(r2)} != {len(r1)}"
        for j, (a, b) in enumerate(zip(r1, r2)):
            if a is None or b is None:
                assert a is None and b is None, f"Row {i} col {j} NULL mismatch: {a!r} vs {b!r}"
            elif isinstance(a, bool):
                assert bool(b) == a, f"Row {i} col {j} bool mismatch: {a!r} vs {b!r}"
            elif isinstance(a, (int, float)) or hasattr(a, "__float__"):
                fa, fb = float(a), float(b)
                rel = abs(fa - fb) / max(1.0, abs(fa))
                if rel > max_rel:
                    max_rel = rel
                assert rel <= tol, f"Row {i} col {j} numeric mismatch: {fa} vs {fb} (rel={rel:.3e})"
            elif isinstance(a, datetime.datetime) and isinstance(b, datetime.date):
                assert a.date() == b, f"Row {i} col {j} date mismatch: {a!r} vs {b!r}"
            else:
                assert str(a) == str(b), f"Row {i} col {j} string mismatch: {a!r} vs {b!r}"
    return max_rel


@pytest.fixture(scope="module")
def tpch_sf005():
    dcon = duckdb.connect(":memory:")
    dcon.execute("INSTALL tpch; LOAD tpch; CALL dbgen(sf=0.05);")
    tmp = Path(tempfile.mkdtemp(prefix="warpdb_tpch_test_"))
    wcon = warpdb.connect(tmp / "db", backend=default_backend())
    wcon.sql("SET jit_threshold = 0")
    for tbl in ["customer", "lineitem", "nation", "orders", "part", "partsupp", "region", "supplier"]:
        wcon.register(tbl, dcon.sql(f"SELECT * FROM {tbl}").to_arrow_table())
    queries = dict(dcon.execute("SELECT query_nr, query FROM tpch_queries() ORDER BY query_nr").fetchall())
    yield dcon, wcon, queries
    wcon.close()
    dcon.close()


@pytest.mark.parametrize("qnr", list(range(1, 23)))
def test_tpch_all_22_ftlc_parity(tpch_sf005, qnr: int) -> None:
    dcon, wcon, queries = tpch_sf005
    sql = queries[qnr]
    expected = dcon.execute(sql).fetchall()
    res = wcon.sql(sql, backend=default_backend())
    assert res.stats.backend != "eval"
    actual = res.fetchall()
    max_rel = _assert_rows_match(expected, actual, tol=1e-7)
    assert max_rel <= 1e-7


@pytest.mark.skipif(not has_ftlc(), reason="fallback already covered by primary parametrized TPC-H suite when ftlc is absent")
@pytest.mark.parametrize("qnr", [1, 2, 4, 5, 7, 8, 9, 11, 13, 15, 16, 17, 18, 19, 20, 21, 22])
def test_tpch_complex_fallback_backend_parity(tpch_sf005, qnr: int) -> None:
    dcon, wcon, queries = tpch_sf005
    sql = queries[qnr]
    expected = dcon.execute(sql).fetchall()
    actual = wcon.sql(sql, backend=_fallback_backend()).fetchall()
    _assert_rows_match(expected, actual, tol=1e-7)


@pytest.mark.skipif(not has_ftlc(), reason="ftlc binary required for --diff-opt")
def test_tpch_ftlc_diff_opt_no_ub(tpch_sf005) -> None:
    """Verify 0 UB differences (-O0 vs -O3) via `ftlc --diff-opt` on representative TPC-H queries."""
    _, wcon, queries = tpch_sf005
    tmp = Path(tempfile.mkdtemp(prefix="warpdb_tpch_ub_"))
    for qnr in [1, 3, 5, 6, 10, 12, 14, 19]:
        cpp_src = wcon.generate_cpp(queries[qnr], bake_table_paths=True)
        src_p = tmp / f"q{qnr}.cpp"
        src_p.write_text(cpp_src)
        ok, out = verify_ftlc_diff_opt(src_p, ["--threads", "1", "--quiet"])
        assert ok, f"ftlc --diff-opt failed on TPC-H Q{qnr}: {out}"


def test_intersect_and_except_set_ops(tmp_path: Path) -> None:
    dcon = duckdb.connect(":memory:")
    dcon.execute("CREATE TABLE a AS SELECT * FROM (VALUES (1, 'x'), (1, 'x'), (2, 'y'), (3, 'z')) t(id, tag)")
    dcon.execute("CREATE TABLE b AS SELECT * FROM (VALUES (1, 'x'), (2, 'y'), (4, 'w')) t(id, tag)")
    wcon = warpdb.connect(tmp_path / "db")
    wcon.register("a", dcon.sql("SELECT * FROM a").to_arrow_table())
    wcon.register("b", dcon.sql("SELECT * FROM b").to_arrow_table())

    for sql in [
        "SELECT id, tag FROM a INTERSECT SELECT id, tag FROM b ORDER BY id",
        "SELECT id, tag FROM a INTERSECT ALL SELECT id, tag FROM b ORDER BY id",
        "SELECT id, tag FROM a EXCEPT SELECT id, tag FROM b ORDER BY id",
        "SELECT id, tag FROM a EXCEPT ALL SELECT id, tag FROM b ORDER BY id",
    ]:
        _assert_rows_match(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close()


def test_date_trunc_and_substring_from_for(tmp_path: Path) -> None:
    dcon = duckdb.connect(":memory:")
    dcon.execute(
        "CREATE TABLE ev AS SELECT * FROM (VALUES "
        "(DATE '2024-03-19', '13-456-7890'), "
        "(DATE '2025-11-05', '31-999-0001')) t(dt, phone)"
    )
    wcon = warpdb.connect(tmp_path / "db")
    wcon.register("ev", dcon.sql("SELECT * FROM ev").to_arrow_table())

    sql = (
        "SELECT DATE_TRUNC('year', dt) AS y, DATE_TRUNC('month', dt) AS m, "
        "DATE_TRUNC('day', dt) AS d, SUBSTRING(phone FROM 1 FOR 2) AS cc "
        "FROM ev ORDER BY dt"
    )
    _assert_rows_match(dcon.execute(sql).fetchall(), wcon.sql(sql).fetchall())
    wcon.close()
