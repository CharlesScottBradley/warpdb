"""WarpDB v2.6.0 FTLC 0.6.1 CUDA GPU Tier, Arrow FixedSizeList (+w:<dim>),
and Zero-IPC CTAS Verification Suite.

Runs cleanly on both CPU-only hosts (macOS / Linux CI) and CUDA GPU hosts
(Linux + libcuda.so.1 + libwarpcc_cuda.so + warpcc-ptx).
"""
from __future__ import annotations

import ctypes
import math
import os
import platform
import threading
import time
from decimal import Decimal
from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

import warpdb
from warpdb.native import get_lib


def _cuda_hw_available() -> bool:
    if platform.system() != "Linux":
        return False
    try:
        cu = ctypes.CDLL("libcuda.so.1")
        if cu.cuInit(0) != 0:
            return False
        cnt = ctypes.c_int(0)
        if cu.cuDeviceGetCount(ctypes.byref(cnt)) != 0 or cnt.value <= 0:
            return False
    except OSError:
        return False
    ptx_bin = os.environ.get("WARPCC_PTX_BIN") or os.path.expanduser("~/.ftlc/bin/warpcc-ptx")
    cuda_lib = os.environ.get("WARPCC_CUDA_LIB") or os.path.expanduser("~/.ftlc/lib/libwarpcc_cuda.so")
    return os.path.isfile(ptx_bin) and os.access(ptx_bin, os.X_OK) and os.path.isfile(cuda_lib)


HAS_CUDA_HW = _cuda_hw_available()


def _assert_tables_close(a: pa.Table, b: pa.Table, rtol: float = 1e-5, atol: float = 1e-6) -> None:
    assert a.num_rows == b.num_rows, f"row count mismatch: {a.num_rows} vs {b.num_rows}"
    assert a.num_columns == b.num_columns, f"col count mismatch: {a.num_columns} vs {b.num_columns}"
    for ci in range(a.num_columns):
        va = a.column(ci).to_pylist()
        vb = b.column(ci).to_pylist()
        for ri, (xa, xb) in enumerate(zip(va, vb)):
            if xa is None or xb is None:
                assert xa is None and xb is None, f"col {ci} row {ri}: {xa} vs {xb}"
            elif isinstance(xa, float) or isinstance(xb, float):
                assert math.isclose(float(xa), float(xb), rel_tol=rtol, abs_tol=atol), (
                    f"col {ci} row {ri}: {xa} vs {xb}"
                )
            elif isinstance(xa, Decimal) or isinstance(xb, Decimal):
                assert xa == xb, f"col {ci} row {ri}: {xa} vs {xb}"
            else:
                assert xa == xb, f"col {ci} row {ri}: {xa} vs {xb}"


# ---------------------------------------------------------------------------
# 1. Additive C ABI v2 GPU exports & capability bitmask
# ---------------------------------------------------------------------------


def test_v2_6_capi_gpu_controls_and_capabilities(tmp_path: Path) -> None:
    lib = get_lib()
    assert lib.warpdb_abi_version() == 2
    caps = lib.warpdb_capabilities()
    assert (caps & (1 << 7)) != 0  # WARPDB_CAP_CUDA_JIT

    sess = lib.warpdb_open(str(tmp_path / "db").encode(), b"", str(tmp_path / "cache").encode(), 2, 1)
    assert sess
    try:
        assert lib.warpdb_set_gpu_mode(sess, b"off") == 0
        assert lib.warpdb_set_gpu_mode(sess, b"auto") == 0
        assert lib.warpdb_set_gpu_mode(sess, b"on") == 0
        assert lib.warpdb_set_gpu_mode(sess, b"bogus_mode") != 0
        assert lib.warpdb_set_gpu_memory_limit(sess, 256 * 1024 * 1024) == 0
        assert lib.warpdb_set_gpu_memory_limit(sess, 0) == 0
        assert lib.warpdb_set_warpcc_cuda_paths(sess, str(tmp_path / "missing_ptx").encode(), None) != 0
        assert lib.warpdb_set_warpcc_cuda_paths(sess, None, str(tmp_path / "missing_lib.so").encode()) != 0
        assert lib.warpdb_set_warpcc_cuda_paths(sess, None, None) == 0
    finally:
        lib.warpdb_close(sess)


