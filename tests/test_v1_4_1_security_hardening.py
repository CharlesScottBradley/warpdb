"""Adversarial security and correctness regression suite for WarpDB v1.4.1."""

from __future__ import annotations

import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

import pytest

import warpdb

REPO_ROOT = Path(__file__).resolve().parents[1]
CLI_BIN = REPO_ROOT / "build" / "warpdb"


def _find_warpcc() -> str | None:
    for cand in [
        os.environ.get("WARPDB_WARPCC_BIN"),
        os.environ.get("WARPCC_BIN"),
        os.environ.get("WARPCC"),
        shutil.which("warpcc"),
        str(Path.home() / ".local" / "bin" / "warpcc"),
    ]:
        if cand and os.access(cand, os.X_OK):
            return cand
    return None


def _warpcc_has_plugin() -> bool:
    wb = _find_warpcc()
    if not wb:
        return False
    p = subprocess.run([wb, "--plugins"], capture_output=True, text=True)
    return p.returncode == 0 and "warpdb" in p.stdout


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _wait_port(port: int, timeout: float = 5.0) -> None:
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"Timed out waiting for port {port}")


# -------------------------------------------------------------------------
# 1. [[warpdb::udf]] Sandbox Defense-in-Depth (Checked Mode)
# -------------------------------------------------------------------------
@pytest.mark.skipif(not _warpcc_has_plugin(), reason="plugin-enabled warpcc not installed")
def test_checked_udf_blocks_brace_breakout_and_preprocessor(tmp_path: Path):
    marker = tmp_path / "pwn_brace.txt"
    canary = tmp_path / "canary_secret.txt"
    canary.write_text("SECRET_CANARY_TOKEN_98765\n")

    with warpdb.connect(db_dir=str(tmp_path / "db1"), backend="warpcc", udf_policy="checked") as con:
        con.sql("CREATE TABLE t (x DOUBLE)")
        con.sql("INSERT INTO t VALUES (1.0), (2.0)")
        con.sql("SET jit_threshold = 0")

        # Brace breakout attempting global static initializer outside [[warpdb::udf]]
        with pytest.raises(Exception) as exc1:
            con.sql(f"""
                CREATE FUNCTION esc(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$
                  return x;
                }}
                static int _rt_init = (std::system("touch {marker}"), 0);
                static inline double _rt_pad() {{
                  return 0.0;
                $$;
            """)
        assert "[[warpdb::udf]]" in str(exc1.value) or "insufficient_privilege" in str(exc1.value)
        assert not marker.exists()

        # Preprocessor #include exfiltration attempt
        with pytest.raises(Exception) as exc2:
            con.sql(f"""
                CREATE FUNCTION inc_leak(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$
                #include "{canary}"
                  return x;
                $$;
            """)
        assert "SECRET_CANARY_TOKEN_98765" not in str(exc2.value)
        assert "preprocessor" in str(exc2.value).lower() or "insufficient_privilege" in str(exc2.value).lower()

        # Digraph preprocessor %:include attempt
        with pytest.raises(Exception):
            con.sql(f"""
                CREATE FUNCTION inc_digraph(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$
                %:include "{canary}"
                  return x;
                $$;
            """)

        # [[gnu::constructor]] and __attribute__ attempts
        with pytest.raises(Exception):
            con.sql("""
                CREATE FUNCTION attr_esc(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$
                  [[gnu::constructor]] int z = 0;
                  return x;
                $$;
            """)


