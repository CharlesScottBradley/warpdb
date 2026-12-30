"""WarpDB v2.3 verification suite: FTLC 0.5.7 single-reduction IntVectorizer
fast path (Track 1A), unified SWAR-32 wv4u32/wv4i32 predicate masks (Track 1B),
and zero-bloat single C++23 WJIT codegen with WarpRgCursor, scratch-arena
locals, direct 1-row global aggregate emission, and template demand gating
(Track 2)."""

from __future__ import annotations

import datetime
import platform
import shutil
import subprocess
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import warpdb
from conftest import fallback_backend
from warpdb.compiler import has_libwarpcc, resolve_compiler_binary
from warpdb.storage import write_arrow_table

HAS_JIT = has_libwarpcc()
WARPCC_BIN = resolve_compiler_binary("warpcc")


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


def _active_backends() -> list[str]:
    bks = [fallback_backend()]
    if HAS_JIT and "warpcc-jit" not in bks:
        bks.append("warpcc-jit")
    return bks


def test_v2_3_track1a_intvec_codegen_and_parity(tmp_path: Path) -> None:
    """Verify Track 1A single-reduction IntVectorizer path vs 4-way fallback and exact NULL/empty parity."""
    rng = np.random.default_rng(2301)
    n = 20_000
    base_d = datetime.date(1960, 1, 1)
    dates = [base_d + datetime.timedelta(days=int(x)) for x in rng.integers(0, 12000, size=n)]
    tb = pa.table({
        "k32": pa.array(rng.integers(-50000, 50000, size=n, dtype=np.int32)),
        "d32": pa.array(dates, type=pa.date32()),
        "u32_for": pa.array(rng.integers(100000, 300000, size=n, dtype=np.int64)),
        "a64": pa.array(rng.integers(-1_000_000_000_000, 1_000_000_000_000, size=n, dtype=np.int64)),
        "b64": pa.array(rng.integers(-500_000, 500_000, size=n, dtype=np.int64)),
    })
    write_arrow_table(tb, tmp_path / "t_iv", name="t_iv", compress=True)
    # Also write an uncompressed table to test RAW INT32 / DATE32 / INT64 paths directly
    write_arrow_table(tb, tmp_path / "t_iv_raw", name="t_iv_raw", compress=False)
    empty_tb = tb.slice(0, 0)
    write_arrow_table(empty_tb, tmp_path / "t_iv_empty", name="t_iv_empty", compress=False)

    dcon = duckdb.connect(":memory:")
    dcon.register("t_iv", tb)
    dcon.register("t_iv_raw", tb)
    dcon.register("t_iv_empty", empty_tb)

    wcon = warpdb.connect(tmp_path / "db", backend=fallback_backend(), cache_dir=tmp_path / "bin")
    try:
        wcon.tables["t_iv"] = warpdb.open_table(tmp_path / "t_iv", name="t_iv")
        wcon.tables["t_iv_raw"] = warpdb.open_table(tmp_path / "t_iv_raw", name="t_iv_raw")
        wcon.tables["t_iv_empty"] = warpdb.open_table(tmp_path / "t_iv_empty", name="t_iv_empty")

        # Codegen routing assertions
        cpp_cnt32 = wcon.generate_cpp("SELECT COUNT(*) FROM t_iv_raw WHERE k32 > 0")
        assert "_mc += 1;" in cpp_cnt32 and "_ok_0" not in cpp_cnt32
        cpp_for32 = wcon.generate_cpp("SELECT COUNT(*) FROM t_iv WHERE u32_for > 150000")
        assert "_mc += 1;" in cpp_for32 and "_ok_0" not in cpp_for32
        cpp_sum64 = wcon.generate_cpp("SELECT SUM(b64) FROM t_iv_raw")
        assert "_ms += static_cast<int64_t>(" in cpp_sum64 and "_ok_0" not in cpp_sum64
        # Multi-reduction must stay on 4-way path (empirically faster than IntVectorizer)
        cpp_multi = wcon.generate_cpp("SELECT SUM(b64), COUNT(*) FROM t_iv_raw WHERE a64 > 0")
        assert "_ok_0" in cpp_multi

        queries = [
            "SELECT COUNT(*) FROM t_iv_raw WHERE k32 > 0",
            "SELECT COUNT(*) FROM t_iv_raw WHERE k32 > 999999",
            "SELECT COUNT(*) FROM t_iv_raw WHERE d32 >= DATE '1965-06-15'",
            "SELECT COUNT(*) FROM t_iv_raw WHERE d32 < DATE '1970-01-01'",
            "SELECT COUNT(*) FROM t_iv WHERE u32_for > 150000",
            "SELECT COUNT(*) FROM t_iv_raw WHERE a64 > 0",
            "SELECT SUM(b64) FROM t_iv_raw",
            "SELECT SUM(b64) FROM t_iv_raw WHERE a64 > 0",
            "SELECT SUM(b64) FROM t_iv_raw WHERE a64 > 9999999999999",
            "SELECT SUM(b64), COUNT(*) FROM t_iv_raw WHERE a64 > 0",
            "SELECT COUNT(*) FROM t_iv_empty WHERE k32 > 0",
            "SELECT SUM(b64) FROM t_iv_empty",
            "SELECT SUM(b64) FROM t_iv_empty WHERE a64 > 0",
        ]
        for q in queries:
            exp = dcon.execute(q).fetchall()
            for bk in _active_backends():
                got = wcon.sql(q, backend=bk).fetchall()
                _assert_rows_close(got, exp)
    finally:
        wcon.close()
        dcon.close()


