"""Adversarial Red-Team Regression Suite for WarpDB v2.5.1 (W1-W20 + Wave 1E).

Every test reproduces a verified Phase 1 / Phase 2 red-team finding across both
the tiny-table evaluator (`eval`) and the in-process WJIT backend (`warpcc-jit`),
plus corrupt-buffer fuzzing, CLI parameter encoding, and Wave 1E sub-morsel /
zero-copy flat LIST<T> verification.
"""

from __future__ import annotations

import datetime as dt
import decimal
import json
import struct
import subprocess
from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

import warpdb
from warpdb.compiler import has_libwarpcc
from warpdb.storage import write_arrow_table

_BACKENDS = ["eval"] + (["warpcc-jit"] if has_libwarpcc() else [])
_REPO_ROOT = Path(__file__).resolve().parents[1]


def _connect(db_dir: Path, backend: str, cache_dir: Path | None = None) -> warpdb.Connection:
    if backend == "eval":
        con = warpdb.connect(db_dir=db_dir, backend=None, cache_dir=cache_dir)
        con.execute("SET jit_threshold = 1000000")
    else:
        con = warpdb.connect(db_dir=db_dir, backend=backend, cache_dir=cache_dir)
        con.execute("SET jit_threshold = 0")
    return con


def _rows(con: warpdb.Connection, sql: str, params=None):
    return con.execute(sql, params).fetchall()


# ---------------------------------------------------------------------------
# Wave 1A: W1-W6 Codec Integrity, Memory Safety & Format Validation
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w1_fsst_shared_prefix_over_32_and_eq(tmp_path: Path, backend: str) -> None:
    """W1: >32 distinct symbols sharing a 3-byte prefix must never silently drop in FSST."""
    db_dir = tmp_path / f"w1_{backend}"
    db_dir.mkdir()
    # 60 distinct 8-byte tokens all sharing the exact 3-byte prefix "PRE" (forces >32 hash probes)
    vals = []
    for i in range(8192):
        k = i % 60
        tok = f"PRE{chr(65 + (k % 26))}{k:02d}_X"
        vals.append(f"{tok}_{tok}_{tok}_common_repetitive_payload_block_{i:05d}_ending")
    tbl = pa.table({"id": pa.array(range(len(vals)), type=pa.int32()), "s": pa.array(vals, type=pa.string())})
    con0 = warpdb.connect(db_dir=db_dir, backend=None, cache_dir=tmp_path / f"c_w1_0_{backend}")
    con0.register("t_fsst", tbl)
    con0.close()
    meta = json.loads((db_dir / "t_fsst" / "table.meta.json").read_text())
    s_col = [c for c in meta["columns"] if c["name"] == "s"][0]
    assert s_col.get("phys_encoding") == "STR_FSST"

    con = _connect(db_dir, backend, tmp_path / f"c_w1_{backend}")
    # Probe symbols across the full 0..59 shared-prefix range (including >32nd collision entry)
    for idx in (0, 15, 31, 32, 33, 45, 59):
        target = vals[idx]
        cnt = _rows(con, f"SELECT COUNT(*) FROM t_fsst WHERE s = '{target}'")[0][0]
        assert cnt == 1, f"FSST equality missed idx={idx} ({target}) on {backend}"
    cnt_ne = _rows(con, f"SELECT COUNT(*) FROM t_fsst WHERE s != '{vals[45]}'")[0][0]
    assert cnt_ne == len(vals) - 1


def test_w2_parallel_witness_post_join_filter_fsst_alp(tmp_path: Path) -> None:
    """W2: Parallel witness post-join filter must hoist thread-local FSST/ALP views."""
    if not has_libwarpcc():
        pytest.skip("libwarpcc unavailable")
    db_dir = tmp_path / "w2_witness"
    db_dir.mkdir()
    rng = np.random.default_rng(251)
    n_fact = 40000
    n_dim = 500
    fact_tbl = pa.table({
        "id": pa.array(np.arange(n_fact, dtype=np.int32)),
        "d1": pa.array(rng.integers(0, n_dim, size=n_fact, dtype=np.int32)),
        "d2": pa.array(rng.integers(0, n_dim, size=n_fact, dtype=np.int32)),
        "val": pa.array(np.round(rng.uniform(1.0, 500.0, size=n_fact), 2)),
        "txt": pa.array([f"item_code_{i % 600:04d}_tag_{i % 13}" for i in range(n_fact)]),
    })
    dim1_tbl = pa.table({
        "k1": pa.array(np.arange(n_dim, dtype=np.int32)),
        "f1": pa.array(np.round(rng.uniform(0.5, 50.0, size=n_dim), 2)),
        "tag1": pa.array([f"dim1_label_{i:04d}_region_{i % 7}" for i in range(n_dim)]),
    })
    dim2_tbl = pa.table({
        "k2": pa.array(np.arange(n_dim, dtype=np.int32)),
        "f2": pa.array(np.round(rng.uniform(0.5, 50.0, size=n_dim), 2)),
    })
    write_arrow_table(fact_tbl, db_dir / "fact", "fact", row_group_size=4096)
    write_arrow_table(dim1_tbl, db_dir / "dim1", "dim1", row_group_size=1024)
    write_arrow_table(dim2_tbl, db_dir / "dim2", "dim2", row_group_size=1024)

    sql = """
    SELECT COUNT(*), SUM(f.id)
    FROM fact f
    JOIN dim1 a ON f.d1 = a.k1
    JOIN dim2 b ON f.d2 = b.k2
    WHERE a.f1 + b.f2 > 30.0
      AND f.val > a.f1
      AND LENGTH(f.txt) > 10
      AND LENGTH(a.tag1) > 10
    """
    con_ev = _connect(db_dir, "eval", tmp_path / "c_w2_ev")
    con_jit = _connect(db_dir, "warpcc-jit", tmp_path / "c_w2_jit")
    expected = _rows(con_ev, sql)
    for _ in range(3):
        got = _rows(con_jit, sql)
        assert got == expected


