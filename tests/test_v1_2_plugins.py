"""Track 1 (v1.2.0) tests: compile-time DFA regex (`re` plugin + static `std::regex` fallback),
`[[warpdb::udf]]` compile-time capability policy (`--udf-policy=checked`), and standalone
`warpdb_schema` (`__import(".../table.meta.json")` + `wsql`) verification.
"""

from __future__ import annotations

import os
import socket
import subprocess
import time
from pathlib import Path

import duckdb
import pyarrow as pa
import pytest

import warpdb
from conftest import fallback_backend, has_ftlc
from warpdb.compiler import CompileError, resolve_compiler_binary
from warpdb.native import native_cli_path


def _has_warpcc_plugins() -> bool:
    try:
        bin_p = resolve_compiler_binary("warpcc")
    except FileNotFoundError:
        return False
    r = subprocess.run([bin_p, "--plugins"], capture_output=True, text=True)
    return r.returncode == 0 and "re" in r.stdout and "warpdb" in r.stdout


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _wait_tcp(port: int, timeout: float = 5.0) -> None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.1):
                return
        except OSError:
            time.sleep(0.03)
    raise RuntimeError(f"pgwire server did not listen on port {port}")


@pytest.mark.skipif(not _has_warpcc_plugins(), reason="plugin-enabled warpcc required")
def test_compile_time_re_plugin_zero_std_regex_include_and_parity(tmp_path: Path) -> None:
    rows = [
        "2026-12-23 GET /api/v1/orders/1042 200 12ms",
        "2026-12-24 POST /api/v2/users/99 201 340ms",
        "2026-12-25 GET /healthz 200 1ms",
        "INVALID LINE no-digits-here",
        "2026-12-26 DELETE /api/v1/orders/887 404 9ms",
        "cost=42.50 usd and tax=3.25 usd",
        None,
    ]
    tbl = pa.table({"id": pa.array(list(range(len(rows))), type=pa.int32()), "msg": pa.array(rows, type=pa.string())})

    dcon = duckdb.connect()
    dcon.register("logs", tbl)

    with warpdb.connect(tmp_path / "db", backend="warpcc") as wcon:
        wcon.register("logs", tbl)

        # 1. Confirm generated C++ under warpcc omits `#include <regex>` and uses `re``...```
        q_match = "SELECT id, REGEXP_MATCHES(msg, '^2026-[0-9]{2}-[0-9]{2} (GET|POST) ') AS ok FROM logs ORDER BY id"
        cpp_src = wcon.generate_cpp(q_match, bake_table_paths=False)
        assert "#include <regex>" not in cpp_src, "warpcc should use compile-time re plugin without <regex>"
        assert "re``" in cpp_src

        # 2. Parity across REGEXP_MATCHES, ~, !~, REGEXP_COUNT, REGEXP_EXTRACT (g=0 and g=1), REGEXP_REPLACE (first & global)
        queries = [
            (
                q_match,
                "SELECT id, regexp_matches(msg, '^2026-[0-9]{2}-[0-9]{2} (GET|POST) ') AS ok FROM logs ORDER BY id",
            ),
            (
                "SELECT id FROM logs WHERE msg ~ '/api/v[0-9]+/orders/[0-9]+' ORDER BY id",
                "SELECT id FROM logs WHERE regexp_matches(msg, '/api/v[0-9]+/orders/[0-9]+') ORDER BY id",
            ),
            (
                "SELECT id FROM logs WHERE msg !~ '[0-9]+' ORDER BY id",
                "SELECT id FROM logs WHERE NOT regexp_matches(msg, '[0-9]+') ORDER BY id",
            ),
            (
                "SELECT id, REGEXP_COUNT(msg, '[0-9]+') AS n FROM logs ORDER BY id",
                "SELECT id, CAST(len(regexp_extract_all(msg, '[0-9]+')) AS BIGINT) AS n FROM logs ORDER BY id",
            ),
            (
                "SELECT id, REGEXP_EXTRACT(msg, '[0-9]+ms') AS lat FROM logs ORDER BY id",
                "SELECT id, regexp_extract(msg, '[0-9]+ms') AS lat FROM logs ORDER BY id",
            ),
            (
                "SELECT id, REGEXP_EXTRACT(msg, '(GET|POST|DELETE) ([^ ]+)', 2) AS path FROM logs ORDER BY id",
                "SELECT id, regexp_extract(msg, '(GET|POST|DELETE) ([^ ]+)', 2) AS path FROM logs ORDER BY id",
            ),
            (
                "SELECT id, REGEXP_REPLACE(msg, '[0-9]+', '#') AS r1 FROM logs ORDER BY id",
                "SELECT id, regexp_replace(msg, '[0-9]+', '#') AS r1 FROM logs ORDER BY id",
            ),
            (
                "SELECT id, REGEXP_REPLACE(msg, '[0-9]+', '#', 'g') AS rg FROM logs ORDER BY id",
                "SELECT id, regexp_replace(msg, '[0-9]+', '#', 'g') AS rg FROM logs ORDER BY id",
            ),
        ]
        for w_sql, d_sql in queries:
            got_w = wcon.sql(w_sql, backend="warpcc").fetchall()
            got_d = dcon.execute(d_sql).fetchall()
            assert got_w == got_d, f"Mismatch on {w_sql}: warpcc={got_w} vs duckdb={got_d}"
            # Also verify static-hoisted std::regex fallback matches identically.
            fb_bk = "ftlc" if has_ftlc() else fallback_backend()
            got_f = wcon.sql(w_sql, backend=fb_bk).fetchall()
            assert got_f == got_d, f"Fallback mismatch on {w_sql}: {fb_bk}={got_f} vs duckdb={got_d}"


