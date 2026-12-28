# Copyright (c) 2026 Charles Scott Bradley
# Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""Wave 2 comprehensive red-team regression tests (v4 WAL/MVCC/locking/schema + parser/planner/codegen/eval)."""

from __future__ import annotations

import math
import os
import struct
from decimal import Decimal
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa
import pytest

import warpdb


def test_wave2_wal_torn_tail_recovery_preserves_subsequent_commits(tmp_path: Path) -> None:
    """WDB-P0-21: Torn tail in wal.bin must be truncated before appending new commits."""
    db = tmp_path / "db_wal"
    con = warpdb.connect(db)
    con.sql("CREATE TABLE t (id BIGINT, v VARCHAR)")
    con.sql("INSERT INTO t VALUES (1, 'one'), (2, 'two')")
    wal_path = db / "t" / "wal.bin"
    assert wal_path.exists()
    # Append simulated crash torn-tail bytes
    with wal_path.open("ab") as f:
        f.write(b"\x57\x41\x4c\x01\xff\x00\x00\x00BROKEN")
    con.close()

    con2 = warpdb.connect(db)
    assert con2.sql("SELECT id, v FROM t ORDER BY id").fetchall() == [(1, "one"), (2, "two")]
    con2.sql("INSERT INTO t VALUES (3, 'three'), (4, 'four')")
    assert con2.sql("SELECT id, v FROM t ORDER BY id").fetchall() == [
        (1, "one"),
        (2, "two"),
        (3, "three"),
        (4, "four"),
    ]
    con2.sql("CHECKPOINT")
    con2.close()

    con3 = warpdb.connect(db)
    assert con3.sql("SELECT id, v FROM t ORDER BY id").fetchall() == [
        (1, "one"),
        (2, "two"),
        (3, "three"),
        (4, "four"),
    ]
    con3.close()


