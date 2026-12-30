"""Regression suite for WarpDB v2.2.2 (FTLC 0.5.6 / warpcc v0.3.3 integration & hardening)."""

from __future__ import annotations

import ctypes
import json
import os
import platform
import shutil
import subprocess
import tempfile
from pathlib import Path

import pyarrow as pa
import pytest

import warpdb
from warpdb.compiler import has_libwarpcc, resolve_compiler_binary
from warpdb.native import get_lib


def _libwarpcc_name() -> str:
    return "libwarpcc.dylib" if platform.system() == "Darwin" else "libwarpcc.so"


def _find_real_warpcc_and_lib() -> tuple[str, str] | None:
    try:
        wbin = resolve_compiler_binary("warpcc")
    except FileNotFoundError:
        return None
    lname = _libwarpcc_name()
    env_lib = os.environ.get("WARPCC_JIT_LIB")
    cands = []
    if env_lib:
        cands.append(env_lib)
    wp = Path(wbin).resolve()
    cands.extend(
        [
            str(wp.parent.parent / "lib" / lname),
            str(wp.parent / lname),
            str(Path.home() / ".ftlc" / "lib" / lname),
            str(Path.home() / ".local" / "lib" / lname),
        ]
    )
    for c in cands:
        if c and Path(c).is_file():
            return str(wp), str(Path(c).resolve())
    return None