def test_v2_6_sql_set_and_pragma_gpu(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=str(tmp_path / "db"), cache_dir=str(tmp_path / "cache"))
    assert con.sql("PRAGMA gpu").arrow().to_pydict()["gpu"] == ["auto"]
    assert con.sql("PRAGMA gpu_memory_limit").arrow().to_pydict()["gpu_memory_limit_bytes"] == [0]

    con.execute("SET gpu = 'off'")
    assert con.sql("PRAGMA gpu").arrow().to_pydict()["gpu"] == ["off"]
    con.execute("SET gpu = 'auto'")
    assert con.sql("PRAGMA gpu").arrow().to_pydict()["gpu"] == ["auto"]
    con.execute("SET gpu_memory_limit = '512MB'")
    assert con.sql("PRAGMA gpu_memory_limit").arrow().to_pydict()["gpu_memory_limit_bytes"] == [512 * 1024 * 1024]
    with pytest.raises(Exception):
        con.execute("SET gpu = 'invalid_value'")


# ---------------------------------------------------------------------------
# 2. Arrow FixedSizeList (+w:<dim>) ingest & zero-IPC CTAS table clone
# ---------------------------------------------------------------------------


def test_v2_6_arrow_fixed_size_list_and_ctas(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=str(tmp_path / "db"), cache_dir=str(tmp_path / "cache"))
    rng = np.random.default_rng(42)
    n, dim = 2000, 128
    flat = rng.standard_normal(n * dim, dtype=np.float32)
    fsl = pa.FixedSizeListArray.from_arrays(pa.array(flat, type=pa.float32()), dim)
    tbl = pa.table({"id": pa.array(np.arange(n, dtype=np.int64)), "vec": fsl})
    con.register("tmp_fsl", tbl)

    # Zero-IPC CTAS table clone from SHM Arrow FixedSizeList table to on-disk table
    con.execute("CREATE TABLE vec_disk AS SELECT * FROM tmp_fsl")
    assert con.sql("SELECT COUNT(*) AS c FROM vec_disk").arrow().to_pydict()["c"] == [n]

    q = [round(float(x), 4) for x in rng.standard_normal(dim)]
    qlit = "[" + ",".join(str(x) for x in q) + "]"
    res_shm = con.sql(
        f"SELECT id, VEC_DOT(vec, {qlit}) AS sc FROM tmp_fsl ORDER BY sc DESC LIMIT 5"
    ).arrow()
    res_disk = con.sql(
        f"SELECT id, VEC_DOT(vec, {qlit}) AS sc FROM vec_disk ORDER BY sc DESC LIMIT 5"
    ).arrow()
    _assert_tables_close(res_shm, res_disk, rtol=1e-5, atol=1e-5)

    # Compare against NumPy reference
    mat = flat.reshape(n, dim).astype(np.float64)
    scores = mat @ np.array(q, dtype=np.float64)
    top5 = np.argsort(-scores)[:5].tolist()
    assert res_disk.to_pydict()["id"] == top5


def test_v2_6_graceful_cpu_fallback_without_gpu(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=str(tmp_path / "db"), cache_dir=str(tmp_path / "cache"))
    con.execute("CREATE TABLE t (k BIGINT, v DOUBLE)")
    con.execute("INSERT INTO t SELECT i, i * 1.5 FROM RANGE(0, 1000) AS r(i)")
    for mode in ("off", "auto", "on"):
        con.execute(f"SET gpu = '{mode}'")
        res = con.sql("SELECT COUNT(*) AS c, SUM(v) AS s FROM t").arrow()
        assert res.to_pydict()["c"] == [1000]
        assert math.isclose(res.to_pydict()["s"][0], 999 * 1000 / 2 * 1.5, rel_tol=1e-9)


# ---------------------------------------------------------------------------
# 3. Hardware CUDA GPU Differential Parity Suite (auto-runs on GPU hosts)
# ---------------------------------------------------------------------------