@pytest.mark.skipif(
    WARPCC_BIN is None or platform.machine().lower() not in ("arm64", "aarch64"),
    reason="requires warpcc on ARM64 to inspect NEON SIMD disassembly",
)
def test_v2_3_assembly_neon_proof_track1a_and_track1b(tmp_path: Path) -> None:
    """Gate 1: assert NEON SIMD ops are actually emitted for Track 1A and Track 1B."""
    rng = np.random.default_rng(2302)
    n = 4096
    tb = pa.table({
        "k32": pa.array(rng.integers(-100000, 100000, size=n, dtype=np.int32)),
        "u32": pa.array(rng.integers(100000, 500000, size=n, dtype=np.int64)),
        "a64": pa.array(rng.integers(-1000000, 1000000, size=n, dtype=np.int64)),
        "b64": pa.array(rng.integers(1, 1000, size=n, dtype=np.int64)),
        "pay": pa.array(np.round(rng.uniform(1.0, 100.0, size=n), 2)),
    })
    write_arrow_table(tb, tmp_path / "t_asm", name="t_asm", compress=False)
    write_arrow_table(tb, tmp_path / "t_asm_c", name="t_asm_c", compress=True)

    wcon = warpdb.connect(tmp_path / "db", backend=fallback_backend(), cache_dir=tmp_path / "bin")
    try:
        wcon.tables["t_asm"] = warpdb.open_table(tmp_path / "t_asm", name="t_asm")
        wcon.tables["t_asm_c"] = warpdb.open_table(tmp_path / "t_asm_c", name="t_asm_c")

        cases = [
            ("track1a_cnt32", "SELECT COUNT(*) FROM t_asm WHERE k32 > 0", "_mc += 1;"),
            ("track1a_sum64", "SELECT SUM(b64) FROM t_asm", "_ms += static_cast<int64_t>("),
            ("track1b_swar32_i32", "SELECT SUM(pay), COUNT(*) FROM t_asm WHERE k32 >= -500 AND k32 <= 500", "wv4u32"),
            ("track1b_swar32_for", "SELECT SUM(pay), COUNT(*) FROM t_asm_c WHERE u32 >= 200000 AND u32 <= 210000", "wv4u32"),
        ]
        disasm_tool = "otool" if platform.system() == "Darwin" else "objdump"
        if shutil.which(disasm_tool) is None:
            pytest.skip(f"{disasm_tool} unavailable")

        for tag, sql, marker in cases:
            cpp = wcon.generate_cpp(sql)
            assert marker in cpp, f"{tag} did not emit expected codegen marker {marker!r}"
            src_p = tmp_path / f"{tag}.cpp"
            bin_p = tmp_path / tag
            src_p.write_text(cpp, encoding="utf-8")
            subprocess.run(
                [WARPCC_BIN, "-std=c++23", "-O3", "-g", str(src_p), "-o", str(bin_p)],
                check=True,
                capture_output=True,
            )
            cmd = ["otool", "-tv", str(bin_p)] if disasm_tool == "otool" else ["objdump", "-d", str(bin_p)]
            asm = subprocess.check_output(cmd, text=True)
            neon_hits = [
                ln for ln in asm.splitlines()
                if any(tok in ln for tok in (".4s", ".2d", ".8h", ".16b", "cmgt", "cmge", "cmhi", "cmeq"))
            ]
            assert len(neon_hits) >= 4, f"{tag} expected NEON SIMD ops, found {len(neon_hits)}"
    finally:
        wcon.close()


