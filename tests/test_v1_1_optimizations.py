"""Milestone v1.1.0 unit & negative tests:
- Overflow-certified per-morsel int64_t accumulators + exact __int128 overflow fallback
- Unsorted multi-thread WitnessCandMap atomic fallback vs. sorted key-aligned zero-atomic path
- Portable SWAR-8 edge/alignment/tail/InList/outer-join-probe filtering
- Constant folding + contiguous/overlapping OR-interval coalescing + 3VL NULL preservation
- EXTRACT(YEAR FROM date/timestamp) dense-array GROUP BY bounds
- RG-hoisted STR_LZ4 build_contains_mask on LEFT JOIN build_filter
- First-class --backend warpcc parity (SQL, EXPLAIN ANALYZE --facts, standalone binary, CLI, --diff-opt)
"""

from __future__ import annotations

import datetime
import shutil
import subprocess
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import warpdb
from warpdb.compiler import resolve_compiler_binary, verify_ftlc_diff_opt
from warpdb.storage import write_arrow_table

REPO_ROOT = Path(__file__).resolve().parent.parent
CLI_BIN = REPO_ROOT / "build" / "warpdb"


def _has_warpcc() -> bool:
    try:
        resolve_compiler_binary("warpcc")
        return True
    except FileNotFoundError:
        return False


def _assert_rows_close(actual, expected, tol: float = 1e-6) -> None:
    assert len(actual) == len(expected), f"row count {len(actual)} != {len(expected)}"
    for i, (ra, re_) in enumerate(zip(actual, expected)):
        assert len(ra) == len(re_), f"row {i} width {len(ra)} != {len(re_)}"
        for j, (a, b) in enumerate(zip(ra, re_)):
            if a is None or b is None:
                assert a is None and b is None, f"row {i} col {j} NULL mismatch: {a!r} vs {b!r}"
            elif isinstance(a, (int, float)) and not isinstance(a, bool):
                fa, fb = float(a), float(b)
                assert abs(fa - fb) <= tol * max(1.0, abs(fb)), f"row {i} col {j}: {fa} != {fb}"
            else:
                assert str(a) == str(b), f"row {i} col {j}: {a!r} != {b!r}"