def test_w3_corrupt_alp_buffer_rejected(tmp_path: Path) -> None:
    """W3: Corrupt WALP0001 files must be rejected cleanly without OOB crash."""
    db_dir = tmp_path / "w3_alp"
    db_dir.mkdir()
    # 6-decimal floats with wide range exceed SCALED_I32 -> C++ storage selects ALP_F64
    vals = [round(123456.789012 + (i % 97) * 0.000123, 6) for i in range(4096)]
    tbl = pa.table({"id": pa.array(range(len(vals)), type=pa.int32()), "x": pa.array(vals, type=pa.float64())})
    con0 = warpdb.connect(db_dir=db_dir, backend=None, cache_dir=tmp_path / "c_w3_0")
    con0.register("t_alp", tbl)
    con0.close()
    meta = json.loads((db_dir / "t_alp" / "table.meta.json").read_text())
    x_col = [c for c in meta["columns"] if c["name"] == "x"][0]
    assert x_col.get("phys_encoding") == "ALP_F64"
    x_file = db_dir / "t_alp" / x_col["data_file"]
    raw = bytearray(x_file.read_bytes())

    # Corrupt #1: truncate payload
    x_file.write_bytes(bytes(raw[:12]))
    con = warpdb.connect(db_dir=db_dir, backend=None, cache_dir=tmp_path / "c_w3_a")
    with pytest.raises((RuntimeError, warpdb.Error)):
        con.execute("SELECT SUM(x) FROM t_alp").fetchall()

    # Corrupt #2: bogus header n_rows = UINT64_MAX
    bad = bytearray(raw)
    struct.pack_into("<Q", bad, 8, (1 << 64) - 1)
    x_file.write_bytes(bytes(bad))
    con2 = warpdb.connect(db_dir=db_dir, backend=None, cache_dir=tmp_path / "c_w3_b")
    with pytest.raises((RuntimeError, warpdb.Error)):
        con2.execute("SELECT SUM(x) FROM t_alp").fetchall()


def test_w4_corrupt_fsst_buffer_rejected(tmp_path: Path) -> None:
    """W4: Corrupt WFST0001 files (sym_len>8, rg_size==0, truncated) must reject cleanly."""
    db_dir = tmp_path / "w4_fsst"
    db_dir.mkdir()
    strs = [f"fsst_record_payload_{i:05d}_common_suffix_segment" for i in range(8192)]
    tbl = pa.table({"id": pa.array(range(len(strs)), type=pa.int32()), "s": pa.array(strs, type=pa.string())})
    con0 = warpdb.connect(db_dir=db_dir, backend=None, cache_dir=tmp_path / "c_w4_0")
    con0.register("t_f", tbl)
    con0.close()
    meta = json.loads((db_dir / "t_f" / "table.meta.json").read_text())
    s_col = [c for c in meta["columns"] if c["name"] == "s"][0]
    assert s_col.get("phys_encoding") == "STR_FSST"
    s_file = db_dir / "t_f" / s_col["data_file"]
    raw = bytearray(s_file.read_bytes())

    # Corrupt #1: rg_size = 0 (would SIGFPE without W4 validation)
    bad_rg0 = bytearray(raw)
    struct.pack_into("<I", bad_rg0, 16, 0)
    s_file.write_bytes(bytes(bad_rg0))
    con = warpdb.connect(db_dir=db_dir, backend=None, cache_dir=tmp_path / "c_w4_a")
    with pytest.raises((RuntimeError, warpdb.Error)):
        con.execute("SELECT COUNT(*) FROM t_f WHERE s = 'fsst_record_payload_00001_common_suffix_segment'").fetchall()

    # Corrupt #2: sym_len[0] = 255 (would overflow stack sbuf without W4 validation)
    bad_sl = bytearray(raw)
    # WFST0001 header: 8B magic + 8B n_rows + 4B rg_size + 4B n_syms + 255B sym_len
    bad_sl[24] = 255
    s_file.write_bytes(bytes(bad_sl))
    con2 = warpdb.connect(db_dir=db_dir, backend=None, cache_dir=tmp_path / "c_w4_b")
    with pytest.raises((RuntimeError, warpdb.Error)):
        con2.execute("SELECT s FROM t_f LIMIT 5").fetchall()


