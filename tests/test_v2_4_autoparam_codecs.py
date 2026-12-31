from __future__ import annotations

import datetime as dt
import decimal
import json
import math
import struct
import uuid
from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

import warpdb
from warpdb.storage import open_table, write_arrow_table


def _meta_encodings(table_dir: Path) -> dict[str, str]:
    meta = json.loads((table_dir / "table.meta.json").read_text())
    return {c["name"]: c.get("phys_encoding", "RAW") for c in meta["columns"]}


def test_track_a_autoparam_100_varying_literals_and_parity(tmp_path: Path) -> None:
    db_dir = tmp_path / "db"
    cache_dir = tmp_path / "cache"
    db_dir.mkdir()
    n = 32_768
    rng = np.random.default_rng(42)

    base_d = dt.date(2020, 1, 1)
    dates = [base_d + dt.timedelta(days=int(i % 730)) for i in range(n)]
    ts_base = dt.datetime(2021, 1, 1, 0, 0, 0)
    tss = [ts_base + dt.timedelta(seconds=int(i * 7)) for i in range(n)]
    decs = [decimal.Decimal(f"{(i % 50000) / 100:.2f}") for i in range(n)]
    uuids = [uuid.UUID(int=100000 + (i % 500)).bytes for i in range(n)]
    cats = ["ALPHA", "BETA", "GAMMA", "DELTA", "EPSILON"]
    cat_col = [cats[i % len(cats)] for i in range(n)]
    str_col = [f"customer_order_note_{i % 2000:04d}_suffix" for i in range(n)]
    disc_col = np.round((rng.integers(0, 11, size=n)) * 0.01, 2)

    tbl = pa.table({
        "id": pa.array(np.arange(n, dtype=np.int32)),
        "grp": pa.array(np.arange(n, dtype=np.int64) % 1000),
        "val": pa.array(np.round(rng.uniform(0.0, 500.0, size=n), 2), type=pa.float64()),
        "disc": pa.array(disc_col, type=pa.float64()),
        "dt": pa.array(dates, type=pa.date32()),
        "ts": pa.array(tss, type=pa.timestamp("us")),
        "amt": pa.array(decs, type=pa.decimal128(12, 2)),
        "uid": pa.array(uuids, type=pa.binary(16)),
        "cat": pa.array(cat_col, type=pa.string()),
        "note": pa.array(str_col, type=pa.string()),
    })
    write_arrow_table(tbl, db_dir / "t", "t", row_group_size=4096)

    con = warpdb.connect(db_dir=db_dir, backend="warpcc-jit", cache_dir=cache_dir)

    # Verify default PRAGMA auto_parameterize is ON
    pr = con.sql("PRAGMA auto_parameterize").to_arrow().to_pydict()
    assert list(pr.values())[0] == [True]

    # 100 varying-literal queries -> exactly 1 compile + 99 cache hits!
    compiles = 0
    hits = 0
    sample_on: dict[int, tuple] = {}
    for k in range(100):
        lo_id = k * 200
        hi_id = lo_id + 5000
        cat_v = cats[k % len(cats)]
        d_lo = base_d + dt.timedelta(days=(k * 3) % 400)
        d_hi = d_lo + dt.timedelta(days=120)
        sql = (
            f"SELECT COUNT(*), SUM(val), SUM(amt) FROM t "
            f"WHERE id BETWEEN {lo_id} AND {hi_id} "
            f"AND cat = '{cat_v}' "
            f"AND dt >= DATE '{d_lo.isoformat()}' AND dt < DATE '{d_hi.isoformat()}'"
        )
        r = con.sql(sql)
        if r.stats.cache_hit:
            hits += 1
        else:
            compiles += 1
        if k < 5:
            d = r.to_arrow().to_pydict()
            sample_on[k] = tuple(v[0] for v in d.values())

    assert compiles == 1, f"Expected 1 compile for 100 varying literals, got {compiles}"
    assert hits == 99, f"Expected 99 cache hits, got {hits}"

    # Verify exact parity with SET auto_parameterize = off
    con.sql("SET auto_parameterize = off")
    pr_off = con.sql("PRAGMA auto_parameterize").to_arrow().to_pydict()
    assert list(pr_off.values())[0] == [False]

    for k in range(5):
        lo_id = k * 200
        hi_id = lo_id + 5000
        cat_v = cats[k % len(cats)]
        d_lo = base_d + dt.timedelta(days=(k * 3) % 400)
        d_hi = d_lo + dt.timedelta(days=120)
        sql = (
            f"SELECT COUNT(*), SUM(val), SUM(amt) FROM t "
            f"WHERE id BETWEEN {lo_id} AND {hi_id} "
            f"AND cat = '{cat_v}' "
            f"AND dt >= DATE '{d_lo.isoformat()}' AND dt < DATE '{d_hi.isoformat()}'"
        )
        d = con.sql(sql).to_arrow().to_pydict()
        got = tuple(v[0] for v in d.values())
        assert got[0] == sample_on[k][0]
        assert math.isclose(float(got[1] or 0.0), float(sample_on[k][1] or 0.0), rel_tol=1e-9, abs_tol=1e-6)
        assert got[2] == sample_on[k][2]

    con.sql("SET auto_parameterize = on")

    # Edge cases: absent DICT_STRING value, empty interval lo > hi, SCALED_U8 out-of-range bounds, IN (<=8)
    r_pres = con.sql("SELECT COUNT(*) FROM t WHERE cat = 'ALPHA'").to_arrow().to_pydict()
    r_abs = con.sql("SELECT COUNT(*) FROM t WHERE cat = 'NONEXISTENT_CATEGORY'")
    assert r_abs.stats.cache_hit
    assert list(r_abs.to_arrow().to_pydict().values())[0] == [0]
    assert list(r_pres.values())[0][0] > 0

    r_ok_rng = con.sql("SELECT COUNT(*) FROM t WHERE id BETWEEN 100 AND 500")
    r_empty_rng = con.sql("SELECT COUNT(*) FROM t WHERE id BETWEEN 500 AND 100")
    assert r_empty_rng.stats.cache_hit
    assert list(r_empty_rng.to_arrow().to_pydict().values())[0] == [0]
    assert list(r_ok_rng.to_arrow().to_pydict().values())[0] == [401]

    # SCALED_U8 runtime-bound SWAR prologue edge cases
    r_d1 = con.sql("SELECT COUNT(*) FROM t WHERE disc >= 0.02 AND disc <= 0.05")
    r_d2 = con.sql("SELECT COUNT(*) FROM t WHERE disc >= -1.0 AND disc <= 5.0")
    r_d3 = con.sql("SELECT COUNT(*) FROM t WHERE disc >= 0.50 AND disc <= 0.90")
    r_d4 = con.sql("SELECT COUNT(*) FROM t WHERE disc >= 0.035 AND disc <= 0.055")
    assert r_d2.stats.cache_hit and r_d3.stats.cache_hit and r_d4.stats.cache_hit
    assert list(r_d2.to_arrow().to_pydict().values())[0] == [n]
    assert list(r_d3.to_arrow().to_pydict().values())[0] == [0]
    expected_d4 = int(np.sum((disc_col >= 0.035) & (disc_col <= 0.055)))
    assert list(r_d4.to_arrow().to_pydict().values())[0] == [expected_d4]
    assert list(r_d1.to_arrow().to_pydict().values())[0] == [int(np.sum((disc_col >= 0.02) & (disc_col <= 0.05)))]

    # IN list (<= 8) auto-parameterization
    r_in1 = con.sql("SELECT COUNT(*) FROM t WHERE grp IN (1, 2, 3)")
    r_in2 = con.sql("SELECT COUNT(*) FROM t WHERE grp IN (10, 20, 30)")
    assert r_in2.stats.cache_hit
    assert list(r_in1.to_arrow().to_pydict().values())[0][0] > 0
    assert list(r_in2.to_arrow().to_pydict().values())[0][0] > 0

    # Structural literals stay literal: LIMIT, GROUP BY ordinal, ROUND(amt, 1), LIKE, WHERE 1 = 0
    r_lim = con.sql("SELECT id FROM t WHERE id > 10 ORDER BY id LIMIT 7").to_arrow().to_pydict()
    assert r_lim["id"] == [11, 12, 13, 14, 15, 16, 17]

    r_ord = con.sql("SELECT cat, COUNT(*) AS c FROM t WHERE id < 5000 GROUP BY 1 ORDER BY 1").to_arrow().to_pydict()
    assert r_ord["cat"] == sorted(cats)
    assert sum(r_ord["c"]) == 5000

    r_rnd = con.sql("SELECT ROUND(amt, 1) AS r FROM t WHERE id = 123").to_arrow().to_pydict()
    assert r_rnd["r"] == [decimal.Decimal("1.2")]

    r_false = con.sql("SELECT COUNT(*) FROM t WHERE 1 = 0").to_arrow().to_pydict()
    assert list(r_false.values())[0] == [0]
    con.close()


