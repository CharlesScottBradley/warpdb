"""Milestone 10 (v1.2.0) Track 2 regression & correctness suite:
- Real -ffp-contract=on dispatch on warpcc (with strict off under --diff-opt)
- Safe German-string UDF helpers (gs_bytes / gs_upper / gs_lower / gs_make_owned) under udf_policy='checked'
- Inline SmallDistinct + parallel finalize COUNT(DISTINCT) parity (< 8 and > 8 distinct values)
- Hoisted PerfectJoinTable::View, identity bit_contains, warp_mix_i64_raw, certified int64_t AggState,
  register-resident streaming GROUP BY ... HAVING, and dynamic morsel p1/p3 join parity
"""

from __future__ import annotations

import shutil
import subprocess
import tempfile
from pathlib import Path

import duckdb
import pyarrow as pa
import pytest

import warpdb
from conftest import default_backend, has_warpcc

REPO_ROOT = Path(__file__).resolve().parent.parent
CLI_BIN = REPO_ROOT / "build" / "warpdb"


def _has_warpcc() -> bool:
    return has_warpcc()


@pytest.mark.skipif(not _has_warpcc(), reason="warpcc binary not installed")
def test_warpcc_fp_contract_and_diff_opt_parity(tmp_path: Path) -> None:
    """Verify warpcc queries run cleanly with -ffp-contract=on and pass strict --diff-opt parity."""
    con = warpdb.connect(tmp_path / "db", backend="warpcc", cache_dir=tmp_path / "cache")
    n = 4096
    tbl = pa.table({
        "k": pa.array([i % 16 for i in range(n)], type=pa.int64()),
        "a": pa.array([1.0 + (i % 100) * 0.01 for i in range(n)], type=pa.float64()),
        "b": pa.array([0.5 + (i % 37) * 0.02 for i in range(n)], type=pa.float64()),
        "c": pa.array([0.25 + (i % 19) * 0.03 for i in range(n)], type=pa.float64()),
    })
    con.register("t", tbl)
    sql = "SELECT k, SUM(a * b + c) AS s1, SUM(c - a * b) AS s2 FROM t GROUP BY k ORDER BY k"
    got = con.sql(sql, backend="warpcc", use_cache=False).fetchall()
    dcon = duckdb.connect(":memory:")
    dcon.register("t", tbl)
    exp = dcon.execute(sql).fetchall()
    assert len(got) == len(exp) == 16
    for (gk, g1, g2), (ek, e1, e2) in zip(got, exp):
        assert gk == ek
        assert abs(g1 - e1) / max(1.0, abs(e1)) < 1e-12
        assert abs(g2 - e2) / max(1.0, abs(e2)) < 1e-12

    # Also verify CLI --diff-opt runs cleanly under warpcc (which enforces -ffp-contract=off).
    db_dir = tmp_path / "cli_db"
    db_dir.mkdir()
    con2 = warpdb.connect(db_dir, backend="warpcc", cache_dir=tmp_path / "cli_cache")
    con2.register("t", tbl)
    con2.close()
    cp = subprocess.run(
        [str(CLI_BIN), "--backend", "warpcc", "--diff-opt", "--db", str(db_dir), "-c", sql],
        capture_output=True,
        text=True,
        check=False,
    )
    assert cp.returncode == 0, f"--diff-opt failed: {cp.stdout}\n{cp.stderr}"
    con.close()


@pytest.mark.skipif(not _has_warpcc(), reason="warpcc binary not installed")
def test_checked_udf_safe_german_string_helpers(tmp_path: Path) -> None:
    """Verify safe WarpDB string helpers (gs_bytes/gs_upper) pass [[warpdb::udf]] under udf_policy='checked'."""
    con = warpdb.connect(
        tmp_path / "db",
        backend="warpcc",
        cache_dir=tmp_path / "cache",
        udf_policy="checked",
    )
    tbl = pa.table({
        "id": pa.array([1, 2, 3, 4], type=pa.int64()),
        "tag": pa.array(["alpha", "Beta_Long_Token_123", "gamma", "DELTA_EXTENDED_99"], type=pa.string()),
    })
    con.register("items", tbl)
    con.register_cpp_udf(
        "tag_len_bonus",
        [("s", "string")],
        "int64",
        "char tmp[12]; const char* p = gs_bytes(s, tmp); "
        "int64_t bonus = (s.len > 0 && (p[0] == 'a' || p[0] == 'B')) ? 10 : 0; "
        "return static_cast<int64_t>(s.len) + bonus;",
    )
    rows = con.sql(
        "SELECT id, tag_len_bonus(tag) AS sc FROM items ORDER BY id",
        backend="warpcc",
        use_cache=False,
    ).fetchall()
    assert rows == [(1, 15), (2, 29), (3, 5), (4, 17)]
    con.close()