def test_morsel_i64_certified_and_i128_overflow_fallback(tmp_path: Path) -> None:
    """Verify per-morsel int64_t fires on certified scaled columns AND falls back cleanly to __int128 when overflow is possible."""
    wcon = warpdb.connect(tmp_path / "db")
    dcon = duckdb.connect(":memory:")
    try:
        # 1. Certified SCALED_I32 + SCALED_U8 table -> MorselDense fires, bit-exact vs DuckDB
        n = 150_000
        rng = np.random.default_rng(42)
        g = rng.integers(0, 4, size=n, dtype=np.int32)
        price = np.round(rng.uniform(10.0, 5000.0, size=n), 2)
        disc = np.round(rng.integers(0, 11, size=n) / 100.0, 2)
        tbl_cert = pa.table({"g": pa.array(g, type=pa.int32()), "price": pa.array(price, type=pa.float64()), "disc": pa.array(disc, type=pa.float64())})
        write_arrow_table(tbl_cert, tmp_path / "cert_tbl", name="cert_tbl", compress=True)
        wcon.tables["cert_tbl"] = warpdb.open_table(tmp_path / "cert_tbl", name="cert_tbl")
        dcon.register("cert_tbl", tbl_cert)

        q_cert = (
            "SELECT g, SUM(price) AS sp, AVG(price) AS ap, "
            "SUM(price * (1.0 - disc)) AS net, COUNT(*) AS cnt "
            "FROM cert_tbl GROUP BY g ORDER BY g"
        )
        cpp_cert = wcon.generate_cpp(q_cert)
        assert "MorselDense" in cpp_cert, "Expected certified MorselDense int64_t accumulator on compressed scaled table"
        _assert_rows_close(wcon.sql(q_cert).fetchall(), dcon.execute(q_cert).fetchall(), tol=1e-9)

        # 2. Negative overflow guard: large scaled values where 65,536 * max_abs_row > 2.0e18
        #    (e.g. price ~ 1e7, scale 2 -> 1e9; price * price -> scale 4 -> 1e18 per row!)
        m = 70_000
        g2 = np.zeros(m, dtype=np.int32)
        big_p = np.full(m, 10_000_000.01, dtype=np.float64)
        big_q = np.full(m, 500_000.02, dtype=np.float64)
        tbl_big = pa.table({"g": pa.array(g2, type=pa.int32()), "p": pa.array(big_p, type=pa.float64()), "q": pa.array(big_q, type=pa.float64())})
        write_arrow_table(tbl_big, tmp_path / "big_tbl", name="big_tbl", compress=True)
        wcon.tables["big_tbl"] = warpdb.open_table(tmp_path / "big_tbl", name="big_tbl")
        dcon.register("big_tbl", tbl_big)

        q_big = "SELECT g, SUM(p * q) AS s_big, COUNT(*) AS c FROM big_tbl GROUP BY g ORDER BY g"
        cpp_big = wcon.generate_cpp(q_big)
        assert "MorselDense" not in cpp_big, "Overflow guard MUST reject MorselDense int64_t when morsel product can exceed INT64_MAX"
        _assert_rows_close(wcon.sql(q_big).fetchall(), dcon.execute(q_big).fetchall(), tol=1e-9)

        # 3. Negative fan-out join guard: many-to-many join can multiply rows per morsel -> MUST NOT use MorselDense
        dim_dup = pa.table({"g": pa.array([0, 0, 1, 1, 2, 2, 3, 3], type=pa.int32()), "w": pa.array([1.0] * 8, type=pa.float64())})
        write_arrow_table(dim_dup, tmp_path / "dim_dup", name="dim_dup", compress=True)
        wcon.tables["dim_dup"] = warpdb.open_table(tmp_path / "dim_dup", name="dim_dup")
        dcon.register("dim_dup", dim_dup)
        q_fan = "SELECT c.g, SUM(c.price * (1.0 - c.disc)) AS net FROM cert_tbl c INNER JOIN dim_dup d ON c.g = d.g GROUP BY c.g ORDER BY c.g"
        cpp_fan = wcon.generate_cpp(q_fan)
        assert "MorselDense" not in cpp_fan, "Fan-out join MUST disable MorselDense int64_t accumulator"
        _assert_rows_close(wcon.sql(q_fan).fetchall(), dcon.execute(q_fan).fetchall(), tol=1e-9)
    finally:
        wcon.close()
        dcon.close()


