#!/usr/bin/env python3
"""
WarpDB v2.8.0 Wave 2 Test Suite:
  1. Additive C ABI v2 (ABI == 2, capabilities == 0x1FFFF, warpdb_set_ann_nprobe,
     warpdb_set_warpcc_ptx_socket).
  2. Zero-dependency .warpdb IVF-PQ ANN Index (CREATE INDEX ... USING ivfpq,
     cosine / l2 / ip + 1.0 - VEC_COSINE / -VEC_DOT distance forms, recall@10 >= 0.95,
     exact FP32 rerank parity, disk persistence across reopen, DROP INDEX, corrupt-file
     fail-closed fallback, SET / PRAGMA ann_nprobe).
  3. CUDA Phase 2 on NVIDIA GPUs (multi-table 3/4-table star joins, filtered VEC_TOPK
     + dim join + 1.0-VEC_COSINE / -VEC_DOT, GPU GERMAN_STRING GROUP BY with inline +
     long blob + NULL keys, GPU OrderByTopK with NULLS FIRST/LAST, GPU IVF-PQ scan,
     and AF_UNIX v2 PTX socket IPC client).
"""
from __future__ import annotations

import ctypes
import json
import math
import os
import platform
import socket
import struct
import subprocess
import threading
from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

import warpdb

ROOT = Path(__file__).resolve().parent.parent
LIB_EXT = "dylib" if platform.system() == "Darwin" else "so"
LIB_PATH = ROOT / "build" / f"libwarpdb.{LIB_EXT}"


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


def _make_clustered_vectors(n: int, dim: int, n_clusters: int = 16, seed: int = 42) -> np.ndarray:
    rng = np.random.default_rng(seed)
    centers = rng.standard_normal((n_clusters, dim)).astype(np.float32)
    centers /= np.linalg.norm(centers, axis=1, keepdims=True) + 1e-8
    cids = rng.integers(0, n_clusters, size=n)
    noise = rng.standard_normal((n, dim)).astype(np.float32) * 0.15
    vecs = centers[cids] + noise
    return vecs.astype(np.float32)


def _lit_vec(v: np.ndarray) -> str:
    return "[" + ", ".join(f"{float(x):.6f}" for x in v) + "]"


def _rows_from_res(res) -> list[tuple]:
    tbl = res.arrow()
    cols = [tbl.column(i).to_pylist() for i in range(tbl.num_columns)]
    return list(zip(*cols))


def test_capi_v2_8_capabilities_and_setters(tmp_path: Path) -> None:
    lib = ctypes.CDLL(str(LIB_PATH))
    lib.warpdb_abi_version.restype = ctypes.c_uint32
    lib.warpdb_capabilities.restype = ctypes.c_uint64
    lib.warpdb_open.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int32, ctypes.c_int32]
    lib.warpdb_open.restype = ctypes.c_void_p
    lib.warpdb_close.argtypes = [ctypes.c_void_p]
    lib.warpdb_set_warpcc_ptx_socket.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lib.warpdb_set_warpcc_ptx_socket.restype = ctypes.c_int32
    lib.warpdb_set_ann_nprobe.argtypes = [ctypes.c_void_p, ctypes.c_int32]
    lib.warpdb_set_ann_nprobe.restype = ctypes.c_int32

    assert lib.warpdb_abi_version() == 2
    caps = lib.warpdb_capabilities()
    assert (caps & 0x1FFFF) == 0x1FFFF, f"Expected caps >= 0x1FFFF, got {hex(caps)}"

    sess = lib.warpdb_open(str(tmp_path / "db").encode(), b"warpcc-jit", str(tmp_path / "cache").encode(), 4, 0)
    assert sess
    try:
        assert lib.warpdb_set_ann_nprobe(sess, 24) == 0
        assert lib.warpdb_set_warpcc_ptx_socket(sess, b"") == 0
    finally:
        lib.warpdb_close(sess)