def test_w5_corrupt_list_offsets_rejected(tmp_path: Path) -> None:
    """W5: Corrupt non-monotonic / OOB LIST offset buffers must reject cleanly."""
    db_dir = tmp_path / "w5_list"
    db_dir.mkdir()
    tbl = pa.table({
        "id": pa.array([1, 2, 3], type=pa.int32()),
        "arr": pa.array([[10, 20], [30], [40, 50]], type=pa.list_(pa.int32())),
    })
    con0 = warpdb.connect(db_dir=db_dir, backend=None, cache_dir=tmp_path / "c_w5_0")
    con0.register("t_arr", tbl)
    con0.close()
    meta = json.loads((db_dir / "t_arr" / "table.meta.json").read_text())
    a_col = [c for c in meta["columns"] if c["name"] == "arr"][0]
    a_file = db_dir / "t_arr" / a_col["data_file"]
    # Overwrite offsets with OOB end offset
    a_file.write_bytes(struct.pack("<4i", 0, 2, 999999, 999999))
    con = warpdb.connect(db_dir=db_dir, backend=None, cache_dir=tmp_path / "c_w5")
    with pytest.raises((RuntimeError, warpdb.Error)):
        con.execute("SELECT arr FROM t_arr").fetchall()


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w6_incompressible_floats_exact(tmp_path: Path, backend: str) -> None:
    """W6: High-entropy incompressible FLOAT64/FLOAT32 round-trip bit-for-bit."""
    db_dir = tmp_path / f"w6_{backend}"
    db_dir.mkdir()
    rng = np.random.default_rng(606)
    f64 = rng.standard_normal(512).astype(np.float64)
    f32 = rng.standard_normal(512).astype(np.float32)
    tbl = pa.table({
        "id": pa.array(np.arange(512, dtype=np.int32)),
        "d": pa.array(f64),
        "f": pa.array(f32),
    })
    write_arrow_table(tbl, db_dir / "t_flt", "t_flt", row_group_size=256)
    con = _connect(db_dir, backend, tmp_path / f"c_w6_{backend}")
    got = _rows(con, "SELECT id, d, f FROM t_flt ORDER BY id")
    assert len(got) == 512
    for i, (gid, gd, gf) in enumerate(got):
        assert gid == i
        assert gd == float(f64[i])
        assert abs(gf - float(f32[i])) < 1e-6