@pytest.mark.skipif(not HAS_CUDA_HW, reason="Requires Linux host with NVIDIA GPU, libcuda.so.1, and libwarpcc_cuda.so")
def test_v2_6_cuda_hw_vec_topk_parity(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=str(tmp_path / "db"), cache_dir=str(tmp_path / "cache"))
    rng = np.random.default_rng(123)
    n, dim = 4096, 128
    flat = rng.standard_normal(n * dim, dtype=np.float32)
    mask = np.zeros(n, dtype=bool)
    mask[7] = True  # NULL vector row to verify exact SQL NULL skipping parity
    fsl = pa.FixedSizeListArray.from_arrays(pa.array(flat, type=pa.float32()), dim, mask=pa.array(mask))
    labels = [f"item_{i}" for i in range(n)]
    cats = (np.arange(n) % 4).astype(np.int32)
    tbl = pa.table({
        "id": pa.array(np.arange(n, dtype=np.int64)),
        "cat": pa.array(cats),
        "lbl": pa.array(labels),
        "vec": fsl,
    })
    con.register("tmp_vec", tbl)
    con.execute("CREATE TABLE vecs AS SELECT * FROM tmp_vec")

    q = [round(float(x), 4) for x in rng.standard_normal(dim)]
    qlit = "[" + ",".join(str(x) for x in q) + "]"

    queries = [
        f"SELECT id, lbl, VEC_DOT(vec, {qlit}) AS sc FROM vecs ORDER BY sc DESC LIMIT 10",
        f"SELECT id, VEC_L2(vec, {qlit}) AS sc FROM vecs WHERE cat = 2 ORDER BY sc ASC LIMIT 8 OFFSET 2",
        f"SELECT id, VEC_COSINE(vec, {qlit}) AS sc FROM vecs ORDER BY sc DESC LIMIT 12",
        f"SELECT id, VEC_DOT(vec, {qlit}) AS sc FROM tmp_vec ORDER BY sc DESC LIMIT 5",
    ]
    for sql in queries:
        con.execute("SET gpu = 'off'")
        cpu_res = con.sql(sql)
        con.execute("SET gpu = 'on'")
        gpu_res = con.sql(sql)
        assert gpu_res.stats.backend == "warpcc-cuda", f"expected warpcc-cuda for: {sql}, got {gpu_res.stats.backend}"
        _assert_tables_close(cpu_res.arrow(), gpu_res.arrow(), rtol=1e-4, atol=1e-4)
        assert 7 not in gpu_res.arrow().to_pydict()["id"]


@pytest.mark.skipif(not HAS_CUDA_HW, reason="Requires Linux host with NVIDIA GPU, libcuda.so.1, and libwarpcc_cuda.so")
def test_v2_6_cuda_hw_global_and_group_agg_parity(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=str(tmp_path / "db"), cache_dir=str(tmp_path / "cache"))
    rng = np.random.default_rng(77)
    n = 50000
    # Include sentinel -1, 0, and NULL group keys
    k1 = rng.integers(-1, 500, size=n, dtype=np.int64).tolist()
    k1[0] = None
    k1[1] = -1
    k1[2] = 0
    k2a = rng.integers(-1, 20, size=n, dtype=np.int32)
    k2b = rng.integers(-1, 20, size=n, dtype=np.int32)
    k2a[5] = -1
    k2b[5] = -1
    # ALP-friendly smooth decimal floats + exact DECIMAL128 values
    f64 = np.round(rng.uniform(-100.0, 100.0, size=n), 2)
    f32 = np.round(rng.uniform(0.0, 50.0, size=n), 2).astype(np.float32)
    v_i64 = rng.integers(-1000, 1000, size=n, dtype=np.int64).tolist()
    v_i64[10] = None
    dec_vals = [Decimal(f"{(i % 1000) / 100:.2f}") if (i % 17 != 0) else None for i in range(n)]

    t_in = pa.table({
        "k1": pa.array(k1, type=pa.int64()),
        "k2a": pa.array(k2a, type=pa.int32()),
        "k2b": pa.array(k2b, type=pa.int32()),
        "v_i64": pa.array(v_i64, type=pa.int64()),
        "f64": pa.array(f64, type=pa.float64()),
        "f32": pa.array(f32, type=pa.float32()),
        "dec": pa.array(dec_vals, type=pa.decimal128(18, 2)),
        "const_c": pa.array(np.full(n, 7, dtype=np.int32)),
    })
    con.register("tmp_agg", t_in)
    con.execute("CREATE TABLE fact AS SELECT * FROM tmp_agg")

    # Empty table & all-NULL column edge cases
    con.execute("CREATE TABLE empty_t (k BIGINT, v DOUBLE)")
    t_null = pa.table({
        "k": pa.array([1, 2, 3], type=pa.int64()),
        "v": pa.array([None, None, None], type=pa.float64()),
    })
    con.register("tmp_null", t_null)
    con.execute("CREATE TABLE all_null AS SELECT * FROM tmp_null")

    queries = [
        "SELECT COUNT(*) AS c, COUNT(v_i64) AS cv, SUM(v_i64) AS si, AVG(v_i64) AS ai, MIN(v_i64) AS mni, MAX(v_i64) AS mxi FROM fact WHERE const_c = 7",
        "SELECT SUM(f64) AS sf, AVG(f32) AS af, MIN(f64) AS mnf, MAX(f64) AS mxf, SUM(dec) AS sd FROM fact WHERE f64 > -50.0 AND f64 < 50.0",
        "SELECT SUM(dec) AS sd, MIN(dec) AS mnd, MAX(dec) AS mxd FROM fact",
        "SELECT COUNT(*) AS c, SUM(v) AS s, AVG(v) AS a, MIN(v) AS mn, MAX(v) AS mx FROM empty_t",
        "SELECT COUNT(*) AS c, COUNT(v) AS cv, SUM(v) AS s, AVG(v) AS a, MIN(v) AS mn, MAX(v) AS mx FROM all_null",
        "SELECT k1, COUNT(*) AS c, SUM(v_i64) AS si, AVG(f64) AS af, MIN(v_i64) AS mni, MAX(f64) AS mxf, SUM(dec) AS sd FROM fact GROUP BY k1 ORDER BY k1 ASC NULLS FIRST LIMIT 50",
        "SELECT k2a, k2b, COUNT(*) AS c, SUM(v_i64) AS si FROM fact WHERE k2a >= -1 GROUP BY k2a, k2b ORDER BY k2a, k2b LIMIT 40",
    ]
    for sql in queries:
        con.execute("SET gpu = 'off'")
        cpu_res = con.sql(sql)
        con.execute("SET gpu = 'on'")
        gpu_res = con.sql(sql)
        assert gpu_res.stats.backend == "warpcc-cuda", f"expected warpcc-cuda for: {sql}, got {gpu_res.stats.backend}"
        _assert_tables_close(cpu_res.arrow(), gpu_res.arrow(), rtol=1e-5, atol=1e-5)

    # Verify auto_param L1 cubin cache hit on repeat template query
    con.execute("SET gpu = 'on'")
    r1 = con.sql("SELECT COUNT(*) AS c, SUM(f64) AS s FROM fact WHERE f64 > 10.0")
    assert r1.stats.backend == "warpcc-cuda"
    r2 = con.sql("SELECT COUNT(*) AS c, SUM(f64) AS s FROM fact WHERE f64 > 25.0")
    assert r2.stats.backend == "warpcc-cuda"
    assert r2.stats.cache_hit is True
    assert r2.stats.compile_ms == 0.0
    con.execute("SET gpu = 'off'")
    r2_cpu = con.sql("SELECT COUNT(*) AS c, SUM(f64) AS s FROM fact WHERE f64 > 25.0")
    _assert_tables_close(r2.arrow(), r2_cpu.arrow(), rtol=1e-5, atol=1e-5)