@pytest.mark.skipif(not _has_warpcc_plugins(), reason="plugin-enabled warpcc required")
def test_re_plugin_redos_linear_time_safety(tmp_path: Path) -> None:
    evil = "a" * 200
    tbl = pa.table({"s": pa.array([evil, "aaab", "a" * 180], type=pa.string())})
    with warpdb.connect(tmp_path / "db", backend="warpcc") as wcon:
        wcon.register("t", tbl)
        t0 = time.perf_counter()
        res = wcon.sql("SELECT COUNT(*) FROM t WHERE REGEXP_MATCHES(s, '(a+)+b')", backend="warpcc").fetchone()
        elapsed_ms = (time.perf_counter() - t0) * 1000.0
        assert res == (1,)
        assert elapsed_ms < 2000.0, f"ReDoS pattern took too long: {elapsed_ms:.1f} ms"


@pytest.mark.skipif(not _has_warpcc_plugins(), reason="plugin-enabled warpcc required")
def test_checked_udf_policy_blocks_18_attacks_and_allows_pure_udfs_udafs(tmp_path: Path) -> None:
    tbl = pa.table({
        "k": pa.array([1, 1, 2, 2], type=pa.int32()),
        "x": pa.array([4.0, 9.0, 16.0, 25.0], type=pa.float64()),
        "w": pa.array([1.0, 3.0, 2.0, 2.0], type=pa.float64()),
    })

    with warpdb.connect(tmp_path / "db", backend="warpcc", udf_policy="checked") as wcon:
        wcon.register("t", tbl)

        # 1. Legitimate pure math UDF and UDAF pass under checked policy.
        wcon.sql(
            "CREATE FUNCTION pure_score(v DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ "
            "return std::sqrt(std::fabs(v)) + std::clamp(v, 0.0, 10.0); $$"
        )
        wcon.sql(
            "CREATE AGGREGATE pure_wavg(v DOUBLE, wt DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ "
            "struct State { double sw = 0.0, w = 0.0; }; "
            "void update(State& s, double v, double wt) { s.sw += v * wt; s.w += wt; } "
            "void merge(State& a, const State& b) { a.sw += b.sw; a.w += b.w; } "
            "double finalize(const State& s) { return s.w > 0.0 ? s.sw / s.w : 0.0; } $$"
        )
        r_udf = wcon.sql("SELECT SUM(pure_score(x)) FROM t", backend="warpcc").fetchone()[0]
        assert abs(r_udf - ((2 + 4) + (3 + 9) + (4 + 10) + (5 + 10))) < 1e-9
        r_udaf = wcon.sql("SELECT k, pure_wavg(x, w) FROM t GROUP BY k ORDER BY k", backend="warpcc").fetchall()
        assert abs(r_udaf[0][1] - 7.75) < 1e-9
        assert abs(r_udaf[1][1] - 20.5) < 1e-9

        # 2. Attempting to bypass checked policy via non-plugin backend must fail.
        with pytest.raises(RuntimeError, match="udf_policy=checked"):
            wcon.sql("SELECT pure_score(x) FROM t", backend=fallback_backend())

        # 3. 18 adversarial attack vectors must all be rejected explicitly by [[warpdb::udf]] or udf_policy=checked.
        attacks = [
            ("atk_system", "return (double)std::system(\"id\") + x;", ""),
            ("atk_popen", "return popen(\"id\", \"r\") ? x : 0.0;", "extern \"C\" FILE* popen(const char*, const char*);"),
            ("atk_fopen", "FILE* f = std::fopen(\"/etc/hosts\", \"r\"); return f ? x : 0.0;", ""),
            ("atk_open", "return (double)open(\"/etc/hosts\", 0) + x;", ""),
            ("atk_fork", "return (double)fork() + x;", ""),
            ("atk_execve", "char* a[] = {nullptr}; return (double)execve(\"/bin/sh\", a, a) + x;", ""),
            ("atk_socket", "return (double)socket(2, 1, 0) + x;", "extern \"C\" int socket(int, int, int);"),
            ("atk_getenv", "return std::getenv(\"PATH\") ? x : 0.0;", ""),
            ("atk_malloc", "void* p = std::malloc(16); std::free(p); return x;", ""),
            ("atk_new", "double* p = new double(x); double r = *p; delete p; return r;", ""),
            ("atk_printf", "std::printf(\"%f\", x); return x;", ""),
            ("atk_puts", "std::puts(\"leak\"); return x;", ""),
            ("atk_transitive", "return bad_helper(x);", "static double bad_helper(double v) { return (double)std::system(\"true\") + v; }"),
            ("atk_inline_asm", "asm volatile(\"\"); return x;", ""),
            ("atk_indirect_fp", "double (*fp)(double) = good_h; return fp(x);", "static double good_h(double v) { return v + 1.0; }"),
            ("atk_int2ptr", "volatile int* p = reinterpret_cast<int*>(static_cast<uintptr_t>(0x1000)); return p ? x : 0.0;", ""),
            ("atk_extern_pid", "return (double)getpid() + x;", "extern \"C\" int getpid(void);"),
            ("atk_lambda_sys", "auto f = [&]() { return (double)std::system(\"id\"); }; return f() + x;", ""),
        ]
        for fname, body, helpers in attacks:
            with pytest.raises((CompileError, RuntimeError)) as exc_info:
                wcon.register_cpp_udf(fname, [("x", "float64")], "float64", body, helpers=helpers)
                wcon.sql(f"SELECT {fname}(x) FROM t", backend="warpcc", use_cache=False)
            msg = str(exc_info.value)
            assert "[[warpdb::udf]]" in msg or "udf_policy=checked" in msg, (
                f"Attack {fname} was not rejected by the UDF sandbox (got: {msg})"
            )