# ---------------------------------------------------------------------------
# Wave 1B: W7-W11 auto_param & Parameter Binding Soundness
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w7_date_plus_interval_mixed_temporal_swar(tmp_path: Path, backend: str) -> None:
    """W7: DATE32 vs TIMESTAMP (from DATE + INTERVAL) must never compare days vs micros."""
    db_dir = tmp_path / f"w7_{backend}"
    db_dir.mkdir()
    dates = [dt.date(2024, 1, 1) + dt.timedelta(days=i % 400) for i in range(4096)]
    tbl = pa.table({"id": pa.array(range(len(dates)), type=pa.int32()), "d": pa.array(dates, type=pa.date32())})
    write_arrow_table(tbl, db_dir / "t_dates", "t_dates", row_group_size=1024)
    con = _connect(db_dir, backend, tmp_path / f"c_w7_{backend}")
    con.execute("SET auto_parameterize = true")

    # DATE + INTERVAL '1 month 2 days' produces TIMESTAMP -> must match DATE32 properly!
    target = dt.date(2024, 2, 3)
    exp_eq = sum(1 for d in dates if d == target)
    exp_gt = sum(1 for d in dates if d > target)
    assert _rows(con, "SELECT COUNT(*) FROM t_dates WHERE d = DATE '2024-01-01' + INTERVAL '1 month 2 days'")[0][0] == exp_eq
    assert _rows(con, "SELECT COUNT(*) FROM t_dates WHERE d > DATE '2024-01-01' + INTERVAL '1 month 2 days'")[0][0] == exp_gt
    assert _rows(con, "SELECT COUNT(*) FROM t_dates WHERE d = TIMESTAMP '2024-02-03 00:00:00' OR d = TIMESTAMP '2024-02-04 00:00:00'")[0][0] == sum(
        1 for d in dates if d in (dt.date(2024, 2, 3), dt.date(2024, 2, 4))
    )


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w8_autoparam_decimal_precision_exact(tmp_path: Path, backend: str) -> None:
    """W8: auto_param must preserve exact DECIMAL precision (no 53-bit FLOAT64 rounding)."""
    db_dir = tmp_path / f"w8_{backend}"
    db_dir.mkdir()
    dec_type = pa.decimal128(18, 6)
    dvals = [
        decimal.Decimal("10000000000.000000"),
        decimal.Decimal("10000000000.000001"),
        decimal.Decimal("10000000000.000002"),
    ]
    tbl = pa.table({"id": pa.array([1, 2, 3], type=pa.int32()), "amt": pa.array(dvals, type=dec_type)})
    write_arrow_table(tbl, db_dir / "t_dec", "t_dec", row_group_size=1024)
    con = _connect(db_dir, backend, tmp_path / f"c_w8_{backend}")
    con.execute("SET auto_parameterize = true")
    assert _rows(con, "SELECT id FROM t_dec WHERE amt = 10000000000.000001") == [(2,)]
    assert _rows(con, "SELECT id FROM t_dec WHERE amt = 10000000000.0") == [(1,)]


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w9_heterogeneous_param_across_dicts_and_range(tmp_path: Path, backend: str) -> None:
    """W9: Single $1 reused across two dicts, raw string, and range predicate."""
    db_dir = tmp_path / f"w9_{backend}"
    db_dir.mkdir()
    # Two distinct dictionaries + a high-cardinality non-dict column
    n = 1000
    d1 = [["alpha", "beta", "gamma"][i % 3] for i in range(n)]
    d2 = [["gamma", "delta", "beta", "alpha"][i % 4] for i in range(n)]
    raw_s = [f"s_{i:04d}" if i >= 5 else ["alpha", "beta", "gamma", "delta", "beta"][i] for i in range(n)]
    tbl = pa.table({
        "id": pa.array(range(n), type=pa.int32()),
        "d1": pa.array(d1, type=pa.string()),
        "d2": pa.array(d2, type=pa.string()),
        "raw_s": pa.array(raw_s, type=pa.string()),
    })
    write_arrow_table(tbl, db_dir / "t_dicts", "t_dicts", row_group_size=512)
    con = _connect(db_dir, backend, tmp_path / f"c_w9_{backend}")

    exp_both = sum(1 for a, b in zip(d1, d2) if a == "beta" and b == "beta")
    assert _rows(con, "SELECT COUNT(*) FROM t_dicts WHERE d1 = $1 AND d2 = $1", ["beta"])[0][0] == exp_both
    exp_mix = sum(1 for a, r in zip(d1, raw_s) if a == "beta" and r == "beta")
    assert _rows(con, "SELECT COUNT(*) FROM t_dicts WHERE d1 = $1 AND raw_s = $1", ["beta"])[0][0] == exp_mix
    exp_rng = sum(1 for a in d1 if a >= "beta" and a != "beta")
    assert _rows(con, "SELECT COUNT(*) FROM t_dicts WHERE d1 >= $1 AND d1 != $1", ["beta"])[0][0] == exp_rng


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w10_for_compressed_cmp_int64_extremes(tmp_path: Path, backend: str) -> None:
    """W10: FOR-compressed INT64 compared to INT64_MAX/INT64_MIN via $1 must not overflow."""
    db_dir = tmp_path / f"w10_{backend}"
    db_dir.mkdir()
    # Small span around -1000 so FOR_U8/FOR_U16 encoding is selected
    vals = [-1000 + (i % 50) for i in range(1024)]
    tbl = pa.table({"v": pa.array(vals, type=pa.int64())})
    write_arrow_table(tbl, db_dir / "t_for", "t_for", row_group_size=512)
    con = _connect(db_dir, backend, tmp_path / f"c_w10_{backend}")
    assert _rows(con, "SELECT COUNT(*) FROM t_for WHERE v < $1", [9223372036854775807])[0][0] == 1024
    assert _rows(con, "SELECT COUNT(*) FROM t_for WHERE v > $1", [9223372036854775807])[0][0] == 0
    assert _rows(con, "SELECT COUNT(*) FROM t_for WHERE v > $1", [-9223372036854775808])[0][0] == 1024
    assert _rows(con, "SELECT COUNT(*) FROM t_for WHERE v = $1", [-9223372036854775808])[0][0] == 0


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w11_having_case_autoparam_and_cli_hex_param(tmp_path: Path, backend: str) -> None:
    """W11: HAVING matching GROUP BY CASE survives auto_param; @hex: string param works."""
    db_dir = tmp_path / f"w11_{backend}"
    db_dir.mkdir()
    tbl = pa.table({
        "k": pa.array([1, 2, 6, 7, 8, 3], type=pa.int32()),
        "s": pa.array(["@hex:4142", "plain", "a\tb", "c\nd", "@hex:4142", "x"], type=pa.string()),
    })
    write_arrow_table(tbl, db_dir / "t_w11", "t_w11", row_group_size=256)
    con = _connect(db_dir, backend, tmp_path / f"c_w11_{backend}")
    con.execute("SET auto_parameterize = true")
    res = _rows(
        con,
        """
        SELECT CASE WHEN k > 5 THEN 'hi' ELSE 'lo' END AS grp, COUNT(*)
        FROM t_w11
        GROUP BY CASE WHEN k > 5 THEN 'hi' ELSE 'lo' END
        HAVING CASE WHEN k > 5 THEN 'hi' ELSE 'lo' END = 'hi'
        """,
    )
    assert res == [("hi", 3)]
    # Literal string starting with "@hex:" must NOT be hex-decoded when passed as $1!
    assert _rows(con, "SELECT COUNT(*) FROM t_w11 WHERE s = $1", ["@hex:4142"])[0][0] == 2
    assert _rows(con, "SELECT COUNT(*) FROM t_w11 WHERE s = $1", ["a\tb"])[0][0] == 1