@pytest.mark.skipif(not HAS_CUDA_HW, reason="Requires Linux host with NVIDIA GPU, libcuda.so.1, and libwarpcc_cuda.so")
def test_v2_6_cuda_hw_sparse_join_parity(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=str(tmp_path / "db"), cache_dir=str(tmp_path / "cache"))
    rng = np.random.default_rng(99)
    # Build table with sparse 64-bit keys + duplicate keys + NULL keys
    b_keys = [1000000001, 2000000002, 2000000002, -1, 0, None] + [int(x) for x in rng.integers(1, 10**12, size=5000)]
    b_vals = [float(i % 100) for i in range(len(b_keys))]
    b_grp = [int(i % 17) for i in range(len(b_keys))]
    dim_tbl = pa.table({
        "dk": pa.array(b_keys, type=pa.int64()),
        "dv": pa.array(b_vals, type=pa.float64()),
        "dg": pa.array(b_grp, type=pa.int32()),
    })
    # Probe table matching a mix of unique, duplicate, sentinel (-1, 0), NULL, and non-matching keys
    sample_pool = [1000000001, 2000000002, -1, 0, 999999999999] + b_keys[6:200]
    p_keys = [None if i % 50 == 0 else sample_pool[i % len(sample_pool)] for i in range(40000)]
    p_vals = [float((i % 50) + 1) for i in range(40000)]
    fact_tbl = pa.table({
        "pk": pa.array(p_keys, type=pa.int64()),
        "pv": pa.array(p_vals, type=pa.float64()),
    })
    con.register("tmp_dim", dim_tbl)
    con.register("tmp_fact", fact_tbl)
    con.execute("CREATE TABLE j_dim AS SELECT * FROM tmp_dim")
    con.execute("CREATE TABLE j_fact AS SELECT * FROM tmp_fact")

    queries = [
        "SELECT COUNT(*) AS c, SUM(f.pv * d.dv) AS rev FROM j_fact f INNER JOIN j_dim d ON f.pk = d.dk",
        "SELECT d.dg, COUNT(*) AS c, SUM(f.pv + d.dv) AS tot FROM j_fact f INNER JOIN j_dim d ON f.pk = d.dk WHERE f.pv > 5.0 AND d.dv < 80.0 GROUP BY d.dg ORDER BY d.dg",
    ]
    for sql in queries:
        con.execute("SET gpu = 'off'")
        cpu_res = con.sql(sql)
        con.execute("SET gpu = 'on'")
        gpu_res = con.sql(sql)
        assert gpu_res.stats.backend == "warpcc-cuda", f"expected warpcc-cuda for: {sql}, got {gpu_res.stats.backend}"
        _assert_tables_close(cpu_res.arrow(), gpu_res.arrow(), rtol=1e-5, atol=1e-5)


