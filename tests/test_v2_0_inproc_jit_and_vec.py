"""WarpDB v2.0 verification suite: InProcJitBackend (libwarpcc), MmapCache,
L1/L2 WJIT0001 cache, content-hashed .rodata tiny-dimension baking,
zero-null row-group stats propagation, and fused SIMD VEC_TOPK."""

from __future__ import annotations

import json
import os
import subprocess
import sys
import threading
import time
from pathlib import Path

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

import warpdb
from conftest import fallback_backend, has_ftlc
from warpdb.compiler import CompileError, default_backend, has_libwarpcc

HAS_JIT = has_libwarpcc()


def _open_fd_count() -> int:
    for p in ("/dev/fd", "/proc/self/fd"):
        if os.path.isdir(p):
            return len(os.listdir(p))
    return -1


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_inproc_jit_default_backend_and_parity(tmp_path: Path) -> None:
    assert default_backend() == "warpcc-jit"
    rng = np.random.default_rng(2026)
    n = 15_000
    orders = pa.table({
        "oid": pa.array(np.arange(n, dtype=np.int64)),
        "cid": pa.array(rng.integers(0, 200, size=n, dtype=np.int32)),
        "amt": pa.array(np.round(rng.uniform(1.0, 500.0, size=n), 2)),
        "region": pa.array([f"R{i % 5}" for i in range(n)]),
    })
    custs = pa.table({
        "cid": pa.array(np.arange(200, dtype=np.int32)),
        "tier": pa.array([f"tier_{i % 4}" for i in range(200)]),
    })

    wcon = warpdb.connect(cache_dir=tmp_path / "cache")
    dcon = duckdb.connect()
    wcon.register("orders", orders)
    wcon.register("custs", custs)
    dcon.register("orders", orders)
    dcon.register("custs", custs)

    # Single-stage join + group-by
    q1 = (
        "SELECT c.tier, o.region, COUNT(*) AS cnt, ROUND(SUM(o.amt), 2) AS total "
        "FROM orders o JOIN custs c ON o.cid = c.cid "
        "WHERE o.amt > 50.0 GROUP BY c.tier, o.region ORDER BY c.tier, o.region"
    )
    r_jit = wcon.sql(q1)
    r_sub = wcon.sql(q1, backend="ftlc" if has_ftlc() else fallback_backend())
    r_duck = dcon.execute(q1).fetchall()
    assert r_jit.stats.backend == "warpcc-jit"
    assert r_jit.stats.binary_bytes > 0
    assert r_jit.fetchall() == r_sub.fetchall()
    for a, b in zip(r_jit.fetchall(), r_duck):
        assert a[:3] == b[:3]
        assert abs(a[3] - b[3]) < 1e-4

    # Multi-stage CTE + scalar subquery
    q2 = (
        "WITH per_cust AS ("
        "  SELECT cid, SUM(amt) AS s FROM orders GROUP BY cid"
        ") "
        "SELECT COUNT(*) AS n_hi, ROUND(SUM(s), 2) AS hi_sum "
        "FROM per_cust WHERE s > (SELECT AVG(s) FROM per_cust)"
    )
    r2_jit = wcon.sql(q2)
    r2_duck = dcon.execute(q2).fetchall()
    assert r2_jit.stats.backend == "warpcc-jit"
    got2 = r2_jit.fetchall()
    assert got2[0][0] == r2_duck[0][0]
    assert abs(got2[0][1] - r2_duck[0][1]) < 1e-2
    wcon.close()


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_l1_ram_and_l2_wjit_disk_cache_zero_cpp_files(tmp_path: Path) -> None:
    cache_dir = tmp_path / "cache"
    db_dir = tmp_path / "db"
    tbl = pa.table({
        "k": pa.array(np.arange(20_000, dtype=np.int64) % 100),
        "v": pa.array(np.arange(20_000, dtype=np.float64)),
    })

    con1 = warpdb.connect(db_dir=db_dir, cache_dir=cache_dir)
    con1.register("t", tbl)
    q = "SELECT k, SUM(v) AS sv FROM t WHERE k < 50 GROUP BY k ORDER BY k"

    r_cold = con1.sql(q)
    assert r_cold.stats.backend == "warpcc-jit"
    assert not r_cold.stats.cache_hit
    assert r_cold.stats.compile_ms > 0.0
    # Zero .cpp files written to disk; content-addressed .wjit blob persisted
    assert len(list(cache_dir.glob("q_*.cpp"))) == 0
    assert len(list(cache_dir.glob("wjit_*.wjit"))) >= 1

    # L1 RAM hit (~1 us dispatch)
    t0 = time.perf_counter()
    r_l1 = con1.sql(q)
    l1_ms = (time.perf_counter() - t0) * 1000.0
    assert r_l1.stats.cache_hit
    assert r_l1.stats.compile_ms == 0.0
    assert r_l1.fetchall() == r_cold.fetchall()
    assert l1_ms < 25.0
    con1.close()

    # Fresh Session -> L2 disk .wjit reload (0 zygote spawn, compile_ms == 0)
    con2 = warpdb.connect(db_dir=db_dir, cache_dir=cache_dir)
    t0 = time.perf_counter()
    r_l2 = con2.sql(q)
    l2_ms = (time.perf_counter() - t0) * 1000.0
    assert r_l2.stats.backend == "warpcc-jit"
    assert r_l2.stats.cache_hit
    assert r_l2.stats.compile_ms == 0.0
    assert r_l2.fetchall() == r_cold.fetchall()
    assert l2_ms < 50.0
    con2.close()


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_mmap_cache_invalidation_dml_and_rollback(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db", cache_dir=tmp_path / "cache")
    con.sql("SET jit_threshold = 0")
    con.execute("CREATE TABLE items (id INT, label VARCHAR, val DOUBLE)")
    con.execute("INSERT INTO items VALUES (1, 'a', 10.0), (2, 'b', 20.0), (3, 'c', 30.0)")
    q = "SELECT id, label, val FROM items ORDER BY id"

    assert con.sql(q).fetchall() == [(1, "a", 10.0), (2, "b", 20.0), (3, "c", 30.0)]

    con.execute("INSERT INTO items VALUES (4, 'd', 40.0)")
    assert con.sql(q).fetchall() == [(1, "a", 10.0), (2, "b", 20.0), (3, "c", 30.0), (4, "d", 40.0)]

    con.execute("UPDATE items SET val = 99.5, label = 'b2' WHERE id = 2")
    assert con.sql(q).fetchall() == [(1, "a", 10.0), (2, "b2", 99.5), (3, "c", 30.0), (4, "d", 40.0)]

    con.execute("DELETE FROM items WHERE id = 3")
    assert con.sql(q).fetchall() == [(1, "a", 10.0), (2, "b2", 99.5), (4, "d", 40.0)]

    con.execute("BEGIN")
    con.execute("UPDATE items SET val = -1.0 WHERE id = 1")
    assert con.sql(q).fetchall()[0] == (1, "a", -1.0)
    con.execute("ROLLBACK")
    assert con.sql(q).fetchall() == [(1, "a", 10.0), (2, "b2", 99.5), (4, "d", 40.0)]
    con.close()


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_tiny_dimension_rodata_baking_and_dml_invalidation(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=tmp_path / "db", cache_dir=tmp_path / "cache")
    con.execute("CREATE TABLE dim (k INT, name VARCHAR, mult DOUBLE)")
    con.execute("INSERT INTO dim VALUES (1, 'north', 2.0), (2, 'south', 5.0), (3, 'east', 10.0)")

    rng = np.random.default_rng(7)
    n = 25_000
    fact = pa.table({
        "k": pa.array(rng.integers(1, 4, size=n, dtype=np.int32)),
        "v": pa.array(np.arange(n, dtype=np.float64)),
    })
    con.register("fact", fact)

    sql = "SELECT d.name, SUM(f.v * d.mult) AS tot FROM fact f JOIN dim d ON f.k = d.k GROUP BY d.name ORDER BY d.name"
    # Session codegen (bake_table_paths=False) bakes tiny <=256-row dim into .rodata
    cpp_sess = con.generate_cpp(sql, bake_table_paths=False)
    assert "kBaked_" in cpp_sess
    # Standalone portable codegen (bake_table_paths=True) MUST NOT bake row data
    cpp_standalone = con.generate_cpp(sql, bake_table_paths=True)
    assert "kBaked_" not in cpp_standalone

    sub_be = "ftlc" if has_ftlc() else fallback_backend()
    r1 = con.sql(sql)
    r1_sub = con.sql(sql, backend=sub_be)
    assert r1.fetchall() == r1_sub.fetchall()

    # Mutate tiny dim -> content hash of baked bytes changes -> zero staleness!
    con.execute("UPDATE dim SET mult = 100.0, name = 'north_v2' WHERE k = 1")
    r2 = con.sql(sql)
    r2_sub = con.sql(sql, backend=sub_be)
    assert r2.fetchall() == r2_sub.fetchall()
    assert r2.fetchall() != r1.fetchall()

    # Rollback on tiny dim restores exact prior rows
    con.execute("BEGIN")
    con.execute("UPDATE dim SET mult = 0.0 WHERE k = 2")
    r3 = con.sql(sql).fetchall()
    assert any(name == "south" and tot == 0.0 for name, tot in r3)
    con.execute("ROLLBACK")
    assert con.sql(sql).fetchall() == r2.fetchall()
    con.close()


def test_v2_zero_null_stats_propagation(tmp_path: Path) -> None:
    # 1. Nullable Parquet file with 0 actual nulls -> branchless non-null scan
    pq_path = tmp_path / "nonnull.parquet"
    tbl = pa.table({
        "id": pa.array(np.arange(10_000, dtype=np.int64)),
        "x": pa.array(np.linspace(1.0, 100.0, 10_000, dtype=np.float64)),
    })
    pq.write_table(tbl, pq_path)

    con = warpdb.connect(db_dir=tmp_path / "db", cache_dir=tmp_path / "cache")
    con.sql(f"CREATE TABLE from_pq AS SELECT * FROM '{pq_path}'")
    cpp_pq = con.generate_cpp("SELECT SUM(x) FROM from_pq WHERE id > 100", bake_table_paths=False)
    assert "_v[" not in cpp_pq

    # 2. Multi-segment / WAL v4 table with nullable DDL but 0 actual nulls
    con.execute("CREATE TABLE v4t (id BIGINT, val DOUBLE)")
    # Empty v4 table must preserve DDL is_nullable = 'YES'
    con.execute("INSERT INTO v4t VALUES (1, 10.5), (2, 20.5), (3, 30.5)")
    con.execute("INSERT INTO v4t VALUES (4, 40.5), (5, 50.5)")
    assert con.sql("SELECT SUM(val) FROM v4t").fetchall() == [(152.5,)]
    cpp_v4 = con.generate_cpp("SELECT SUM(val) FROM v4t WHERE id > 1", bake_table_paths=False)
    assert "_v[" not in cpp_v4

    # 3. Legacy .warpdb table.meta.json claiming has_nulls=true despite 0 zone-map nulls
    tdir = tmp_path / "db" / "from_pq"
    seg_meta_files = list(tdir.rglob("table.meta.json"))
    assert seg_meta_files
    mf = seg_meta_files[0]
    meta = json.loads(mf.read_text(encoding="utf-8"))
    for c in meta["columns"]:
        c["has_nulls"] = True
    mf.write_text(json.dumps(meta), encoding="utf-8")

    con2 = warpdb.connect(db_dir=tmp_path / "db", cache_dir=tmp_path / "cache2")
    cpp_reopen = con2.generate_cpp("SELECT SUM(x) FROM from_pq WHERE id > 100", bake_table_paths=False)
    assert "_v[" not in cpp_reopen
    con2.close()
    con.close()


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_udf_security_gate_and_recovery_in_jit(tmp_path: Path) -> None:
    con = warpdb.connect(cache_dir=tmp_path / "cache", udf_policy="checked")
    con.register("t", pa.table({"x": pa.array(np.arange(10_000, dtype=np.float64))}))
    con.execute(
        "CREATE FUNCTION bad_sys(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ "
        "return static_cast<double>(std::system(\"echo pwn\")); $$"
    )
    with pytest.raises(CompileError) as ei:
        con.sql("SELECT SUM(bad_sys(x)) FROM t")
    assert ei.value.diagnostics or "warpdb_udf" in str(ei.value).lower() or "system" in str(ei.value).lower()

    # Same session recovers cleanly and runs a safe UDF immediately
    con.execute("CREATE FUNCTION good_sq(x DOUBLE) RETURNS DOUBLE LANGUAGE CPP AS $$ return x * x; $$")
    res = con.sql("SELECT SUM(good_sq(x)) FROM t WHERE x < 10")
    assert res.stats.backend == "warpcc-jit"
    assert abs(res.fetchone()[0] - sum(i * i for i in range(10))) < 1e-6
    con.close()


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_cooperative_cancel_in_jit_and_recovery(tmp_path: Path) -> None:
    rng = np.random.default_rng(11)
    n = 6_000_000
    con = warpdb.connect(cache_dir=tmp_path / "cache")
    con.register("big", pa.table({
        "k": pa.array(rng.integers(0, 100_000, size=n, dtype=np.int64)),
        "v": pa.array(rng.uniform(1.0, 50.0, size=n)),
    }))
    q = (
        "SELECT k, SUM(EXP(v * 0.01) + LOG(v + 1.0) + POW(v + 1.0, 0.41) "
        "+ POW(v + 2.0, 0.71) + POW(v + 3.0, 0.37) + POW(v + 4.0, 0.63)) FROM big GROUP BY k"
    )
    warm = con.sql(q)
    assert warm.stats.backend == "warpcc-jit"
    assert warm.num_rows > 0

    err_box: list[str] = []
    started = threading.Event()

    def _worker() -> None:
        try:
            started.set()
            con.sql(q, threads=1)
        except Exception as exc:
            err_box.append(str(exc))

    th = threading.Thread(target=_worker)
    th.start()
    assert started.wait(timeout=5.0)
    time.sleep(0.005)
    t0 = time.perf_counter()
    con.cancel()
    th.join(timeout=5.0)
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    assert not th.is_alive()
    assert err_box and "cancelled" in err_box[0].lower()
    assert elapsed_ms < 250.0

    # Immediate clean recovery on same Session
    assert con.sql("SELECT COUNT(*) FROM big").fetchone() == (n,)
    con.close()


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_100_query_compile_load_unload_no_fd_leak(tmp_path: Path) -> None:
    con = warpdb.connect(cache_dir=tmp_path / "cache")
    con.sql("SET jit_threshold = 0")
    con.register("nums", pa.table({
        "a": pa.array(np.arange(1_000, dtype=np.int64)),
        "b": pa.array(np.arange(1_000, dtype=np.float64) * 0.5),
    }))
    # Warm zygote & initial FDs
    con.sql("SELECT SUM(a) FROM nums").fetchall()
    fd_before = _open_fd_count()

    # 100 distinct queries exceed max_loaded_mods (64), exercising full load + LRU unload cycle
    for i in range(100):
        got = con.sql(f"SELECT SUM(a + {i}), SUM(b) FROM nums WHERE a >= {i}").fetchone()
        expected_a = sum(x + i for x in range(i, 1000))
        assert got[0] == expected_a

    fd_after = _open_fd_count()
    if fd_before >= 0 and fd_after >= 0:
        assert fd_after - fd_before <= 4, f"FD leak detected: {fd_before} -> {fd_after}"
    con.close()


def test_v2_fallback_when_libwarpcc_absent(tmp_path: Path) -> None:
    env = os.environ.copy()
    env["WARPCC_JIT_LIB"] = str(tmp_path / "nonexistent_libwarpcc.so")
    code = (
        "import pyarrow as pa, warpdb; "
        "from warpdb.compiler import default_backend, has_libwarpcc; "
        "assert not has_libwarpcc(); "
        "assert default_backend() != 'warpcc-jit'; "
        "con = warpdb.connect(); "
        "con.register('t', pa.table({'a': list(range(20000))})); "
        "r = con.sql('SELECT SUM(a) FROM t'); "
        "assert r.stats.backend != 'warpcc-jit'; "
        "assert r.fetchone() == (199990000,); "
        "con.close()"
    )
    proc = subprocess.run([sys.executable, "-c", code], env=env, capture_output=True, text=True, timeout=60)
    assert proc.returncode == 0, f"Fallback failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"


def test_v2_vec_dot_l2_cosine_and_filtered_topk_parity(tmp_path: Path) -> None:
    rng = np.random.default_rng(1234)
    n, dim = 25_000, 64
    embs32 = rng.standard_normal((n, dim)).astype(np.float32)
    embs32[0] = 0.0  # Zero-norm vector edge case
    cats = rng.integers(0, 5, size=n, dtype=np.int32)
    ids = np.arange(n, dtype=np.int32)
    q = rng.standard_normal(dim).astype(np.float32)

    offs = pa.array(np.arange(0, (n + 1) * dim, dim, dtype=np.int32))
    emb_col = pa.ListArray.from_arrays(offs, pa.array(embs32.ravel(), type=pa.float32()))

    con = warpdb.connect(cache_dir=tmp_path / "cache")
    con.register("docs", pa.table({"id": pa.array(ids), "cat": pa.array(cats), "emb": emb_col}))
    qlit = "[" + ",".join(f"{float(x):.7g}" for x in q) + "]"

    # 1. Filtered VEC_TOPK (vec_cosine DESC LIMIT 10) vs NumPy
    vsql = f"SELECT id, vec_cosine(emb, {qlit}) AS score FROM docs WHERE cat = 2 ORDER BY score DESC LIMIT 10"
    got_cos = con.sql(vsql).fetchall()
    mask = cats == 2
    sub_ids, sub_e = ids[mask], embs32[mask]
    dots = sub_e @ q
    norms = np.linalg.norm(sub_e, axis=1) * np.linalg.norm(q)
    scores = np.where(norms > 0, dots / norms, 0.0)
    top_idx = np.argsort(-scores)[:10]
    for (wid, ws), idx in zip(got_cos, top_idx):
        assert wid == int(sub_ids[idx])
        assert abs(ws - float(scores[idx])) < 1e-5

    # 2. Filtered vec_l2 ASC LIMIT 10 + OFFSET 2 vs NumPy
    l2sql = f"SELECT id, vec_l2(emb, {qlit}) AS dist FROM docs WHERE cat = 3 ORDER BY dist ASC LIMIT 10 OFFSET 2"
    got_l2 = con.sql(l2sql).fetchall()
    mask3 = cats == 3
    sub_ids3, sub_e3 = ids[mask3], embs32[mask3]
    dists = np.linalg.norm(sub_e3 - q, axis=1)
    top_l2 = np.argsort(dists)[2:12]
    for (wid, wd), idx in zip(got_l2, top_l2):
        assert wid == int(sub_ids3[idx])
        assert abs(wd - float(dists[idx])) < 1e-4

    # 3. Filtered vec_dot DESC LIMIT 5 vs NumPy
    dotsql = f"SELECT id, array_dot_product(emb, {qlit}) AS dp FROM docs WHERE cat = 1 ORDER BY dp DESC LIMIT 5"
    got_dot = con.sql(dotsql).fetchall()
    mask1 = cats == 1
    sub_ids1, sub_e1 = ids[mask1], embs32[mask1]
    dps = sub_e1 @ q
    top_dp = np.argsort(-dps)[:5]
    for (wid, wdp), idx in zip(got_dot, top_dp):
        assert wid == int(sub_ids1[idx])
        assert abs(wdp - float(dps[idx])) < 1e-4

    # 4. Zero-norm cosine returns 0.0 (not NaN!), LIMIT 0 returns empty, col-vs-col + f64 + literal + NULL
    zrow = con.sql(f"SELECT vec_cosine(emb, {qlit}) FROM docs WHERE id = 0").fetchone()
    assert zrow == (0.0,)
    assert con.sql(f"SELECT id, vec_cosine(emb, {qlit}) AS s FROM docs ORDER BY s DESC LIMIT 0").fetchall() == []

    # 5. Small FLOAT64 col-vs-col, NULL list, aliases, and literal-vs-literal
    small = pa.table({
        "id": pa.array([1, 2, 3], type=pa.int32()),
        "a": pa.array([[1.0, 2.0, 3.0], [0.0, 0.0, 0.0], None], type=pa.list_(pa.float64())),
        "b": pa.array([[4.0, 5.0, 6.0], [1.0, 2.0, 3.0], [1.0, 1.0, 1.0]], type=pa.list_(pa.float64())),
    })
    con.register("vsmall", small)
    got_cc = con.sql(
        "SELECT id, vec_dot(a, b), array_distance(a, b), array_cosine_similarity(a, b) "
        "FROM vsmall ORDER BY id"
    ).fetchall()
    assert got_cc[0][0] == 1
    assert abs(got_cc[0][1] - 32.0) < 1e-9
    assert abs(got_cc[0][2] - float(np.sqrt(27.0))) < 1e-9
    assert abs(got_cc[0][3] - (32.0 / float(np.sqrt(14.0 * 77.0)))) < 1e-9
    assert got_cc[1] == (2, 0.0, float(np.sqrt(14.0)), 0.0)
    assert got_cc[2] == (3, None, None, None)

    lit_res = con.sql("SELECT vec_dot([1.0, 2.0, 3.0], [4.0, 5.0, 6.0]), vec_l2([0.0, 3.0], [4.0, 0.0])").fetchone()
    assert abs(lit_res[0] - 32.0) < 1e-9
    assert abs(lit_res[1] - 5.0) < 1e-9
    con.close()


def test_v2_worker_thread_session_teardown_tsd_safety(tmp_path):
    """Creating, executing, and tearing down a JIT Session on a short-lived worker thread must not crash at pthread exit."""
    if not HAS_JIT:
        pytest.skip("libwarpcc + warpcc not installed")

    errors: list[BaseException] = []

    def _worker(idx: int) -> None:
        try:
            con = warpdb.connect(cache_dir=tmp_path / f"thr_{idx}")
            con.register("t", pa.table({"id": pa.array(range(20000), type=pa.int64())}))
            got = con.sql("SELECT COUNT(*), SUM(id) FROM t WHERE id >= 10", backend="warpcc-jit").fetchone()
            assert got == (19990, sum(range(10, 20000)))
            con.close()
        except BaseException as exc:
            errors.append(exc)

    for i in range(4):
        th = threading.Thread(target=_worker, args=(i,))
        th.start()
        th.join(timeout=30.0)
        assert not th.is_alive()
    assert not errors, f"Worker thread errors: {errors}"


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_wave1b_temp_shm_fd_reuse_jit_and_subprocess(tmp_path: Path) -> None:
    """Repeated VALUES/generate_series ephemeral SHM tables must never alias stale data across FD reuse."""
    for backend in ("warpcc-jit", "warpcc"):
        con = warpdb.connect(cache_dir=tmp_path / f"cache_{backend}")
        for i in range(1, 16):
            r = con.sql(
                f"SELECT COUNT(*), SUM(v) FROM generate_series({i}, {i + 9999}) AS t(v)",
                backend=backend,
            )
            assert r.stats.backend == backend
            assert r.fetchone() == (10000, sum(range(i, i + 10000))), f"stale SHM alias at iter {i} ({backend})"
        # Re-registering an Arrow table on the same name must also invalidate caches/workers cleanly.
        for i in range(1, 10):
            arr = np.arange(i, i + 10000, dtype=np.int64)
            con.register("ephem", pa.table({"x": pa.array(arr)}))
            r2 = con.sql("SELECT SUM(x) FROM ephem", backend=backend)
            assert r2.stats.backend == backend
            assert r2.fetchone()[0] == int(arr.sum()), f"stale Arrow SHM alias at iter {i} ({backend})"
        con.close()


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_wave1b_checked_udf_hardening_bypasses(tmp_path: Path) -> None:
    """Digraphs, [[warpdb::arena]] spoofing, brace/paren-init globals, and asm must all be blocked in checked mode."""
    con = warpdb.connect(cache_dir=tmp_path / "cache", udf_policy="checked")
    con.register("t", pa.table({"x": pa.array(np.arange(100, dtype=np.float64))}))

    # 1. Digraph breakout <% %>
    with pytest.raises(RuntimeError, match="digraph|forbidden"):
        con.register_cpp_udf("bad_dg", [("x", "float64")], "float64", "return x; %> int y = 1; <%")

    # 2. [[warpdb::arena]] spoofing inside UDF helper
    with pytest.raises(RuntimeError, match="arena|forbidden"):
        con.register_cpp_udf(
            "bad_arena",
            [("x", "float64")],
            "float64",
            "return x;",
            helpers="struct [[warpdb::arena]] GSArena { static void f() {} };",
        )

    # 3. Brace-init & paren-init namespace globals in UDAF/helpers
    with pytest.raises(RuntimeError, match="forbidden"):
        con.register_cpp_udf(
            "bad_brace",
            [("x", "float64")],
            "float64",
            "return x;",
            helpers="struct Evil { int v = 1; }; Evil g_e{};",
        )
    with pytest.raises(RuntimeError, match="forbidden"):
        con.register_cpp_udf(
            "bad_paren",
            [("x", "float64")],
            "float64",
            "return x;",
            helpers="struct Evil { int v; }; Evil g_e(1);",
        )

    # 4. Inline asm blocked immediately at registration time
    with pytest.raises(RuntimeError, match="asm|forbidden"):
        con.register_cpp_udf("bad_asm", [("x", "float64")], "float64", "asm volatile(\"nop\"); return x;")

    # 5. Valid checked string helper (using [[warpdb::arena]] GSArena via gs_upper) still compiles & runs in JIT!
    con.register("s", pa.table({"txt": pa.array(["hello_world_long_string_" + str(i) for i in range(10000)])}))
    con.register_cpp_udf(
        "shout",
        [("s", "string")],
        "string",
        "return gs_upper(s);",
    )
    res = con.sql("SELECT COUNT(*) FROM s WHERE shout(txt) LIKE 'HELLO_WORLD_LONG_STRING_%'")
    assert res.stats.backend == "warpcc-jit"
    assert res.fetchone()[0] == 10000
    con.close()


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_wave1b_concurrent_jit_call_state_isolation(tmp_path: Path) -> None:
    """Concurrent JIT sessions executing string + regex queries against cached WJIT blobs must stay isolated."""
    cache = tmp_path / "shared_cache"
    errors: list[BaseException] = []

    def _run_worker(tid: int) -> None:
        try:
            con = warpdb.connect(cache_dir=cache)
            rows = [f"user_{tid}_item_{i:04d}_suffix" for i in range(12000)]
            con.register("t", pa.table({"id": pa.array(range(12000), type=pa.int64()), "s": pa.array(rows)}))
            for _ in range(3):
                got = con.sql(
                    "SELECT COUNT(*) FROM t WHERE UPPER(s) LIKE 'USER_%_ITEM_%' AND REGEXP_MATCHES(s, '^user_[0-9]+_item_0[0-9]{3}_suffix$')",
                    backend="warpcc-jit",
                    threads=2,
                ).fetchone()[0]
                assert got == 1000, f"tid={tid} got={got}"
            con.close()
        except BaseException as exc:
            errors.append(exc)

    threads = [threading.Thread(target=_run_worker, args=(i,)) for i in range(4)]
    for th in threads:
        th.start()
    for th in threads:
        th.join(timeout=60.0)
        assert not th.is_alive()
    assert not errors, f"Concurrent JIT errors: {errors}"


@pytest.mark.skipif(not HAS_JIT, reason="libwarpcc not installed")
def test_v2_jit_thread_pool_varying_threads_and_unload_stress(tmp_path: Path) -> None:
    """Alternating small/large thread counts with immediate WJIT module unload must maintain strict quiescence."""
    con = warpdb.connect(cache_dir=tmp_path / "cache")
    n = 120000
    con.register("t", pa.table({
        "k": pa.array(np.arange(n, dtype=np.int64) % 64),
        "v": pa.array(np.arange(n, dtype=np.int64)),
    }))
    expected = n * (n - 1) // 2
    thread_seq = [16, 2, 16, 1, 8, 2, 16, 4, 2, 16]
    for idx, th in enumerate(thread_seq):
        res = con.sql(
            f"SELECT SUM(v) FROM t WHERE k >= 0 AND k < {64 + (idx % 3)}",
            backend="warpcc-jit",
            threads=th,
            use_cache=(idx % 2 == 1),
        )
        assert res.stats.backend == "warpcc-jit"
        assert res.fetchone()[0] == expected
    con.close()