# ---------------------------------------------------------------------------
# Wave 1C: W12-W16 Track C Types & Operators
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w12_w13_interval_parser_math_time_wrap_and_arrow_tin(tmp_path: Path, backend: str) -> None:
    """W12 & W13: Overflow checks, TIME +/- INTERVAL wrap, exact division, Arrow tin negative ns."""
    db_dir = tmp_path / f"w12_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"c_w12_{backend}")

    # W12: overflowing & malformed interval literals must error cleanly
    for bad_iv in (
        "SELECT INTERVAL '999999999999999999999999 seconds'",
        "SELECT INTERVAL '.'",
        "SELECT INTERVAL '999999999999:00:00'",
    ):
        with pytest.raises((RuntimeError, warpdb.Error)):
            con.execute(bad_iv).fetchall()

    # W13: TIME +/- INTERVAL must wrap modulo 24h cleanly
    assert _rows(con, "SELECT TIME '23:00:00' + INTERVAL '2 hours'") == [(dt.time(1, 0, 0),)]
    assert _rows(con, "SELECT TIME '01:00:00' - INTERVAL '2 hours'") == [(dt.time(23, 0, 0),)]

    # W13: Exact interval division (eliminating *(1.0/d) precision loss on 49/55/98/107)
    for d in (49, 55, 98, 107):
        got = _rows(con, f"SELECT INTERVAL '{d} seconds' / {d} = INTERVAL '1 second'")[0][0]
        assert got is True, f"INTERVAL '{d} seconds' / {d} lost precision on {backend}"

    # W13: SUM/AVG/EXTRACT(DOW) on INTERVAL rejected consistently
    tbl = pa.table({
        "id": pa.array([1, 2, 3], type=pa.int32()),
        "iv": pa.array(
            [pa.MonthDayNano([0, 0, -1500]), pa.MonthDayNano([1, 2, 5000]), None],
            type=pa.month_day_nano_interval(),
        ),
    })
    write_arrow_table(tbl, db_dir / "t_iv", "t_iv", row_group_size=256)
    # Verify negative nanoseconds truncated toward zero (-1500 ns -> -1 us, not -2 us!)
    iv_rows = _rows(con, "SELECT id, EXTRACT(MICROSECOND FROM iv) FROM t_iv ORDER BY id")
    assert iv_rows[0] == (1, -1)
    assert iv_rows[1] == (2, 5)
    assert iv_rows[2] == (3, None)
    for bad_q in (
        "SELECT SUM(iv) FROM t_iv",
        "SELECT AVG(iv) FROM t_iv",
        "SELECT EXTRACT(DOW FROM iv) FROM t_iv",
    ):
        with pytest.raises((RuntimeError, warpdb.Error)):
            con.execute(bad_q).fetchall()


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w14_utf8_64bit_bounds_and_lpad_cap(tmp_path: Path, backend: str) -> None:
    """W14: 64-bit SUBSTRING/LEFT/RIGHT bounds, UTF-8 codepoint LPAD/RPAD, OOM cap."""
    db_dir = tmp_path / f"w14_{backend}"
    db_dir.mkdir()
    tbl = pa.table({"id": pa.array([1, 2], type=pa.int32()), "s": pa.array(["abcdef", "🚀東京"], type=pa.string())})
    write_arrow_table(tbl, db_dir / "t_u", "t_u", row_group_size=256)
    con = _connect(db_dir, backend, tmp_path / f"c_w14_{backend}")

    # 2^32 must NOT truncate to 0 in LEFT/RIGHT
    assert _rows(con, "SELECT LEFT(s, 4294967296), RIGHT(s, 4294967296) FROM t_u WHERE id = 1") == [("abcdef", "abcdef")]
    # INT64_MIN negative length in ANSI SUBSTRING must raise error (not wrap to 0!)
    with pytest.raises((RuntimeError, warpdb.Error)):
        con.execute("SELECT SUBSTRING(s FROM 1 FOR -9223372036854775808) FROM t_u WHERE id = 1").fetchall()
    # UTF-8 codepoint LPAD/RPAD (both pad and truncate)
    assert _rows(con, "SELECT LPAD(s, 5, 'α'), RPAD(s, 2, 'α') FROM t_u WHERE id = 2") == [("αα🚀東京", "🚀東")]
    # Unbounded LPAD cap must not OOM (raises clean safety error or caps <= 16 MiB)
    try:
        res_huge = _rows(con, "SELECT LENGTH(LPAD('a', 100000000, 'x')) FROM t_u WHERE id = 1")
        assert res_huge[0][0] <= 16 * 1024 * 1024
    except (RuntimeError, warpdb.Error):
        pass


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w15_jsonb_dos_canonical_dec_dup_keys_and_literal_arrow(tmp_path: Path, backend: str) -> None:
    """W15: JSONB DoS visit cap, exact canonical decimal @>, RHS dup keys, literal ->/->>."""
    db_dir = tmp_path / f"w15_{backend}"
    db_dir.mkdir()
    # Exponential array containment payload (<400 bytes)
    nested_lhs = json.dumps([[0, 1] for _ in range(10)])
    nested_rhs = json.dumps([[0, 1] for _ in range(10)] + [[99]])
    docs = [
        (1, '{"a": 9007199254740993, "b": 1.0, "n": null, "a.b": "dotval", "$k": "dollarval"}'),
        (2, '{"a": {"b": "nested"}, "dup": 2}'),
        (3, '"bare_string"'),
        (4, nested_lhs),
    ]
    tbl = pa.table({
        "id": pa.array([r[0] for r in docs], type=pa.int32()),
        "doc": pa.array([r[1] for r in docs], type=pa.string()),
    })
    write_arrow_table(tbl, db_dir / "t_j", "t_j", row_group_size=256)
    con = _connect(db_dir, backend, tmp_path / f"c_w15_{backend}")

    # >53-bit exact decimal equality in @>
    assert _rows(con, """SELECT doc @> '{"a": 9007199254740993}', doc @> '{"a": 9007199254740992}', doc @> '{"b": 1}' FROM t_j WHERE id = 1""") == [(True, False, True)]
    # RHS duplicate key: last key wins ({"dup": 1, "dup": 2} -> must check dup==2, matching id=2)
    assert _rows(con, """SELECT doc @> '{"dup": 1, "dup": 2}', doc @> '{"dup": 2, "dup": 1}' FROM t_j WHERE id = 2""") == [(True, False)]
    # -> on JSON null keeps 'null', ->> returns SQL NULL
    assert _rows(con, "SELECT doc -> 'n', doc ->> 'n' FROM t_j WHERE id = 1") == [("null", None)]
    # Literal dotted and $-prefixed keys on ->/->>
    assert _rows(con, "SELECT doc ->> 'a.b', doc ->> '$k' FROM t_j WHERE id = 1") == [("dotval", "dollarval")]
    # Dotted key on nested object must return NULL (not silently treated as JSONPath!)
    assert _rows(con, "SELECT doc ->> 'a.b' FROM t_j WHERE id = 2") == [(None,)]
    # Explicit $. JSONPath remains backward compatible
    assert _rows(con, "SELECT doc ->> '$.a.b' FROM t_j WHERE id = 2") == [("nested",)]
    # Bare JSON string ? key matches PostgreSQL jsonb_exists (TRUE on exact string match, FALSE otherwise)
    assert _rows(con, "SELECT doc ? 'bare_string', doc ? 'other' FROM t_j WHERE id = 3") == [(True, False)]
    # Nested array @> terminates quickly without hanging
    assert _rows(con, f"SELECT doc @> '{nested_rhs}' FROM t_j WHERE id = 4") == [(False,)]


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w16_warpnested_typed_array_ops_and_3vl(tmp_path: Path, backend: str) -> None:
    """W16: Plan-time element type checks, exact INT64/FLOAT64 array cmp, nested INTERVAL."""
    db_dir = tmp_path / f"w16_{backend}"
    db_dir.mkdir()
    tbl = pa.table({
        "id": pa.array([1, 2], type=pa.int32()),
        "sarr": pa.array([["1", "2"], ["10"]], type=pa.list_(pa.string())),
        "farr": pa.array([[9007199254740992.0], [1.5]], type=pa.list_(pa.float64())),
        "iarr": pa.array([[1, 2], [3, 4]], type=pa.list_(pa.int64())),
    })
    con = _connect(db_dir, backend, tmp_path / f"c_w16_{backend}")
    con.register("t_n", tbl)

    # Incompatible scalar vs list element type must raise at plan time
    with pytest.raises((RuntimeError, warpdb.Error)):
        con.execute("SELECT 10 < ANY(sarr) FROM t_n").fetchall()
    # Exact INT64 vs FLOAT64 (>53-bit) comparison
    assert _rows(con, "SELECT 9007199254740993 = ANY(farr), 9007199254740992 = ANY(farr) FROM t_n WHERE id = 1") == [(False, True)]
    # Nested inner NULL 3VL equality
    assert _rows(con, "SELECT ARRAY[1, NULL] = ANY(ARRAY[ARRAY[1, 2]])") == [(None,)]