def test_v2_3_track1b_swar32_boundaries_and_tails(tmp_path: Path) -> None:
    """Exhaustive SWAR-32 boundary, signed-overflow, scaled-i32, IN-list, contradiction, join, and tail tests."""
    # 1. Tail lengths: 0, 1, 15, 16, 17, 31, 32, 33
    dcon = duckdb.connect(":memory:")
    wcon = warpdb.connect(tmp_path / "db_t", backend=fallback_backend(), cache_dir=tmp_path / "bin_t")
    try:
        for tail_n in (0, 1, 15, 16, 17, 31, 32, 33):
            vals = np.array([(-100 if i % 3 == 0 else (50 if i % 3 == 1 else 250)) for i in range(tail_n)], dtype=np.int32)
            pay = np.array([float(i + 1) * 1.5 for i in range(tail_n)], dtype=np.float64)
            tb = pa.table({"x": pa.array(vals, type=pa.int32()), "pay": pa.array(pay, type=pa.float64())})
            tname = f"tail_{tail_n}"
            write_arrow_table(tb, tmp_path / tname, name=tname, compress=False)
            wcon.tables[tname] = warpdb.open_table(tmp_path / tname, name=tname)
            dcon.register(tname, tb)

            q = f"SELECT COUNT(*), SUM(pay) FROM {tname} WHERE x >= -100 AND x <= 60"
            exp = dcon.execute(q).fetchall()
            for bk in _active_backends():
                _assert_rows_close(wcon.sql(q, backend=bk).fetchall(), exp)

        # 2. Extreme boundaries: INT32_MIN/MAX, negative-to-positive, pre-1970 DATE32, FOR_U32, SCALED_I32, IN(1..4)
        base_vals = [
            -2147483648, -2147483647, -1000, -100, -1, 0, 1, 100, 1000, 2147483646, 2147483647,
        ]
        # Repeat to cover >100 rows (multiple 16-row SIMD blocks + tail)
        reps = 11
        i32_arr = np.array((base_vals * reps)[:115], dtype=np.int32)
        n = len(i32_arr)
        date_base = [
            datetime.date(1950, 1, 1),
            datetime.date(1969, 12, 31),
            datetime.date(1970, 1, 1),
            datetime.date(1975, 7, 4),
            datetime.date(2000, 2, 29),
            datetime.date(2035, 11, 30),
        ]
        d32_arr = [date_base[i % len(date_base)] for i in range(n)]
        # FOR_U32: span > 65535 so compressor chooses FOR_U32
        for32_arr = np.array([10_000_000 + (i * 10000) for i in range(n)], dtype=np.int64)
        # SCALED_I32: scale 2 with span > 65535
        sc32_arr = np.array([round(-5000.0 + i * 123.45, 2) for i in range(n)], dtype=np.float64)
        u8_arr = np.array([i % 5 for i in range(n)], dtype=np.int32)
        pay_arr = np.array([float(i + 1) * 2.25 for i in range(n)], dtype=np.float64)

        tb_edge = pa.table({
            "i32": pa.array(i32_arr, type=pa.int32()),
            "d32": pa.array(d32_arr, type=pa.date32()),
            "f32": pa.array(for32_arr, type=pa.int64()),
            "s32": pa.array(sc32_arr, type=pa.float64()),
            "u8c": pa.array(u8_arr, type=pa.int32()),
            "pay": pa.array(pay_arr, type=pa.float64()),
        })
        write_arrow_table(tb_edge, tmp_path / "t_edge_raw", name="t_edge_raw", compress=False)
        write_arrow_table(tb_edge, tmp_path / "t_edge_cmp", name="t_edge_cmp", compress=True)
        wcon.tables["t_edge_raw"] = warpdb.open_table(tmp_path / "t_edge_raw", name="t_edge_raw")
        wcon.tables["t_edge_cmp"] = warpdb.open_table(tmp_path / "t_edge_cmp", name="t_edge_cmp")
        dcon.register("t_edge_raw", tb_edge)
        dcon.register("t_edge_cmp", tb_edge)

        # Build small dimension table for SWAR-32 + JOIN verification
        dim_tb = pa.table({
            "dk": pa.array([-100, -1, 0, 1, 100], type=pa.int32()),
            "w": pa.array([10.0, 20.0, 30.0, 40.0, 50.0], type=pa.float64()),
        })
        write_arrow_table(dim_tb, tmp_path / "dim_k", name="dim_k", compress=False)
        wcon.tables["dim_k"] = warpdb.open_table(tmp_path / "dim_k", name="dim_k")
        dcon.register("dim_k", dim_tb)

        # Ensure SWAR-32 actually fires on compressed FOR_U32 and RAW INT32
        assert "wv4u32" in wcon.generate_cpp(
            "SELECT SUM(pay), COUNT(*) FROM t_edge_raw WHERE i32 >= -100 AND i32 <= 100"
        )
        assert "wv4u32" in wcon.generate_cpp(
            "SELECT SUM(pay), COUNT(*) FROM t_edge_cmp WHERE f32 >= 10100000 AND f32 <= 10500000"
        )

        edge_queries = [
            # Signed INT32 negative-to-positive and INT32_MIN/MAX boundaries
            "SELECT COUNT(*), SUM(pay) FROM t_edge_raw WHERE i32 >= -100 AND i32 <= 100",
            "SELECT COUNT(*), SUM(pay) FROM t_edge_raw WHERE i32 = -2147483648",
            "SELECT COUNT(*), SUM(pay) FROM t_edge_raw WHERE i32 = 2147483647",
            "SELECT COUNT(*), SUM(pay) FROM t_edge_raw WHERE i32 >= -2147483648 AND i32 <= -1",
            "SELECT COUNT(*), SUM(pay) FROM t_edge_raw WHERE i32 >= -2147483648 AND i32 <= 2147483647",
            "SELECT COUNT(*), SUM(pay) FROM t_edge_raw WHERE i32 > 10 AND i32 < 5",  # contradiction
            "SELECT COUNT(*), SUM(pay) FROM t_edge_raw WHERE i32 IN (-2147483648, -1, 0, 2147483647)",
            # Pre-1970 negative DATE32 epochs
            "SELECT COUNT(*), SUM(pay) FROM t_edge_raw WHERE d32 >= DATE '1950-01-01' AND d32 <= DATE '1970-01-01'",
            "SELECT COUNT(*), SUM(pay) FROM t_edge_raw WHERE d32 = DATE '1969-12-31'",
            # FOR_U32 clamping + ranges + IN
            "SELECT COUNT(*), SUM(pay) FROM t_edge_cmp WHERE f32 >= 10100000 AND f32 <= 10500000",
            "SELECT COUNT(*), SUM(pay) FROM t_edge_cmp WHERE f32 < 0",
            "SELECT COUNT(*), SUM(pay) FROM t_edge_cmp WHERE f32 > 999999999999",
            "SELECT COUNT(*), SUM(pay) FROM t_edge_cmp WHERE f32 IN (10000000, 10050000, 10100000)",
            # SCALED_I32 exact boundaries
            "SELECT COUNT(*), SUM(pay) FROM t_edge_cmp WHERE s32 >= -5000.00 AND s32 <= 0.00",
            "SELECT COUNT(*), SUM(pay) FROM t_edge_cmp WHERE s32 = -4876.55",
            "SELECT COUNT(*), SUM(pay) FROM t_edge_cmp WHERE s32 IN (-5000.00, -4876.55, -4753.10)",
            # Combined u8 + u32 SWAR mask
            "SELECT COUNT(*), SUM(pay) FROM t_edge_cmp WHERE u8c IN (0, 2) AND f32 >= 10100000 AND f32 <= 10600000",
            # Selective join with SWAR-32 probe filter
            "SELECT COUNT(*), SUM(t.pay * d.w) FROM t_edge_raw t JOIN dim_k d ON t.i32 = d.dk WHERE t.i32 >= -100 AND t.i32 <= 100",
        ]
        for q in edge_queries:
            exp = dcon.execute(q).fetchall()
            for bk in _active_backends():
                _assert_rows_close(wcon.sql(q, backend=bk).fetchall(), exp)
    finally:
        wcon.close()
        dcon.close()


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_3_track2_zero_bloat_wjit_and_edge_cases(tmp_path: Path) -> None:
    """Verify WarpRgCursor, direct 1-row global agg emission, HAVING/LIMIT/OFFSET,
    0 active RGs, parameterized RG subsets, GERMAN_STRING/NULL outputs, and memory_limit."""
    rng = np.random.default_rng(2303)
    n = 300_000  # > 2 row groups (rg_size=131072) to exercise multi-RG WarpRgCursor + pruning
    keys = np.arange(n, dtype=np.int64)
    vals = rng.integers(1, 100, size=n, dtype=np.int64)
    s_short = [f"s{i % 7}" for i in range(n)]
    s_long = [f"long_string_payload_{i % 13:02d}_value" for i in range(n)]
    s_null = [None] * n

    tb = pa.table({
        "k": pa.array(keys, type=pa.int64()),
        "v": pa.array(vals, type=pa.int64()),
        "s_short": pa.array(s_short, type=pa.string()),
        "s_long": pa.array(s_long, type=pa.string()),
        "s_null": pa.array(s_null, type=pa.string()),
    })
    write_arrow_table(tb, tmp_path / "t_z", name="t_z", compress=False)

    dcon = duckdb.connect(":memory:")
    dcon.register("t_z", tb)
    wcon = warpdb.connect(tmp_path / "db_z", backend="warpcc-jit", cache_dir=tmp_path / "bin_z")
    try:
        wcon.tables["t_z"] = warpdb.open_table(tmp_path / "t_z", name="t_z")

        # 1. Binary size check: direct global agg without WarpVec/OutputRow/write_output_rows_jit
        r_simple = wcon.sql("SELECT SUM(v), COUNT(*) FROM t_z WHERE k > 10000", backend="warpcc-jit")
        assert r_simple.stats.backend == "warpcc-jit"
        assert r_simple.stats.binary_bytes < 6000, f"Expected slim WJIT binary < 6000B, got {r_simple.stats.binary_bytes}"
        _assert_rows_close(r_simple.fetchall(), dcon.execute("SELECT SUM(v), COUNT(*) FROM t_z WHERE k > 10000").fetchall())

        # 2. Direct 1-row global agg edge cases: HAVING true/false, LIMIT 0, OFFSET 1, 0 active RGs, strings & NULLs
        direct_queries = [
            "SELECT COUNT(*), SUM(v) FROM t_z HAVING COUNT(*) > 10",
            "SELECT COUNT(*), SUM(v) FROM t_z HAVING COUNT(*) < 0",
            "SELECT COUNT(*), SUM(v) FROM t_z LIMIT 0",
            "SELECT COUNT(*), SUM(v) FROM t_z OFFSET 1",
            "SELECT COUNT(*), SUM(v) FROM t_z LIMIT 1 OFFSET 0",
            "SELECT COUNT(*), SUM(v) FROM t_z WHERE k > 9999999",  # 0 active RGs after zone-map pruning
            "SELECT COUNT(*), SUM(v) FROM t_z WHERE k >= 200000 AND k < 250000",  # single pruned RG subset
            "SELECT MIN(s_short), MAX(s_long), MIN(s_null) FROM t_z WHERE k < 1000",
            "SELECT MIN(s_short), MAX(s_long) FROM t_z WHERE k < 0",  # all NULL string aggs
        ]
        for q in direct_queries:
            exp = dcon.execute(q).fetchall()
            got = wcon.sql(q, backend="warpcc-jit").fetchall()
            _assert_rows_close(got, exp)

        # 3. Parameterized RG subset via ctx->has_active_rgs == 1
        pq = "SELECT COUNT(*), SUM(v) FROM t_z WHERE k >= $1 AND k < $2"
        for lo, hi in [(0, 100), (150000, 160000), (999999, 1000000)]:
            exp = dcon.execute(f"SELECT COUNT(*), SUM(v) FROM t_z WHERE k >= {lo} AND k < {hi}").fetchall()
            got = wcon.sql(pq, params={1: lo, 2: hi}, backend="warpcc-jit").fetchall()
            _assert_rows_close(got, exp)

        # 4. memory_limit OOM handling on scratch-allocated locals (tiny 32-byte limit must fail cleanly, no crash)
        wcon_lim = warpdb.connect(tmp_path / "db_z", backend="warpcc-jit", cache_dir=tmp_path / "bin_z")
        try:
            wcon_lim.tables["t_z"] = warpdb.open_table(tmp_path / "t_z", name="t_z")
            wcon_lim.sql("SET memory_limit = '64B'")
            with pytest.raises(Exception, match="memory_limit"):
                wcon_lim.sql("SELECT SUM(v), COUNT(*) FROM t_z WHERE k >= 0", backend="warpcc-jit")
        finally:
            wcon_lim.close()
    finally:
        wcon.close()
        dcon.close()