@pytest.mark.skipif(not HAS_CUDA_HW, reason="Requires Linux host with NVIDIA GPU, libcuda.so.1, and libwarpcc_cuda.so")
def test_v2_6_cuda_hw_post_fork_safety(tmp_path: Path) -> None:
    import subprocess
    import sys

    # Verify PostgreSQL postmaster -> fork -> child backend model in a clean subprocess:
    # Parent opens WarpDB with gpu='auto' and executes a small OLTP query (MUST NOT call cuInit),
    # then forks two independent child backends that each initialize CUDA and execute on GPU.
    script = f"""
import os, warpdb
con = warpdb.connect(db_dir={str(tmp_path / "db")!r}, cache_dir={str(tmp_path / "cache")!r})
con.execute("CREATE TABLE pf (k BIGINT, v DOUBLE)")
con.execute("INSERT INTO pf SELECT i, i * 2.0 FROM RANGE(0, 10000) AS r(i)")
# Small query in parent under default gpu='auto' must stay on CPU (zero cuInit in postmaster)
rp = con.sql("SELECT COUNT(*) AS c, SUM(v) AS s FROM pf")
assert rp.stats.backend != "warpcc-cuda", f"unexpected GPU init on small query: {{rp.stats.backend}}"
assert rp.arrow().to_pydict()["c"] == [10000]

pids = []
for _ in range(2):
    pid = os.fork()
    if pid == 0:
        try:
            c2 = warpdb.connect(db_dir={str(tmp_path / "db")!r}, cache_dir={str(tmp_path / "cache")!r})
            c2.execute("SET gpu = 'on'")
            rc = c2.sql("SELECT COUNT(*) AS c, SUM(v) AS s FROM pf")
            ok = (rc.stats.backend == "warpcc-cuda" and rc.arrow().to_pydict()["c"] == [10000])
            os._exit(0 if ok else 2)
        except Exception:
            os._exit(3)
    pids.append(pid)

for pid in pids:
    _, status = os.waitpid(pid, 0)
    assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0, f"child failed status={{status}}"
"""
    env = os.environ.copy()
    env["PYTHONPATH"] = str(Path(__file__).resolve().parents[1] / "src")
    proc = subprocess.run([sys.executable, "-c", script], env=env, capture_output=True, text=True, timeout=60)
    assert proc.returncode == 0, f"post-fork test failed:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"


@pytest.mark.skipif(not HAS_CUDA_HW, reason="Requires Linux host with NVIDIA GPU, libcuda.so.1, and libwarpcc_cuda.so")
def test_v2_6_cuda_hw_cancel(tmp_path: Path) -> None:
    lib = get_lib()
    con = warpdb.connect(db_dir=str(tmp_path / "db"), cache_dir=str(tmp_path / "cache"))
    con.execute("CREATE TABLE big_c (k BIGINT, v DOUBLE)")
    con.execute("INSERT INTO big_c SELECT i, i * 0.5 FROM RANGE(0, 200000) AS r(i)")
    con.execute("SET gpu = 'on'")
    warm = con.sql("SELECT COUNT(*) AS c, SUM(v) AS s FROM big_c")
    assert warm.stats.backend == "warpcc-cuda"
    assert warm.arrow().to_pydict()["c"] == [200000]

    sess_ptr = con._sess

    def _cancel_soon() -> None:
        time.sleep(0.0005)
        lib.warpdb_cancel(sess_ptr)

    t = threading.Thread(target=_cancel_soon)
    t.start()
    try:
        con.sql("SELECT SUM(v * v + v) AS s FROM big_c WHERE k >= 0")
    except Exception:
        pass
    t.join()
    # Session must remain healthy after cancel attempt
    after = con.sql("SELECT COUNT(*) AS c FROM big_c")
    assert after.stats.backend == "warpcc-cuda"
    assert after.arrow().to_pydict()["c"] == [200000]
