"""WarpDB v2.4.0 Track A (Auto-Parameterized WJIT Cache) & Track B (ALP + FSST Codecs) Benchmarks.

Produces clean, leak-free JSON artifacts for:
  - Track A: 100-query varying-literal suite (auto_parameterize=on vs off vs DuckDB)
  - Track B: ALP_F64 / ALP_F32 float compression & STR_FSST string compression + TPC-H SF1/SF10 storage
"""

from __future__ import annotations

import argparse
import datetime as dt
import gc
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
from warpdb.storage import open_table, write_arrow_table

REPO_ROOT = Path(__file__).resolve().parent.parent
TPCH_TABLES = ["region", "nation", "supplier", "part", "partsupp", "customer", "orders", "lineitem"]


def _dir_size_bytes(p: Path) -> int:
    if not p.exists():
        return 0
    if p.is_file():
        return p.stat().st_size
    return sum(f.stat().st_size for f in p.rglob("*") if f.is_file() and not f.name.startswith("."))


def ensure_tpch_v24(sf: int, data_dir: Path) -> Tuple[Path, Path, Path]:
    sf_dir = data_dir / f"tpch_sf{sf}"
    duck_path = sf_dir / f"tpch_sf{sf}.duckdb"
    v3_dir = sf_dir / "warpdb_v3"
    v24_dir = sf_dir / "warpdb_v24"
    ready_flag = v24_dir / "_READY_V24"
    if not ready_flag.exists():
        if v24_dir.exists():
            shutil.rmtree(v24_dir)
        v24_dir.mkdir(parents=True, exist_ok=True)
        for t in TPCH_TABLES:
            arr = open_table(v3_dir / t, name=t).to_arrow()
            write_arrow_table(arr, v24_dir / t, name=t, compress=True)
            del arr
            gc.collect()
        ready_flag.write_text("ok\n")
    return duck_path, v3_dir, v24_dir


def run_autoparam_bench(data_dir: Path, sf: int, n_queries: int = 100) -> Dict[str, Any]:
    duck_path, _, v24_dir = ensure_tpch_v24(sf, data_dir)
    base_d = dt.date(1993, 1, 1)
    priorities = ["1-URGENT", "2-HIGH", "3-MEDIUM", "4-NOT SPECIFIED", "5-LOW"]
    queries: List[str] = []
    for k in range(n_queries):
        d_lo = base_d + dt.timedelta(days=(k * 17) % 1500)
        d_hi = d_lo + dt.timedelta(days=90)
        prio = priorities[k % len(priorities)]
        c_lo = 1 + (k * 1000) % 50000
        c_hi = c_lo + 40000
        queries.append(
            f"SELECT o_orderstatus, COUNT(*) AS cnt, SUM(o_totalprice) AS rev "
            f"FROM orders "
            f"WHERE o_orderdate >= DATE '{d_lo.isoformat()}' AND o_orderdate < DATE '{d_hi.isoformat()}' "
            f"AND o_orderpriority = '{prio}' "
            f"AND o_custkey BETWEEN {c_lo} AND {c_hi} "
            f"GROUP BY o_orderstatus ORDER BY o_orderstatus"
        )

    # DuckDB baseline
    dcon = duckdb.connect(str(duck_path), read_only=True)
    dcon.execute(queries[0]).fetchall()  # warm page cache
    d_lat: List[float] = []
    t0 = time.perf_counter()
    for q in queries:
        qs = time.perf_counter()
        dcon.execute(q).fetchall()
        d_lat.append((time.perf_counter() - qs) * 1000.0)
    duck_total_ms = (time.perf_counter() - t0) * 1000.0
    dcon.close()

    # WarpDB auto_parameterize = ON (empty cache)
    with tempfile.TemporaryDirectory(prefix="wdb_ap_on_") as cdir:
        wcon = warpdb.connect(db_dir=v24_dir, backend="warpcc-jit", cache_dir=Path(cdir))
        wcon.sql("SET auto_parameterize = on")
        on_lat: List[float] = []
        on_compiles = 0
        on_hits = 0
        on_compile_ms = 0.0
        on_results = []
        t0 = time.perf_counter()
        for idx, q in enumerate(queries):
            qs = time.perf_counter()
            r = wcon.sql(q)
            rows = r.fetchall()
            on_lat.append((time.perf_counter() - qs) * 1000.0)
            if r.stats.cache_hit:
                on_hits += 1
            else:
                on_compiles += 1
                on_compile_ms += r.stats.compile_ms
            if idx < 5:
                on_results.append(rows)
        on_total_ms = (time.perf_counter() - t0) * 1000.0
        wcon.close()

    # WarpDB auto_parameterize = OFF (empty cache)
    with tempfile.TemporaryDirectory(prefix="wdb_ap_off_") as cdir:
        wcon = warpdb.connect(db_dir=v24_dir, backend="warpcc-jit", cache_dir=Path(cdir))
        wcon.sql("SET auto_parameterize = off")
        off_lat: List[float] = []
        off_compiles = 0
        off_hits = 0
        off_compile_ms = 0.0
        t0 = time.perf_counter()
        for idx, q in enumerate(queries):
            qs = time.perf_counter()
            r = wcon.sql(q)
            rows = r.fetchall()
            off_lat.append((time.perf_counter() - qs) * 1000.0)
            if r.stats.cache_hit:
                off_hits += 1
            else:
                off_compiles += 1
                off_compile_ms += r.stats.compile_ms
            if idx < 5:
                assert len(rows) == len(on_results[idx]), f"Parity mismatch at query {idx}"
        off_total_ms = (time.perf_counter() - t0) * 1000.0
        wcon.close()

    return {
        "scale_factor": sf,
        "num_queries": n_queries,
        "auto_param_on": {
            "total_ms": round(on_total_ms, 2),
            "median_query_ms": round(float(statistics.median(on_lat)), 3),
            "first_query_ms": round(on_lat[0], 2),
            "median_hit_ms": round(float(statistics.median(on_lat[1:])), 3),
            "compiles": on_compiles,
            "cache_hits": on_hits,
            "compile_ms_total": round(on_compile_ms, 2),
        },
        "auto_param_off": {
            "total_ms": round(off_total_ms, 2),
            "median_query_ms": round(float(statistics.median(off_lat)), 3),
            "compiles": off_compiles,
            "cache_hits": off_hits,
            "compile_ms_total": round(off_compile_ms, 2),
        },
        "duckdb": {
            "total_ms": round(duck_total_ms, 2),
            "median_query_ms": round(float(statistics.median(d_lat)), 3),
        },
        "speedup_on_vs_off": round(off_total_ms / max(0.001, on_total_ms), 2),
        "speedup_on_vs_duckdb": round(duck_total_ms / max(0.001, on_total_ms), 2),
    }