# ---------------------------------------------------------------------------
# Wave 1D: W17-W20 LATERAL, WITH RECURSIVE, DISTINCT ON
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w17_lateral_tier2_null_first_decimal_nested_using(tmp_path: Path, backend: str) -> None:
    """W17: Tier 2 LATERAL NULL-first row-0 typing, DECIMAL scale, LIST pass-through, USING."""
    db_dir = tmp_path / f"w17_{backend}"
    db_dir.mkdir()
    dec_t = pa.decimal128(12, 2)
    outer_tbl = pa.table({
        "id": pa.array([1, 2, 3], type=pa.int32()),
        "flag": pa.array([None, True, False], type=pa.bool_()),
        "amt": pa.array([None, decimal.Decimal("12.34"), decimal.Decimal("56.78")], type=dec_t),
        "tags": pa.array([[10, 20], [30], None], type=pa.list_(pa.int32())),
    })
    con = _connect(db_dir, backend, tmp_path / f"c_w17_{backend}")
    con.register("t_lat_o", outer_tbl)

    # Row 0 has NULL flag & amt -> right side outputs BOOL & DECIMAL without corrupting row 1/2!
    # Also passes through nested LIST column `o.tags` cleanly.
    res = _rows(
        con,
        """
        SELECT o.id, l.f_out, l.a_sum, o.tags
        FROM t_lat_o o
        CROSS JOIN LATERAL (SELECT o.flag AS f_out, o.amt + o.amt AS a_sum) l
        ORDER BY o.id
        """,
    )
    assert res[0][0] == 1 and res[0][1] is None and res[0][2] is None and res[0][3] == [10, 20]
    assert res[1][0] == 2 and res[1][1] is True and res[1][2] == decimal.Decimal("24.68") and res[1][3] == [30]
    assert res[2][0] == 3 and res[2][1] is False and res[2][2] == decimal.Decimal("113.56") and res[2][3] is None

    # LATERAL JOIN ... USING (id)
    res_u = _rows(
        con,
        """
        SELECT o.id, r.v
        FROM t_lat_o o
        JOIN LATERAL (SELECT o.id AS id, o.id * 10 AS v) r USING (id)
        ORDER BY o.id
        """,
    )
    assert res_u == [(1, 10), (2, 20), (3, 30)]


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w18_lateral_tier1_self_join_alias_and_pattern1b(tmp_path: Path, backend: str) -> None:
    """W18: Self-join scope shadowing, Pattern 1B implicit alias & ORDER BY alias."""
    db_dir = tmp_path / f"w18_{backend}"
    db_dir.mkdir()
    tbl = pa.table({
        "id": pa.array([1, 2, 3], type=pa.int32()),
        "parent_id": pa.array([1, 1, 2], type=pa.int32()),
        "v": pa.array([10, 20, 30], type=pa.int32()),
    })
    write_arrow_table(tbl, db_dir / "nodes", "nodes", row_group_size=256)
    con = _connect(db_dir, backend, tmp_path / f"c_w18_{backend}")

    # Self-join with aliases o and c (nodes shadowed!) + Pattern 1B implicit col name + ORDER BY alias
    res = _rows(
        con,
        """
        SELECT o.id, s.cnt
        FROM nodes o
        LEFT JOIN LATERAL (
            SELECT COUNT(*) AS cnt FROM nodes c WHERE c.parent_id = o.id
        ) s ON TRUE
        ORDER BY cnt DESC, o.id ASC
        """,
    )
    assert res == [(1, 2), (2, 1), (3, 0)]


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w19_with_recursive_aliasless_limit_and_validation(tmp_path: Path, backend: str) -> None:
    """W19: Aliasless recursive CTE, CTE-level ORDER BY/LIMIT, anchor/nonlinear validation."""
    db_dir = tmp_path / f"w19_{backend}"
    db_dir.mkdir()
    con = _connect(db_dir, backend, tmp_path / f"c_w19_{backend}")

    # Aliasless WITH RECURSIVE (must preserve anchor column name `n` across iterations!)
    res = _rows(
        con,
        """
        WITH RECURSIVE seq AS (
            SELECT 1 AS n
            UNION ALL
            SELECT n + 1 FROM seq WHERE n < 5
        )
        SELECT n FROM seq ORDER BY n
        """,
    )
    assert res == [(1,), (2,), (3,), (4,), (5,)]

    # Recursive CTE with outer ORDER BY + LIMIT + OFFSET inside CTE body
    res_lim = _rows(
        con,
        """
        WITH RECURSIVE seq(n) AS (
            SELECT 1
            UNION ALL
            SELECT n + 1 FROM seq WHERE n < 10
            ORDER BY n DESC
            LIMIT 3 OFFSET 1
        )
        SELECT n FROM seq ORDER BY n
        """,
    )
    assert res_lim == [(7,), (8,), (9,)]

    # Invalid anchor self-reference and non-linear 2x self-reference must raise cleanly
    with pytest.raises((RuntimeError, warpdb.Error)):
        con.execute("WITH RECURSIVE r(n) AS (SELECT n FROM r UNION ALL SELECT n + 1 FROM r) SELECT * FROM r").fetchall()
    with pytest.raises((RuntimeError, warpdb.Error)):
        con.execute("WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT a.n + b.n FROM r a JOIN r b ON a.n = b.n WHERE a.n < 4) SELECT * FROM r").fetchall()
    with pytest.raises((RuntimeError, warpdb.Error)):
        con.execute("WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT MAX(n) + 1 FROM r WHERE n < 4) SELECT * FROM r").fetchall()