@pytest.mark.skipif(not _has_warpcc_plugins(), reason="plugin-enabled warpcc required")
def test_pgwire_serve_udf_policy_checked_live(tmp_path: Path) -> None:
    psycopg = pytest.importorskip("psycopg")
    db_dir = tmp_path / "pg_db"
    tbl = pa.table({"x": pa.array([1.0, 4.0, 9.0], type=pa.float64())})
    with warpdb.connect(db_dir, backend="warpcc") as wcon:
        wcon.register("nums", tbl)

    port = _free_port()
    cli = native_cli_path()
    proc = subprocess.Popen(
        [
            str(cli),
            "serve",
            str(db_dir),
            "--host",
            "127.0.0.1",
            "--port",
            str(port),
            "--backend",
            "warpcc",
            "--udf-policy=checked",
            "--quiet",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        _wait_tcp(port)
        with psycopg.connect(host="127.0.0.1", port=port, autocommit=True) as pcon:
            with pcon.cursor() as cur:
                cur.execute(
                    "CREATE FUNCTION ok_sqrt(v DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return std::sqrt(v); $$"
                )
                cur.execute("SELECT SUM(ok_sqrt(x)) FROM nums")
                assert abs(cur.fetchone()[0] - 6.0) < 1e-9

                cur.execute(
                    "CREATE FUNCTION bad_sys(v DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return (double)std::system(\"id\") + v; $$"
                )
                with pytest.raises(psycopg.Error):
                    cur.execute("SELECT bad_sys(x) FROM nums")
    finally:
        proc.terminate()
        proc.wait(timeout=5)


@pytest.mark.skipif(not _has_warpcc_plugins(), reason="plugin-enabled warpcc required")
def test_standalone_warpdb_schema_import_and_wsql_literal(tmp_path: Path) -> None:
    db_dir = tmp_path / "schema_db"
    tbl = pa.table({
        "o_id": pa.array([10, 20, 30], type=pa.int64()),
        "o_price": pa.array([12.5, 25.0, 50.0], type=pa.float64()),
        "o_note": pa.array(["alpha", None, "gamma"], type=pa.string()),
    })
    with warpdb.connect(db_dir, backend="warpcc") as wcon:
        wcon.register("orders", tbl)

    meta_rel = (db_dir / "orders" / "table.meta.json").resolve()
    client_cpp = tmp_path / "client.cpp"
    client_cpp.write_text(
        f"""
#include <cstdio>
#include <string_view>

__import("{meta_rel}");

constexpr auto q = wsql`SELECT o_id, o_price FROM orders WHERE o_price >= $1 ORDER BY o_id`;
static_assert(q.param_count == 1UL);
static_assert(orders_row::num_rows == 3LL);
static_assert(orders_row::column_count == 3UL);

int main() {{
    orders_row r{{10LL, 12.5, std::nullopt}};
    if (r.o_id != 10LL || r.o_note.has_value()) return 2;
    if (std::string_view(orders_row::table_name) != "orders") return 3;
    std::printf("SCHEMA_CLIENT_OK rows=%lld params=%zu\\n", orders_row::num_rows, q.param_count);
    return 0;
}}
""",
        encoding="utf-8",
    )
    out_bin = tmp_path / "client_bin"
    warpcc = resolve_compiler_binary("warpcc")
    r_c = subprocess.run([warpcc, "-std=c++23", "-O3", str(client_cpp), "-o", str(out_bin)], capture_output=True, text=True)
    assert r_c.returncode == 0, f"warpcc failed:\n{r_c.stderr}"
    r_run = subprocess.run([str(out_bin)], capture_output=True, text=True, check=True)
    assert "SCHEMA_CLIENT_OK rows=3 params=1" in r_run.stdout
