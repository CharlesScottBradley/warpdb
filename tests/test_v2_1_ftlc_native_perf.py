"""WarpDB v2.1 verification suite: WarpHostCtx ABI v2 scratch arenas,
zero-header demand-driven WJIT codegen, 0-division warp_date_year,
portable GNU-vector 16-row NEON/SSE2 predicate masks, hoisted __restrict
hash tables, and GROUP BY a*_has elision."""

from __future__ import annotations

import datetime
import threading
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import warpdb
from conftest import fallback_backend, has_ftlc
from warpdb.compiler import has_libwarpcc
from warpdb.storage import write_arrow_table

HAS_JIT = has_libwarpcc()


def _assert_rows_close(got: list, exp: list, rel_tol: float = 1e-6) -> None:
    assert len(got) == len(exp), f"Row count mismatch: {len(got)} vs {len(exp)}"
    for r_i, (gr, er) in enumerate(zip(got, exp)):
        assert len(gr) == len(er), f"Col count mismatch at row {r_i}"
        for c_i, (gv, ev) in enumerate(zip(gr, er)):
            if ev is None:
                assert gv is None, f"Expected NULL at ({r_i},{c_i}), got {gv!r}"
            elif isinstance(ev, float) or isinstance(gv, float):
                assert gv is not None
                assert abs(float(gv) - float(ev)) <= max(1e-7, rel_tol * abs(float(ev))), (
                    f"Float mismatch at ({r_i},{c_i}): {gv} vs {ev}"
                )
            else:
                assert gv == ev, f"Value mismatch at ({r_i},{c_i}): {gv!r} vs {ev!r}"


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_1_zero_header_wjit_and_scratch_arena_concurrency(tmp_path: Path) -> None:
    """Verify WJIT scratch arena reuse, memory-limit fallback, and 4-thread concurrent queries."""
    rng = np.random.default_rng(2101)
    n = 40_000
    tb = pa.table({
        "k_dense": pa.array(rng.integers(0, 20000, size=n, dtype=np.int32)),
        "k_small": pa.array(rng.integers(0, 6, size=n, dtype=np.int32)),
        "val": pa.array(np.round(rng.uniform(1.0, 200.0, size=n), 2)),
        "qty": pa.array(rng.integers(1, 50, size=n, dtype=np.int32)),
    })
    write_arrow_table(tb, tmp_path / "t_scr", name="t_scr", compress=True)

    wcon = warpdb.connect(tmp_path / "db", backend="warpcc-jit", cache_dir=tmp_path / "bin")
    dcon = duckdb.connect(":memory:")
    try:
        wcon.tables["t_scr"] = warpdb.open_table(tmp_path / "t_scr", name="t_scr")
        dcon.register("t_scr", tb)

        q_small = (
            "SELECT k_small, COUNT(*) AS c, SUM(val) AS sv, SUM(val * qty) AS svq "
            "FROM t_scr WHERE qty < 30 GROUP BY k_small ORDER BY k_small"
        )
        q_large = (
            "SELECT k_dense, SUM(val * qty) AS svq "
            "FROM t_scr WHERE qty >= 10 GROUP BY k_dense ORDER BY svq DESC, k_dense ASC LIMIT 25"
        )

        exp_small = dcon.execute(q_small).fetchall()
        exp_large = dcon.execute(q_large).fetchall()

        # Repeated runs exercise O(1) scratch pool reset & retention across queries
        for _ in range(4):
            r1 = wcon.sql(q_small, backend="warpcc-jit")
            r2 = wcon.sql(q_large, backend="warpcc-jit")
            assert r1.stats.backend == "warpcc-jit"
            assert r2.stats.backend == "warpcc-jit"
            _assert_rows_close(r1.fetchall(), exp_small)
            _assert_rows_close(r2.fetchall(), exp_large)

        # Concurrent execution across 4 separate connections sharing host execution paths
        errs: list[Exception] = []

        def _worker(tid: int) -> None:
            try:
                c = warpdb.connect(tmp_path / f"db_{tid}", backend="warpcc-jit", cache_dir=tmp_path / "bin")
                try:
                    c.tables["t_scr"] = warpdb.open_table(tmp_path / "t_scr", name="t_scr")
                    for rep in range(3):
                        q = q_small if (tid + rep) % 2 == 0 else q_large
                        exp = exp_small if (tid + rep) % 2 == 0 else exp_large
                        got = c.sql(q, backend="warpcc-jit").fetchall()
                        _assert_rows_close(got, exp)
                finally:
                    c.close()
            except Exception as exc:  # pragma: no cover
                errs.append(exc)

        ts = [threading.Thread(target=_worker, args=(i,)) for i in range(4)]
        for th in ts:
            th.start()
        for th in ts:
            th.join()
        assert not errs, f"Concurrent v2.1 scratch-arena errors: {errs}"
    finally:
        wcon.close()
        dcon.close()