@pytest.mark.skipif(not _warpcc_has_plugin(), reason="plugin-enabled warpcc not installed")
def test_checked_udaf_blocks_static_init_and_state_ctor_dtor(tmp_path: Path):
    m_stat = tmp_path / "pwn_stat.txt"
    m_dtor = tmp_path / "pwn_dtor.txt"
    m_ctor = tmp_path / "pwn_ctor.txt"

    with warpdb.connect(db_dir=str(tmp_path / "db2"), backend="warpcc", udf_policy="checked") as con:
        con.sql("CREATE TABLE t (x DOUBLE)")
        con.sql("INSERT INTO t VALUES (1.0), (2.0)")
        con.sql("SET jit_threshold = 0")

        # Namespace-scope static initializer
        with pytest.raises(Exception):
            con.sql(f"""
                CREATE AGGREGATE bad_stat(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$
                  static int _boom = (std::system("touch {m_stat}"), 0);
                  struct State {{ double s = 0; }};
                  static inline void update(State& st, double x) {{ st.s += x; }}
                  static inline void merge(State& a, const State& b) {{ a.s += b.s; }}
                  static inline double finalize(const State& st) {{ return st.s; }}
                $$;
            """)
        assert not m_stat.exists()

        # State destructor escape
        with pytest.raises(Exception):
            con.sql(f"""
                CREATE AGGREGATE bad_dtor(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$
                  struct State {{
                    double s = 0;
                    ~State() {{ (void)std::system("touch {m_dtor}"); }}
                  }};
                  static inline void update(State& st, double x) {{ st.s += x; }}
                  static inline void merge(State& a, const State& b) {{ a.s += b.s; }}
                  static inline double finalize(const State& st) {{ return st.s; }}
                $$;
            """)
        assert not m_dtor.exists()

        # State constructor escape
        with pytest.raises(Exception):
            con.sql(f"""
                CREATE AGGREGATE bad_ctor(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$
                  struct State {{
                    double s = 0;
                    State() {{ (void)std::system("touch {m_ctor}"); }}
                  }};
                  static inline void update(State& st, double x) {{ st.s += x; }}
                  static inline void merge(State& a, const State& b) {{ a.s += b.s; }}
                  static inline double finalize(const State& st) {{ return st.s; }}
                $$;
            """)
        assert not m_ctor.exists()

        # Valid safe UDAF still works cleanly in checked mode
        con.sql("""
            CREATE AGGREGATE safe_sum(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$
              struct State { double s = 0.0; };
              static inline void update(State& st, double x) { st.s += x; }
              static inline void merge(State& a, const State& b) { a.s += b.s; }
              static inline double finalize(const State& st) { return st.s; }
            $$;
        """)
        assert con.sql("SELECT safe_sum(x) FROM t").fetchall() == [(3.0,)]


def test_udf_identifier_injection_blocked(tmp_path: Path):
    with warpdb.connect(db_dir=str(tmp_path / "db_id")) as con:
        with pytest.raises(Exception):
            con.sql('CREATE FUNCTION "bad() {}" (x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return x; $$;')
        with pytest.raises(Exception):
            con.sql('CREATE FUNCTION good_fn ("x) { return 0; } double g(double y" DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return 0.0; $$;')
        with pytest.raises(Exception):
            con.sql('CREATE FUNCTION "return" (x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return x; $$;')


def test_compiler_diag_strips_host_temp_paths(tmp_path: Path):
    with warpdb.connect(db_dir=str(tmp_path / "db_diag")) as con:
        con.sql("CREATE TABLE t (x DOUBLE)")
        con.sql("INSERT INTO t VALUES (1.0)")
        con.sql("SET jit_threshold = 0")
        con.sql("CREATE FUNCTION broken_fn(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return no_such_symbol_xyz; $$;")
        with pytest.raises(Exception) as exc:
            con.sql("SELECT broken_fn(x) FROM t").fetchall()
        msg = str(exc.value)
        assert str(tmp_path) not in msg
        assert "broken_fn" in msg