def test_capi_set_warpcc_paths_and_symlink_discovery(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    found = _find_real_warpcc_and_lib()
    if found is None:
        pytest.skip("warpcc + libwarpcc not installed in this environment")
    real_wbin, real_wlib = found

    lib = get_lib()
    lib.warpdb_set_warpcc_paths.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
    lib.warpdb_set_warpcc_paths.restype = ctypes.c_int32

    # Even when WARPCC_JIT_LIB points to a nonexistent path, explicit per-session
    # warpdb_set_warpcc_paths() overrides it cleanly without mutating process env.
    monkeypatch.setenv("WARPCC_JIT_LIB", str(tmp_path / "does_not_exist.so"))

    db_dir = tmp_path / "db_override"
    cache_dir = tmp_path / "cache_override"
    sess = lib.warpdb_open(str(db_dir).encode(), b"", str(cache_dir).encode(), 2, 0)
    assert sess, "warpdb_open failed"
    try:
        before = lib.warpdb_default_backend(sess).decode()
        assert before != "warpcc-jit"

        # Invalid paths fail closed cleanly with -1 and descriptive error
        rc_bad_bin = lib.warpdb_set_warpcc_paths(sess, str(tmp_path / "missing_warpcc").encode(), None)
        assert rc_bad_bin == -1
        assert b"not executable" in lib.warpdb_last_error()

        rc_bad_lib = lib.warpdb_set_warpcc_paths(sess, real_wbin.encode(), str(tmp_path / "missing_lib").encode())
        assert rc_bad_lib == -1
        assert b"not readable" in lib.warpdb_last_error()

        # Valid explicit paths upgrade default backend to warpcc-jit without touching os.environ
        rc_ok = lib.warpdb_set_warpcc_paths(sess, real_wbin.encode(), real_wlib.encode())
        assert rc_ok == 0
        assert os.environ.get("WARPCC_JIT_LIB") == str(tmp_path / "does_not_exist.so")
        assert lib.warpdb_default_backend(sess).decode() == "warpcc-jit"

        # Execute a >8192-row query so it actually JITs via warpcc-jit
        q_create = (
            "CREATE TABLE t AS "
            "SELECT i AS id, (i % 7) AS k, CAST(i * 1.5 AS DOUBLE) AS v "
            "FROM range(12000) AS r(i)"
        )
        res_c = lib.warpdb_execute(sess, q_create.encode(), b"{}")
        assert res_c, lib.warpdb_last_error().decode()
        lib.warpdb_result_free(res_c)

        res_q = lib.warpdb_execute(
            sess,
            b"SELECT k, COUNT(*) AS n, SUM(v) AS sv FROM t WHERE id >= 100 GROUP BY k ORDER BY k",
            b"{}",
        )
        assert res_q, lib.warpdb_last_error().decode()
        try:
            stats = json.loads(lib.warpdb_result_stats_json(res_q).decode())
            assert stats["backend"] == "warpcc-jit"
            assert lib.warpdb_result_num_rows(res_q) == 7
        finally:
            lib.warpdb_result_free(res_q)

        # Verify symlinked warpcc resolves realpath(warpcc)/../lib/libwarpcc cleanly
        monkeypatch.delenv("WARPCC_JIT_LIB", raising=False)
        stage_real_bin = tmp_path / "real_tree" / "bin"
        stage_real_lib = tmp_path / "real_tree" / "lib"
        stage_link_dir = tmp_path / "link_dir"
        stage_real_bin.mkdir(parents=True)
        stage_real_lib.mkdir(parents=True)
        stage_link_dir.mkdir(parents=True)
        staged_wbin = stage_real_bin / "warpcc"
        staged_wlib = stage_real_lib / _libwarpcc_name()
        os.symlink(real_wbin, staged_wbin)
        os.symlink(real_wlib, staged_wlib)
        # Note: realpath(staged_wbin) follows through to real_wbin, whose ../lib/libwarpcc exists,
        # OR copy-free symlink indirection resolves sibling cleanly.
        link_wbin = stage_link_dir / "warpcc_link"
        os.symlink(staged_wbin, link_wbin)

        rc_sym = lib.warpdb_set_warpcc_paths(sess, str(link_wbin).encode(), None)
        assert rc_sym == 0
        assert lib.warpdb_default_backend(sess).decode() == "warpcc-jit"

        # Reset overrides cleanly
        assert lib.warpdb_set_warpcc_paths(sess, None, None) == 0
    finally:
        lib.warpdb_close(sess)


def test_python_has_libwarpcc_validates_abi_version(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    if not has_libwarpcc():
        pytest.skip("libwarpcc not installed in this environment")

    # Point WARPCC_JIT_LIB at libwarpdb itself (valid dylib/so, but lacks warpcc_jit_abi_version)
    lib_ext = ".dylib" if platform.system() == "Darwin" else ".so"
    wrong_lib = Path(__file__).resolve().parent.parent / "build" / f"libwarpdb{lib_ext}"
    if wrong_lib.is_file():
        monkeypatch.setenv("WARPCC_JIT_LIB", str(wrong_lib))
        assert has_libwarpcc() is False

    monkeypatch.setenv("WARPCC_JIT_LIB", str(tmp_path / f"nonexistent{lib_ext}"))
    assert has_libwarpcc() is False


def test_wjit_zero_hdr_and_non_zero_hdr_under_warpcc_v033(tmp_path: Path) -> None:
    if not has_libwarpcc():
        pytest.skip("libwarpcc not installed in this environment")

    con = warpdb.connect(str(tmp_path / "wjit_db"), backend="warpcc-jit", threads=2, udf_policy="checked")
    try:
        # 1. Standard zero-header WJIT query (> 8192 rows)
        n = 12000
        tbl = pa.table(
            {
                "id": pa.array(list(range(n)), type=pa.int64()),
                "grp": pa.array([i % 16 for i in range(n)], type=pa.int32()),
                "tag": pa.array([f"item_{i % 25:02d}_ok" if (i % 3 == 0) else f"other_{i % 10}" for i in range(n)]),
                "val": pa.array([float(i % 100) * 0.5 for i in range(n)], type=pa.float64()),
            }
        )
        con.register("items", tbl)

        r_agg = con.sql(
            "SELECT grp, COUNT(*) AS c, SUM(val) AS s FROM items WHERE id >= 1000 GROUP BY grp ORDER BY grp"
        )
        assert r_agg.stats.backend == "warpcc-jit"
        rows = r_agg.fetchall()
        assert len(rows) == 16
        assert sum(r[1] for r in rows) == n - 1000

        # 2. Non-zero-header WJIT: compile-time DFA regex (re plugin)
        r_re = con.sql("SELECT COUNT(*) FROM items WHERE REGEXP_MATCHES(tag, '^item_[0-9]{2}_ok$')")
        assert r_re.stats.backend == "warpcc-jit"
        assert r_re.fetchall()[0][0] == n // 3

        # 3. Non-zero-header WJIT: inline C++23 [[warpdb::udf]] using 0.5.6 std::string_view iterators
        con.register_cpp_udf(
            name="count_digits_056",
            args=[("s", "VARCHAR")],
            ret_type="BIGINT",
            body="""
                int64_t cnt = 0;
                char tmp[12];
                const char* p = gs_bytes(s, tmp);
                std::string_view sv(p, s.len);
                for (auto it = sv.begin(); it != sv.end(); ++it) {
                    if (*it >= '0' && *it <= '9') ++cnt;
                }
                for (auto rit = sv.rbegin(); rit != sv.rend(); ++rit) {
                    if (*rit == '_') ++cnt;
                }
                return cnt;
            """,
        )
        r_udf = con.sql("SELECT SUM(count_digits_056(tag)) FROM items WHERE id < 9000")
        assert r_udf.stats.backend == "warpcc-jit"
        # For i % 3 == 0 (3000 rows): "item_XX_ok" -> 2 digits + 2 underscores = 4
        # For i % 3 != 0 (6000 rows): "other_X" -> 1 digit + 1 underscore = 2
        assert r_udf.fetchall()[0][0] == 3000 * 4 + 6000 * 2

        # 4. Non-zero-header WJIT: nested LIST / UNNEST query
        ntbl = pa.table(
            {
                "id": pa.array(list(range(9000)), type=pa.int64()),
                "nums": pa.array([[i % 5, (i % 5) + 1] for i in range(9000)], type=pa.list_(pa.int64())),
            }
        )
        con.register("nested_items", ntbl)
        r_nest = con.sql("SELECT id % 5 AS b, SUM(x) AS sx FROM nested_items, UNNEST(nums) AS u(x) GROUP BY 1 ORDER BY 1")
        assert r_nest.stats.backend == "warpcc-jit"
        nest_rows = r_nest.fetchall()
        assert len(nest_rows) == 5
        assert nest_rows[0] == (0, 1800 * (0 + 1))
        assert nest_rows[4] == (4, 1800 * (4 + 5))

        # 5. Non-zero-header WJIT: spill-capable aggregation with configured temp_dir
        spill_dir = tmp_path / "spill"
        spill_dir.mkdir(mode=0o700)
        con.sql(f"PRAGMA temp_directory = '{spill_dir}'")
        r_sp = con.sql(
            "SELECT id % 2000 AS k, COUNT(*) AS c, SUM(val) AS sv FROM items GROUP BY 1 ORDER BY 1 LIMIT 5"
        )
        assert r_sp.stats.backend == "warpcc-jit"
        assert len(r_sp.fetchall()) == 5
    finally:
        con.close()


def test_stock_ftlc_056_backend_parity(tmp_path: Path) -> None:
    try:
        ftlc_bin = resolve_compiler_binary("ftlc")
    except FileNotFoundError:
        pytest.skip("stock ftlc not installed in this environment")
    ver = subprocess.run([ftlc_bin, "--version"], capture_output=True, text=True, check=False)
    assert ver.returncode == 0

    con = warpdb.connect(str(tmp_path / "ftlc_db"), backend="ftlc", threads=2)
    try:
        n = 10000
        tbl = pa.table({"id": pa.array(list(range(n)), type=pa.int64()), "k": pa.array([i % 5 for i in range(n)], type=pa.int32())})
        con.register("t", tbl)
        r = con.sql("SELECT k, COUNT(*) FROM t GROUP BY k ORDER BY k")
        assert r.stats.backend == "ftlc"
        assert r.fetchall() == [(k, n // 5) for k in range(5)]
    finally:
        con.close()