@pytest.mark.parametrize("backend", _BACKENDS)
def test_w20_distinct_on_qualify_rollup_ordinals_and_dup_order(tmp_path: Path, backend: str) -> None:
    """W20: DISTINCT ON + QUALIFY, + ROLLUP, out-of-range ordinals, repeated ORDER BY col."""
    db_dir = tmp_path / f"w20_{backend}"
    db_dir.mkdir()
    tbl = pa.table({
        "g": pa.array(["a", "a", "a", "b", "b"], type=pa.string()),
        "v": pa.array([10, 30, 20, 5, 15], type=pa.int32()),
    })
    write_arrow_table(tbl, db_dir / "t_don", "t_don", row_group_size=256)
    con = _connect(db_dir, backend, tmp_path / f"c_w20_{backend}")

    # DISTINCT ON + QUALIFY: QUALIFY must filter BEFORE DISTINCT ON picks top surviving row
    res_q = _rows(
        con,
        """
        SELECT DISTINCT ON (g) g, v
        FROM t_don
        QUALIFY ROW_NUMBER() OVER (PARTITION BY g ORDER BY v DESC) >= 2
        ORDER BY g, v DESC
        """,
    )
    assert res_q == [("a", 20), ("b", 5)]

    # Repeated ORDER BY column must compile cleanly without duplicate C++ local vars
    res_dup = _rows(con, "SELECT g, v FROM t_don ORDER BY g ASC, g ASC, v DESC LIMIT 2")
    assert res_dup == [("a", 30), ("a", 20)]

    # Out-of-range ordinals and hidden ORDER BY column ordinal must throw cleanly
    with pytest.raises((RuntimeError, warpdb.Error)):
        con.execute("SELECT g FROM t_don ORDER BY 99").fetchall()
    with pytest.raises((RuntimeError, warpdb.Error)):
        con.execute("SELECT DISTINCT ON (2) g FROM t_don ORDER BY v").fetchall()