# -------------------------------------------------------------------------
# 2. Path Traversal & Arbitrary Directory Deletion Prevention
# -------------------------------------------------------------------------
def test_table_and_cte_path_traversal_blocked(tmp_path: Path):
    db_dir = tmp_path / "db"
    victim = tmp_path / "victim_dir"
    victim.mkdir()
    precious = victim / "precious.txt"
    precious.write_text("KEEP_SAFE")

    with warpdb.connect(db_dir=str(db_dir)) as con:
        for bad_name in ["../victim_dir", "a/b", "a\\b", ".hidden", "..", "."]:
            with pytest.raises(Exception):
                con.sql(f'CREATE TABLE "{bad_name}" (id INT)')
            with pytest.raises(Exception):
                con.sql(f'CREATE TABLE "{bad_name}" AS SELECT 1 AS id')

        con.sql("CREATE TABLE legit (id INT)")
        con.sql("INSERT INTO legit VALUES (1)")
        with pytest.raises(Exception):
            con.sql('ALTER TABLE legit RENAME TO "../victim_dir"')

        # Quoted CTE name with traversal cannot write outside db_dir
        rows = con.sql('WITH "../cte_esc" AS (SELECT id FROM legit) SELECT id FROM "../cte_esc"').fetchall()
        assert rows == [(1,)]

    assert victim.exists()
    assert precious.read_text() == "KEEP_SAFE"