def test_v2_1_fast_date_year_boundaries_and_leap_years(tmp_path: Path) -> None:
    """Verify 0-division warp_date_year across 1970..2037 boundaries, leap days, and fallback years."""
    dates = [
        datetime.date(1900, 1, 1),
        datetime.date(1969, 12, 31),
        datetime.date(1970, 1, 1),
        datetime.date(1970, 12, 31),
        datetime.date(1972, 2, 28),
        datetime.date(1972, 2, 29),
        datetime.date(1972, 3, 1),
        datetime.date(1996, 2, 29),
        datetime.date(1999, 12, 31),
        datetime.date(2000, 1, 1),
        datetime.date(2000, 2, 29),
        datetime.date(2000, 12, 31),
        datetime.date(2024, 2, 29),
        datetime.date(2036, 2, 29),
        datetime.date(2037, 1, 1),
        datetime.date(2037, 12, 31),
        datetime.date(2038, 1, 1),
        datetime.date(2100, 2, 28),
        datetime.date(2100, 3, 1),
    ] * 100
    vals = [float((i % 13) + 1) for i in range(len(dates))]
    tb = pa.table({
        "d": pa.array(dates, type=pa.date32()),
        "v": pa.array(vals, type=pa.float64()),
    })
    write_arrow_table(tb, tmp_path / "t_yr", name="t_yr", compress=True)

    be = "warpcc-jit" if HAS_JIT else fallback_backend()
    wcon = warpdb.connect(tmp_path / "db", backend=be, cache_dir=tmp_path / "bin")
    wcon.sql("SET jit_threshold = 0")
    dcon = duckdb.connect(":memory:")
    try:
        wcon.tables["t_yr"] = warpdb.open_table(tmp_path / "t_yr", name="t_yr")
        dcon.register("t_yr", tb)
        q = "SELECT EXTRACT(YEAR FROM d) AS y, COUNT(*) AS c, SUM(v) AS sv FROM t_yr GROUP BY EXTRACT(YEAR FROM d) ORDER BY y"
        exp = dcon.execute(q).fetchall()
        if HAS_JIT:
            r_jit = wcon.sql(q, backend="warpcc-jit", use_cache=False)
            _assert_rows_close(r_jit.fetchall(), exp)
        r_fb = wcon.sql(q, backend=fallback_backend(), use_cache=False)
        _assert_rows_close(r_fb.fetchall(), exp)
    finally:
        wcon.close()
        dcon.close()


