"""Tests for zone-map row-group pruning, parameterized query caching, and EXPLAIN ANALYZE."""

from __future__ import annotations

import math
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa

import warpdb


def test_zone_map_row_group_pruning(tmp_path: Path) -> None:
    # 200,000 sorted rows = 4 row groups of 65,536
    n = 200_000
    ts = np.arange(n, dtype=np.int64)
    val = (ts % 100).astype(np.float64) * 1.5
    tbl = pa.table({"ts": ts, "val": val})

    dcon = duckdb.connect(":memory:")
    dcon.register("events", tbl)

    with warpdb.connect(tmp_path / "zm_db", backend="ftlc") as con:
        con.register("events", tbl)
        # Predicate matches ONLY inside row group 3 (rows 196,608..199,999)
        q = "SELECT COUNT(*) AS n, SUM(val) AS s FROM events WHERE ts >= 197000 AND ts < 199500"
        res = con.sql(q)
        assert res.stats.row_groups_total == 4
        assert res.stats.row_groups_scanned == 1
        assert res.stats.row_groups_pruned == 3

        exp = dcon.execute(q).fetchone()
        got = res.fetchone()
        assert got[0] == exp[0]
        assert math.isclose(got[1], exp[1], rel_tol=1e-9)

        # Out-of-range predicate prunes ALL 4 row groups
        q_empty = "SELECT COUNT(*) AS n, SUM(val) AS s FROM events WHERE ts > 500000"
        res_e = con.sql(q_empty)
        assert res_e.stats.row_groups_scanned == 0
        assert res_e.stats.row_groups_pruned == 4
        assert res_e.fetchone() == (0, None)

    dcon.close()


def test_parameterized_query_cache_zero_compile_ms(tmp_path: Path) -> None:
    n = 50_000
    x = np.arange(n, dtype=np.int64)
    y = np.linspace(0.0, 100.0, n, dtype=np.float64)
    tbl = pa.table({"x": x, "y": y})

    with warpdb.connect(tmp_path / "param_db", backend="ftlc") as con:
        con.register("nums", tbl)
        q = "SELECT COUNT(*) AS n, SUM(y) AS s FROM nums WHERE x >= $1 AND y <= $2"

        r1 = con.sql(q, params=[10000, 50.0], use_cache=True)
        assert not r1.stats.cache_hit
        assert r1.stats.compile_ms > 0.0

        # Re-execute with DIFFERENT parameter bindings -> 0.0 ms compile cache hit!
        r2 = con.sql(q, params=[20000, 80.0], use_cache=True)
        assert r2.stats.cache_hit
        assert r2.stats.compile_ms == 0.0
        assert r2.fetchone()[0] != r1.fetchone()[0]

        # Verify numerical accuracy against numpy
        mask = (x >= 20000) & (y <= 80.0)
        assert r2.fetchone()[0] == int(mask.sum())
        assert math.isclose(r2.fetchone()[1], float(y[mask].sum()), rel_tol=1e-6)


def test_explain_and_explain_analyze_facts(tmp_path: Path) -> None:
    tbl = pa.table({"a": np.arange(10_000, dtype=np.int32), "b": np.ones(10_000, dtype=np.float64)})
    with warpdb.connect(tmp_path / "exp_db", backend="ftlc") as con:
        con.register("t", tbl)
        r_exp = con.sql("EXPLAIN SELECT SUM(b) FROM t WHERE a >= 5000")
        txt = r_exp.fetchone()[0]
        assert "WarpDB Physical Execution Plan" in txt
        assert "Zone Maps:" in txt

        r_ana = con.sql("EXPLAIN ANALYZE SELECT SUM(b) FROM t WHERE a >= 5000")
        txt_a = r_ana.fetchone()[0]
        assert "Execution Telemetry (EXPLAIN ANALYZE)" in txt_a
        assert "FTLC --facts:" in txt_a
        assert r_ana.stats.facts is not None