def test_witness_sorted_zero_atomic_and_unsorted_atomic_fallback(tmp_path: Path) -> None:
    """Test Q21-style semi+anti witness join on BOTH sorted (zero-atomic key-aligned) and unsorted (atomic fallback) tables."""
    wcon = warpdb.connect(tmp_path / "db")
    dcon = duckdb.connect(":memory:")
    try:
        rng = np.random.default_rng(2026)
        n_orders = 30_000
        n_supp = 200
        # Generate ~120K lineitems (4 items per order on average)
        o_keys = np.arange(1, n_orders + 1, dtype=np.int32)
        o_status = np.where(rng.random(n_orders) < 0.5, "F", "O")
        s_keys = np.arange(1, n_supp + 1, dtype=np.int32)
        s_names = [f"Supp_{k:03d}" for k in s_keys]
        s_nat = rng.integers(0, 5, size=n_supp, dtype=np.int32)

        li_ord_sorted = np.repeat(o_keys, 4)
        n_li = len(li_ord_sorted)
        li_supp_sorted = rng.integers(1, n_supp + 1, size=n_li, dtype=np.int32)
        li_late_sorted = rng.integers(0, 2, size=n_li, dtype=np.int32)

        # Shuffled copy (unsorted l_orderkey!)
        perm = rng.permutation(n_li)
        li_ord_unsorted = li_ord_sorted[perm]
        li_supp_unsorted = li_supp_sorted[perm]
        li_late_unsorted = li_late_sorted[perm]

        orders_t = pa.table({"o_orderkey": pa.array(o_keys), "o_orderstatus": pa.array(o_status.tolist())})
        supp_t = pa.table({"s_suppkey": pa.array(s_keys), "s_name": pa.array(s_names), "s_nationkey": pa.array(s_nat)})
        li_s_t = pa.table({"l_orderkey": pa.array(li_ord_sorted), "l_suppkey": pa.array(li_supp_sorted), "l_late": pa.array(li_late_sorted)})
        li_u_t = pa.table({"l_orderkey": pa.array(li_ord_unsorted), "l_suppkey": pa.array(li_supp_unsorted), "l_late": pa.array(li_late_unsorted)})

        for nm, tb in [("orders", orders_t), ("supplier", supp_t), ("li_sorted", li_s_t), ("li_unsorted", li_u_t)]:
            write_arrow_table(tb, tmp_path / nm, name=nm, compress=True)
            wcon.tables[nm] = warpdb.open_table(tmp_path / nm, name=nm)
            dcon.register(nm, tb)

        def make_q(tbl: str) -> str:
            return f"""
                SELECT s.s_name, COUNT(*) AS numwait
                FROM supplier s, {tbl} l1, orders o
                WHERE s.s_suppkey = l1.l_suppkey
                  AND o.o_orderkey = l1.l_orderkey
                  AND o.o_orderstatus = 'F'
                  AND l1.l_late = 1
                  AND s.s_nationkey = 2
                  AND EXISTS (
                      SELECT * FROM {tbl} l2
                      WHERE l2.l_orderkey = l1.l_orderkey
                        AND l2.l_suppkey <> l1.l_suppkey
                  )
                  AND NOT EXISTS (
                      SELECT * FROM {tbl} l3
                      WHERE l3.l_orderkey = l1.l_orderkey
                        AND l3.l_suppkey <> l1.l_suppkey
                        AND l3.l_late = 1
                  )
                GROUP BY s.s_name
                ORDER BY numwait DESC, s.s_name ASC
                LIMIT 50
            """

        q_sorted = make_q("li_sorted")
        cpp_s = wcon.generate_cpp(q_sorted)
        assert "WitnessCandMap" in cpp_s
        assert "atomic_min" not in cpp_s, "Sorted witness scan should use zero-atomic key-aligned path"
        assert "std::calloc" in cpp_s
        res_s = wcon.sql(q_sorted).fetchall()
        exp_s = dcon.execute(q_sorted).fetchall()
        assert len(exp_s) > 0
        _assert_rows_close(res_s, exp_s)

        q_unsorted = make_q("li_unsorted")
        cpp_u = wcon.generate_cpp(q_unsorted)
        assert "WitnessCandMap" in cpp_u
        assert "atomic_min" in cpp_u, "Unsorted witness scan MUST fall back to atomic_min/atomic_max"
        res_u = wcon.sql(q_unsorted).fetchall()
        exp_u = dcon.execute(q_unsorted).fetchall()
        _assert_rows_close(res_u, exp_u)
        _assert_rows_close(res_u, res_s)
    finally:
        wcon.close()
        dcon.close()