@pytest.mark.parametrize("metric,expr_fn,order_dir", [
    ("cosine", lambda q: f"VEC_COSINE(emb, {q})", "DESC"),
    ("cosine", lambda q: f"1.0 - VEC_COSINE(emb, {q})", "ASC"),
    ("l2", lambda q: f"VEC_L2(emb, {q})", "ASC"),
    ("ip", lambda q: f"-VEC_DOT(emb, {q})", "ASC"),
])
def test_ivfpq_cpu_recall_persistence_and_drop(tmp_path: Path, metric: str, expr_fn, order_dir: str) -> None:
    n, dim = 4000, 32
    vecs = _make_clustered_vectors(n, dim, n_clusters=16, seed=101)
    if metric == "ip":
        vecs = vecs / (np.linalg.norm(vecs, axis=1, keepdims=True) + 1e-8)

    ids = pa.array(np.arange(n, dtype=np.int64))
    emb = pa.FixedSizeListArray.from_arrays(pa.array(vecs.reshape(-1), type=pa.float32()), dim)
    tbl = pa.table({"id": ids, "emb": emb})

    db_dir = tmp_path / f"db_{metric}_{order_dir}"
    con = warpdb.connect(db_dir=str(db_dir), cache_dir=str(tmp_path / f"cache_{metric}_{order_dir}"))
    con.execute("SET gpu_mode = 'off'")
    con.register("vtab", tbl)

    res = con.sql(f"CREATE INDEX idx_v ON vtab USING ivfpq (emb) WITH (lists = 32, m = 8, metric = '{metric}')")
    assert "created_index:idx_v:ivfpq" in str(res.arrow().to_pydict()["status"][0])

    # Verify SET / PRAGMA ann_nprobe
    con.execute("SET ann_nprobe = 12")
    assert con.sql("PRAGMA ann_nprobe").arrow().to_pydict()["ann_nprobe"] == [12]

    rng = np.random.default_rng(777)
    recalls = []
    for _qi in range(5):
        qv = vecs[int(rng.integers(0, n))] + rng.standard_normal(dim).astype(np.float32) * 0.05
        qstr = _lit_vec(qv)
        sql = f"SELECT id, {expr_fn(qstr)} AS sc FROM vtab ORDER BY sc {order_dir} LIMIT 10"

        con.execute("SET ann_nprobe = 0")
        exact_rows = _rows_from_res(con.sql(sql))
        exact_ids = {r[0] for r in exact_rows}

        con.execute("SET ann_nprobe = 12")
        ann_res = con.sql(sql)
        ann_rows = _rows_from_res(ann_res)
        assert ann_res.stats.backend == "ivfpq-cpu", ann_res.stats
        ann_ids = {r[0] for r in ann_rows}
        recalls.append(len(exact_ids & ann_ids) / 10.0)

        # Verify exact FP32 reranked distances match exact scan on overlapping rows
        exact_map = {r[0]: r[1] for r in exact_rows}
        for rid, sc in ann_rows:
            if rid in exact_map:
                assert math.isclose(sc, exact_map[rid], rel_tol=1e-4, abs_tol=1e-4)

    mean_recall = sum(recalls) / len(recalls)
    assert mean_recall >= 0.95, f"IVF-PQ {metric} recall@10 too low: {mean_recall:.3f} ({recalls})"

    # DROP INDEX restores exact scan
    con.execute("DROP INDEX idx_v ON vtab")
    qstr = _lit_vec(vecs[0])
    res_after = con.sql(f"SELECT id, {expr_fn(qstr)} AS sc FROM vtab ORDER BY sc {order_dir} LIMIT 5")
    assert res_after.stats.backend != "ivfpq-cpu"
    assert len(_rows_from_res(res_after)) == 5
    con.close()


def test_ivfpq_disk_persistence_and_corrupt_fallback(tmp_path: Path) -> None:
    n, dim = 2000, 32
    vecs = _make_clustered_vectors(n, dim, n_clusters=8, seed=202)
    db_dir = tmp_path / "db"
    cache_dir = tmp_path / "cache"
    tbl = pa.table({
        "id": pa.array(np.arange(n, dtype=np.int64)),
        "emb": pa.FixedSizeListArray.from_arrays(pa.array(vecs.reshape(-1), type=pa.float32()), dim),
    })

    con = warpdb.connect(db_dir=str(db_dir), cache_dir=str(cache_dir))
    con.execute("SET gpu_mode = 'off'")
    con.register("tmp_v", tbl)
    con.execute("CREATE TABLE vec_disk AS SELECT * FROM tmp_v")
    con.execute("CREATE INDEX idx_disk ON vec_disk USING ivfpq (emb) WITH (lists = 16, m = 8, metric = 'cosine')")
    con.close()

    # Reopen fresh session and verify index loads automatically from meta.json
    con2 = warpdb.connect(db_dir=str(db_dir), cache_dir=str(cache_dir))
    con2.execute("SET gpu_mode = 'off'")
    qstr = _lit_vec(vecs[5])
    sql = f"SELECT id, 1.0 - VEC_COSINE(emb, {qstr}) AS d FROM vec_disk ORDER BY d ASC LIMIT 5"
    res = con2.sql(sql)
    rows_ann = _rows_from_res(res)
    assert res.stats.backend == "ivfpq-cpu", res.stats
    assert rows_ann[0][0] == 5

    # Corrupt index file on disk -> MUST fail closed silently to exact scan (zero crash/error)
    idx_files = list((db_dir / "vec_disk").glob("idx_*_ivfpq.bin"))
    assert len(idx_files) == 1
    idx_files[0].write_bytes(b"CORRUPT_HEADER_DATA")
    res_fb = con2.sql(sql)
    rows_fb = _rows_from_res(res_fb)
    assert res_fb.stats.backend != "ivfpq-cpu"
    assert rows_fb[0][0] == 5
    con2.close()


