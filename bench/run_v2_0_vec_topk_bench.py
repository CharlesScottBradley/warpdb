"""WarpDB v2.0 Filtered Vector Top-K Benchmark (100k x 128d float32 embeddings, K=10).

Compares WarpDB v2.0 fused SIMD VEC_TOPK (warpcc-jit cold & warm, ftlc subprocess warm)
against DuckDB (native FLOAT[128] array_cosine_similarity and LIST<FLOAT> list_cosine_similarity)
and NumPy (filtered matrix-vector dot + norm + argpartition), asserting exact Top-10 parity.
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import shutil
import statistics
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

import duckdb
import numpy as np
import pyarrow as pa

import warpdb


def _time_fn(fn, *, warmups: int = 2, repeats: int = 9):
    out = None
    for _ in range(warmups):
        out = fn()
    ts: List[float] = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        out = fn()
        ts.append((time.perf_counter() - t0) * 1000.0)
    return out, float(statistics.median(ts))


def _check_topk(expected: List[Tuple[int, float]], actual: List[Tuple[Any, ...]], tol: float = 1e-4) -> float:
    assert len(actual) == len(expected), f"Row count mismatch: {len(actual)} != {len(expected)}"
    max_diff = 0.0
    for i, ((eid, es), (aid, as_)) in enumerate(zip(expected, actual)):
        assert int(aid) == int(eid), f"Rank {i} id mismatch: {aid} != {eid} (scores {as_} vs {es})"
        d = abs(float(as_) - float(es))
        if d > max_diff:
            max_diff = d
        assert d <= tol, f"Rank {i} score mismatch: {as_} vs {es} (diff={d:.3e})"
    return max_diff


def run_benchmark(n_rows: int = 100_000, dim: int = 128, k: int = 10, repeats: int = 9) -> Dict[str, Any]:
    rng = np.random.default_rng(20260401)
    embs = rng.standard_normal((n_rows, dim)).astype(np.float32)
    cats = rng.integers(0, 5, size=n_rows, dtype=np.int32)
    scores_meta = rng.uniform(0.0, 100.0, size=n_rows).astype(np.float32)
    ids = np.arange(n_rows, dtype=np.int32)
    q = rng.standard_normal(dim).astype(np.float32)

    # Filter: cat = 2 AND meta_score >= 25.0 (~15% selectivity -> ~15,000 surviving vectors, scanning all 100,000 metadata rows)
    # Plus unfiltered / 20% cat = 2 scan
    qlit = "[" + ",".join(f"{float(x):.7g}" for x in q) + "]"

    offs = pa.array(np.arange(0, (n_rows + 1) * dim, dim, dtype=np.int32))
    emb_list = pa.ListArray.from_arrays(offs, pa.array(embs.ravel(), type=pa.float32()))
    emb_fixed = pa.FixedSizeListArray.from_arrays(pa.array(embs.ravel(), type=pa.float32()), dim)

    pa_tbl = pa.table({
        "id": pa.array(ids),
        "cat": pa.array(cats),
        "meta_score": pa.array(scores_meta),
        "emb": emb_list,
    })
    pa_tbl_fixed = pa.table({
        "id": pa.array(ids),
        "cat": pa.array(cats),
        "meta_score": pa.array(scores_meta),
        "emb": emb_fixed,
    })

    cache_dir = Path(tempfile.mkdtemp(prefix="warpdb_v2_vec_"))
    wcon = warpdb.connect(cache_dir / "db", backend="warpcc-jit", cache_dir=cache_dir / "bin")
    wcon.register("docs", pa_tbl)

    # Pre-warm zygote
    _ = wcon.sql("SELECT COUNT(*) FROM docs WHERE cat = 0", backend="warpcc-jit", use_cache=False).fetchall()
    _ = wcon.sql("SELECT COUNT(*) FROM docs WHERE cat = 0", backend="ftlc", use_cache=False, use_worker=False).fetchall()

    dcon = duckdb.connect(":memory:")
    dcon.register("_tmp_list", pa_tbl)
    dcon.execute("CREATE TABLE docs_list AS SELECT * FROM _tmp_list")
    dcon.unregister("_tmp_list")
    dcon.register("_tmp_fixed", pa_tbl_fixed)
    dcon.execute(f"CREATE TABLE docs_arr AS SELECT id, cat, meta_score, CAST(emb AS FLOAT[{dim}]) AS emb FROM _tmp_fixed")
    dcon.unregister("_tmp_fixed")

    workloads = [
        {
            "name": "filtered_cosine_topk10_20pct",
            "metric": "cosine",
            "where_sql": "WHERE cat = 2",
            "order_dir": "DESC",
            "warp_fn": "vec_cosine",
            "duck_list_fn": "list_cosine_similarity",
            "duck_arr_fn": "array_cosine_similarity",
            "np_mask": cats == 2,
        },
        {
            "name": "filtered_l2_topk10_15pct",
            "metric": "l2",
            "where_sql": "WHERE cat = 2 AND meta_score >= 25.0",
            "order_dir": "ASC",
            "warp_fn": "vec_l2",
            "duck_list_fn": "list_distance",
            "duck_arr_fn": "array_distance",
            "np_mask": (cats == 2) & (scores_meta >= 25.0),
        },
        {
            "name": "unfiltered_dot_topk10_100pct",
            "metric": "dot",
            "where_sql": "",
            "order_dir": "DESC",
            "warp_fn": "vec_dot",
            "duck_list_fn": "list_dot_product",
            "duck_arr_fn": "array_dot_product",
            "np_mask": np.ones(n_rows, dtype=bool),
        },
    ]

    results: Dict[str, Any] = {}
    q_norm = float(np.linalg.norm(q))

    for wl in workloads:
        wname = wl["name"]
        mask = wl["np_mask"]
        where_clause = f" {wl['where_sql']}" if wl["where_sql"] else ""
        wsql = f"SELECT id, {wl['warp_fn']}(emb, {qlit}) AS score FROM docs{where_clause} ORDER BY score {wl['order_dir']} LIMIT {k}"
        dsql_list = f"SELECT id, {wl['duck_list_fn']}(emb, {qlit}::FLOAT[]) AS score FROM docs_list{where_clause} ORDER BY score {wl['order_dir']} LIMIT {k}"
        dsql_arr = f"SELECT id, {wl['duck_arr_fn']}(emb, {qlit}::FLOAT[{dim}]) AS score FROM docs_arr{where_clause} ORDER BY score {wl['order_dir']} LIMIT {k}"

        def _numpy_run() -> List[Tuple[int, float]]:
            if wl["metric"] == "cosine":
                sub_ids = ids[mask]
                sub_e = embs[mask]
                dots = sub_e @ q
                norms = np.linalg.norm(sub_e, axis=1) * q_norm
                sc = np.where(norms > 0, dots / norms, 0.0)
                idx = np.argpartition(-sc, k)[:k]
                idx = idx[np.argsort(-sc[idx])]
                return [(int(sub_ids[i]), float(sc[i])) for i in idx]
            if wl["metric"] == "l2":
                sub_ids = ids[mask]
                sub_e = embs[mask]
                sc = np.linalg.norm(sub_e - q, axis=1)
                idx = np.argpartition(sc, k)[:k]
                idx = idx[np.argsort(sc[idx])]
                return [(int(sub_ids[i]), float(sc[i])) for i in idx]
            sub_ids = ids
            sc = embs @ q
            idx = np.argpartition(-sc, k)[:k]
            idx = idx[np.argsort(-sc[idx])]
            return [(int(sub_ids[i]), float(sc[i])) for i in idx]

        np_rows, np_ms = _time_fn(_numpy_run, warmups=2, repeats=repeats)

        # WarpDB warpcc-jit cold
        t_c0 = time.perf_counter()
        r_jit_cold = wcon.sql(wsql, backend="warpcc-jit", use_cache=False, use_worker=False)
        jit_cold_rows = r_jit_cold.fetchall()
        jit_cold_e2e_ms = (time.perf_counter() - t_c0) * 1000.0
        jit_diff = _check_topk(np_rows, jit_cold_rows)

        # Populate L1 cache & time warm
        _ = wcon.sql(wsql, backend="warpcc-jit", use_cache=True, use_worker=True).fetchall()
        jit_warm_e2e: List[float] = []
        jit_warm_exec: List[float] = []
        for _ in range(repeats):
            t0 = time.perf_counter()
            rw = wcon.sql(wsql, backend="warpcc-jit", use_cache=True, use_worker=True)
            _ = rw.fetchall()
            jit_warm_e2e.append((time.perf_counter() - t0) * 1000.0)
            jit_warm_exec.append(rw.stats.exec_ms)

        # WarpDB ftlc subprocess cold & warm
        t_fc0 = time.perf_counter()
        r_ftlc_cold = wcon.sql(wsql, backend="ftlc", use_cache=False, use_worker=False)
        _check_topk(np_rows, r_ftlc_cold.fetchall())
        ftlc_cold_e2e_ms = (time.perf_counter() - t_fc0) * 1000.0
        _ = wcon.sql(wsql, backend="ftlc", use_cache=True, use_worker=True).fetchall()
        ftlc_warm_e2e: List[float] = []
        ftlc_warm_exec: List[float] = []
        for _ in range(repeats):
            t0 = time.perf_counter()
            rw = wcon.sql(wsql, backend="ftlc", use_cache=True, use_worker=True)
            _ = rw.fetchall()
            ftlc_warm_e2e.append((time.perf_counter() - t0) * 1000.0)
            ftlc_warm_exec.append(rw.stats.exec_ms)

        # DuckDB fixed-size FLOAT[128] array & variable LIST<FLOAT>
        d_arr_rows, d_arr_ms = _time_fn(lambda: dcon.execute(dsql_arr).fetchall(), warmups=2, repeats=repeats)
        _check_topk(np_rows, d_arr_rows)
        d_list_rows, d_list_ms = _time_fn(lambda: dcon.execute(dsql_list).fetchall(), warmups=2, repeats=repeats)
        _check_topk(np_rows, d_list_rows)

        jw_e2e = float(statistics.median(jit_warm_e2e))
        jw_exec = float(statistics.median(jit_warm_exec))
        fw_e2e = float(statistics.median(ftlc_warm_e2e))
        fw_exec = float(statistics.median(ftlc_warm_exec))

        entry = {
            "rows_total": n_rows,
            "rows_matching_filter": int(mask.sum()),
            "dim": dim,
            "k": k,
            "max_score_diff_vs_numpy": float(f"{jit_diff:.3e}"),
            "warpdb_jit_cold_e2e_ms": round(jit_cold_e2e_ms, 2),
            "warpdb_jit_compile_ms": round(r_jit_cold.stats.compile_ms, 2),
            "warpdb_jit_warm_e2e_ms": round(jw_e2e, 3),
            "warpdb_jit_warm_exec_ms": round(jw_exec, 3),
            "warpdb_ftlc_cold_e2e_ms": round(ftlc_cold_e2e_ms, 2),
            "warpdb_ftlc_warm_e2e_ms": round(fw_e2e, 3),
            "warpdb_ftlc_warm_exec_ms": round(fw_exec, 3),
            "duckdb_array_ms": round(d_arr_ms, 3),
            "duckdb_list_ms": round(d_list_ms, 3),
            "numpy_ms": round(np_ms, 3),
            "speedup_jit_e2e_vs_duckdb_array": round(d_arr_ms / max(0.001, jw_e2e), 2),
            "speedup_jit_e2e_vs_duckdb_list": round(d_list_ms / max(0.001, jw_e2e), 2),
            "speedup_jit_e2e_vs_numpy": round(np_ms / max(0.001, jw_e2e), 2),
            "speedup_jit_exec_vs_duckdb_array": round(d_arr_ms / max(0.001, jw_exec), 2),
            "speedup_jit_cold_vs_ftlc_cold": round(ftlc_cold_e2e_ms / max(0.01, jit_cold_e2e_ms), 2),
        }
        results[wname] = entry
        print(
            f"{wname}: JIT warm={jw_e2e:.2f}ms (exec={jw_exec:.2f}ms, cold={jit_cold_e2e_ms:.1f}ms) | "
            f"DuckDB FLOAT[{dim}]={d_arr_ms:.2f}ms ({entry['speedup_jit_e2e_vs_duckdb_array']:.2f}x) | "
            f"DuckDB LIST={d_list_ms:.2f}ms ({entry['speedup_jit_e2e_vs_duckdb_list']:.2f}x) | "
            f"NumPy={np_ms:.2f}ms ({entry['speedup_jit_e2e_vs_numpy']:.2f}x)",
            flush=True,
        )

    wcon.close()
    dcon.close()
    shutil.rmtree(cache_dir, ignore_errors=True)
    return {
        "version": "2.0.0",
        "platform": platform.system(),
        "machine": platform.machine(),
        "cpu_count": os.cpu_count(),
        "duckdb_version": duckdb.__version__,
        "numpy_version": np.__version__,
        "n_rows": n_rows,
        "dim": dim,
        "k": k,
        "repeats": repeats,
        "workloads": results,
    }


def main() -> None:
    ap = argparse.ArgumentParser(description="Run WarpDB v2.0 Filtered VEC_TOPK Benchmark.")
    ap.add_argument("--out", type=str, required=True)
    ap.add_argument("--rows", type=int, default=100_000)
    ap.add_argument("--dim", type=int, default=128)
    ap.add_argument("--k", type=int, default=10)
    ap.add_argument("--repeats", type=int, default=9)
    args = ap.parse_args()

    payload = run_benchmark(n_rows=args.rows, dim=args.dim, k=args.k, repeats=args.repeats)
    out_p = Path(args.out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(json.dumps(payload, indent=2) + "\n")
    print(f"Saved locked VEC_TOPK benchmark to {out_p}", flush=True)


if __name__ == "__main__":
    main()