def test_swar8_edge_lengths_inlist_and_outer_join_probe(tmp_path: Path) -> None:
    """Verify SWAR-8 tail/alignment handling across lengths 0, 1, 7, 8, 9, 15, 16, 65535, 65536 and outer join >= 1M."""
    wcon = warpdb.connect(tmp_path / "db")
    wcon.sql("SET jit_threshold = 0")
    dcon = duckdb.connect(":memory:")
    try:
        rng = np.random.default_rng(77)
        for n in [0, 1, 7, 8, 9, 15, 16, 65535, 65536]:
            a = rng.integers(0, 10, size=n, dtype=np.int32)
            b = rng.integers(100, 120, size=n, dtype=np.int32)
            v = rng.integers(1, 50, size=n, dtype=np.int64)
            tb = pa.table({"a": pa.array(a, type=pa.int32()), "b": pa.array(b, type=pa.int32()), "v": pa.array(v, type=pa.int64())})
            tname = f"sw_{n}"
            write_arrow_table(tb, tmp_path / tname, name=tname, compress=True)
            wcon.tables[tname] = warpdb.open_table(tmp_path / tname, name=tname)
            dcon.register(tname, tb)

            for q in [
                f"SELECT COUNT(*), COALESCE(SUM(v), 0) FROM {tname} WHERE a IN (1, 3, 7) AND b >= 105 AND b <= 112",
                f"SELECT COUNT(*) FROM {tname} WHERE a = 4 AND b = 100",
                f"SELECT COUNT(*) FROM {tname} WHERE a IN (2, 5) AND a = 9",  # contradiction -> 0 rows
            ]:
                res = wcon.sql(q)
                assert res.stats.backend != "eval", f"Expected compiled SWAR execution for {q}"
                _assert_rows_close(res.fetchall(), dcon.execute(q).fetchall())

        # Large >= 1M probe with join: verify outer SWAR-8 triggers AND matches DuckDB
        n_big = 1_000_005
        k = rng.integers(1, 500, size=n_big, dtype=np.int32)
        c1 = rng.integers(0, 16, size=n_big, dtype=np.int32)
        c2 = rng.integers(0, 16, size=n_big, dtype=np.int32)
        val = rng.integers(1, 100, size=n_big, dtype=np.int64)
        fact = pa.table({"k": pa.array(k), "c1": pa.array(c1), "c2": pa.array(c2), "val": pa.array(val)})
        dim = pa.table({"dk": pa.array(np.arange(1, 251, dtype=np.int32)), "mult": pa.array(np.full(250, 2, dtype=np.int64))})
        write_arrow_table(fact, tmp_path / "sw_fact", name="sw_fact", compress=True)
        write_arrow_table(dim, tmp_path / "sw_dim", name="sw_dim", compress=True)
        wcon.tables["sw_fact"] = warpdb.open_table(tmp_path / "sw_fact", name="sw_fact")
        wcon.tables["sw_dim"] = warpdb.open_table(tmp_path / "sw_dim", name="sw_dim")
        dcon.register("sw_fact", fact)
        dcon.register("sw_dim", dim)

        q_join = (
            "SELECT COUNT(*), SUM(f.val * d.mult) "
            "FROM sw_fact f INNER JOIN sw_dim d ON f.k = d.dk "
            "WHERE f.c1 IN (1, 4, 9) AND f.c2 >= 2 AND f.c2 <= 6"
        )
        cpp_j = wcon.generate_cpp(q_join)
        assert ("_vm8" in cpp_j or "_m8" in cpp_j), "Expected outer SIMD/SWAR-8 filter before join on >= 1M-row probe"
        _assert_rows_close(wcon.sql(q_join).fetchall(), dcon.execute(q_join).fetchall())
    finally:
        wcon.close()
        dcon.close()


def test_constant_folding_and_or_interval_coalescing(tmp_path: Path) -> None:
    """Verify constant folding + OR-interval coalescing + DICT_STRING OR->IN + 3VL NULL preservation."""
    wcon = warpdb.connect(tmp_path / "db")
    wcon.sql("SET jit_threshold = 0")
    dcon = duckdb.connect(":memory:")
    try:
        vals = [None, -5, 0, 1, 5, 10, 11, 15, 20, 25, 30, 31, 40]
        cats = [None, "A", "B", "C", "D", "A", "B", "C", "D", "A", "B", "C", "D"]
        nn_x = [1, 2, 5, 10, 11, 15, 20, 25, 30, 31, 35, 40, 50]
        tb = pa.table({
            "id": pa.array(list(range(len(vals))), type=pa.int32()),
            "x": pa.array(vals, type=pa.int32()),
            "nx": pa.array(nn_x, type=pa.int32()),
            "cat": pa.array(cats, type=pa.string()),
        })
        wcon.register("t_cf", tb, string_mode="dict")
        dcon.register("t_cf", tb)

        queries = [
            # Constant folding before comparison
            "SELECT id FROM t_cf WHERE nx >= 1 + 9 AND nx <= 10 + 10 ORDER BY id",
            # Overlapping & touching OR intervals coalesced into [1, 30]
            "SELECT id FROM t_cf WHERE (nx >= 1 AND nx <= 11) OR (nx >= 10 AND nx <= 20) OR (nx >= 20 AND nx <= 30) ORDER BY id",
            # Disjoint intervals must stay distinct
            "SELECT id FROM t_cf WHERE (nx >= 1 AND nx <= 5) OR (nx >= 25 AND nx <= 35) ORDER BY id",
            # DICT_STRING OR equality coalesced to IN
            "SELECT id FROM t_cf WHERE cat = 'A' OR cat = 'C' ORDER BY id",
            # Nullable 3VL preservation
            "SELECT id FROM t_cf WHERE (x >= 1 AND x <= 10) OR (x >= 8 AND x <= 20) ORDER BY id",
            "SELECT id FROM t_cf WHERE NOT ((x >= 1 AND x <= 10) OR (x >= 8 AND x <= 20)) ORDER BY id",
            "SELECT id FROM t_cf WHERE NOT (cat = 'A' OR cat = 'B') ORDER BY id",
        ]
        for q in queries:
            res = wcon.sql(q)
            assert res.stats.backend != "eval", f"Expected compiled constant-fold execution for {q}"
            _assert_rows_close(res.fetchall(), dcon.execute(q).fetchall())
    finally:
        wcon.close()
        dcon.close()