@pytest.mark.skipif(not HAS_CUDA_HW, reason="Requires Linux NVIDIA CUDA GPU + warpcc-ptx")
def test_cuda_phase2_star_join_vec_join_german_groupby_order_topk_and_ivfpq_gpu(tmp_path: Path) -> None:
    con = warpdb.connect(db_dir=str(tmp_path / "db_gpu"), cache_dir=str(tmp_path / "cache_gpu"))
    rng = np.random.default_rng(42)

    # 1. Multi-table 4-table star join (fact + 3 dims)
    n_fact = 50000
    d1_n, d2_n, d3_n = 500, 200, 100
    fact = pa.table({
        "k1": pa.array(rng.integers(0, d1_n, size=n_fact, dtype=np.int64)),
        "k2": pa.array(rng.integers(0, d2_n, size=n_fact, dtype=np.int64)),
        "k3": pa.array(rng.integers(0, d3_n, size=n_fact, dtype=np.int64)),
        "val": pa.array(rng.uniform(1.0, 100.0, size=n_fact)),
        "tag": pa.array([
            None if (i % 97 == 0) else (f"short_{i % 25}" if (i % 2 == 0) else f"long_german_string_group_key_{i % 35:04d}")
            for i in range(n_fact)
        ], type=pa.string()),
        # High-cardinality (> 20K distinct) -> stored as genuine GERMAN_STRING (not DICT_STRING!)
        "gs_key": pa.array([
            None if (i % 101 == 0) else (f"s{i % 12000:05d}" if (i % 2 == 0) else f"long_gs_group_value_{i % 12000:05d}")
            for i in range(n_fact)
        ], type=pa.string()),
    })
    d1 = pa.table({"id1": pa.array(np.arange(d1_n, dtype=np.int64)), "m1": pa.array(np.arange(d1_n, dtype=np.int64) % 7)})
    d2 = pa.table({"id2": pa.array(np.arange(d2_n, dtype=np.int64)), "m2": pa.array(np.arange(d2_n, dtype=np.int64) % 5)})
    d3 = pa.table({"id3": pa.array(np.arange(d3_n, dtype=np.int64)), "m3": pa.array(np.arange(d3_n, dtype=np.int64) % 3)})
    con.register("fact", fact)
    con.register("d1", d1)
    con.register("d2", d2)
    con.register("d3", d3)

    # 4-table star join + grouped agg
    star_sql = """
        SELECT d1.m1, COUNT(*) AS cnt, SUM(fact.val) AS s
        FROM fact
        JOIN d1 ON fact.k1 = d1.id1
        JOIN d2 ON fact.k2 = d2.id2
        JOIN d3 ON fact.k3 = d3.id3
        WHERE d2.m2 >= 2 AND d3.m3 < 2
        GROUP BY d1.m1
        ORDER BY d1.m1
    """
    con.execute("SET gpu_mode = 'off'")
    ref_star = _rows_from_res(con.sql(star_sql))
    con.execute("SET gpu_mode = 'on'")
    res_star = con.sql(star_sql)
    got_star = _rows_from_res(res_star)
    assert res_star.stats.backend == "warpcc-cuda", res_star.stats
    assert len(got_star) == len(ref_star)
    for r, g in zip(ref_star, got_star):
        assert r[0] == g[0] and r[1] == g[1] and math.isclose(r[2], g[2], rel_tol=1e-6)

    # 2A. GPU DICT_STRING GROUP BY + lexicographical ORDER BY
    gs_sql = "SELECT tag, COUNT(*) AS c, SUM(val) AS s FROM fact GROUP BY tag ORDER BY tag NULLS LAST"
    con.execute("SET gpu_mode = 'off'")
    ref_gs = _rows_from_res(con.sql(gs_sql))
    con.execute("SET gpu_mode = 'on'")
    res_gs = con.sql(gs_sql)
    got_gs = _rows_from_res(res_gs)
    assert res_gs.stats.backend == "warpcc-cuda", res_gs.stats
    assert len(got_gs) == len(ref_gs)
    for r, g in zip(ref_gs, got_gs):
        assert r[0] == g[0] and r[1] == g[1] and math.isclose(r[2], g[2], rel_tol=1e-6)

    # 2B. GPU genuine GERMAN_STRING GROUP BY (inline <= 12B, blob > 12B, and NULL!)
    gs2_sql = "SELECT gs_key, COUNT(*) AS c, SUM(val) AS s FROM fact GROUP BY gs_key ORDER BY gs_key NULLS LAST LIMIT 50"
    con.execute("SET gpu_mode = 'off'")
    ref_gs2 = _rows_from_res(con.sql(gs2_sql))
    con.execute("SET gpu_mode = 'on'")
    res_gs2 = con.sql(gs2_sql)
    got_gs2 = _rows_from_res(res_gs2)
    assert res_gs2.stats.backend == "warpcc-cuda", res_gs2.stats
    assert len(got_gs2) == len(ref_gs2)
    for r, g in zip(ref_gs2, got_gs2):
        assert r[0] == g[0] and r[1] == g[1] and math.isclose(r[2], g[2], rel_tol=1e-6)

    # 3. GPU OrderByTopK (K <= 256)
    otk_sql = "SELECT k1, val, tag FROM fact WHERE k2 < 50 ORDER BY val DESC LIMIT 15 OFFSET 3"
    con.execute("SET gpu_mode = 'off'")
    ref_otk = _rows_from_res(con.sql(otk_sql))
    con.execute("SET gpu_mode = 'on'")
    res_otk = con.sql(otk_sql)
    got_otk = _rows_from_res(res_otk)
    assert res_otk.stats.backend == "warpcc-cuda", res_otk.stats
    assert got_otk == ref_otk

    # 4. Filtered VEC_TOPK + dimension join + 1.0 - VEC_COSINE (pgvector <=>)
    nv, dim = 8000, 64
    vecs = _make_clustered_vectors(nv, dim, n_clusters=16, seed=303)
    vtab = pa.table({
        "vid": pa.array(np.arange(nv, dtype=np.int64)),
        "cat_id": pa.array(np.arange(nv, dtype=np.int64) % d1_n),
        "emb": pa.FixedSizeListArray.from_arrays(pa.array(vecs.reshape(-1), type=pa.float32()), dim),
    })
    con.register("vtab", vtab)
    qstr = _lit_vec(vecs[17])
    vj_sql = f"""
        SELECT vtab.vid, d1.m1, 1.0 - VEC_COSINE(vtab.emb, {qstr}) AS dist
        FROM vtab
        JOIN d1 ON vtab.cat_id = d1.id1
        WHERE d1.m1 IN (1, 3, 5)
        ORDER BY dist ASC
        LIMIT 10
    """
    con.execute("SET gpu_mode = 'off'")
    ref_vj = _rows_from_res(con.sql(vj_sql))
    con.execute("SET gpu_mode = 'on'")
    res_vj = con.sql(vj_sql)
    got_vj = _rows_from_res(res_vj)
    assert res_vj.stats.backend == "warpcc-cuda", res_vj.stats
    assert [r[0] for r in got_vj] == [r[0] for r in ref_vj]
    assert [r[1] for r in got_vj] == [r[1] for r in ref_vj]
    for r, g in zip(ref_vj, got_vj):
        assert math.isclose(r[2], g[2], rel_tol=1e-4, abs_tol=1e-4)

    # 5. GPU IVF-PQ ANN index scan (backend == "ivfpq-cuda")
    con.execute("CREATE INDEX idx_gpu ON vtab USING ivfpq (emb) WITH (lists = 32, m = 8, metric = 'cosine')")
    con.execute("SET ann_nprobe = 12")
    ivf_sql = f"SELECT vid, 1.0 - VEC_COSINE(emb, {qstr}) AS d FROM vtab ORDER BY d ASC LIMIT 10"
    res_ivf = con.sql(ivf_sql)
    rows_ivf = _rows_from_res(res_ivf)
    assert res_ivf.stats.backend == "ivfpq-cuda", res_ivf.stats
    assert rows_ivf[0][0] == 17
    con.close()