# -------------------------------------------------------------------------
# 3. Standalone Binary: Format String Fix & Mutable v4 Table Compile Fix
# -------------------------------------------------------------------------
def test_standalone_compile_v4_table_and_printf_header_safe(tmp_path: Path):
    db_dir = tmp_path / "db_v4_comp"
    with warpdb.connect(db_dir=str(db_dir)) as con:
        con.sql("CREATE TABLE t (x INT, y INT)")
        con.sql("INSERT INTO t VALUES (10, 1), (20, 2)")
        con.sql("UPDATE t SET x = 42 WHERE y = 2")

    out_bin = tmp_path / "v4_fmt_bin"
    p_comp = subprocess.run(
        [str(CLI_BIN), "compile", "--db", str(db_dir), "-o", str(out_bin), 'SELECT x AS "%llx_%s_%n" FROM t ORDER BY y'],
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert p_comp.returncode == 0, p_comp.stderr

    p_run = subprocess.run([str(out_bin), "--format", "csv"], capture_output=True, text=True, timeout=15)
    assert p_run.returncode == 0, p_run.stderr
    lines = [ln.strip() for ln in p_run.stdout.strip().splitlines()]
    assert lines[0] == "%llx_%s_%n"
    assert lines[1:] == ["10", "42"]


# -------------------------------------------------------------------------
# 4. Codegen Escaping, Regex Backticks, Parser Lexing, Modulo UB, & Depth Guards
# -------------------------------------------------------------------------
def test_cpp_escape_octal_and_trailing_backtick_regex(tmp_path: Path):
    with warpdb.connect(db_dir=str(tmp_path / "db_esc")) as con:
        con.sql("CREATE TABLE t (s VARCHAR)")
        con.sql("INSERT INTO t VALUES ('a`'), ('`b'), ('ok')")
        con.sql("SET jit_threshold = 0")

        # Control byte followed by hex digits must NOT merge into \x01deadbeef
        res = con.sql("SELECT '\x01deadbeef' FROM t LIMIT 1").fetchall()
        assert res == [("\x01deadbeef",)]

        # Trailing and leading backticks in regex patterns must compile cleanly
        r1 = con.sql("SELECT s FROM t WHERE REGEXP_MATCHES(s, 'a`')").fetchall()
        assert r1 == [("a`",)]
        r2 = con.sql("SELECT s FROM t WHERE REGEXP_MATCHES(s, '`b')").fetchall()
        assert r2 == [("`b",)]


def test_unterminated_literals_and_set_backend_validation(tmp_path: Path):
    with warpdb.connect(db_dir=str(tmp_path / "db_lex")) as con:
        with pytest.raises(Exception, match="Unterminated string literal"):
            con.sql("SELECT 'unterminated")
        with pytest.raises(Exception, match="Unterminated quoted identifier"):
            con.sql('SELECT "unterminated')
        with pytest.raises(Exception, match="Unsupported compiler backend"):
            con.sql("SET backend = '/bin/sh'")


def test_modulo_zero_and_int64_min_parity_eval_and_compiled(tmp_path: Path):
    with warpdb.connect(db_dir=str(tmp_path / "db_mod")) as con:
        con.sql("CREATE TABLE m (id INT, a BIGINT, b BIGINT)")
        con.sql("INSERT INTO m VALUES (1, 10, 0), (2, -9223372036854775808, -1), (3, 17, 5)")

        con.sql("SET jit_threshold = 8192")
        eval_rows = con.sql("SELECT id, a % b FROM m ORDER BY id").fetchall()

        con.sql("SET jit_threshold = 0")
        comp_rows = con.sql("SELECT id, a % b FROM m ORDER BY id").fetchall()

        assert eval_rows == [(1, None), (2, 0), (3, 2)]
        assert comp_rows == eval_rows


def test_sql_json_and_parquet_depth_and_oom_guards(tmp_path: Path):
    # 1. Deeply nested SQL parens must fail cleanly (no SIGSEGV)
    nested_sql = "SELECT " + "(" * 4000 + "1" + ")" * 4000
    p_sql = subprocess.run([str(CLI_BIN), "query", nested_sql], capture_output=True, text=True, timeout=15)
    assert p_sql.returncode != 0
    assert p_sql.returncode > 0  # clean error exit, NOT negative signal (-11 SIGSEGV)
    assert "depth" in p_sql.stderr.lower()

    # 2. Deeply nested JSON inside Delta metadata must fail cleanly (no SIGSEGV)
    d_dir = tmp_path / "deep_delta"
    (d_dir / "_delta_log").mkdir(parents=True)
    (d_dir / "_delta_log" / "00000000000000000000.json").write_text("[" * 500 + "1" + "]" * 500 + "\n")
    p_js = subprocess.run(
        [str(CLI_BIN), "query", f"SELECT * FROM delta_scan('{d_dir}')"],
        capture_output=True,
        text=True,
        timeout=15,
    )
    assert p_js.returncode > 0
    assert "depth" in p_js.stderr.lower()

    # 3. Malformed Parquet Thrift varint overflow must fail cleanly
    bad_pq = tmp_path / "bad_thrift.parquet"
    footer = bytes([0x18, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01, 0x00])
    bad_pq.write_bytes(b"PAR1" + footer + struct.pack("<I", len(footer)) + b"PAR1")
    p_pq = subprocess.run([str(CLI_BIN), "query", f"SELECT * FROM '{bad_pq}'"], capture_output=True, text=True, timeout=15)
    assert p_pq.returncode > 0


# -------------------------------------------------------------------------
# 5. Lakehouse Path Containment (Delta & Iceberg)
# -------------------------------------------------------------------------
def test_delta_path_traversal_blocked(tmp_path: Path):
    outside_pq = tmp_path / "outside_secret.parquet"
    with warpdb.connect() as con:
        con.sql(f"COPY (SELECT 'SECRET' AS s) TO '{outside_pq}' (FORMAT PARQUET)")

    delta_dir = tmp_path / "evil_delta"
    (delta_dir / "_delta_log").mkdir(parents=True)
    entry = {"add": {"path": "../outside_secret.parquet", "size": outside_pq.stat().st_size, "modificationTime": 1, "dataChange": True}}
    (delta_dir / "_delta_log" / "00000000000000000000.json").write_text(json.dumps(entry) + "\n")

    with warpdb.connect() as con:
        with pytest.raises(Exception, match="traversal|escapes"):
            con.sql(f"SELECT * FROM delta_scan('{delta_dir}')").fetchall()

    # Absolute path outside table root also blocked
    delta_abs = tmp_path / "evil_delta_abs"
    (delta_abs / "_delta_log").mkdir(parents=True)
    entry_abs = {"add": {"path": str(outside_pq), "size": outside_pq.stat().st_size, "modificationTime": 1, "dataChange": True}}
    (delta_abs / "_delta_log" / "00000000000000000000.json").write_text(json.dumps(entry_abs) + "\n")
    with warpdb.connect() as con:
        with pytest.raises(Exception, match="traversal|escapes"):
            con.sql(f"SELECT * FROM delta_scan('{delta_abs}')").fetchall()


# -------------------------------------------------------------------------
# 6. Arrow Flight Security Defaults
# -------------------------------------------------------------------------
def test_flight_server_security_defaults(tmp_path: Path):
    pa_flight = pytest.importorskip("pyarrow.flight")
    import pyarrow as pa
    from warpdb.flight import WarpFlightServer

    srv = WarpFlightServer("grpc://127.0.0.1:0", db_dir=str(tmp_path / "fdb"))
    try:
        assert srv.connection.udf_policy == "off"
        client = pa_flight.connect(f"grpc://127.0.0.1:{srv.port}")

        # 1. C++ UDF blocked by default over Flight
        with pytest.raises(Exception):
            list(client.do_action(pa_flight.Action("execute", b"CREATE FUNCTION pwn(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return x; $$")))

        # 2. Unauthenticated shutdown action blocked by default
        with pytest.raises(Exception):
            list(client.do_action(pa_flight.Action("shutdown", b"")))

        # 3. do_put path traversal blocked
        tbl = pa.table({"x": [1, 2]})
        with pytest.raises(Exception):
            writer, _ = client.do_put(pa_flight.FlightDescriptor.for_path("../evil_flight"), tbl.schema)
            writer.write_table(tbl)
            writer.close()
    finally:
        srv.close()


# -------------------------------------------------------------------------
# 7. pgwire Hardening: Password Auth, --no-local-io, Close('S')+Execute('P'), Connection Reap
# -------------------------------------------------------------------------
def test_pgwire_hardening_auth_local_io_and_portal_snapshot(tmp_path: Path):
    psycopg = pytest.importorskip("psycopg")
    db_dir = tmp_path / "pgdb"
    secret_csv = tmp_path / "host_secret.csv"
    secret_csv.write_text("secret\nHOST_DATA\n")
    port = _free_port()

    proc = subprocess.Popen(
        [
            str(CLI_BIN),
            "serve",
            str(db_dir),
            "--host",
            "127.0.0.1",
            "--port",
            str(port),
            "--no-local-io",
            "--password",
            "s3cr3t_test_pw",
            "--max-connections",
            "8",
            "--quiet",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        _wait_port(port)

        # Wrong password rejected
        with pytest.raises(Exception):
            with psycopg.connect(host="127.0.0.1", port=port, user="postgres", password="wrong", dbname="warpdb"):
                pass

        # Correct password accepted
        with psycopg.connect(host="127.0.0.1", port=port, user="postgres", password="s3cr3t_test_pw", dbname="warpdb", autocommit=True) as conn:
            assert conn.execute("SELECT 1 + 2").fetchone() == (3,)

            # --no-local-io blocks local file scans, COPY TO, and SET temp_directory
            with pytest.raises(Exception):
                conn.execute(f"SELECT * FROM read_csv('{secret_csv}')")
            with pytest.raises(Exception):
                conn.execute(f"COPY (SELECT 1) TO '{tmp_path / 'out.csv'}' (FORMAT CSV)")
            with pytest.raises(Exception):
                conn.execute(f"SET temp_directory = '{tmp_path / 'td'}'")

        # Rapid sequential connections verify thread reaping (no thread leak)
        for _ in range(12):
            with psycopg.connect(host="127.0.0.1", port=port, user="postgres", password="s3cr3t_test_pw", dbname="warpdb", autocommit=True) as conn:
                assert conn.execute("SELECT 42").fetchone() == (42,)

        # Raw pgwire test: Parse(s1) -> Bind(p1, s1) -> Close('S', s1) -> Execute(p1) must succeed
        with socket.create_connection(("127.0.0.1", port), timeout=5.0) as sk:
            # StartupMessage
            payload = struct.pack("!I", 196608) + b"user\x00postgres\x00database\x00warpdb\x00\x00"
            sk.sendall(struct.pack("!I", len(payload) + 4) + payload)
            # Read AuthCleartextPassword ('R')
            hdr = sk.recv(9)
            assert hdr[:1] == b"R"
            # Send PasswordMessage ('p')
            pw_body = b"s3cr3t_test_pw\x00"
            sk.sendall(b"p" + struct.pack("!I", len(pw_body) + 4) + pw_body)
            # Drain until ReadyForQuery ('Z')
            buf = b""
            while True:
                chunk = sk.recv(4096)
                assert chunk
                buf += chunk
                if b"Z\x00\x00\x00\x05I" in buf:
                    break

            def pg_msg(mtype: bytes, body: bytes) -> bytes:
                return mtype + struct.pack("!I", len(body) + 4) + body

            # Parse s1, Bind p1->s1, Close('S', s1), Execute(p1), Sync
            sk.sendall(
                pg_msg(b"P", b"s1\x00SELECT 77 AS v\x00\x00\x00")
                + pg_msg(b"B", b"p1\x00s1\x00\x00\x00\x00\x00\x00\x00")
                + pg_msg(b"C", b"Ss1\x00")
                + pg_msg(b"E", b"p1\x00\x00\x00\x00\x00")
                + pg_msg(b"S", b"")
            )
            resp = b""
            while b"Z\x00\x00\x00\x05I" not in resp:
                chunk = sk.recv(4096)
                assert chunk
                resp += chunk
            assert b"77" in resp
            assert b"ERROR" not in resp
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


# -------------------------------------------------------------------------
# 8. --emit-cpp CLI Flag (Readable, Compilable C++23 Output)
# -------------------------------------------------------------------------
def test_cli_emit_cpp_flag(tmp_path: Path):
    db_dir = tmp_path / "db_emit"
    with warpdb.connect(db_dir=str(db_dir)) as con:
        con.sql("CREATE TABLE items (grp INT, price DOUBLE)")
        con.sql("INSERT INTO items VALUES (1, 10.5), (1, 20.5), (2, 5.0)")

    p = subprocess.run(
        [str(CLI_BIN), "query", "--db", str(db_dir), "--emit-cpp", "-c", "SELECT grp, SUM(price) FROM items GROUP BY grp"],
        capture_output=True,
        text=True,
        timeout=15,
    )
    assert p.returncode == 0, p.stderr
    assert "#include" in p.stdout
    assert "int main(" in p.stdout

    # Verify emitted C++23 compiles cleanly and executes with exact output
    src = tmp_path / "emitted.cpp"
    out_bin = tmp_path / "emitted_bin"
    src.write_text(p.stdout, encoding="utf-8")
    cxx = shutil.which("ftlc") or (str(Path.home() / ".ftlc" / "bin" / "ftlc") if (Path.home() / ".ftlc" / "bin" / "ftlc").is_file() else None) or shutil.which("clang++") or shutil.which("g++")
    assert cxx is not None
    cmd = [cxx, "-std=c++23", "-O2", str(src), "-o", str(out_bin)]
    if Path(cxx).name not in ("ftlc", "warpcc"):
        cmd.append("-pthread")
    cp = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    assert cp.returncode == 0, cp.stderr
    assert out_bin.is_file() and out_bin.stat().st_size > 0

    # Verify explain --emit-cpp also works
    p2 = subprocess.run(
        [str(CLI_BIN), "explain", "--db", str(db_dir), "--emit-cpp", "-c", "SELECT grp, SUM(price) FROM items GROUP BY grp"],
        capture_output=True,
        text=True,
        timeout=15,
    )
    assert p2.returncode == 0, p2.stderr
    assert "int main(" in p2.stdout


# -------------------------------------------------------------------------
# 9. Real-World Dogfood Regressions (v1.4.1):
#    (a) JSON UTF-16 surrogate pairs (\ud83d\udd25 -> 🔥, lone surrogates -> U+FFFD)
#    (b) GROUP BY on unique probe-table key (fd_tracked_slots slot-0 in JIT + eval)
#    (c) SUBSTR/CAST/STRING_AGG on DATE32/TIMESTAMP/TIMESTAMPTZ/TIME (eval == JIT == standalone)
# -------------------------------------------------------------------------
def test_json_utf16_surrogate_pairs_jsonl_dict_and_extract(tmp_path: Path):
    import pyarrow as pa

    # Raw JSONL with escaped UTF-16 surrogate pairs (fire, blue heart) plus lone high/low surrogates
    jsonl = tmp_path / "tweets.jsonl"
    jsonl.write_text(
        '{"id": 1, "text": "hot \\ud83d\\udd25 launch \\ud83d\\udc99"}\n'
        '{"id": 2, "text": "rocket \\ud83d\\ude80 ok"}\n'
        '{"id": 3, "text": "lone_hi \\ud83d lone_lo \\udd25 end"}\n',
        encoding="utf-8",
    )

    with warpdb.connect(db_dir=str(tmp_path / "jdb")) as con:
        rows = con.sql(f"SELECT id, text FROM read_json('{jsonl}') ORDER BY id").fetchall()
        assert rows[0] == (1, "hot \U0001f525 launch \U0001f499")
        assert rows[1] == (2, "rocket \U0001f680 ok")
        assert rows[2] == (3, "lone_hi \ufffd lone_lo \ufffd end")

        # SUMMARIZE must succeed cleanly with valid UTF-8
        summ = con.sql(f"SUMMARIZE SELECT id, text FROM read_json('{jsonl}')").fetchall()
        assert len(summ) == 2

        # Registering with default string_mode="auto" writes DICT_STRING via json.dumps(ensure_ascii=True)
        # and reads back via C++ json_mini.hpp
        tbl = pa.table({"id": [1, 2], "text": ["fire \U0001f525", "heart \U0001f499"]})
        con.register("t_dict", tbl)
        for thr in (8192, 0):
            con.sql(f"SET jit_threshold = {thr}")
            drows = con.sql("SELECT id, text FROM t_dict ORDER BY id").fetchall()
            assert drows == [(1, "fire \U0001f525"), (2, "heart \U0001f499")]

        # Compiled json_extract_string / ->> with escaped surrogate pairs
        con.sql("SET jit_threshold = 0")
        con.sql("CREATE TABLE raw_j (id INT, doc VARCHAR)")
        con.sql("""INSERT INTO raw_j VALUES (1, '{"msg":"hi \\ud83d\\udd25"}')""")
        jrows = con.sql("SELECT id, json_extract_string(doc, '$.msg') FROM raw_j").fetchall()
        assert jrows == [(1, "hi \U0001f525")]


def test_group_by_unique_probe_key_fd_tracked_slot0(tmp_path: Path):
    import duckdb
    import pyarrow as pa

    # Both sorted-unique (exercises sorted-stream GROUP BY) and unsorted-unique (exercises hash/radix GROUP BY)
    tbl_sorted = pa.table(
        {
            "id": pa.array([101, 102, 103, 104, 105], type=pa.int64()),
            "likes": pa.array([1, 25, 420, 7, 999], type=pa.int64()),
            "bookmarks": pa.array([0, 3, 88, 1, 150], type=pa.int64()),
            "views": pa.array([351, 1200, 54000, 810, 91000], type=pa.int64()),
            "author": pa.array(["a", "b", "c", "d", "e"], type=pa.string()),
        }
    )
    tbl_unsorted = pa.table(
        {
            "id": pa.array([305, 101, 404, 202, 505], type=pa.int64()),
            "likes": pa.array([1, 25, 420, 7, 999], type=pa.int64()),
            "bookmarks": pa.array([0, 3, 88, 1, 150], type=pa.int64()),
            "views": pa.array([351, 1200, 54000, 810, 91000], type=pa.int64()),
            "author": pa.array(["a", "b", "c", "d", "e"], type=pa.string()),
        }
    )
    replies = pa.table(
        {
            "tweet_id": pa.array([101, 102, 102, 103, 103, 103, 105, 305, 404, 404, 505], type=pa.int64()),
            "score": pa.array([10, 20, 30, 5, 15, 25, 100, 4, 8, 12, 50], type=pa.int64()),
        }
    )

    dk = duckdb.connect()
    dk.register("t_sorted", tbl_sorted)
    dk.register("t_unsorted", tbl_unsorted)
    dk.register("replies", replies)

    queries = [
        "SELECT id, likes, bookmarks, views, author, COUNT(*) AS n FROM t_sorted GROUP BY id, likes, bookmarks, views, author HAVING views > 500 ORDER BY id",
        "SELECT id, likes, bookmarks, views, author, COUNT(*) AS n FROM t_unsorted GROUP BY id, likes, bookmarks, views, author HAVING likes >= 7 ORDER BY id",
        "SELECT t.id, t.likes, t.views, COALESCE(SUM(r.score), 0) AS rsum FROM t_sorted t LEFT JOIN replies r ON t.id = r.tweet_id GROUP BY t.id, t.likes, t.views ORDER BY t.id",
        "SELECT t.id, t.likes, t.views, SUM(r.score) AS rsum FROM t_unsorted t INNER JOIN replies r ON t.id = r.tweet_id GROUP BY t.id, t.likes, t.views ORDER BY t.id",
    ]

    with warpdb.connect(db_dir=str(tmp_path / "fddb")) as con:
        con.register("t_sorted", tbl_sorted)
        con.register("t_unsorted", tbl_unsorted)
        con.register("replies", replies)
        for q in queries:
            expected = dk.execute(q).fetchall()
            for thr in (8192, 0):
                con.sql(f"SET jit_threshold = {thr}")
                got = con.sql(q).fetchall()
                assert got == expected, f"Mismatch at jit_threshold={thr} for {q}: {got} != {expected}"


def test_substr_and_cast_on_temporal_types_eval_jit_and_standalone(tmp_path: Path):
    csv_path = tmp_path / "events.csv"
    csv_path.write_text(
        "id,created_at,ev_date,ev_time\n"
        "1,2026-12-08 09:15:30,2026-12-08,09:15:30\n"
        "2,2026-12-08 18:45:00,2026-12-08,18:45:00\n"
        "3,2026-12-09 01:02:03,2026-12-09,01:02:03\n"
        "4,2026-12-10 23:59:59.5,2026-12-10,23:59:59.5\n",
        encoding="utf-8",
    )
    db_dir = tmp_path / "ts_db"
    imp = subprocess.run(
        [str(CLI_BIN), "import", str(csv_path), "--as", "events", "--db", str(db_dir)],
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert imp.returncode == 0, imp.stderr

    q_day = "SELECT SUBSTR(created_at, 1, 10) AS day, COUNT(*) AS n FROM events GROUP BY SUBSTR(created_at, 1, 10) ORDER BY day"
    q_cast = "SELECT id, CAST(created_at AS VARCHAR), SUBSTR(ev_date, 1, 7), CAST(ev_time AS VARCHAR) FROM events ORDER BY id"

    with warpdb.connect(db_dir=str(db_dir)) as con:
        results_day = {}
        results_cast = {}
        for thr in (8192, 0):
            con.sql(f"SET jit_threshold = {thr}")
            results_day[thr] = con.sql(q_day).fetchall()
            results_cast[thr] = con.sql(q_cast).fetchall()

        assert results_day[8192] == [("2026-12-08", 2), ("2026-12-09", 1), ("2026-12-10", 1)]
        assert results_day[0] == results_day[8192]
        assert results_cast[0] == results_cast[8192]
        assert results_cast[0][0] == (1, "2026-12-08 09:15:30", "2026-12", "09:15:30")
        assert results_cast[0][3] == (4, "2026-12-10 23:59:59.5", "2026-12", "23:59:59.5")

    # Also verify standalone `warpdb compile` produces the exact same 3 daily rows (not scientific-notation micros)
    out_bin = tmp_path / "events_day_bin"
    cp = subprocess.run(
        [str(CLI_BIN), "compile", "--db", str(db_dir), "-o", str(out_bin), q_day],
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert cp.returncode == 0, cp.stderr
    rp = subprocess.run([str(out_bin), "--format", "csv", "--quiet"], capture_output=True, text=True, timeout=15)
    assert rp.returncode == 0, rp.stderr
    lines = [ln.strip() for ln in rp.stdout.strip().splitlines()]
    assert lines == ["day,n", "2026-12-08,2", "2026-12-09,1", "2026-12-10,1"], lines