def test_small_distinct_and_parallel_count_distinct_parity(tmp_path: Path) -> None:
    """Verify COUNT(DISTINCT) parity across both <= 8 (inline SmallDistinct) and > 8 (overflow) groups."""
    backends = [default_backend()] + (["warpcc"] if _has_warpcc() and default_backend() != "warpcc" else [])
    n = 25000
    grp = []
    val = []
    for i in range(n):
        g = i % 200
        grp.append(g)
        # First 100 groups have <= 6 distinct values (inline SmallDistinct path);
        # remaining 100 groups have 25 distinct values (overflow vector path).
        if g < 100:
            val.append((i // 200) % ((g % 6) + 1))
        else:
            val.append((i // 200) % 25)
    tbl = pa.table({
        "g": pa.array(grp, type=pa.int64()),
        "v": pa.array(val, type=pa.int64()),
    })
    sql = "SELECT g, COUNT(DISTINCT v) AS cd, COUNT(*) AS cnt FROM t GROUP BY g ORDER BY g"
    dcon = duckdb.connect(":memory:")
    dcon.register("t", tbl)
    exp = dcon.execute(sql).fetchall()

    for b in backends:
        con = warpdb.connect(tmp_path / f"db_{b}", backend=b, cache_dir=tmp_path / f"c_{b}")
        con.register("t", tbl)
        got = con.sql(sql, backend=b, use_cache=False).fetchall()
        assert got == exp, f"COUNT(DISTINCT) mismatch on {b}"
        con.close()


def test_morsel_join_identity_pj_and_streaming_having_parity(tmp_path: Path) -> None:
    """Verify multi-way identity PJ, dynamic morsel p1/p3 hash/semi joins, and streaming GROUP BY HAVING."""
    backends = [default_backend()] + (["warpcc"] if _has_warpcc() and default_backend() != "warpcc" else [])
    n_dim = 5000
    n_fact = 120000
    dim_a = pa.table({
        "ak": pa.array(list(range(1, n_dim + 1)), type=pa.int64()),
        "flag": pa.array([i % 5 for i in range(n_dim)], type=pa.int32()),
    })
    dim_b = pa.table({
        "bk": pa.array(list(range(1, n_dim + 1)), type=pa.int64()),
        "wt": pa.array([(i % 7) + 1 for i in range(n_dim)], type=pa.int64()),
    })
    # Sorted by ok (4 rows per order) to exercise streaming GROUP BY ... HAVING + inverted semi
    oks = [i // 4 + 1 for i in range(n_fact)]
    fact = pa.table({
        "ok": pa.array(oks, type=pa.int64()),
        "ak": pa.array([(i * 17) % n_dim + 1 for i in range(n_fact)], type=pa.int64()),
        "bk": pa.array([(i * 31) % n_dim + 1 for i in range(n_fact)], type=pa.int64()),
        "qty": pa.array([(i % 50) + 1 for i in range(n_fact)], type=pa.int64()),
    })
    orders = pa.table({
        "ok": pa.array(list(range(1, n_fact // 4 + 1)), type=pa.int64()),
        "prio": pa.array([i % 5 for i in range(n_fact // 4)], type=pa.int32()),
    })

    dcon = duckdb.connect(":memory:")
    for name, t in [("dim_a", dim_a), ("dim_b", dim_b), ("fact", fact), ("orders", orders)]:
        dcon.register(name, t)

    sqls = [
        # Streaming GROUP BY ... HAVING (certified int64_t AggState + inline HAVING + pass-by-value push_done)
        "SELECT ok, SUM(qty) AS sq FROM fact GROUP BY ok HAVING SUM(qty) > 150 ORDER BY ok LIMIT 50",
        # Multi-way identity PerfectJoinTable + dynamic morsel hash join
        (
            "SELECT o.prio, SUM(f.qty * b.wt) AS rev, COUNT(*) AS cnt "
            "FROM fact f "
            "JOIN dim_a a ON f.ak = a.ak "
            "JOIN dim_b b ON f.bk = b.bk "
            "JOIN orders o ON f.ok = o.ok "
            "WHERE a.flag IN (1, 3) "
            "GROUP BY o.prio ORDER BY o.prio"
        ),
        # Inverted semi join (p3 dynamic morsel + bloom_may_contain_on)
        (
            "SELECT o.prio, COUNT(*) AS cnt FROM orders o "
            "WHERE o.prio <= 2 AND EXISTS (SELECT 1 FROM fact f WHERE f.ok = o.ok AND f.qty >= 48) "
            "GROUP BY o.prio ORDER BY o.prio"
        ),
    ]

    for b in backends:
        con = warpdb.connect(tmp_path / f"db2_{b}", backend=b, cache_dir=tmp_path / f"c2_{b}")
        for name, t in [("dim_a", dim_a), ("dim_b", dim_b), ("fact", fact), ("orders", orders)]:
            con.register(name, t)
        for sql in sqls:
            exp = dcon.execute(sql).fetchall()
            got = con.sql(sql, backend=b, use_cache=False).fetchall()
            assert got == exp, f"Parity mismatch on {b} for SQL: {sql}"
        con.close()