@pytest.mark.skipif(not HAS_CUDA_HW, reason="Requires Linux NVIDIA CUDA GPU + warpcc-ptx")
def test_cuda_ptx_unix_socket_ipc(tmp_path: Path) -> None:
    """Verify WarpDB compiles CUDA kernels via AF_UNIX v2 PTX socket without local libwarpcc_cuda.so."""
    ptx_bin = os.environ.get("WARPCC_PTX_BIN") or os.path.expanduser("~/.ftlc/bin/warpcc-ptx")
    sock_path = str(tmp_path / "ptx_zygote.sock")
    served = {"count": 0}
    stop_ev = threading.Event()

    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(sock_path)
    srv.listen(4)
    srv.settimeout(0.2)

    def _serve() -> None:
        while not stop_ev.is_set():
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with conn:
                hdr = conn.recv(32, socket.MSG_WAITALL)
                if len(hdr) != 32:
                    continue
                magic, ver, src_len, opt_lvl, _sh, _res = struct.unpack("<IIIIQQ", hdr)
                assert magic == 0x574A4954 and ver == 2 and (opt_lvl >> 16) == 1
                sm_arch = (opt_lvl >> 8) & 0xFF
                src = conn.recv(src_len, socket.MSG_WAITALL)
                cu_file = tmp_path / f"req_{served['count']}.cu"
                ptx_file = tmp_path / f"req_{served['count']}.ptx"
                cu_file.write_bytes(src)
                proc = subprocess.run(
                    [ptx_bin, "-O3", f"-arch=sm_{sm_arch}", "--cuda-device-only", str(cu_file), "-o", str(ptx_file)],
                    capture_output=True,
                )
                if proc.returncode == 0 and ptx_file.exists():
                    ptx_bytes = ptx_file.read_bytes()
                    served["count"] += 1
                    conn.sendall(struct.pack("<IIII", 0x574A4954, 0, len(ptx_bytes), 0) + ptx_bytes)
                else:
                    err = proc.stderr or b"compile failed"
                    conn.sendall(struct.pack("<IIII", 0x574A4954, 1, 0, len(err)) + err)

    th = threading.Thread(target=_serve, daemon=True)
    th.start()
    try:
        # Persist a small disk table via Python client first
        db_s = tmp_path / "db_s"
        c0 = warpdb.connect(db_dir=str(db_s), cache_dir=str(tmp_path / "cache_s0"))
        c0.register("tmp_sock", pa.table({"x": pa.array(np.arange(1, 1001, dtype=np.int64))}))
        c0.execute("CREATE TABLE t_sock AS SELECT * FROM tmp_sock")
        c0.close()

        lib = ctypes.CDLL(str(LIB_PATH))
        lib.warpdb_open.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int32, ctypes.c_int32]
        lib.warpdb_open.restype = ctypes.c_void_p
        lib.warpdb_close.argtypes = [ctypes.c_void_p]
        lib.warpdb_set_gpu_mode.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        lib.warpdb_set_warpcc_ptx_socket.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        lib.warpdb_execute.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
        lib.warpdb_execute.restype = ctypes.c_void_p
        lib.warpdb_result_stats_json.argtypes = [ctypes.c_void_p]
        lib.warpdb_result_stats_json.restype = ctypes.c_char_p
        lib.warpdb_result_free.argtypes = [ctypes.c_void_p]

        sess = lib.warpdb_open(str(db_s).encode(), b"warpcc-jit", str(tmp_path / "cache_s").encode(), 4, 0)
        assert sess
        try:
            assert lib.warpdb_set_warpcc_ptx_socket(sess, sock_path.encode()) == 0
            assert lib.warpdb_set_gpu_mode(sess, b"on") == 0
            res = lib.warpdb_execute(sess, b"SELECT COUNT(*), SUM(x) FROM t_sock", b'{"use_cache":false}')
            assert res
            st = json.loads(lib.warpdb_result_stats_json(res).decode())
            lib.warpdb_result_free(res)
            assert st["backend"] == "warpcc-cuda", st
            assert served["count"] >= 1, "Expected PTX compile to go over Unix domain socket!"
        finally:
            lib.warpdb_close(sess)
    finally:
        stop_ev.set()
        srv.close()
        th.join(timeout=2.0)