def test_wave2_tx_lock_blocks_autocommit_and_vacuum_during_open_tx(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """WDB-P0-22 & WDB-P0-25: Autocommit DML & VACUUM must acquire .tx.lock and never corrupt an active TX rollback."""
    monkeypatch.setenv("WARPDB_LOCK_TIMEOUT_MS", "350")
    db = tmp_path / "db_lock"
    s1 = warpdb.connect(db)
    s1.sql("CREATE TABLE t (id BIGINT, v BIGINT)")
    s1.sql("INSERT INTO t VALUES (1, 10), (2, 20)")
    s1.sql("CHECKPOINT")

    s2 = warpdb.connect(db)
    s1.sql("BEGIN")
    s1.sql("INSERT INTO t VALUES (3, 30)")

    # Autocommit writer & VACUUM on s2 must contend on .tx.lock and time out cleanly (not silently corrupt s1 rollback)
    with pytest.raises(RuntimeError, match="Lock timeout|deadlock|lock"):
        s2.sql("INSERT INTO t VALUES (99, 999)")
    with pytest.raises(RuntimeError, match="Lock timeout|deadlock|lock"):
        s2.sql("VACUUM t")

    s1.sql("ROLLBACK")
    assert s1.sql("SELECT id, v FROM t ORDER BY id").fetchall() == [(1, 10), (2, 20)]
    # Once rolled back, s2 succeeds cleanly
    s2.sql("INSERT INTO t VALUES (99, 999)")
    assert s2.sql("SELECT id, v FROM t ORDER BY id").fetchall() == [(1, 10), (2, 20), (99, 999)]
    s1.close()
    s2.close()


def test_wave2_alter_rename_table_persists_across_restart(tmp_path: Path) -> None:
    """WDB-P0-23: ALTER TABLE a RENAME TO b must update manifest.json and stay canonical on restart."""
    db = tmp_path / "db_ren"
    con = warpdb.connect(db)
    con.sql("CREATE TABLE a (id BIGINT, v VARCHAR)")
    con.sql("INSERT INTO a VALUES (1, 'from_a')")
    con.sql("ALTER TABLE a RENAME TO b")
    con.sql("CREATE TABLE a (id BIGINT, v VARCHAR)")
    con.sql("INSERT INTO a VALUES (2, 'new_a')")
    con.close()

    con2 = warpdb.connect(db)
    assert con2.sql("SELECT id, v FROM b").fetchall() == [(1, "from_a")]
    assert con2.sql("SELECT id, v FROM a").fetchall() == [(2, "new_a")]
    con2.close()


def test_wave2_schema_evolution_col_id_and_not_null(tmp_path: Path) -> None:
    """WDB-P0-24: Multi-rename preserves values, DROP+ADD never resurrects old values, NOT NULL enforced."""
    db = tmp_path / "db_schema"
    con = warpdb.connect(db)
    con.sql("CREATE TABLE s (id BIGINT, a VARCHAR)")
    con.sql("INSERT INTO s VALUES (1, 'seg1_val')")
    con.sql("CHECKPOINT")
    con.sql("ALTER TABLE s RENAME COLUMN a TO b")
    con.sql("INSERT INTO s VALUES (2, 'seg2_val')")
    con.sql("CHECKPOINT")
    con.sql("ALTER TABLE s RENAME COLUMN b TO c")
    con.sql("INSERT INTO s VALUES (3, 'seg3_val')")
    assert con.sql("SELECT id, c FROM s ORDER BY id").fetchall() == [
        (1, "seg1_val"),
        (2, "seg2_val"),
        (3, "seg3_val"),
    ]

    # DROP + ADD same column name must NOT resurrect dropped values
    con.sql("CREATE TABLE sec (id BIGINT, secret VARCHAR)")
    con.sql("INSERT INTO sec VALUES (1, 'top_secret_old')")
    con.sql("CHECKPOINT")
    con.sql("ALTER TABLE sec DROP COLUMN secret")
    con.sql("ALTER TABLE sec ADD COLUMN secret VARCHAR")
    assert con.sql("SELECT id, secret FROM sec").fetchall() == [(1, None)]

    # ADD COLUMN ... NOT NULL without non-null DEFAULT on non-empty table must fail
    with pytest.raises(RuntimeError, match="NOT NULL"):
        con.sql("ALTER TABLE sec ADD COLUMN req BIGINT NOT NULL")
    # With non-null DEFAULT succeeds cleanly
    con.sql("ALTER TABLE sec ADD COLUMN req BIGINT NOT NULL DEFAULT 7")
    assert con.sql("SELECT id, req FROM sec").fetchall() == [(1, 7)]
    con.close()


def test_wave2_scaled_f64_bit_exactness_and_tombstones_eval_and_exists(tmp_path: Path) -> None:
    """WDB-P0-28, WDB-P0-9, WDB-P0-10: Bit-exact f64 storage, eval 64-bit tombstone bitmap, EXISTS build tombstones."""
    db = tmp_path / "db_tomb"
    con = warpdb.connect(db)

    # Bit-exact f64 roundtrip
    con.sql("CREATE TABLE fp (id BIGINT, v DOUBLE)")
    con.sql("INSERT INTO fp VALUES (1, 1.0000000000005), (2, 2.0000000000005)")
    con.sql("CHECKPOINT")
    got_fp = con.sql("SELECT id, v FROM fp ORDER BY id").fetchall()
    assert got_fp == [(1, 1.0000000000005), (2, 2.0000000000005)]

    # eval 64-bit tombstone bitmap (5 rows, delete id=2 after checkpoint)
    con.sql("CREATE TABLE small (id BIGINT, v BIGINT)")
    con.sql("INSERT INTO small VALUES (1, 10), (2, 20), (3, 30), (4, 40), (5, 50)")
    con.sql("CHECKPOINT")
    con.sql("DELETE FROM small WHERE id = 2")
    for jt in (8192, 0):
        con.sql(f"SET jit_threshold = {jt}")
        assert con.sql("SELECT id, v FROM small ORDER BY id").fetchall() == [
            (1, 10),
            (3, 30),
            (4, 40),
            (5, 50),
        ]

    # EXISTS / NOT EXISTS build-side tombstones
    con.sql("CREATE TABLE fact (id BIGINT)")
    con.sql("CREATE TABLE dim (id BIGINT)")
    vals = ", ".join(f"({i})" for i in range(1, 101))
    con.sql(f"INSERT INTO fact VALUES {vals}")
    con.sql(f"INSERT INTO dim VALUES {vals}")
    con.sql("CHECKPOINT")
    con.sql("DELETE FROM dim WHERE id > 10")
    for jt in (8192, 0):
        con.sql(f"SET jit_threshold = {jt}")
        assert con.sql("SELECT COUNT(*) FROM fact f WHERE EXISTS (SELECT 1 FROM dim d WHERE d.id = f.id)").fetchone()[0] == 10
        assert con.sql("SELECT COUNT(*) FROM fact f WHERE NOT EXISTS (SELECT 1 FROM dim d WHERE d.id = f.id)").fetchone()[0] == 90
    con.close()


def test_wave2_dense_span_overflow_param_typing_and_nan_semantics(tmp_path: Path) -> None:
    """WDB-P0-12, WDB-P0-13, WDB-P0-14, WDB-P0-15: Extreme int64 keys, string $1 params, NaN total order & OR intervals."""
    con = warpdb.connect(tmp_path / "db_sem")

    # WDB-P0-12: extreme key span must not overflow signed span
    ext = pa.table({"k": pa.array([-9_000_000_000_000_000_000, 5_000_000_000_000_000_000], type=pa.int64()),
                    "v": pa.array([10, 20], type=pa.int64())})
    con.register("ext", ext)
    for jt in (8192, 0):
        con.sql(f"SET jit_threshold = {jt}")
        assert con.sql("SELECT k, SUM(v) FROM ext GROUP BY k ORDER BY k").fetchall() == [
            (-9_000_000_000_000_000_000, 10),
            (5_000_000_000_000_000_000, 20),
        ]
        assert con.sql("SELECT a.k, b.v FROM ext a JOIN ext b ON a.k = b.k ORDER BY a.k").fetchall() == [
            (-9_000_000_000_000_000_000, 10),
            (5_000_000_000_000_000_000, 20),
        ]

    # WDB-P0-13: bound string $1 param
    con.register("one", pa.table({"x": pa.array([1], type=pa.int64())}))
    for jt in (8192, 0):
        con.sql(f"SET jit_threshold = {jt}")
        assert con.sql("SELECT $1, $1 || '_tail', CONCAT($1, '_tail'), CAST($1 AS VARCHAR) FROM one", params={1: "hello"}).fetchone() == (
            "hello", "hello_tail", "hello_tail", "hello"
        )

    # WDB-P0-14 & WDB-P0-15: NaN grouping, MIN, ROW_NUMBER at >=256 rows, and OR interval coalescing
    neg_nan = struct.unpack("<d", struct.pack("<Q", 0xFFF8000000000001))[0]
    pos_nan = float("nan")
    vals = [1.0, 2.0, pos_nan, neg_nan, pos_nan] + [float(i) for i in range(3, 300)]
    con.register("nf", pa.table({"id": pa.array(range(len(vals)), type=pa.int64()), "f": pa.array(vals, type=pa.float64())}))
    for jt in (8192, 0):
        con.sql(f"SET jit_threshold = {jt}")
        # 3 NaNs must collapse into 1 group
        g = con.sql("SELECT f, COUNT(*) FROM nf WHERE id < 5 GROUP BY f").fetchall()
        nan_groups = [cnt for fv, cnt in g if math.isnan(fv)]
        assert nan_groups == [3], f"jt={jt}: {g}"
        # MIN(f) must be 1.0, never NaN
        mn = con.sql("SELECT MIN(f) FROM nf WHERE id < 5").fetchone()[0]
        assert mn == 1.0
        # WHERE f < 5.0 OR f >= 5.0 must exclude all 3 NaNs
        cnt_or = con.sql("SELECT COUNT(*) FROM nf WHERE id < 5 AND (f < 5.0 OR f >= 5.0)").fetchone()[0]
        assert cnt_or == 2
        # -NaN ROW_NUMBER() in >=256-row window must sort LAST (not rank 1!)
        rn = con.sql("SELECT rn FROM (SELECT id, ROW_NUMBER() OVER (ORDER BY f ASC) AS rn FROM nf) t WHERE id = 3").fetchone()[0]
        assert rn >= 299, f"jt={jt}: -NaN sorted at rank {rn}"
    con.close()


def test_wave2_modulo_casts_decimal_dict_hex_and_nested_decimal(tmp_path: Path) -> None:
    """WDB-P0-16, WDB-P0-17, WDB-P0-18, WDB-P0-20: %, CAST/as_gs, IN, DEC(38,20), DICT @hex:, WarpNested DEC128."""
    con = warpdb.connect(tmp_path / "db_types")
    con.register("t", pa.table({
        "id": pa.array([1], type=pa.int64()),
        "big": pa.array([9007199254740993], type=pa.int64()),
        "flag": pa.array([True], type=pa.bool_()),
        "dstr": pa.array(["@hex:41424344"], type=pa.string()),
    }), string_mode="dict")

    for jt in (8192, 0):
        con.sql(f"SET jit_threshold = {jt}")
        assert abs(con.sql("SELECT 5.5 % 2.0 FROM t").fetchone()[0] - 1.5) < 1e-12
        assert con.sql("SELECT CAST(5.50 AS DECIMAL(10,2)) % CAST(2.00 AS DECIMAL(10,2)) FROM t").fetchone()[0] == Decimal("1.50")
        assert con.sql("SELECT CAST(big AS VARCHAR), CAST(flag AS VARCHAR) FROM t").fetchone() == ("9007199254740993", "true")
        assert con.sql("SELECT 1.2 IN (1.25) FROM t").fetchone()[0] is False
        dec_mul = con.sql("SELECT CAST(1.0 AS DECIMAL(38,20)) * CAST(1.0 AS DECIMAL(38,20)) FROM t").fetchone()[0]
        assert dec_mul == Decimal("1")
        assert con.sql("SELECT UPPER(dstr) FROM t").fetchone()[0] == "@HEX:41424344"
        nested_s = con.sql("SELECT CAST(LIST_VALUE(CAST(12345678901234567890.12 AS DECIMAL(38,2))) AS VARCHAR) FROM t").fetchone()[0]
        assert "12345678901234567890.12" in nested_s, f"jt={jt}: {nested_s}"
    con.close()


def test_wave2_parser_window_range_distinct_aggs_setops_and_cte_rewrites(tmp_path: Path) -> None:
    """WDB-P0-6, WDB-P0-7, WDB-P0-19, WDB-P1-7, WDB-P1-9: INT64_MIN, PERCENTILE DESC, RANGE, INTERSECT, QUALIFY/ROLLUP CTE, nested UNION."""
    dcon = duckdb.connect(":memory:")
    con = warpdb.connect(tmp_path / "db_sql")

    # INT64_MIN & INTERSECT precedence
    assert con.sql("SELECT -9223372036854775808").fetchone()[0] == -9223372036854775808
    assert sorted(con.sql("SELECT 1 UNION SELECT 2 INTERSECT SELECT 2").fetchall()) == [(1,), (2,)]

    # DepthGuard on parse_not & parse_type_name
    with pytest.raises(RuntimeError, match="depth|nested|nesting"):
        con.sql("SELECT " + ("NOT " * 400) + "TRUE")
    with pytest.raises(RuntimeError, match="depth|nested|nesting"):
        con.sql("SELECT CAST(NULL AS " + ("LIST<" * 300) + "INT" + (">" * 300) + ")")

    # PERCENTILE_CONT DESC, RANGE peer framing, STRING_AGG(DISTINCT), FILTER short-circuit
    tbl = pa.table({
        "g": pa.array([1, 1, 1, 1, 2, 2], type=pa.int64()),
        "x": pa.array([10.0, 20.0, 30.0, 40.0, 10.0, 10.0], type=pa.float64()),
        "s": pa.array(["a", "a", "b", "b", "x", "x"], type=pa.string()),
        "ok": pa.array([1, 1, 0, 1, 1, 1], type=pa.int64()),
        "pat": pa.array(["^a$", "^a$", "[invalid", "^b$", "^x$", "^x$"], type=pa.string()),
    })
    dcon.register("w", tbl)
    con.register("w", tbl)

    for q in (
        "SELECT PERCENTILE_CONT(0.25) WITHIN GROUP (ORDER BY x DESC) FROM w WHERE g = 1",
        "SELECT x, SUM(x) OVER (ORDER BY x RANGE BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) FROM w ORDER BY x",
        "SELECT g, SUM(DISTINCT x), COUNT(DISTINCT s) FROM w GROUP BY g ORDER BY g",
        "WITH c AS (SELECT g, x, ROW_NUMBER() OVER (PARTITION BY g ORDER BY x) AS rn FROM w QUALIFY rn = 1) SELECT g, x FROM c ORDER BY g",
        "WITH r AS (SELECT g, SUM(x) AS sx FROM w GROUP BY ROLLUP(g)) SELECT g, sx FROM r ORDER BY g NULLS LAST",
    ):
        exp = dcon.execute(q).fetchall()
        for jt in (8192, 0):
            con.sql(f"SET jit_threshold = {jt}")
            got = con.sql(q).fetchall()
            assert got == exp, f"Mismatch jt={jt} on {q}: got={got} exp={exp}"

    # WDB-P0-19: STRING_AGG(DISTINCT s, ',') deduplicates
    for jt in (8192, 0):
        con.sql(f"SET jit_threshold = {jt}")
        got_sa = con.sql("SELECT g, STRING_AGG(DISTINCT s, ',') FROM w GROUP BY g ORDER BY g").fetchall()
        assert got_sa[0][0] == 1 and sorted(got_sa[0][1].split(",")) == ["a", "b"]
        assert got_sa[1] == (2, "x")

    # WDB-P1-9: FILTER (WHERE ok = 1) must short-circuit arg evaluation (invalid regex on ok=0 row must not fire!)
    for jt in (8192, 0):
        con.sql(f"SET jit_threshold = {jt}")
        got_f = con.sql("SELECT COUNT(CASE WHEN REGEXP_MATCHES(s, pat) THEN 1 END) FILTER (WHERE ok = 1) FROM w").fetchone()[0]
        assert got_f == 5, f"jt={jt}: got={got_f}"

    # WDB-P0-6: Nested LIST / STRUCT / MAP UNION & EXCEPT
    for nq in (
        "SELECT LIST_VALUE(1, 2) AS a UNION ALL SELECT LIST_VALUE(3, 4)",
        "SELECT {'k': 1, 'v': 'x'} AS s UNION ALL SELECT {'k': 2, 'v': 'y'}",
    ):
        assert con.sql(nq).fetchall() == dcon.execute(nq).fetchall()

    # WDB-P0-1: --serve worker @hex: string param >12B intact alongside string arena allocations
    from conftest import fallback_backend, has_warpcc
    sub_be = "warpcc" if has_warpcc() else fallback_backend()
    con.register("bigs", pa.table({"id": pa.array(range(10000), type=pa.int64()),
                                   "s": pa.array([f"ROW_{i:05d}_ABCDEFGHIJKLM" for i in range(10000)])}))
    long_p = "PREFIX_EXCEEDS_TWELVE_BYTES_0123456789"
    for _ in range(3):
        got_p = con.sql(
            "SELECT MIN(LOWER(s)), MIN($1) FROM bigs WHERE id < 5",
            backend=sub_be,
            params={1: long_p},
        ).fetchone()
        assert got_p[1] == long_p
    con.close()
    dcon.close()