def test_track_a_multistage_dynamic_rg_pruning(tmp_path: Path) -> None:
    db_dir = tmp_path / "db"
    cache_dir = tmp_path / "cache"
    db_dir.mkdir()
    n = 65_536
    # Sorted id column across 16 row groups of 4096 rows
    tbl = pa.table({
        "id": pa.array(np.arange(n, dtype=np.int32)),
        "grp": pa.array((np.arange(n, dtype=np.int32) // 4096) % 16),
        "val": pa.array(np.arange(n, dtype=np.float64) * 0.5),
    })
    write_arrow_table(tbl, db_dir / "t", "t", row_group_size=4096)
    con = warpdb.connect(db_dir=db_dir, backend="warpcc-jit", cache_dir=cache_dir)

    q1 = "WITH s AS (SELECT grp, SUM(val) AS sv FROM t WHERE id >= 4096 AND id < 8192 GROUP BY grp) SELECT grp, sv FROM s WHERE sv > 100.0"
    q2 = "WITH s AS (SELECT grp, SUM(val) AS sv FROM t WHERE id >= 49152 AND id < 53248 GROUP BY grp) SELECT grp, sv FROM s WHERE sv > 100.0"
    r1 = con.sql(q1)
    r2 = con.sql(q2)
    assert r2.stats.cache_hit
    d1 = r1.to_arrow().to_pydict()
    d2 = r2.to_arrow().to_pydict()
    assert d1["grp"] == [1]
    assert d2["grp"] == [12]
    assert math.isclose(d1["sv"][0], float(np.sum(np.arange(4096, 8192, dtype=np.float64) * 0.5)), rel_tol=1e-9)
    assert math.isclose(d2["sv"][0], float(np.sum(np.arange(49152, 53248, dtype=np.float64) * 0.5)), rel_tol=1e-9)
    con.close()


def test_track_b_alp_f64_f32_bit_exact_and_v4_dml(tmp_path: Path) -> None:
    db_dir = tmp_path / "db"
    cache_dir = tmp_path / "cache"
    db_dir.mkdir()
    n = 20_480
    rng = np.random.default_rng(1234)

    # Large decimal f64 column (>32-bit scaled range so SCALED_I32 cannot represent it, forcing ALP_F64)
    # Plus special IEEE-754 bit patterns: -0.0, +0.0, subnormals, NaN, +Inf, -Inf
    f64_vals = np.round(rng.uniform(1e9, 1e9 + 1e5, size=n), 2).astype(np.float64)
    f64_vals[0] = -0.0
    f64_vals[1] = 0.0
    f64_vals[2] = 5e-324  # smallest positive subnormal
    f64_vals[3] = -2.225073858507201e-308  # negative subnormal
    f64_vals[4] = float("nan")
    f64_vals[5] = float("inf")
    f64_vals[6] = float("-inf")
    f64_vals[7] = 19.99
    f64_vals[1024] = -0.0
    f64_vals[1025] = float("inf")
    f64_vals[20479] = -1234567890.12
    f64_valid = np.ones(n, dtype=bool)
    f64_valid[10] = False
    f64_valid[1030] = False
    f64_list = [None if not f64_valid[i] else float(f64_vals[i]) for i in range(n)]

    # FLOAT32 decimal column + IEEE-754 edge values
    f32_vals = np.round(rng.uniform(-500.0, 500.0, size=n), 2).astype(np.float32)
    f32_vals[0] = np.float32(-0.0)
    f32_vals[1] = np.float32(0.0)
    f32_vals[2] = np.float32(1.4e-45)  # subnormal
    f32_vals[3] = np.float32("nan")
    f32_vals[4] = np.float32("inf")
    f32_vals[5] = np.float32("-inf")
    f32_vals[1024] = np.float32(-0.0)
    f32_list = [None if i in (11, 2050) else float(f32_vals[i]) for i in range(n)]

    # Small SCALED_U8 column must NOT be bitpacked into ALP (preserves SWAR speed)
    disc_vals = np.round(rng.integers(0, 11, size=n) * 0.01, 2).astype(np.float64)

    tbl = pa.table({
        "id": pa.array(np.arange(n, dtype=np.int32)),
        "f64_edge": pa.array(f64_list, type=pa.float64()),
        "f32_edge": pa.array(f32_list, type=pa.float32()),
        "disc": pa.array(disc_vals, type=pa.float64()),
    })
    write_arrow_table(tbl, db_dir / "floats", "floats", row_group_size=4096)

    encs = _meta_encodings(db_dir / "floats")
    assert encs["f64_edge"] == "ALP_F64", f"Expected ALP_F64, got {encs}"
    assert encs["f32_edge"] == "ALP_F32", f"Expected ALP_F32, got {encs}"
    assert encs["disc"] == "SCALED_U8", f"Expected SCALED_U8 preserved, got {encs}"

    # 1. Bit-exact Arrow storage round-trip
    rt = open_table(db_dir / "floats").to_arrow()
    got_f64 = rt.column("f64_edge").to_pylist()
    got_f32 = rt.column("f32_edge").to_pylist()
    for i in range(n):
        if f64_list[i] is None:
            assert got_f64[i] is None
        else:
            b_exp = struct.pack("<d", f64_list[i])
            b_got = struct.pack("<d", got_f64[i])
            if math.isnan(f64_list[i]):
                assert math.isnan(got_f64[i])
            else:
                assert b_got == b_exp, f"f64 bit mismatch at row {i}: {b_got!r} != {b_exp!r}"
        if f32_list[i] is None:
            assert got_f32[i] is None
        else:
            b_exp = struct.pack("<f", f32_list[i])
            b_got = struct.pack("<f", got_f32[i])
            if math.isnan(f32_list[i]):
                assert math.isnan(got_f32[i])
            else:
                assert b_got == b_exp, f"f32 bit mismatch at row {i}: {b_got!r} != {b_exp!r}"

    # Probe table for random-access join test (exercises warp_alp_one_f64/f32!)
    probe_ids = np.array([0, 1, 2, 3, 5, 6, 7, 10, 1024, 1025, 20479, 5555, 12345], dtype=np.int32)
    write_arrow_table(pa.table({"pid": pa.array(probe_ids)}), db_dir / "probe", "probe", row_group_size=4096)

    con = warpdb.connect(db_dir=db_dir, backend="warpcc-jit", cache_dir=cache_dir)

    # 2. Compiled WJIT sequential scan bit-exact check on edge rows
    r_seq = con.sql("SELECT id, f64_edge, f32_edge FROM floats WHERE id <= 12 OR id IN (1024, 1025, 20479) ORDER BY id").to_arrow().to_pydict()
    for idx_i, rid in enumerate(r_seq["id"]):
        exp64 = f64_list[rid]
        got64 = r_seq["f64_edge"][idx_i]
        if exp64 is None:
            assert got64 is None
        elif math.isnan(exp64):
            assert math.isnan(got64)
        else:
            assert struct.pack("<d", got64) == struct.pack("<d", exp64), f"WJIT seq f64 mismatch at {rid}"

        exp32 = f32_list[rid]
        got32 = r_seq["f32_edge"][idx_i]
        if exp32 is None:
            assert got32 is None
        elif math.isnan(exp32):
            assert math.isnan(got32)
        else:
            assert struct.pack("<f", got32) == struct.pack("<f", exp32), f"WJIT seq f32 mismatch at {rid}"

    # 3. Random-access join lookup into ALP build table
    r_join = con.sql(
        "SELECT p.pid, f.f64_edge, f.f32_edge FROM probe p JOIN floats f ON p.pid = f.id ORDER BY p.pid"
    ).to_arrow().to_pydict()
    assert r_join["pid"] == sorted(probe_ids.tolist())
    for idx_i, rid in enumerate(r_join["pid"]):
        exp64 = f64_list[rid]
        got64 = r_join["f64_edge"][idx_i]
        if exp64 is None:
            assert got64 is None
        else:
            assert struct.pack("<d", got64) == struct.pack("<d", exp64)

    # 4. Aggregate parity over finite rows
    r_agg = con.sql("SELECT COUNT(f64_edge), SUM(f64_edge), MIN(f32_edge), MAX(f32_edge) FROM floats WHERE id >= 100 AND id < 1000").to_arrow().to_pydict()
    slice64 = [x for x in f64_list[100:1000] if x is not None]
    slice32 = [x for x in f32_list[100:1000] if x is not None]
    assert list(r_agg.values())[0] == [len(slice64)]
    assert math.isclose(list(r_agg.values())[1][0], sum(slice64), rel_tol=1e-9)
    assert math.isclose(list(r_agg.values())[2][0], min(slice32), rel_tol=1e-6)
    assert math.isclose(list(r_agg.values())[3][0], max(slice32), rel_tol=1e-6)

    # 5. Eval fallback check (force runtime_eval via high jit_threshold)
    con_eval = warpdb.connect(db_dir=db_dir, cache_dir=cache_dir)
    con_eval.sql("SET jit_threshold = 100000000")
    r_ev = con_eval.sql("SELECT id, f64_edge FROM floats WHERE id = 7").to_arrow().to_pydict()
    assert r_ev["id"] == [7]
    assert struct.pack("<d", r_ev["f64_edge"][0]) == struct.pack("<d", 19.99)
    con_eval.close()

    # 6. v4 WAL INSERT + DELETE + VACUUM round-trip on ALP_F64/ALP_F32 table
    con.sql("INSERT INTO floats VALUES (99999, 42.25, -3.5, 0.05)")
    con.sql("DELETE FROM floats WHERE id = 7")
    r_dml = con.sql("SELECT id, f64_edge FROM floats WHERE id IN (7, 99999) ORDER BY id").to_arrow().to_pydict()
    assert r_dml["id"] == [99999]
    assert r_dml["f64_edge"] == [42.25]
    con.sql("VACUUM floats")
    r_vac = con.sql("SELECT COUNT(*), MAX(id) FROM floats").to_arrow().to_pydict()
    assert list(r_vac.values())[0] == [n]
    assert list(r_vac.values())[1] == [99999]
    con.close()


def test_track_b_str_fsst_random_access_compressed_predicates_and_v4_dml(tmp_path: Path) -> None:
    db_dir = tmp_path / "db"
    cache_dir = tmp_path / "cache"
    db_dir.mkdir()
    n = 16_384

    words_a = ["furious", "special", "regular", "express", "pending", "unusual", "careful", "silent"]
    words_b = ["packages", "requests", "accounts", "deposits", "foxes", "instructions", "pinto", "beans"]
    comments: list[str | None] = []
    long_docs: list[str | None] = []
    keys: list[str] = []

    for i in range(n):
        wa = words_a[i % len(words_a)]
        wb = words_b[(i // 3) % len(words_b)]
        keys.append(f"tenant/region-{(i % 20):02d}/entity-{i:06d}/record")
        if i == 0:
            comments.append("")
        elif i == 1:
            comments.append("short")
        elif i == 2:
            comments.append("café 東京 résumé naïve — special requests")
        elif i == 3:
            comments.append(None)
        elif i == 4:
            comments.append("exact_target_value_for_compressed_eq_check")
        elif i == 5:
            comments.append("PREFIX_MATCH_special_and_requests_tail")
        else:
            comments.append(f"the {wa} sly foxes wake around the {wb} number {i % 997}")

        # Include >400-byte strings in long_docs to exercise the uint32_t RG offset mode!
        if i % 500 == 0:
            long_docs.append(("https://api.example.com/v2/accounts/orders/events/" + f"row={i}&payload=") * 12)
        elif i == 17:
            long_docs.append(None)
        else:
            long_docs.append(f"https://api.example.com/v2/items/{wa}/{wb}/{i}")

    tbl = pa.table({
        "id": pa.array(np.arange(n, dtype=np.int32)),
        "k": pa.array(keys, type=pa.string()),
        "comment": pa.array(comments, type=pa.string()),
        "doc": pa.array(long_docs, type=pa.string()),
    })
    write_arrow_table(tbl, db_dir / "docs", "docs", row_group_size=4096)

    encs = _meta_encodings(db_dir / "docs")
    assert encs["k"] == "STR_FSST", f"Expected STR_FSST on k, got {encs}"
    assert encs["comment"] == "STR_FSST", f"Expected STR_FSST on comment, got {encs}"
    assert encs["doc"] == "STR_FSST", f"Expected STR_FSST on doc, got {encs}"

    # 1. Bit-exact Arrow storage round-trip (both uint8_t compact RG mode and uint32_t long RG mode)
    rt = open_table(db_dir / "docs").to_arrow()
    assert rt.column("k").to_pylist() == keys
    assert rt.column("comment").to_pylist() == comments
    assert rt.column("doc").to_pylist() == long_docs

    # Probe table for random-access join + Top-K test
    probe_ids = np.array([0, 1, 2, 3, 4, 5, 500, 1000, 12345, 16383], dtype=np.int32)
    write_arrow_table(pa.table({"pid": pa.array(probe_ids)}), db_dir / "probe", "probe", row_group_size=4096)

    con = warpdb.connect(db_dir=db_dir, backend="warpcc-jit", cache_dir=cache_dir)

    # 2. Compressed-domain equality (= and !=) with auto-parameterization cache hits
    r_eq1 = con.sql("SELECT id FROM docs WHERE comment = 'exact_target_value_for_compressed_eq_check'")
    r_eq2 = con.sql("SELECT id FROM docs WHERE comment = ''")
    r_eq3 = con.sql("SELECT id FROM docs WHERE comment = 'café 東京 résumé naïve — special requests'")
    r_eq4 = con.sql("SELECT id FROM docs WHERE comment = 'definitely_not_in_table'")
    assert r_eq2.stats.cache_hit and r_eq3.stats.cache_hit and r_eq4.stats.cache_hit
    assert r_eq1.to_arrow().to_pydict()["id"] == [4]
    assert r_eq2.to_arrow().to_pydict()["id"] == [0]
    assert r_eq3.to_arrow().to_pydict()["id"] == [2]
    assert r_eq4.to_arrow().to_pydict()["id"] == []

    # Literal equality with auto_parameterize = off (exercises fsst_eq_bytes literal path!)
    con.sql("SET auto_parameterize = off")
    r_lit_eq = con.sql("SELECT id FROM docs WHERE comment = 'exact_target_value_for_compressed_eq_check'").to_arrow().to_pydict()
    assert r_lit_eq["id"] == [4]
    r_lit_neq = con.sql("SELECT COUNT(*) FROM docs WHERE comment != 'exact_target_value_for_compressed_eq_check'").to_arrow().to_pydict()
    # Row 3 is NULL so excluded by !=
    assert list(r_lit_neq.values())[0] == [n - 2]
    con.sql("SET auto_parameterize = on")

    # 3. Prefix LIKE, single-contains LIKE, 2-segment LIKE/NOT LIKE, ILIKE, single-char '_' LIKE
    r_pfx = con.sql("SELECT id FROM docs WHERE comment LIKE 'PREFIX_MATCH%' ORDER BY id").to_arrow().to_pydict()
    assert r_pfx["id"] == [5]

    r_c1 = con.sql("SELECT COUNT(*) FROM docs WHERE comment LIKE '%café%'").to_arrow().to_pydict()
    assert list(r_c1.values())[0] == [1]

    exp_sr = sum(1 for c in comments if c is not None and "special" in c and "requests" in c and c.index("special") + 7 <= c.rfind("requests"))
    r_c2 = con.sql("SELECT COUNT(*) FROM docs WHERE comment LIKE '%special%requests%'").to_arrow().to_pydict()
    assert list(r_c2.values())[0] == [exp_sr]

    exp_not_sr = sum(1 for c in comments if c is not None and not ("special" in c and "requests" in c and c.index("special") + 7 <= c.rfind("requests")))
    r_nc2 = con.sql("SELECT COUNT(*) FROM docs WHERE comment NOT LIKE '%special%requests%'").to_arrow().to_pydict()
    assert list(r_nc2.values())[0] == [exp_not_sr]

    r_ilike = con.sql("SELECT id FROM docs WHERE comment ILIKE '%prefix_match%'").to_arrow().to_pydict()
    assert r_ilike["id"] == [5]

    r_us = con.sql("SELECT id FROM docs WHERE comment LIKE 'sh_rt'").to_arrow().to_pydict()
    assert r_us["id"] == [1]

    # 4. Random-access join lookup + Top-K output across both compact and long STR_FSST columns
    r_join = con.sql(
        "SELECT p.pid, d.comment, d.doc FROM probe p JOIN docs d ON p.pid = d.id ORDER BY p.pid"
    ).to_arrow().to_pydict()
    assert r_join["pid"] == sorted(probe_ids.tolist())
    assert r_join["comment"] == [comments[i] for i in sorted(probe_ids.tolist())]
    assert r_join["doc"] == [long_docs[i] for i in sorted(probe_ids.tolist())]

    # 5. Multi-stage CTE reading STR_FSST
    r_cte = con.sql(
        "WITH f AS (SELECT id, comment FROM docs WHERE comment LIKE 'PREFIX_MATCH%' OR id = 4) "
        "SELECT id, comment FROM f ORDER BY id"
    ).to_arrow().to_pydict()
    assert r_cte["id"] == [4, 5]
    assert r_cte["comment"] == [comments[4], comments[5]]

    # 6. Eval fallback on STR_FSST (force runtime_eval via high jit_threshold)
    con_eval = warpdb.connect(db_dir=db_dir, cache_dir=cache_dir)
    con_eval.sql("SET jit_threshold = 100000000")
    r_ev = con_eval.sql("SELECT id, comment FROM docs WHERE id IN (2, 4) ORDER BY id").to_arrow().to_pydict()
    assert r_ev["id"] == [2, 4]
    assert r_ev["comment"] == [comments[2], comments[4]]
    con_eval.close()

    # 7. v4 WAL INSERT + PK DELETE on STR_FSST column (FastKeyReader) + VACUUM
    con.sql("INSERT INTO docs VALUES (99999, 'tenant/new/key', 'brand new comment', 'https://api.example.com/new')")
    con.sql(f"DELETE FROM docs WHERE k = '{keys[42]}'")
    r_del = con.sql("SELECT COUNT(*) FROM docs WHERE id = 42").to_arrow().to_pydict()
    assert list(r_del.values())[0] == [0]
    r_ins = con.sql("SELECT comment FROM docs WHERE k = 'tenant/new/key'").to_arrow().to_pydict()
    assert r_ins["comment"] == ["brand new comment"]
    con.sql("VACUUM docs")
    r_vac = con.sql("SELECT COUNT(*) FROM docs").to_arrow().to_pydict()
    assert list(r_vac.values())[0] == [n]
    con.close()


def test_track_a_group_by_case_equivalence(tmp_path: Path) -> None:
    db_dir = tmp_path / "db"
    cache_dir = tmp_path / "cache"
    db_dir.mkdir()

    # Test both tiny eval (8 rows) and compiled warpcc-jit (16,384 rows)
    n_big = 16_384
    depts_big = ["eng" if (i % 3 == 0) else ("ops" if (i % 3 == 1) else "fin") for i in range(n_big)]
    amts_big = [float(100 + (i % 5) * 50) for i in range(n_big)]
    write_arrow_table(
        pa.table({
            "id": pa.array(np.arange(n_big, dtype=np.int32)),
            "dept": pa.array(depts_big, type=pa.string()),
            "amt": pa.array(amts_big, type=pa.float64()),
        }),
        db_dir / "sales_big",
        "sales_big",
        row_group_size=4096,
    )

    con = warpdb.connect(db_dir=db_dir, backend="warpcc-jit", cache_dir=cache_dir)
    con.sql("CREATE TABLE sales_small (id INT, dept VARCHAR, amt DOUBLE)")
    con.sql(
        "INSERT INTO sales_small VALUES "
        "(1,'eng',100.0),(2,'eng',150.0),(3,'eng',200.0),(4,'eng',200.0),"
        "(5,'ops',125.0),(6,'ops',250.0),(7,'ops',250.0),(8,'ops',250.0)"
    )

    queries = [
        (
            "SELECT CASE WHEN (dept = 'eng') THEN 1 WHEN (dept = 'ops') THEN 2 ELSE 0 END AS d, "
            "COUNT(*), SUM(amt) "
            "FROM sales_small "
            "GROUP BY CASE WHEN (dept = 'eng') THEN 1 WHEN (dept = 'ops') THEN 2 ELSE 0 END "
            "ORDER BY 1"
        ),
        (
            "SELECT CASE dept WHEN 'eng' THEN 1 WHEN 'ops' THEN 2 ELSE 0 END AS d, "
            "COUNT(*), SUM(amt) "
            "FROM sales_small "
            "GROUP BY CASE dept WHEN 'eng' THEN 1 WHEN 'ops' THEN 2 ELSE 0 END "
            "ORDER BY 1"
        ),
        (
            "SELECT CASE WHEN amt >= 200.0 THEN 'high' ELSE 'low' END AS bucket, "
            "COUNT(*), SUM(amt) "
            "FROM sales_big "
            "GROUP BY CASE WHEN amt >= 200.0 THEN 'high' ELSE 'low' END "
            "ORDER BY 1"
        ),
        (
            "SELECT CASE WHEN (dept = 'eng') THEN 1 WHEN (dept = 'ops') THEN 2 ELSE 0 END AS d, "
            "COUNT(*), SUM(amt) "
            "FROM sales_big "
            "GROUP BY CASE WHEN (dept = 'eng') THEN 1 WHEN (dept = 'ops') THEN 2 ELSE 0 END "
            "ORDER BY 1"
        ),
    ]

    for q in queries:
        con.sql("SET auto_parameterize = on")
        got_on = con.sql(q).fetchall()
        con.sql("SET auto_parameterize = off")
        got_off = con.sql(q).fetchall()
        assert got_on == got_off, f"auto_param mismatch on {q}: ON={got_on} vs OFF={got_off}"

    # Verify SUM(CASE WHEN ...) inside aggregate arguments STILL auto-parameterizes
    con.sql("SET auto_parameterize = on")
    r1 = con.sql("SELECT SUM(CASE WHEN dept = 'eng' THEN amt ELSE 0.0 END) FROM sales_big")
    r2 = con.sql("SELECT SUM(CASE WHEN dept = 'ops' THEN amt ELSE 0.0 END) FROM sales_big")
    assert r2.stats.cache_hit, "Expected SUM(CASE WHEN ...) to share compiled WJIT cache entry"
    assert math.isclose(r1.fetchall()[0][0], sum(a for d, a in zip(depts_big, amts_big) if d == "eng"), rel_tol=1e-9)
    assert math.isclose(r2.fetchall()[0][0], sum(a for d, a in zip(depts_big, amts_big) if d == "ops"), rel_tol=1e-9)
    con.close()