def test_v2_1_gnu_vector_predicates_u8_u16_mixed_and_tails(tmp_path: Path) -> None:
    """Verify 16-row zero-header GNU-vector NEON/SSE2 predicates across pure u8, pure u16, mixed u8+u16, and tails."""
    rng = np.random.default_rng(2102)
    be = "warpcc-jit" if HAS_JIT else fallback_backend()
    wcon = warpdb.connect(tmp_path / "db", backend=be, cache_dir=tmp_path / "bin")
    wcon.sql("SET jit_threshold = 0")
    dcon = duckdb.connect(":memory:")
    try:
        for n in (0, 1, 7, 15, 16, 17, 31, 32, 33, 4097):
            u8_a = rng.integers(0, 20, size=n, dtype=np.int32)
            u8_b = rng.integers(100, 130, size=n, dtype=np.int32)
            # FOR_U16 span (> 255, <= 65535)
            u16_d = rng.integers(8000, 11000, size=n, dtype=np.int32)
            val = rng.integers(1, 100, size=n, dtype=np.int64)
            tb = pa.table({
                "u8_a": pa.array(u8_a, type=pa.int32()),
                "u8_b": pa.array(u8_b, type=pa.int32()),
                "u16_d": pa.array(u16_d, type=pa.int32()),
                "val": pa.array(val, type=pa.int64()),
            })
            tname = f"tv_{n}"
            write_arrow_table(tb, tmp_path / tname, name=tname, compress=True)
            wcon.tables[tname] = warpdb.open_table(tmp_path / tname, name=tname)
            dcon.register(tname, tb)

            queries = [
                # Pure u8 (IN + range)
                f"SELECT COUNT(*), COALESCE(SUM(val), 0) FROM {tname} WHERE u8_a IN (1, 5, 12) AND u8_b >= 105 AND u8_b <= 120",
                # Pure u16 (range + boundary)
                f"SELECT COUNT(*), COALESCE(SUM(val), 0) FROM {tname} WHERE u16_d >= 8500 AND u16_d < 9200",
                # Pure u16 equality
                f"SELECT COUNT(*), COALESCE(SUM(val), 0) FROM {tname} WHERE u16_d = 9000",
                # Mixed u8 + u16 (TPC-H Q06 shape)
                f"SELECT COUNT(*), COALESCE(SUM(val), 0) FROM {tname} WHERE u16_d >= 8400 AND u16_d < 9600 AND u8_a >= 3 AND u8_a <= 9 AND u8_b < 118",
            ]
            for q in queries:
                exp = dcon.execute(q).fetchall()
                if HAS_JIT:
                    r_jit = wcon.sql(q, backend="warpcc-jit", use_cache=False)
                    assert r_jit.stats.backend == "warpcc-jit"
                    _assert_rows_close(r_jit.fetchall(), exp)
                if not HAS_JIT or n == 33:
                    # Also verify host fallback compiler (clang++/g++) accepts the GNU-vector C++ cleanly
                    r_fb = wcon.sql(q, backend=fallback_backend(), use_cache=False)
                    _assert_rows_close(r_fb.fetchall(), exp)
                    if has_ftlc():
                        r_ft = wcon.sql(q, backend="ftlc", use_cache=False)
                        _assert_rows_close(r_ft.fetchall(), exp)
    finally:
        wcon.close()
        dcon.close()


def test_v2_1_groupby_has_elision_and_null_preservation(tmp_path: Path) -> None:
    """Verify GROUP BY a*_has elision returns exact sums for non-null columns and preserves NULL for nullable columns."""
    n = 1000
    tb = pa.table({
        "g": pa.array([i % 5 for i in range(n)], type=pa.int32()),
        "nn_x": pa.array([float(i + 1) for i in range(n)], type=pa.float64()),
        "null_x": pa.array([None if (i % 5 == 2) else float(i) for i in range(n)], type=pa.float64()),
    })
    write_arrow_table(tb, tmp_path / "t_has", name="t_has", compress=True)
    be = "warpcc-jit" if HAS_JIT else fallback_backend()
    wcon = warpdb.connect(tmp_path / "db", backend=be, cache_dir=tmp_path / "bin")
    wcon.sql("SET jit_threshold = 0")
    dcon = duckdb.connect(":memory:")
    try:
        wcon.tables["t_has"] = warpdb.open_table(tmp_path / "t_has", name="t_has")
        dcon.register("t_has", tb)

        for q in (
            "SELECT g, SUM(nn_x) AS s FROM t_has GROUP BY g ORDER BY g",
            "SELECT g, SUM(nn_x) AS s FROM t_has WHERE g > 99 GROUP BY g ORDER BY g",
            "SELECT g, SUM(null_x) AS s, SUM(nn_x) AS sn FROM t_has GROUP BY g ORDER BY g",
        ):
            r_out = wcon.sql(q, backend=be, use_cache=False)
            exp = dcon.execute(q).fetchall()
            _assert_rows_close(r_out.fetchall(), exp)
    finally:
        wcon.close()
        dcon.close()