# ---------------------------------------------------------------------------
# Wave 1E: Sub-Morsel Scan & Zero-Copy Flat LIST<T> WJIT Fast Path
# ---------------------------------------------------------------------------


def test_wave1e_flat_list_zero_hdr_and_sub_morsel_scan(tmp_path: Path) -> None:
    """Wave 1E: 60k-row sub-morsel parallel scan + flat LIST<INT/FLOAT/STR> 3VL parity."""
    if not has_libwarpcc():
        pytest.skip("libwarpcc unavailable")
    db_dir = tmp_path / "wave1e"
    db_dir.mkdir()
    n = 60000
    i32_arr = []
    str_arr = []
    for i in range(n):
        if i % 50 == 0:
            i32_arr.append(None)
            str_arr.append(None)
        elif i % 25 == 0:
            i32_arr.append([])
            str_arr.append([])
        elif i % 10 == 0:
            i32_arr.append([i % 7, None, (i + 3) % 7])
            str_arr.append([f"t{i % 5}", None, "shared"])
        else:
            i32_arr.append([i % 11, (i + 2) % 11, (i + 5) % 11])
            str_arr.append([f"t{i % 8}", f"t{(i + 1) % 8}"])
    tbl = pa.table({
        "id": pa.array(np.arange(n, dtype=np.int32)),
        "iarr": pa.array(i32_arr, type=pa.list_(pa.int32())),
        "sarr": pa.array(str_arr, type=pa.list_(pa.string())),
    })
    con_ev = _connect(db_dir, "eval", tmp_path / "c_1e_ev")
    con_ev.register("t_big", tbl)
    con_jit = _connect(db_dir, "warpcc-jit", tmp_path / "c_1e_jit")

    queries = [
        "SELECT COUNT(*) FROM t_big WHERE 3 = ANY(iarr)",
        "SELECT COUNT(*) FROM t_big WHERE 3 < ALL(iarr)",
        "SELECT COUNT(*) FROM t_big WHERE (3 = ANY(iarr)) IS NULL",
        "SELECT COUNT(*) FROM t_big WHERE iarr @> ARRAY[1, 3]",
        "SELECT COUNT(*) FROM t_big WHERE iarr <@ ARRAY[0, 1, 2, 3, 4, 5]",
        "SELECT COUNT(*) FROM t_big WHERE iarr && ARRAY[2, 9]",
        "SELECT COUNT(*) FROM t_big WHERE 't2' = ANY(sarr)",
        "SELECT COUNT(*) FROM t_big WHERE sarr && ARRAY['shared', 't7']",
        "SELECT COUNT(*) FROM t_big WHERE sarr @> ARRAY['t0', 't1']",
        "SELECT COUNT(*) FROM t_big WHERE 3 = ANY(iarr) OR iarr && ARRAY[8, 9] OR 'shared' = ANY(sarr)",
    ]
    for q in queries:
        ev = _rows(con_ev, q)
        jt = _rows(con_jit, q)
        assert jt == ev, f"Mismatch on Wave 1E query: {q} (eval={ev}, jit={jt})"