def test_extract_year_dense_array_groupby_and_rg_like_mask(tmp_path: Path) -> None:
    """Verify EXTRACT(YEAR FROM date/ts) unlocks dense array GROUP BY and RG-hoisted STR_LZ4 build_contains_mask on LEFT JOIN."""
    wcon = warpdb.connect(tmp_path / "db")
    wcon.sql("SET jit_threshold = 0")
    dcon = duckdb.connect(":memory:")
    try:
        dates = [
            datetime.date(1969, 12, 31),
            datetime.date(1970, 1, 1),
            datetime.date(1996, 2, 29),
            datetime.date(2000, 2, 29),
            datetime.date(2024, 12, 31),
        ] * 200
        ts = [datetime.datetime(d.year, d.month, d.day, 12, 30, 0) for d in dates]
        ids = list(range(len(dates)))
        amt = [float((i % 17) + 1) for i in ids]
        tb = pa.table({
            "id": pa.array(ids, type=pa.int32()),
            "d": pa.array(dates, type=pa.date32()),
            "ts": pa.array(ts, type=pa.timestamp("us")),
            "amt": pa.array(amt, type=pa.float64()),
        })
        write_arrow_table(tb, tmp_path / "t_yr", name="t_yr", compress=True)
        wcon.tables["t_yr"] = warpdb.open_table(tmp_path / "t_yr", name="t_yr")
        dcon.register("t_yr", tb)

        q_d = "SELECT EXTRACT(YEAR FROM d) AS y, COUNT(*), SUM(amt) FROM t_yr GROUP BY EXTRACT(YEAR FROM d) ORDER BY y"
        cpp_d = wcon.generate_cpp(q_d)
        assert "kDenseSpan" in cpp_d, "Expected EXTRACT(YEAR FROM date) to trigger dense array GROUP BY"
        rd = wcon.sql(q_d)
        assert rd.stats.backend != "eval"
        _assert_rows_close(rd.fetchall(), dcon.execute(q_d).fetchall())

        q_t = "SELECT EXTRACT(YEAR FROM ts) AS y, COUNT(*), SUM(amt) FROM t_yr GROUP BY EXTRACT(YEAR FROM ts) ORDER BY y"
        cpp_t = wcon.generate_cpp(q_t)
        assert "kDenseSpan" in cpp_t, "Expected EXTRACT(YEAR FROM timestamp) to trigger dense array GROUP BY"
        rt = wcon.sql(q_t)
        assert rt.stats.backend != "eval"
        _assert_rows_close(rt.fetchall(), dcon.execute(q_t).fetchall())

        # RG-hoisted STR_LZ4 build_contains_mask on LEFT JOIN build_filter (Q13 pattern)
        n_c = 2_000
        n_o = 80_000
        rng = np.random.default_rng(99)
        cust = pa.table({"cid": pa.array(np.arange(1, n_c + 1, dtype=np.int32))})
        o_cid = rng.integers(1, n_c + 1, size=n_o, dtype=np.int32)
        lz_pad = "_lz4_repetitive_payload_segment_0123456789" * 3
        comments = [
            f"row_{i}_special_middle_requests_tail_padding_text{lz_pad}" if (i % 7 == 0) else f"ordinary_order_comment_payload_with_extra_words_{i:06d}{lz_pad}"
            for i in range(n_o)
        ]
        ords = pa.table({"oid": pa.array(np.arange(1, n_o + 1, dtype=np.int32)), "ocid": pa.array(o_cid), "ocomment": pa.array(comments)})
        write_arrow_table(cust, tmp_path / "c_lz4", name="c_lz4", compress=True)
        write_arrow_table(ords, tmp_path / "o_lz4", name="o_lz4", compress=True)
        wcon.tables["c_lz4"] = warpdb.open_table(tmp_path / "c_lz4", name="c_lz4")
        wcon.tables["o_lz4"] = warpdb.open_table(tmp_path / "o_lz4", name="o_lz4")
        dcon.register("c_lz4", cust)
        dcon.register("o_lz4", ords)

        q_l = (
            "SELECT c_count, COUNT(*) AS custdist FROM ("
            "  SELECT c.cid, COUNT(o.oid) AS c_count "
            "  FROM c_lz4 c LEFT OUTER JOIN o_lz4 o ON c.cid = o.ocid AND o.ocomment NOT LIKE '%special%requests%' "
            "  GROUP BY c.cid"
            ") AS sub GROUP BY c_count ORDER BY custdist DESC, c_count DESC"
        )
        cpp_l = wcon.generate_cpp(q_l)
        assert "_rlm_" in cpp_l and "build_contains_mask" in cpp_l, "Expected RG-hoisted build_contains_mask on STR_LZ4 LEFT JOIN build_filter"
        _assert_rows_close(wcon.sql(q_l).fetchall(), dcon.execute(q_l).fetchall())
    finally:
        wcon.close()
        dcon.close()