def run_codecs_bench(data_dir: Path, sfs: List[int]) -> Dict[str, Any]:
    tpch_storage: Dict[str, Any] = {}
    for sf in sfs:
        duck_path, v3_dir, v24_dir = ensure_tpch_v24(sf, data_dir)
        b_duck = _dir_size_bytes(duck_path)
        b_v3 = _dir_size_bytes(v3_dir)
        b_v24 = _dir_size_bytes(v24_dir)
        b_v2 = _dir_size_bytes(data_dir / f"tpch_sf{sf}" / "warpdb")
        col_breakdown: Dict[str, Any] = {}
        for t in TPCH_TABLES:
            m24 = json.loads((v24_dir / t / "table.meta.json").read_text())
            m3 = json.loads((v3_dir / t / "table.meta.json").read_text())
            m3_map = {c["name"]: c for c in m3["columns"]}
            for c in m24["columns"]:
                if c["phys_encoding"] in ("STR_FSST", "ALP_F64", "ALP_F32"):
                    p24 = v24_dir / t / c["data_file"]
                    sz24 = p24.stat().st_size if p24.exists() else 0
                    c3 = m3_map.get(c["name"], {})
                    sz3 = 0
                    if c3.get("data_file"):
                        p3 = v3_dir / t / c3["data_file"]
                        if p3.exists():
                            sz3 += p3.stat().st_size
                    if c3.get("blob_file"):
                        b3 = v3_dir / t / c3["blob_file"]
                        if b3.exists():
                            sz3 += b3.stat().st_size
                    col_breakdown[f"{t}.{c['name']}"] = {
                        "v3_encoding": c3.get("phys_encoding", "RAW"),
                        "v24_encoding": c["phys_encoding"],
                        "v3_mib": round(sz3 / 1048576.0, 2),
                        "v24_mib": round(sz24 / 1048576.0, 2),
                        "ratio_v3_over_v24": round(sz3 / max(1, sz24), 3),
                    }
        entry: Dict[str, Any] = {
            "duckdb_mib": round(b_duck / 1048576.0, 2),
            "warpdb_v3_mib": round(b_v3 / 1048576.0, 2),
            "warpdb_v24_mib": round(b_v24 / 1048576.0, 2),
            "saved_vs_v3_mib": round((b_v3 - b_v24) / 1048576.0, 2),
            "v3_vs_duckdb_ratio": round(b_v3 / max(1, b_duck), 3),
            "v24_vs_duckdb_ratio": round(b_v24 / max(1, b_duck), 3),
            "columns": col_breakdown,
        }
        if b_v2 > 0:
            entry["warpdb_v2_mib"] = round(b_v2 / 1048576.0, 2)
            entry["v2_to_v24_ratio"] = round(b_v2 / max(1, b_v24), 3)
        tpch_storage[f"sf{sf}"] = entry

    # Synthetic telemetry/scientific ALP_F64, ALP_F32 & URL/text STR_FSST codec shootout (1M rows)
    n = 1_000_000
    rng = np.random.default_rng(2026)
    # High-precision decimal telemetry exceeding SCALED_I32 range (triggers ALP_F64)
    f64_sci = np.round(rng.uniform(1e9, 1e9 + 25000.0, size=n), 2).astype(np.float64)
    f32_sci = np.round(rng.uniform(-500.0, 500.0, size=n), 2).astype(np.float32)
    # Realistic URL/log strings (triggers STR_FSST)
    regions = ["us-east-1", "us-west-2", "eu-central-1", "ap-northeast-1"]
    services = ["checkout", "inventory", "billing", "analytics", "search", "recommendations"]
    urls = [
        f"https://api.example.com/v2/{regions[i & 3]}/{services[i % 6]}/orders/{100000 + (i % 50000)}?status=ok"
        for i in range(n)
    ]

    with tempfile.TemporaryDirectory(prefix="wdb_codec_bench_") as tmp:
        tp = Path(tmp)
        tbl = pa.table({
            "id": pa.array(np.arange(n, dtype=np.int32)),
            "f64_sci": pa.array(f64_sci, type=pa.float64()),
            "f32_sci": pa.array(f32_sci, type=pa.float32()),
            "url": pa.array(urls, type=pa.string()),
        })
        t0 = time.perf_counter()
        write_arrow_table(tbl, tp / "raw", name="raw", compress=False)
        t_raw_w = (time.perf_counter() - t0) * 1000.0

        t0 = time.perf_counter()
        write_arrow_table(tbl, tp / "comp", name="comp", compress=True)
        t_comp_w = (time.perf_counter() - t0) * 1000.0

        m_comp = json.loads((tp / "comp" / "table.meta.json").read_text())
        encs = {c["name"]: c["phys_encoding"] for c in m_comp["columns"]}

        raw_f64_b = (tp / "raw" / "col_1.data.bin").stat().st_size
        alp_f64_b = (tp / "comp" / "col_1.data.bin").stat().st_size
        raw_f32_b = (tp / "raw" / "col_2.data.bin").stat().st_size
        alp_f32_b = (tp / "comp" / "col_2.data.bin").stat().st_size
        raw_str_b = (tp / "raw" / "col_3.data.bin").stat().st_size + (tp / "raw" / "col_3.blob.bin").stat().st_size
        fsst_str_b = (tp / "comp" / "col_3.data.bin").stat().st_size

        w_raw = warpdb.connect(db_dir=tp, backend="warpcc-jit", cache_dir=tp / "c_raw")
        w_comp = warpdb.connect(db_dir=tp, backend="warpcc-jit", cache_dir=tp / "c_comp")

        def _med(con, q: str) -> float:
            con.sql(q).fetchall()
            ts = []
            for _ in range(5):
                s = time.perf_counter()
                con.sql(q).fetchall()
                ts.append((time.perf_counter() - s) * 1000.0)
            return round(float(statistics.median(ts)), 3)

        target_url = urls[12345]
        alp_f64_scan_raw_ms = _med(w_raw, "SELECT SUM(f64_sci) FROM raw")
        alp_f64_scan_comp_ms = _med(w_comp, "SELECT SUM(f64_sci) FROM comp")
        alp_f32_scan_raw_ms = _med(w_raw, "SELECT SUM(f32_sci) FROM raw")
        alp_f32_scan_comp_ms = _med(w_comp, "SELECT SUM(f32_sci) FROM comp")
        fsst_eq_raw_ms = _med(w_raw, f"SELECT COUNT(*) FROM raw WHERE url = '{target_url}'")
        fsst_eq_comp_ms = _med(w_comp, f"SELECT COUNT(*) FROM comp WHERE url = '{target_url}'")
        fsst_pfx_raw_ms = _med(w_raw, "SELECT COUNT(*) FROM raw WHERE url LIKE 'https://api.example.com/v2/eu-central-1/%'")
        fsst_pfx_comp_ms = _med(w_comp, "SELECT COUNT(*) FROM comp WHERE url LIKE 'https://api.example.com/v2/eu-central-1/%'")
        fsst_topk_raw_ms = _med(w_raw, "SELECT id, url FROM raw ORDER BY id DESC LIMIT 20")
        fsst_topk_comp_ms = _med(w_comp, "SELECT id, url FROM comp ORDER BY id DESC LIMIT 20")

        w_raw.close()
        w_comp.close()

    return {
        "tpch_storage": tpch_storage,
        "synthetic_1m": {
            "rows": n,
            "encodings": encs,
            "write_raw_ms": round(t_raw_w, 2),
            "write_compressed_ms": round(t_comp_w, 2),
            "alp_f64": {
                "raw_mib": round(raw_f64_b / 1048576.0, 2),
                "compressed_mib": round(alp_f64_b / 1048576.0, 2),
                "compression_ratio": round(raw_f64_b / max(1, alp_f64_b), 2),
                "sum_raw_ms": alp_f64_scan_raw_ms,
                "sum_alp_ms": alp_f64_scan_comp_ms,
            },
            "alp_f32": {
                "raw_mib": round(raw_f32_b / 1048576.0, 2),
                "compressed_mib": round(alp_f32_b / 1048576.0, 2),
                "compression_ratio": round(raw_f32_b / max(1, alp_f32_b), 2),
                "sum_raw_ms": alp_f32_scan_raw_ms,
                "sum_alp_ms": alp_f32_scan_comp_ms,
            },
            "str_fsst": {
                "raw_gs_plus_blob_mib": round(raw_str_b / 1048576.0, 2),
                "compressed_mib": round(fsst_str_b / 1048576.0, 2),
                "compression_ratio": round(raw_str_b / max(1, fsst_str_b), 2),
                "eq_raw_ms": fsst_eq_raw_ms,
                "eq_fsst_ms": fsst_eq_comp_ms,
                "prefix_like_raw_ms": fsst_pfx_raw_ms,
                "prefix_like_fsst_ms": fsst_pfx_comp_ms,
                "topk_raw_ms": fsst_topk_raw_ms,
                "topk_fsst_ms": fsst_topk_comp_ms,
            },
        },
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--data-dir", type=Path, default=REPO_ROOT / "data")
    ap.add_argument("--sfs", type=int, nargs="+", default=[1, 10])
    ap.add_argument("--autoparam-out", type=Path, required=True)
    ap.add_argument("--codecs-out", type=Path, required=True)
    args = ap.parse_args()

    meta = {
        "version": warpdb.__version__,
        "platform": platform.system(),
        "machine": platform.machine(),
        "cpu_count": os.cpu_count() or 1,
        "duckdb_version": duckdb.__version__,
    }

    ap_res = {**meta, "results": {}}
    for sf in args.sfs:
        print(f"Running Track A 100-query auto-param benchmark (SF{sf})...", flush=True)
        ap_res["results"][f"sf{sf}"] = run_autoparam_bench(args.data_dir, sf, n_queries=100)
        r = ap_res["results"][f"sf{sf}"]
        print(
            f"  SF{sf}: ON={r['auto_param_on']['total_ms']}ms ({r['auto_param_on']['compiles']} compile, {r['auto_param_on']['cache_hits']} hits) "
            f"vs OFF={r['auto_param_off']['total_ms']}ms ({r['speedup_on_vs_off']}x) vs DuckDB={r['duckdb']['total_ms']}ms ({r['speedup_on_vs_duckdb']}x)",
            flush=True,
        )
    args.autoparam_out.parent.mkdir(parents=True, exist_ok=True)
    args.autoparam_out.write_text(json.dumps(ap_res, indent=2) + "\n")

    print("Running Track B codecs & storage benchmark...", flush=True)
    codec_res = {**meta, **run_codecs_bench(args.data_dir, args.sfs)}
    args.codecs_out.parent.mkdir(parents=True, exist_ok=True)
    args.codecs_out.write_text(json.dumps(codec_res, indent=2) + "\n")
    s1m = codec_res["synthetic_1m"]
    print(
        f"  1M ALP_F64: {s1m['alp_f64']['compression_ratio']}x ({s1m['alp_f64']['compressed_mib']} vs {s1m['alp_f64']['raw_mib']} MiB), "
        f"ALP_F32: {s1m['alp_f32']['compression_ratio']}x, "
        f"STR_FSST: {s1m['str_fsst']['compression_ratio']}x (eq {s1m['str_fsst']['eq_fsst_ms']}ms vs {s1m['str_fsst']['eq_raw_ms']}ms)",
        flush=True,
    )


if __name__ == "__main__":
    main()