@pytest.mark.skipif(not _has_warpcc(), reason="warpcc binary not installed")
def test_warpcc_first_class_backend_parity_and_cli(tmp_path: Path) -> None:
    """Verify first-class --backend warpcc across Python API, EXPLAIN ANALYZE --facts, standalone binary, CLI, and --diff-opt."""
    wcon = warpdb.connect(tmp_path / "wdb", backend="warpcc")
    dcon = duckdb.connect(":memory:")
    try:
        n = 5_000
        rng = np.random.default_rng(123)
        tb = pa.table({
            "k": pa.array(rng.integers(0, 20, size=n, dtype=np.int32)),
            "x": pa.array(np.round(rng.uniform(-50.0, 150.0, size=n), 2)),
            "s": pa.array([f"grp_{i % 7}" for i in range(n)]),
        })
        wcon.register("tw", tb)
        dcon.register("tw", tb)

        q = "SELECT k, s, COUNT(*) AS c, SUM(x) AS sx, AVG(x) AS ax FROM tw WHERE x > 0 GROUP BY k, s ORDER BY k, s"
        res = wcon.sql(q, backend="warpcc", use_cache=False)
        assert res.stats.backend == "warpcc"
        _assert_rows_close(res.fetchall(), dcon.execute(q).fetchall())

        # EXPLAIN ANALYZE should emit compiler facts from warpcc --facts
        ex = wcon.sql("EXPLAIN ANALYZE " + q, backend="warpcc").fetchall()
        ex_txt = "\n".join(str(r[0]) for r in ex)
        assert "warpcc" in ex_txt.lower() or "compile" in ex_txt.lower()

        # Standalone binary export via warpcc
        out_bin = tmp_path / "q_standalone"
        art, _cpp = wcon.compile_standalone(q, out_bin, backend="warpcc")
        assert art.binary_path.exists() and art.binary_bytes > 0
        proc = subprocess.run([str(art.binary_path)], capture_output=True, text=True, check=True)
        assert len(proc.stdout.strip().splitlines()) > 10

        # warpcc --diff-opt O0 vs O3 verification
        cpp_src = wcon.generate_cpp(q, bake_table_paths=True)
        src_p = tmp_path / "diff_warpcc.cpp"
        out_d = tmp_path / "diff_warpcc_out"
        out_d.mkdir()
        src_p.write_text(cpp_src, encoding="utf-8")
        ok, msg = verify_ftlc_diff_opt(src_p, ["--out", str(out_d), "--threads", "4", "--quiet"], backend="warpcc")
        assert ok, f"warpcc --diff-opt failed: {msg}"

        # Native CLI --backend warpcc
        if CLI_BIN.exists():
            tdir = tmp_path / "cli_tbl"
            write_arrow_table(tb, tdir, name="tw", compress=True)
            cli_out = subprocess.run(
                [str(CLI_BIN), "query", "--table", f"tw={tdir}", "--backend", "warpcc", "--format", "csv", "-c", "SELECT COUNT(*) AS c FROM tw WHERE x > 0"],
                capture_output=True,
                text=True,
                check=True,
            )
            lines = [ln.strip() for ln in cli_out.stdout.strip().splitlines() if ln.strip()]
            exp_cnt = dcon.execute("SELECT COUNT(*) FROM tw WHERE x > 0").fetchone()[0]
            assert int(lines[-1]) == int(exp_cnt)
    finally:
        wcon.close()
        dcon.close()
