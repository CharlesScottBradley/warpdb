"""Generate the self-contained interactive WarpDB v1.4.1 HTML benchmark dashboard
directly from locked cross-platform results JSON files across 3 architectures
(ARM64 Linux, Apple Silicon macOS, and x86_64 Linux AVX2).
"""

from __future__ import annotations

import json
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
RESULTS_DIR = REPO_ROOT / "results"
DOCS_DIR = REPO_ROOT / "docs"


def _load(name: str) -> dict:
    return json.loads((RESULTS_DIR / name).read_text(encoding="utf-8"))


def build_payload() -> dict:
    tpch_lin = _load("v1_3_tpch_linux_a64.json")
    tpch_mac = _load("v1_3_tpch_macos.json")
    tpch_x64 = _load("v1_3_tpch_linux_x64.json")
    v1_2_lin = _load("v1_2_tpch_linux_a64.json")
    v1_2_mac = _load("v1_2_tpch_macos.json")
    plug_lin = _load("v1_2_plugins_linux_a64.json")
    plug_mac = _load("v1_2_plugins_macos.json")
    neon_lin = _load("warpcc_neon_shootout_linux_a64.json")
    neon_mac = _load("warpcc_neon_shootout_macos.json")
    eco_lin = _load("v1_ecosystem_linux_a64.json")
    eco_mac = _load("v1_ecosystem_macos.json")
    m6_lin = _load("m6_usability_linux_a64.json")
    m6_mac = _load("m6_usability_macos.json")
    m2_lin = _load("m2_shootout_linux_a64.json")
    m2_mac = _load("m2_shootout_macos.json")
    daily_lin = _load("v1_4_daily_driver_linux_a64.json")
    daily_mac = _load("v1_4_daily_driver_macos.json")

    v1_lin = _load("v1_tpch_linux_a64.json")
    v1_fixd_lin = _load("v1_1_fixd_tpch_linux_a64.json")
    v1_mac = _load("v1_tpch_macos.json")
    v1_1_mac = _load("v1_1_tpch_macos.json")
    v1_fixd_mac = _load("v1_1_fixd_tpch_macos.json")

    def extract_tpch(doc: dict, fb_key: str, fb_label: str) -> dict:
        has_wc = bool(doc.get("include_warpcc", False))
        out = {"cli": doc["cli"], "fallback_label": fb_label, "has_warpcc": has_wc, "scales": {}}
        for sf in ("sf1", "sf10"):
            if sf not in doc["results"]:
                continue
            s = doc["results"][sf]["summary"]
            qs = []
            for i in range(1, 23):
                qk = f"Q{i:02d}"
                q = doc["results"][sf]["queries"][qk]
                wc = q.get("warpdb_warpcc")
                qs.append({
                    "id": qk,
                    "duckdb_ms": q["duckdb_ms"],
                    "polars_ms": q["polars_ms"],
                    "ftlc_ms": q["warpdb_ftlc"]["warm_exec_ms"],
                    "ftlc_compile_ms": q["warpdb_ftlc"]["compile_ms"],
                    "warpcc_ms": wc["warm_exec_ms"] if wc else None,
                    "warpcc_compile_ms": wc["compile_ms"] if wc else None,
                    "fb_ms": q[fb_key]["warm_exec_ms"],
                    "fb_compile_ms": q[fb_key]["compile_ms"],
                    "max_rel_diff": wc["max_rel_diff"] if wc else q["warpdb_ftlc"]["max_rel_diff"],
                })
            st = s["storage"]
            out["scales"][sf] = {
                "summary": {
                    "duckdb_total_ms": s["duckdb_total_ms"],
                    "polars_total_ms": s["polars_total_ms"],
                    "ftlc_total_ms": s["warpdb_ftlc_total_warm_ms"],
                    "ftlc_wall_ms": s["warpdb_ftlc_total_wall_ms"],
                    "ftlc_geomean": s["warpdb_ftlc_geomean_speedup"],
                    "ftlc_wins": s["warpdb_ftlc_wins_count"],
                    "ftlc_compile_ms": s["warpdb_ftlc_median_compile_ms"],
                    "ftlc_vs_polars": s["warpdb_ftlc_geomean_vs_polars"],
                    "ftlc_wins_polars": s["warpdb_ftlc_wins_vs_polars"],
                    "warpcc_total_ms": s.get("warpdb_warpcc_total_warm_ms"),
                    "warpcc_wall_ms": s.get("warpdb_warpcc_total_wall_ms"),
                    "warpcc_geomean": s.get("warpdb_warpcc_geomean_speedup"),
                    "warpcc_wins": s.get("warpdb_warpcc_wins_count"),
                    "warpcc_compile_ms": s.get("warpdb_warpcc_median_compile_ms"),
                    "warpcc_vs_polars": s.get("warpdb_warpcc_geomean_vs_polars"),
                    "warpcc_wins_polars": s.get("warpdb_warpcc_wins_vs_polars"),
                    "warpcc_vs_ftlc": s.get("warpcc_vs_ftlc_geomean_ratio"),
                    "fb_total_ms": s[f"{fb_key}_total_warm_ms"],
                    "fb_geomean": s[f"{fb_key}_geomean_speedup"],
                    "fb_wins": s[f"{fb_key}_wins_count"],
                    "fb_compile_ms": s[f"{fb_key}_median_compile_ms"],
                    "warpcc_vs_fb": s.get("warpcc_vs_gcc_geomean_ratio", s.get("warpcc_vs_clang_geomean_ratio")),
                    "storage_v3_mb": st["warpdb_v3_mb"],
                    "storage_v2_mb": st.get("warpdb_v2_mb"),
                    "storage_duckdb_mb": st["duckdb_mb"],
                    "storage_ratio": st.get("v2_to_v3_compression_ratio"),
                },
                "queries": qs,
            }
        return out

    def extract_plugins(doc: dict, fb_key: str, fb_label: str) -> dict:
        labels = {
            "regexp_matches_filter_10m": ("REGEXP_MATCHES Filter", "10M rows, status/code filter"),
            "regexp_matches_alt_latency_10m": ("Alternation + Latency", "10M rows, multi-branch DFA"),
            "regexp_replace_selective_10m": ("Selective REGEXP_REPLACE", "10M rows, matched token rewrite"),
        }
        rows = []
        for qk, (title, sub) in labels.items():
            q = doc["queries"][qk]
            b = q["backends"]
            rows.append({
                "key": qk,
                "title": title,
                "subtitle": sub,
                "warpcc_ms": b["warpcc"]["warm_exec_ms"],
                "warpcc_compile_ms": b["warpcc"]["compile_ms"],
                "ftlc_ms": b["ftlc"]["warm_exec_ms"],
                "ftlc_compile_ms": b["ftlc"]["compile_ms"],
                "fb_ms": b[fb_key]["warm_exec_ms"],
                "fb_compile_ms": b[fb_key]["compile_ms"],
                "duckdb_ms": q["duckdb_ms"],
                "polars_ms": q["polars_ms"],
                "vs_duckdb": b["warpcc"]["speedup_vs_duckdb"],
                "vs_polars": b["warpcc"]["speedup_vs_polars"],
                "vs_std": q["warpcc_re_vs_ftlc_std_regex"],
            })
        return {"fallback_label": fb_label, "rows": rows}

    def extract_neon(doc: dict) -> dict:
        sys_key = doc["reference_sys_cc"]
        sys_label = "Clang -O3" if "clang" in sys_key else "GCC -O3 -march=native"
        wc_key = doc["primary_warpcc"]
        rows = []
        for k, v in doc["kernels"].items():
            m = v["median_ms"]
            rows.append({
                "name": k,
                "elements": v["elements"],
                "warpcc_ms": m[wc_key],
                "warpcc_v81_ms": m.get("warpcc_v81", m[wc_key]),
                "ftlc_ms": m["ftlc_0_4_24"],
                "sys_ms": m[sys_key],
                "vs_ftlc": v["speedup_vs_ftlc"],
                "vs_sys": v["speedup_vs_sys"],
            })
        return {
            "sys_label": sys_label,
            "compile_warpcc_ms": doc["compile_median_ms"][wc_key],
            "compile_ftlc_ms": doc["compile_median_ms"]["ftlc_0_4_24"],
            "compile_sys_ms": doc["compile_median_ms"][sys_key],
            "rows": rows,
        }

    progression = {
        "linux": [
            {
                "ver": "v1.0.0",
                "note": "Baseline FTLC 0.4.24",
                "ftlc_ms": v1_lin["results"]["sf10"]["summary"]["warpdb_ftlc_total_warm_ms"],
                "warpcc_ms": None,
                "fb_ms": v1_lin["results"]["sf10"]["summary"]["warpdb_gcc_total_warm_ms"],
                "duckdb_ms": v1_lin["results"]["sf10"]["summary"]["duckdb_total_ms"],
                "geomean": v1_lin["results"]["sf10"]["summary"]["warpdb_ftlc_geomean_speedup"],
            },
            {
                "ver": "v1.1.0 Fix D",
                "note": "7 codegen upgrades + warpcc NEON & ccmp",
                "ftlc_ms": v1_fixd_lin["results"]["sf10"]["summary"]["warpdb_ftlc_total_warm_ms"],
                "warpcc_ms": v1_fixd_lin["results"]["sf10"]["summary"]["warpdb_warpcc_total_warm_ms"],
                "fb_ms": v1_fixd_lin["results"]["sf10"]["summary"]["warpdb_gcc_total_warm_ms"],
                "duckdb_ms": v1_fixd_lin["results"]["sf10"]["summary"]["duckdb_total_ms"],
                "geomean": v1_fixd_lin["results"]["sf10"]["summary"]["warpdb_warpcc_geomean_speedup"],
            },
            {
                "ver": "v1.2.0",
                "note": "Plugins + regfreq/FMA + SmallDistinct/morsels",
                "ftlc_ms": v1_2_lin["results"]["sf10"]["summary"]["warpdb_ftlc_total_warm_ms"],
                "warpcc_ms": v1_2_lin["results"]["sf10"]["summary"]["warpdb_warpcc_total_warm_ms"],
                "fb_ms": v1_2_lin["results"]["sf10"]["summary"]["warpdb_gcc_total_warm_ms"],
                "duckdb_ms": v1_2_lin["results"]["sf10"]["summary"]["duckdb_total_ms"],
                "geomean": v1_2_lin["results"]["sf10"]["summary"]["warpdb_warpcc_geomean_speedup"],
            },
            {
                "ver": "v1.3.0",
                "note": "Nested v5 + Delta/Iceberg + ADBC/Rust/Node (0% reg)",
                "ftlc_ms": tpch_lin["results"]["sf10"]["summary"]["warpdb_ftlc_total_warm_ms"],
                "warpcc_ms": tpch_lin["results"]["sf10"]["summary"]["warpdb_warpcc_total_warm_ms"],
                "fb_ms": tpch_lin["results"]["sf10"]["summary"]["warpdb_gcc_total_warm_ms"],
                "duckdb_ms": tpch_lin["results"]["sf10"]["summary"]["duckdb_total_ms"],
                "geomean": tpch_lin["results"]["sf10"]["summary"]["warpdb_warpcc_geomean_speedup"],
            },
        ],
        "macos": [
            {
                "ver": "v1.0.0",
                "note": "Baseline FTLC 0.4.24",
                "ftlc_ms": v1_mac["results"]["sf10"]["summary"]["warpdb_ftlc_total_warm_ms"],
                "warpcc_ms": None,
                "fb_ms": v1_mac["results"]["sf10"]["summary"]["warpdb_clang_total_warm_ms"],
                "duckdb_ms": v1_mac["results"]["sf10"]["summary"]["duckdb_total_ms"],
                "geomean": v1_mac["results"]["sf10"]["summary"]["warpdb_ftlc_geomean_speedup"],
            },
            {
                "ver": "v1.1.0",
                "note": "7 codegen upgrades + warpcc a64-perf",
                "ftlc_ms": v1_1_mac["results"]["sf10"]["summary"]["warpdb_ftlc_total_warm_ms"],
                "warpcc_ms": v1_1_mac["results"]["sf10"]["summary"]["warpdb_warpcc_total_warm_ms"],
                "fb_ms": v1_1_mac["results"]["sf10"]["summary"]["warpdb_clang_total_warm_ms"],
                "duckdb_ms": v1_1_mac["results"]["sf10"]["summary"]["duckdb_total_ms"],
                "geomean": v1_1_mac["results"]["sf10"]["summary"]["warpdb_warpcc_geomean_speedup"],
            },
            {
                "ver": "v1.1.0 Fix D",
                "note": "warpcc NEON + ccmp + DefLocal",
                "ftlc_ms": v1_fixd_mac["results"]["sf10"]["summary"]["warpdb_ftlc_total_warm_ms"],
                "warpcc_ms": v1_fixd_mac["results"]["sf10"]["summary"]["warpdb_warpcc_total_warm_ms"],
                "fb_ms": v1_fixd_mac["results"]["sf10"]["summary"]["warpdb_clang_total_warm_ms"],
                "duckdb_ms": v1_fixd_mac["results"]["sf10"]["summary"]["duckdb_total_ms"],
                "geomean": v1_fixd_mac["results"]["sf10"]["summary"]["warpdb_warpcc_geomean_speedup"],
            },
            {
                "ver": "v1.2.0",
                "note": "Plugins + regfreq/FMA + SmallDistinct/morsels",
                "ftlc_ms": v1_2_mac["results"]["sf10"]["summary"]["warpdb_ftlc_total_warm_ms"],
                "warpcc_ms": v1_2_mac["results"]["sf10"]["summary"]["warpdb_warpcc_total_warm_ms"],
                "fb_ms": v1_2_mac["results"]["sf10"]["summary"]["warpdb_clang_total_warm_ms"],
                "duckdb_ms": v1_2_mac["results"]["sf10"]["summary"]["duckdb_total_ms"],
                "geomean": v1_2_mac["results"]["sf10"]["summary"]["warpdb_warpcc_geomean_speedup"],
            },
            {
                "ver": "v1.3.0",
                "note": "Idle M5 Max + Nested v5 + Delta/Iceberg + ADBC",
                "ftlc_ms": tpch_mac["results"]["sf10"]["summary"]["warpdb_ftlc_total_warm_ms"],
                "warpcc_ms": tpch_mac["results"]["sf10"]["summary"]["warpdb_warpcc_total_warm_ms"],
                "fb_ms": tpch_mac["results"]["sf10"]["summary"]["warpdb_clang_total_warm_ms"],
                "duckdb_ms": tpch_mac["results"]["sf10"]["summary"]["duckdb_total_ms"],
                "geomean": tpch_mac["results"]["sf10"]["summary"]["warpdb_warpcc_geomean_speedup"],
            },
        ],
    }

    ecosystem = {
        "udaf": {
            "macos": eco_mac["g8_3_udaf_20m"],
            "linux": eco_lin["g8_3_udaf_20m"],
        },
        "asof": {
            "macos": m2_mac["benchmarks"]["Q8_asof_join_10m_x_10m"],
            "linux": m2_lin["benchmarks"]["Q8_asof_join_10m_x_10m"],
        },
        "shm": {
            "macos": m6_mac["zero_disk_shm_10m"],
            "linux": m6_lin["zero_disk_shm_10m"],
        },
        "ndjson": {
            "macos": m6_mac["parquet_hive_ndjson"]["parallel_ndjson"],
            "linux": m6_lin["parquet_hive_ndjson"]["parallel_ndjson"],
        },
        "s3": {
            "macos": eco_mac["g8_1_httpfs_s3"],
            "linux": eco_lin["g8_1_httpfs_s3"],
        },
        "pgwire": {
            "macos": eco_mac["g8_2_pgwire_v3"],
            "linux": eco_lin["g8_2_pgwire_v3"],
        },
        "shm_ipc": {
            "macos": eco_mac["perf_hunt_3_shm_topk"],
            "linux": eco_lin["perf_hunt_3_shm_topk"],
        },
    }

    return {
        "version": "1.4.1",
        "duckdb_version": tpch_lin["duckdb_version"],
        "polars_version": tpch_lin["polars_version"],
        "tpch": {
            "linux": extract_tpch(tpch_lin, "warpdb_gcc", "GCC -O3"),
            "macos": extract_tpch(tpch_mac, "warpdb_clang", "Clang -O3"),
            "x64": extract_tpch(tpch_x64, "warpdb_gcc", "GCC -O3"),
        },
        "plugins": {
            "linux": extract_plugins(plug_lin, "gcc", "GCC -O3 (std::regex)"),
            "macos": extract_plugins(plug_mac, "clang", "Clang -O3 (std::regex)"),
        },
        "neon": {
            "linux": extract_neon(neon_lin),
            "macos": extract_neon(neon_mac),
        },
        "daily": {
            "linux": daily_lin,
            "macos": daily_mac,
        },
        "progression": progression,
        "ecosystem": ecosystem,
    }


HTML_TEMPLATE = r"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8" />
<meta name="viewport" content="width=device-width, initial-scale=1" />
<title>WarpDB v1.4.1 Benchmarks</title>
<style>
  :root {
    --bg-outer: #0b0d11;
    --bg-card: #101318;
    --bg-panel: #141820;
    --bg-track: #171b23;
    --border: #232833;
    --divider: #1d222c;
    --text-primary: #f3f5f8;
    --text-secondary: #bcc5d2;
    --text-muted: #7a8597;
    --text-section: #707b8e;
    --gold: #f2c238;
    --teal: #2dd4bf;
    --blue: #3b82f6;
    --red: #e5484d;
    --slate: #747e90;
    --slate-dim: #525b6b;
    --green: #34d399;
    --radius: 16px;
    --mono: ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace;
    --sans: "Helvetica Neue", -apple-system, BlinkMacSystemFont, "Segoe UI", Arial, sans-serif;
  }

  * { box-sizing: border-box; }
  html, body {
    margin: 0;
    padding: 0;
    background: var(--bg-outer);
    color: var(--text-primary);
    font-family: var(--sans);
    -webkit-font-smoothing: antialiased;
    line-height: 1.45;
  }

  .wrap {
    max-width: 1440px;
    margin: 0 auto;
    padding: 28px 28px 56px;
  }

  /* Header */
  header {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    justify-content: space-between;
    gap: 16px;
    margin-bottom: 18px;
  }
  .brand {
    display: flex;
    align-items: baseline;
    gap: 14px;
    flex-wrap: wrap;
  }
  .brand h1 {
    margin: 0;
    font-size: 32px;
    font-weight: 700;
    letter-spacing: -0.5px;
  }
  .brand .sub {
    color: var(--text-secondary);
    font-size: 18px;
    font-weight: 400;
  }
  .bauhaus {
    display: flex;
    align-items: center;
    gap: 10px;
  }
  .bh-circle { width: 18px; height: 18px; border-radius: 50%; background: var(--gold); }
  .bh-square { width: 18px; height: 18px; border-radius: 2px; background: var(--blue); }
  .bh-tri {
    width: 0; height: 0;
    border-left: 10px solid transparent;
    border-right: 10px solid transparent;
    border-bottom: 18px solid var(--red);
  }

  .badges {
    display: flex;
    flex-wrap: wrap;
    gap: 8px;
    margin-bottom: 20px;
  }
  .badge {
    font-size: 12.5px;
    color: var(--text-secondary);
    background: var(--bg-card);
    border: 1px solid var(--border);
    padding: 5px 11px;
    border-radius: 999px;
    font-family: var(--mono);
  }
  .badge strong { color: var(--text-primary); font-weight: 600; }

  /* Legend */
  .legend {
    display: flex;
    flex-wrap: wrap;
    gap: 18px 26px;
    align-items: center;
    margin-bottom: 22px;
    font-size: 14px;
    color: var(--text-secondary);
  }
  .legend-item { display: flex; align-items: center; gap: 9px; }
  .swatch { width: 14px; height: 14px; border-radius: 3px; display: inline-block; flex-shrink: 0; }

  /* KPI Grid */
  .kpi-grid {
    display: grid;
    grid-template-columns: repeat(5, minmax(0, 1fr));
    gap: 14px;
    margin-bottom: 24px;
  }
  @media (max-width: 1120px) { .kpi-grid { grid-template-columns: repeat(3, minmax(0, 1fr)); } }
  @media (max-width: 680px) { .kpi-grid { grid-template-columns: repeat(1, minmax(0, 1fr)); } }
  .kpi {
    background: var(--bg-card);
    border: 1px solid var(--border);
    border-radius: 14px;
    padding: 16px 18px;
  }
  .kpi .k-label {
    font-size: 11.5px;
    text-transform: uppercase;
    letter-spacing: 1.3px;
    color: var(--text-section);
    font-weight: 600;
  }
  .kpi .k-val {
    font-size: 30px;
    font-weight: 700;
    margin: 4px 0 3px;
    letter-spacing: -0.5px;
  }
  .kpi .k-sub {
    font-size: 12.5px;
    color: var(--text-muted);
  }

  /* Section Card */
  .card {
    background: var(--bg-card);
    border: 1px solid var(--border);
    border-radius: var(--radius);
    padding: 24px 26px;
    margin-bottom: 24px;
  }
  .card-head {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    justify-content: space-between;
    gap: 14px;
    margin-bottom: 18px;
    padding-bottom: 14px;
    border-bottom: 1px solid var(--divider);
  }
  .card-title-group h2 {
    margin: 0;
    font-size: 19px;
    font-weight: 700;
    letter-spacing: -0.2px;
  }
  .card-title-group p {
    margin: 4px 0 0;
    font-size: 13.5px;
    color: var(--text-muted);
  }

  /* Segmented controls */
  .controls {
    display: flex;
    flex-wrap: wrap;
    gap: 10px;
    align-items: center;
  }
  .seg {
    display: inline-flex;
    background: var(--bg-outer);
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 3px;
    gap: 2px;
  }
  .seg button {
    border: 0;
    background: transparent;
    color: var(--text-muted);
    font-family: var(--sans);
    font-size: 13px;
    font-weight: 600;
    padding: 6px 12px;
    border-radius: 7px;
    cursor: pointer;
    transition: background 120ms ease, color 120ms ease;
  }
  .seg button:hover { color: var(--text-primary); }
  .seg button.active {
    background: var(--bg-panel);
    color: var(--text-primary);
    box-shadow: inset 0 0 0 1px #2f3646;
  }

  /* Two-column Bauhaus overview */
  .overview-cols {
    display: grid;
    grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: 0 36px;
    position: relative;
  }
  @media (max-width: 1020px) { .overview-cols { grid-template-columns: 1fr; gap: 24px 0; } }
  .col-sec-hdr {
    font-size: 12px;
    font-weight: 600;
    letter-spacing: 1.5px;
    color: var(--text-section);
    text-transform: uppercase;
    margin-bottom: 10px;
  }
  .ov-row {
    display: grid;
    grid-template-columns: 155px minmax(120px, 190px) 1fr;
    align-items: center;
    gap: 16px;
    padding: 16px 0;
    border-top: 1px solid var(--divider);
  }
  .ov-row:first-of-type { border-top: 0; }
  @media (max-width: 640px) { .ov-row { grid-template-columns: 1fr; gap: 8px; } }
  .ov-name { font-size: 15.5px; font-weight: 700; color: var(--text-primary); }
  .ov-sub { font-size: 12.5px; color: var(--text-muted); margin-top: 2px; }
  .bar-stack { display: flex; flex-direction: column; gap: 4px; }
  .bar-stack.thick { gap: 8px; }
  .bar-track {
    width: 100%;
    height: 7px;
    background: var(--bg-track);
    border-radius: 4px;
    overflow: hidden;
  }
  .bar-stack.n3 .bar-track { height: 8.5px; }
  .bar-stack.n4 .bar-track { height: 7.5px; }
  .bar-stack.n5 .bar-track { height: 6px; }
  .bar-stack.thick .bar-track { height: 14px; }
  .bar-fill {
    height: 100%;
    border-radius: 4px;
    min-width: 6px;
  }
  .ov-head { font-size: 15px; color: var(--text-secondary); }
  .ov-head strong { color: var(--text-primary); font-weight: 700; margin-right: 4px; }
  .ov-det { font-size: 12.2px; color: var(--text-muted); margin-top: 3px; }

  /* Summary strip inside explorer */
  .summary-strip {
    display: grid;
    grid-template-columns: repeat(5, minmax(0, 1fr));
    gap: 12px;
    margin-bottom: 18px;
  }
  @media (max-width: 960px) { .summary-strip { grid-template-columns: repeat(2, minmax(0, 1fr)); } }
  .s-box {
    background: var(--bg-panel);
    border: 1px solid var(--divider);
    border-radius: 10px;
    padding: 11px 14px;
  }
  .s-box .sl { font-size: 11.5px; color: var(--text-muted); }
  .s-box .sv { font-size: 19px; font-weight: 700; margin-top: 2px; font-family: var(--mono); }
  .s-box .sd { font-size: 11.5px; color: var(--text-muted); margin-top: 2px; }

  /* Query bar chart */
  .q-chart {
    display: grid;
    grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: 8px 26px;
    margin-bottom: 20px;
  }
  @media (max-width: 960px) { .q-chart { grid-template-columns: 1fr; } }
  .q-bar-row {
    display: grid;
    grid-template-columns: 44px 1fr 122px;
    align-items: center;
    gap: 10px;
    padding: 6px 8px;
    border-radius: 8px;
    background: rgba(255,255,255,0.012);
    border: 1px solid transparent;
  }
  .q-bar-row:hover { border-color: var(--border); background: var(--bg-panel); }
  .q-id { font-family: var(--mono); font-size: 13px; font-weight: 700; color: var(--text-primary); }
  .q-stat { text-align: right; font-family: var(--mono); font-size: 12px; color: var(--text-secondary); }
  .q-stat .win { color: var(--gold); font-weight: 700; }

  /* Tables */
  .table-wrap { overflow-x: auto; }
  table {
    width: 100%;
    border-collapse: collapse;
    font-size: 13px;
    font-family: var(--mono);
  }
  thead th {
    text-align: right;
    padding: 9px 10px;
    color: var(--text-muted);
    font-size: 11.5px;
    text-transform: uppercase;
    letter-spacing: 0.6px;
    border-bottom: 1px solid var(--border);
    white-space: nowrap;
    cursor: pointer;
    user-select: none;
  }
  thead th:first-child { text-align: left; }
  thead th:hover { color: var(--text-primary); }
  tbody td {
    text-align: right;
    padding: 8px 10px;
    border-bottom: 1px solid var(--divider);
    color: var(--text-secondary);
    white-space: nowrap;
  }
  tbody td:first-child { text-align: left; color: var(--text-primary); font-weight: 600; }
  tbody tr:hover td { background: rgba(255,255,255,0.02); }
  .hl-gold { color: var(--gold); font-weight: 700; }
  .hl-teal { color: var(--teal); font-weight: 600; }
  .hl-blue { color: #7cb3ff; font-weight: 600; }
  .hl-green { color: var(--green); font-weight: 700; }
  .pill {
    display: inline-block;
    padding: 2px 7px;
    border-radius: 6px;
    font-size: 11.5px;
    background: rgba(242, 194, 56, 0.14);
    color: var(--gold);
    font-weight: 700;
  }
  .pill.teal { background: rgba(45, 212, 191, 0.14); color: var(--teal); }
  .pill.muted { background: rgba(116, 126, 144, 0.18); color: var(--text-secondary); }

  /* 2-col split grids */
  .split-2 {
    display: grid;
    grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: 24px;
    margin-bottom: 24px;
  }
  @media (max-width: 1020px) { .split-2 { grid-template-columns: 1fr; } }
  .split-2 .card { margin-bottom: 0; }

  /* Progression cards */
  .prog-row {
    display: grid;
    grid-template-columns: 112px 1fr 140px;
    gap: 12px;
    align-items: center;
    padding: 12px 0;
    border-top: 1px solid var(--divider);
  }
  .prog-row:first-of-type { border-top: 0; }
  .prog-ver { font-weight: 700; font-size: 14px; font-family: var(--mono); }
  .prog-note { font-size: 11.5px; color: var(--text-muted); margin-top: 2px; }

  .callout-note {
    margin-top: 14px;
    padding: 12px 14px;
    border-radius: 10px;
    background: var(--bg-panel);
    border: 1px solid var(--divider);
    font-size: 12.8px;
    color: var(--text-muted);
  }
  .callout-note strong { color: var(--text-secondary); }

  footer {
    margin-top: 28px;
    padding-top: 18px;
    border-top: 1px solid var(--divider);
    display: flex;
    flex-wrap: wrap;
    justify-content: space-between;
    gap: 12px;
    font-size: 12.8px;
    color: var(--text-muted);
  }
</style>
</head>
<body>
<div class="wrap">
  <header>
    <div class="brand">
      <h1>warpdb</h1>
      <div class="sub">Native C++23 Compiled Analytical SQL Engine &middot; v1.4.1 Benchmarks (3 Architectures)</div>
    </div>
    <div class="bauhaus" aria-hidden="true">
      <div class="bh-circle"></div>
      <div class="bh-square"></div>
      <div class="bh-tri"></div>
    </div>
  </header>

  <div class="badges">
    <span class="badge"><strong>MITNC-1.0</strong> WarpDB (source-available) &middot; <strong>MIT</strong> <a href="https://github.com/CharlesScottBradley/warpcc" style="color:inherit;">warpcc</a></span>
    <span class="badge"><strong>3 Archs</strong> ARM64 Linux / Apple Silicon / x86_64 AVX2</span>
    <span class="badge"><strong>707</strong> macOS / <strong>706</strong> Linux pytest</span>
    <span class="badge"><strong>2,100/2,100</strong> diff fuzz</span>
    <span class="badge"><strong>44/44</strong> TPC-H --diff-opt</span>
    <span class="badge"><strong>31/31</strong> [[warpdb::udf]] blocked</span>
    <span class="badge"><strong>9/9</strong> ASan/UBSan/LSan (0 findings)</span>
    <span class="badge"><strong>$0.00</strong> cloud spend</span>
  </div>

  <div class="legend">
    <div class="legend-item"><span class="swatch" style="background:var(--gold)"></span>WarpDB (warpcc)</div>
    <div class="legend-item"><span class="swatch" style="background:var(--teal)"></span>WarpDB (FTLC 0.4.24)</div>
    <div class="legend-item"><span class="swatch" style="background:var(--blue)"></span>WarpDB (Clang / GCC -O3)</div>
    <div class="legend-item"><span class="swatch" style="background:var(--red)"></span>Polars 2.2.0</div>
    <div class="legend-item"><span class="swatch" style="background:var(--slate)"></span>DuckDB 2.0.1 (warm in-memory) / baseline</div>
  </div>

  <section class="kpi-grid" id="kpi-grid"></section>

  <!-- Overview Card -->
  <section class="card">
    <div class="card-head">
      <div class="card-title-group">
        <h2>Executive Benchmark Summary</h2>
        <p>Longer bar equals higher throughput / faster execution. All figures sourced directly from locked v1.4.0, v1.3.0, v1.2.0, Fix D, and v1.0.0 JSON artifacts across ARM64 Linux, Apple Silicon macOS, and x86_64 Linux AVX2.</p>
      </div>
    </div>
    <div class="overview-cols" id="overview-cols"></div>
  </section>

  <!-- Interactive 22-Query TPC-H Explorer -->
  <section class="card">
    <div class="card-head">
      <div class="card-title-group">
        <h2>Official 22-Query TPC-H Explorer</h2>
        <p id="tpch-subtitle">All 22 queries single-binary fused (0 temp disk directories), verified &le; 2.2e-16 max relative diff against DuckDB 2.0.1.</p>
      </div>
      <div class="controls">
        <div class="seg" id="tpch-plat-seg">
          <button class="active" data-val="linux">ARM64 Linux 20c (Idle)</button>
          <button data-val="macos">Apple Silicon macOS 18c</button>
          <button data-val="x64">x86_64 Linux AVX2 2c</button>
        </div>
        <div class="seg" id="tpch-scale-seg">
          <button class="active" data-val="sf10">SF10 (60M rows)</button>
          <button data-val="sf1">SF1 (6M rows)</button>
        </div>
        <div class="seg" id="tpch-metric-seg">
          <button class="active" data-val="throughput">Throughput (Bars)</button>
          <button data-val="speedup">Speedup vs DuckDB</button>
          <button data-val="compile">Compile Latency</button>
        </div>
      </div>
    </div>
    <div class="summary-strip" id="tpch-summary"></div>
    <div class="q-chart" id="tpch-chart"></div>
    <div class="table-wrap">
      <table id="tpch-table"></table>
    </div>
    <div class="callout-note" id="tpch-note"></div>
  </section>

  <!-- Track 1 Plugins & Compile-Time DFA Regex -->
  <section class="card">
    <div class="card-head">
      <div class="card-title-group">
        <h2>Track 1 Spotlight: Compile-Time DFA Regex (10M Rows) &amp; [[warpdb::udf]] Gate</h2>
        <p>Constant SQL regex literals lower to zero-allocation compile-time Thompson DFAs via warpcc's re plugin (no #include &lt;regex&gt;, zero ReDoS backtracking).</p>
      </div>
      <div class="controls">
        <div class="seg" id="plug-plat-seg">
          <button class="active" data-val="linux">ARM64 Linux 20c</button>
          <button data-val="macos">Apple Silicon macOS 18c</button>
        </div>
      </div>
    </div>
    <div class="table-wrap">
      <table id="plug-table"></table>
    </div>
    <div class="callout-note">
      <strong>Compile-Time Capability Gate (udf_policy=checked):</strong> Every user C++23 UDF and UDAF is pre-validated by a lexer-aware sandbox check (blocking brace breakouts, preprocessor <code>#include</code>, namespace static initializers, and <code>State</code> constructors/destructors) and audited across its transitive AST call graph in <code>warpcc</code> before code generation. <strong>31 / 31</strong> adversarial attack vectors are rejected at compile time in <code>warpcc</code> alongside full WarpDB SQL/UDAF security tests, while scalar math and safe German-string helpers execute at native speed.
    </div>
  </section>

  <!-- v1.4 Tiered Small-Table Cold Exploratory Shootout -->
  <section class="card">
    <div class="card-head">
      <div class="card-title-group">
        <h2>Tiered Small-Table Cold Shootout (&le; 8,192 Rows, 0 Compiles)</h2>
        <p>Queries up to <code>SET jit_threshold = 8192</code> rows run directly in-process via the flat evaluator (<code>eval</code>) instead of spawning the compiler, beating DuckDB 2.0.1 cold across small exploratory workloads (<code>results/v1_4_daily_driver_*.json</code>).</p>
      </div>
      <div class="controls">
        <div class="seg" id="daily-plat-seg">
          <button class="active" data-val="linux">ARM64 Linux 20c</button>
          <button data-val="macos">Apple Silicon macOS 18c</button>
        </div>
      </div>
    </div>
    <div class="table-wrap">
      <table id="daily-table"></table>
    </div>
    <div class="callout-note" id="daily-note"></div>
  </section>

  <!-- Progression + NEON Shootout -->
  <div class="split-2">
    <section class="card">
      <div class="card-head">
        <div class="card-title-group">
          <h2>SF10 Progression (v1.0.0 to v1.3.0)</h2>
          <p>Total warm execution time across all 22 TPC-H SF10 queries (lower ms is faster).</p>
        </div>
        <div class="controls">
          <div class="seg" id="prog-plat-seg">
            <button class="active" data-val="linux">Linux 20c</button>
            <button data-val="macos">macOS 18c</button>
          </div>
        </div>
      </div>
      <div id="prog-body"></div>
      <div class="callout-note" id="prog-note"></div>
    </section>

    <section class="card">
      <div class="card-head">
        <div class="card-title-group">
          <h2>11-Kernel ARM64 NEON &amp; ccmp Shootout</h2>
          <p>100% bit-exact checksum parity across all compilers (results/warpcc_neon_shootout_*.json).</p>
        </div>
        <div class="controls">
          <div class="seg" id="neon-plat-seg">
            <button class="active" data-val="macos">macOS 18c</button>
            <button data-val="linux">Linux 20c</button>
          </div>
        </div>
      </div>
      <div class="table-wrap">
        <table id="neon-table"></table>
      </div>
      <div class="callout-note" id="neon-note"></div>
    </section>
  </div>

  <!-- Ecosystem & Protocol Benchmarks -->
  <section class="card">
    <div class="card-head">
      <div class="card-title-group">
        <h2>Ecosystem, Storage, &amp; Protocol Benchmarks</h2>
        <p>Verified cross-platform benchmarks covering zero-FFI C++23 UDAFs, time-series ASOF joins, zero-disk SHM Arrow scans, parallel NDJSON, S3 SigV4 Range Parquet, and pgwire v3.</p>
      </div>
    </div>
    <div class="table-wrap">
      <table id="eco-table"></table>
    </div>
  </section>

  <!-- v1.3.0 Capabilities & Multi-Language Surface -->
  <section class="card">
    <div class="card-head">
      <div class="card-title-group">
        <h2>v1.4.1 Platform Capabilities &amp; Security Hardening</h2>
        <p>Zero-dependency C++23 core with two-tier execution, nested types, lakehouse readers, ADBC/Flight, Rust/Node bindings, and pre-release red-team hardening verified with 0 sanitizer findings across ASan, UBSan, and LSan.</p>
      </div>
    </div>
    <div style="display:grid; grid-template-columns: repeat(auto-fit, minmax(290px, 1fr)); gap: 14px; font-size: 13.2px; color: var(--text-secondary);">
      <div class="s-box">
        <div style="font-weight:700; color:var(--gold); margin-bottom:6px;">Nested Columnar Types (.warpdb v5)</div>
        <div>Native <code>LIST&lt;T&gt;</code>, <code>STRUCT&lt;...&gt;</code>, and <code>MAP&lt;K,V&gt;</code> with Dremel rep/def Parquet R/W, Arrow C Data Interface round-trip, <code>UNNEST</code>, <code>ARRAY_AGG</code>, and <code>STRUCT</code> leaf projection pushdown that emits <code>0</code> nested runtime overhead on flat queries and pushed-down scalar struct fields.</div>
      </div>
      <div class="s-box">
        <div style="font-weight:700; color:var(--teal); margin-bottom:6px;">Delta Lake &amp; Apache Iceberg Readers</div>
        <div>Native <code>delta_scan()</code> (multi-commit <code>_delta_log</code>, Parquet checkpoints, <code>VERSION AS OF</code>, partition + stats pruning) and <code>iceberg_scan()</code> (pure-C++23 Avro OCF reader with <code>deflate</code>/<code>snappy</code>/<code>zstd</code>, <code>SNAPSHOT AS OF</code>, lower/upper bounds pruning) over local files and remote S3 SigV4 <code>httpfs</code>.</div>
      </div>
      <div class="s-box">
        <div style="font-weight:700; color:#7cb3ff; margin-bottom:6px;">Arrow ADBC 1.1.0 &amp; Arrow Flight Server</div>
        <div>Standard C <code>libwarpdb_adbc.{dylib,so}</code> driver (Apache-2.0 <code>adbc.h</code>, bundled in wheels) verified with <code>adbc-driver-manager</code> and <code>polars.read_database</code> (prepared statements, bulk ingest, metadata, transactions), plus <code>warpdb flight</code> Arrow Flight RPC server.</div>
      </div>
      <div class="s-box">
        <div style="font-weight:700; color:var(--text-primary); margin-bottom:6px;">Native Rust &amp; Node.js Bindings</div>
        <div>Zero-registry-dependency Rust crate (<code>bindings/rust</code>, <code>warpdb-rs</code> with zero-copy Arrow C export) and pure C++23 Node.js N-API addon (<code>bindings/node</code>, <code>@warpdb/node</code> with zero <code>node-gyp</code>), both verified in cross-arch CI.</div>
      </div>
    </div>
  </section>

  <!-- Honest Methodology & Caveats -->
  <section class="card">
    <div class="card-head">
      <div class="card-title-group">
        <h2>Methodology &amp; Honest Accounting</h2>
        <p>Exact test harness settings, locked artifact provenance, and compiler trade-offs across all 3 architectures.</p>
      </div>
    </div>
    <div style="display:grid; grid-template-columns: repeat(auto-fit, minmax(300px, 1fr)); gap: 16px; font-size: 13.2px; color: var(--text-secondary);">
      <div class="s-box">
        <div style="font-weight:700; color:var(--text-primary); margin-bottom:6px;">Fair In-Memory Baselines</div>
        <div>DuckDB 2.0.1 tables are materialized into pure RAM (<code>:memory:</code>) and Polars 2.2.0 DataFrames are loaded in RAM prior to timing. WarpDB scans compressed <code>.warpdb</code> v3 mmap files (3.04x smaller than uncompressed v2, 3.67 GiB at SF10). Every query is verified to &le; 2.2e-16 relative numeric difference.</div>
      </div>
      <div class="s-box">
        <div style="font-weight:700; color:var(--text-primary); margin-bottom:6px;">Compile Speed vs. Peak LLVM / GCC Codegen</div>
        <div>On idle ARM64 Linux (20c), <code>warpcc</code> finishes TPC-H SF10 in 500.58 ms (22/22 sweep over DuckDB and Polars), beating <code>GCC -O3</code> (507.06 ms) while compiling 42.9x faster (22.7 vs. 972.9 ms). On idle Apple Silicon macOS (18c), <code>warpcc</code> hits 333.84 ms (27.3x faster compile than Clang), while <code>Clang -O3</code> reaches 299.30 ms (22/22 sweep) at 591.4 ms median compile.</div>
      </div>
      <div class="s-box">
        <div style="font-weight:700; color:var(--text-primary); margin-bottom:6px;">Native x86_64 AVX2 Verification</div>
        <div>Locked <code>results/v1_3_tpch_linux_x64.json</code> ran natively on a 2-vCPU GitHub Actions <code>ubuntu-latest</code> x86_64 AVX2 runner using stock <code>FTLC 0.4.24</code> (504.97 ms SF1, 2.778x vs. DuckDB 21/22, 3.352x vs. Polars 22/22, 18.3x faster compile than <code>GCC -O3</code> at 492.76 ms). SF10 is omitted on 2-vCPU CI runners due to 7 GB RAM limits.</div>
      </div>
    </div>
  </section>

  <footer>
    <div><strong>Longer bar = faster / better (relative throughput).</strong> Zero external CDN or JS dependencies. Generated from locked JSON artifacts in <code>results/</code>.</div>
    <div>WarpDB v1.4.1 (MITNC-1.0, source-available) &middot; <a href="https://github.com/CharlesScottBradley/warpcc" style="color:inherit;">warpcc</a> (MIT fork of FTLC 0.4.28) &middot; Milestone audits in <code>docs/milestones/</code> &middot; Copyright 2026 Charles Scott Bradley</div>
  </footer>
</div>

<script id="bench-data" type="application/json">__BENCH_JSON__</script>
<script>
(() => {
  const DATA = JSON.parse(document.getElementById("bench-data").textContent);

  const COL = {
    gold: "#f2c238",
    teal: "#2dd4bf",
    blue: "#3b82f6",
    red: "#e5484d",
    slate: "#747e90",
    slateDim: "#525b6b",
  };

  const fmt = (n, d = 2) => Number(n).toLocaleString("en-US", { minimumFractionDigits: d, maximumFractionDigits: d });
  const fmtInt = (n) => Math.round(Number(n)).toLocaleString("en-US");

  // 1. KPI Strip
  const lin10 = DATA.tpch.linux.scales.sf10.summary;
  const mac10 = DATA.tpch.macos.scales.sf10.summary;
  const x64_1 = DATA.tpch.x64.scales.sf1.summary;
  const rxLin = DATA.plugins.linux.rows[0];
  const rxMac = DATA.plugins.macos.rows[0];
  const udafMac = DATA.ecosystem.udaf.macos;
  const udafLin = DATA.ecosystem.udaf.linux;
  const s3Mac = DATA.ecosystem.s3.macos;
  const s3Ratio = s3Mac.file_bytes / s3Mac.s3_sigv4_selective_range.bytes_transferred;
  const s3CntRatio = s3Mac.file_bytes / s3Mac.footer_count_star.bytes_transferred;

  const kpis = [
    {
      label: "TPC-H SF10 Linux (22/22)",
      val: `${fmt(lin10.warpcc_geomean)}x`,
      color: COL.gold,
      sub: `${fmtInt(lin10.warpcc_total_ms)} ms vs ${fmtInt(lin10.duckdb_total_ms)} ms DuckDB · ${fmt(lin10.warpcc_vs_polars)}x Polars (22/22) · beats GCC`,
    },
    {
      label: "TPC-H SF10 macOS (Idle)",
      val: `${fmt(mac10.warpcc_geomean)}x`,
      color: COL.teal,
      sub: `${fmtInt(mac10.warpcc_total_ms)} ms warpcc · ${fmtInt(mac10.fb_total_ms)} ms Clang (22/22) · ${fmt(mac10.warpcc_vs_polars)}x Polars`,
    },
    {
      label: "TPC-H SF1 x86_64 AVX2",
      val: `${fmt(x64_1.ftlc_geomean)}x`,
      color: COL.blue,
      sub: `${fmtInt(x64_1.ftlc_total_ms)} vs ${fmtInt(x64_1.duckdb_total_ms)} ms DuckDB · ${fmt(x64_1.ftlc_vs_polars)}x Polars (22/22)`,
    },
    {
      label: "Median Query Compile",
      val: `${fmt(lin10.fb_compile_ms / lin10.warpcc_compile_ms, 1)}x`,
      color: COL.gold,
      sub: `${fmt(lin10.warpcc_compile_ms, 1)} vs ${fmtInt(lin10.fb_compile_ms)} ms GCC · ${fmt(mac10.fb_compile_ms / mac10.warpcc_compile_ms, 1)}x vs Clang · ${fmt(x64_1.fb_compile_ms / x64_1.ftlc_compile_ms, 1)}x x64`,
    },
    {
      label: "20M Inline C++23 UDAF",
      val: `${fmtInt(udafMac.speedup_vs_duckdb_python_udf_x)}x`,
      color: COL.teal,
      sub: `vs DuckDB Python UDF · ${fmt(udafMac.speedup_vs_duckdb_native_sql_x)}x SQL · ${fmtInt(s3Ratio)}x less S3 I/O`,
    },
  ];

  document.getElementById("kpi-grid").innerHTML = kpis.map(k => `
    <div class="kpi">
      <div class="k-label">${k.label}</div>
      <div class="k-val" style="color:${k.color}">${k.val}</div>
      <div class="k-sub">${k.sub}</div>
    </div>
  `).join("");

  // 2. Two-column Bauhaus Overview
  function renderBarStack(bars, thick = false) {
    const cls = thick ? "bar-stack thick" : `bar-stack n${bars.length}`;
    return `<div class="${cls}">${bars.map(b => {
      const pct = Math.max(3, Math.min(100, b.ratio * 100));
      return `<div class="bar-track"><div class="bar-fill" style="width:${pct.toFixed(1)}%;background:${b.color}"></div></div>`;
    }).join("")}</div>`;
  }

  const q01m = DATA.tpch.macos.scales.sf10.queries[0];
  const q01l = DATA.tpch.linux.scales.sf10.queries[0];
  const q19m = DATA.tpch.macos.scales.sf10.queries[18];
  const q19l = DATA.tpch.linux.scales.sf10.queries[18];
  const q01Best = Math.min(q01m.warpcc_ms, q01m.ftlc_ms, q01m.fb_ms);
  const q19Best = Math.min(q19m.warpcc_ms, q19m.ftlc_ms, q19m.fb_ms);
  const linMax = Math.max(lin10.warpcc_geomean, lin10.ftlc_geomean, lin10.fb_geomean, 1.0);
  const macMax = Math.max(mac10.warpcc_geomean, mac10.ftlc_geomean, mac10.fb_geomean, 1.0);
  const asofM = DATA.ecosystem.asof.macos;
  const asofL = DATA.ecosystem.asof.linux;
  const asofBest = Math.min(asofM.warpdb_ftlc.warm_exec_ms, asofM.warpdb_clang.warm_exec_ms);
  const shmL = DATA.ecosystem.shm.linux;
  const shmM = DATA.ecosystem.shm.macos;

  const leftRows = [
    {
      name: "Query Compile",
      sub: "TPC-H 22q median",
      bars: [
        { color: COL.gold, ratio: Math.min(lin10.warpcc_compile_ms, lin10.ftlc_compile_ms) / lin10.warpcc_compile_ms },
        { color: COL.teal, ratio: Math.min(lin10.warpcc_compile_ms, lin10.ftlc_compile_ms) / lin10.ftlc_compile_ms },
        { color: COL.blue, ratio: Math.min(lin10.warpcc_compile_ms, lin10.ftlc_compile_ms) / lin10.fb_compile_ms },
      ],
      num: `${fmt(lin10.fb_compile_ms / lin10.warpcc_compile_ms, 1)}x`,
      rest: "faster compile than GCC -O3",
      det: `${fmt(lin10.warpcc_compile_ms, 1)} vs ${fmtInt(lin10.fb_compile_ms)} ms Linux · ${fmt(mac10.fb_compile_ms / mac10.warpcc_compile_ms, 1)}x vs Clang (${fmt(mac10.warpcc_compile_ms, 1)} ms)`,
    },
    {
      name: "TPC-H SF10 Linux",
      sub: "60M rows · ARM64 20c",
      bars: [
        { color: COL.gold, ratio: lin10.warpcc_geomean / linMax },
        { color: COL.teal, ratio: lin10.ftlc_geomean / linMax },
        { color: COL.blue, ratio: lin10.fb_geomean / linMax },
        { color: COL.slate, ratio: 1.0 / linMax },
        { color: COL.red, ratio: (lin10.duckdb_total_ms / lin10.polars_total_ms) / linMax },
      ],
      num: `${fmt(lin10.warpcc_geomean)}x`,
      rest: "warpcc geomean (22/22 sweep)",
      det: `${fmtInt(lin10.warpcc_total_ms)} vs ${fmtInt(lin10.duckdb_total_ms)} ms · ${fmt(lin10.warpcc_vs_polars)}x Polars (22/22) · beats GCC`,
    },
    {
      name: "TPC-H SF10 macOS",
      sub: "60M rows · M5 Max 18c",
      bars: [
        { color: COL.gold, ratio: mac10.warpcc_geomean / macMax },
        { color: COL.teal, ratio: mac10.ftlc_geomean / macMax },
        { color: COL.blue, ratio: mac10.fb_geomean / macMax },
        { color: COL.slate, ratio: 1.0 / macMax },
        { color: COL.red, ratio: (mac10.duckdb_total_ms / mac10.polars_total_ms) / macMax },
      ],
      num: `${fmt(mac10.warpcc_geomean)}x`,
      rest: `warpcc vs DuckDB (${fmt(mac10.warpcc_vs_polars)}x Polars)`,
      det: `${fmtInt(mac10.warpcc_total_ms)} vs ${fmtInt(mac10.duckdb_total_ms)} ms · Clang ${fmtInt(mac10.fb_total_ms)} ms (22/22) · FTLC ${fmt(mac10.ftlc_geomean)}x`,
    },
    {
      name: "TPC-H SF1 x86_64",
      sub: "6M rows · AVX2 2c CI",
      bars: [
        { color: COL.teal, ratio: x64_1.ftlc_geomean / Math.max(x64_1.ftlc_geomean, x64_1.fb_geomean, 1.0) },
        { color: COL.blue, ratio: x64_1.fb_geomean / Math.max(x64_1.ftlc_geomean, x64_1.fb_geomean, 1.0) },
        { color: COL.slate, ratio: 1.0 / Math.max(x64_1.ftlc_geomean, x64_1.fb_geomean, 1.0) },
        { color: COL.red, ratio: (x64_1.duckdb_total_ms / x64_1.polars_total_ms) / Math.max(x64_1.ftlc_geomean, x64_1.fb_geomean, 1.0) },
      ],
      num: `${fmt(x64_1.ftlc_geomean)}x`,
      rest: `FTLC vs DuckDB (${fmt(x64_1.ftlc_vs_polars)}x Polars)`,
      det: `${fmtInt(x64_1.ftlc_total_ms)} vs ${fmtInt(x64_1.duckdb_total_ms)} ms · GCC ${fmt(x64_1.fb_geomean)}x · ${fmt(x64_1.fb_compile_ms / x64_1.ftlc_compile_ms, 1)}x faster compile`,
    },
    {
      name: "TPC-H Q19 SF10",
      sub: "60M rows · SWAR-8 join",
      bars: [
        { color: COL.gold, ratio: q19Best / q19m.warpcc_ms },
        { color: COL.teal, ratio: q19Best / q19m.ftlc_ms },
        { color: COL.blue, ratio: q19Best / q19m.fb_ms },
        { color: COL.slate, ratio: q19Best / q19m.duckdb_ms },
        { color: COL.red, ratio: q19Best / q19m.polars_ms },
      ],
      num: `${fmt(q19m.duckdb_ms / q19m.warpcc_ms, 1)}x`,
      rest: `vs DuckDB (${fmt(q19m.polars_ms / q19m.warpcc_ms, 1)}x vs Polars)`,
      det: `${fmt(q19m.warpcc_ms)} / ${fmt(q19m.ftlc_ms)} ms vs ${fmt(q19m.duckdb_ms, 1)} ms DuckDB · ${fmt(q19l.duckdb_ms / q19l.warpcc_ms, 1)}x Linux`,
    },
  ];

  const rightRows = [
    {
      name: "Compile-Time Regex",
      sub: "10M rows · warpcc re DFA",
      bars: [
        { color: COL.gold, ratio: 1.0 },
        { color: COL.red, ratio: rxMac.warpcc_ms / rxMac.polars_ms },
        { color: COL.slate, ratio: rxMac.warpcc_ms / rxMac.duckdb_ms },
        { color: COL.teal, ratio: rxMac.warpcc_ms / rxMac.ftlc_ms },
      ],
      num: `${fmt(rxLin.vs_duckdb)}x`,
      rest: `vs DuckDB Linux (${fmt(rxMac.vs_duckdb)}x macOS)`,
      det: `${fmt(rxMac.warpcc_ms)} ms macOS · ${fmt(rxLin.warpcc_ms, 1)} ms Linux · ${fmt(rxMac.vs_std, 1)}x std::regex`,
    },
    {
      name: "Inline C++23 UDAF",
      sub: "20M rows · wavg(x, w)",
      bars: [
        { color: COL.teal, ratio: 1.0 },
        { color: COL.slate, ratio: udafMac.warpdb_wall_ms / udafMac.duckdb_native_sql_ms },
        { color: COL.slateDim, ratio: udafMac.warpdb_wall_ms / udafMac.duckdb_python_udf_ms },
      ],
      num: `${fmtInt(udafMac.speedup_vs_duckdb_python_udf_x)}x`,
      rest: "vs DuckDB Python UDF",
      det: `${fmt(udafMac.speedup_vs_duckdb_native_sql_x)}x vs DuckDB SQL · ${fmt(udafMac.warpdb_rows_per_sec / 1e9)}B rows/s · ${fmtInt(udafLin.speedup_vs_duckdb_python_udf_x)}x Linux`,
    },
    {
      name: "ASOF Join",
      sub: "10M x 10M time-series",
      bars: [
        { color: COL.teal, ratio: asofBest / asofM.warpdb_ftlc.warm_exec_ms },
        { color: COL.blue, ratio: asofBest / asofM.warpdb_clang.warm_exec_ms },
        { color: COL.slate, ratio: asofBest / asofM.duckdb_ms },
        { color: COL.red, ratio: asofBest / asofM.polars_ms },
      ],
      num: `${fmt(asofM.duckdb_ms / asofM.warpdb_clang.warm_exec_ms)}x`,
      rest: "faster than DuckDB (Clang)",
      det: `${fmt(asofM.duckdb_ms / asofM.warpdb_ftlc.warm_exec_ms)}x FTLC · ${fmt(asofM.polars_ms / asofM.warpdb_clang.warm_exec_ms)}x vs Polars · ${fmt(asofL.duckdb_ms / asofL.warpdb_ftlc.warm_exec_ms)}x Linux`,
    },
    {
      name: "Zero-Disk SHM",
      sub: "10M Arrow rows · 0 B disk",
      bars: [
        { color: COL.teal, ratio: 1.0 },
        { color: COL.slate, ratio: shmL.warpdb_ftlc_wall_ms / shmL.duckdb_warm_ms },
      ],
      thick: true,
      num: `${fmt(shmL.speedup_wall_vs_duckdb)}x`,
      rest: "faster wall than DuckDB",
      det: `${fmt(shmL.warpdb_ftlc_wall_ms)} vs ${fmt(shmL.duckdb_warm_ms)} ms Linux (${fmt(shmL.speedup_exec_vs_duckdb)}x exec) · ${fmt(shmM.speedup_wall_vs_duckdb)}x macOS`,
    },
    {
      name: "Remote S3 Parquet",
      sub: "23.2 MB · SigV4 Range",
      bars: [
        { color: COL.teal, ratio: 1.0 },
        { color: COL.slate, ratio: s3Mac.s3_sigv4_selective_range.bytes_transferred / s3Mac.file_bytes },
      ],
      thick: true,
      num: `${fmtInt(s3Ratio)}x`,
      rest: "less S3 transfer (0.57%)",
      det: `${fmtInt(s3Mac.s3_sigv4_selective_range.bytes_transferred / 1e3)} KB vs ${fmt(s3Mac.file_bytes / 1e6, 1)} MB · ${fmtInt(s3CntRatio)}x footer COUNT(*) · LRU 0 B`,
    },
  ];

  function renderOvCol(header, rows) {
    return `<div><div class="col-sec-hdr">${header}</div>${rows.map(r => `
      <div class="ov-row">
        <div><div class="ov-name">${r.name}</div><div class="ov-sub">${r.sub}</div></div>
        ${renderBarStack(r.bars, !!r.thick)}
        <div><div class="ov-head"><strong>${r.num}</strong>${r.rest}</div><div class="ov-det">${r.det}</div></div>
      </div>
    `).join("")}</div>`;
  }
  document.getElementById("overview-cols").innerHTML =
    renderOvCol("TPC-H (22 Queries) · 3 Architectures · Compile", leftRows) +
    renderOvCol("Plugins · Zero-FFI C++23 · ASOF · SHM · S3 I/O", rightRows);

  // 3. Interactive TPC-H Explorer
  const state = { tpchPlat: "linux", tpchScale: "sf10", tpchMetric: "throughput", sortKey: "id", sortDir: 1, plugPlat: "linux", progPlat: "linux", neonPlat: "macos" };

  function bindSeg(id, key, onChange) {
    const el = document.getElementById(id);
    el.addEventListener("click", (e) => {
      const btn = e.target.closest("button");
      if (!btn) return;
      el.querySelectorAll("button").forEach(b => b.classList.remove("active"));
      btn.classList.add("active");
      state[key] = btn.dataset.val;
      onChange();
    });
  }

  function renderTpch() {
    const platObj = DATA.tpch[state.tpchPlat];
    const hasWc = !!platObj.has_warpcc;
    const sf10Btn = document.querySelector('#tpch-scale-seg button[data-val="sf10"]');
    const sf1Btn = document.querySelector('#tpch-scale-seg button[data-val="sf1"]');
    if (!platObj.scales.sf10) {
      state.tpchScale = "sf1";
      sf10Btn.disabled = true;
      sf10Btn.style.opacity = "0.35";
      sf10Btn.classList.remove("active");
      sf1Btn.classList.add("active");
    } else {
      sf10Btn.disabled = false;
      sf10Btn.style.opacity = "1";
    }
    const fbLabel = platObj.fallback_label;
    const sc = platObj.scales[state.tpchScale];
    const s = sc.summary;
    const pTotal = hasWc ? s.warpcc_total_ms : s.ftlc_total_ms;
    const pComp = hasWc ? s.warpcc_compile_ms : s.ftlc_compile_ms;
    const pName = hasWc ? "warpcc" : "FTLC";

    const sumCards = [];
    if (hasWc) {
      sumCards.push({ l: "WarpDB (warpcc) Total", v: `${fmt(s.warpcc_total_ms)} ms`, d: `${fmt(s.warpcc_geomean)}x vs DuckDB (${s.warpcc_wins}/22) · ${fmt(s.warpcc_vs_polars)}x Polars (${s.warpcc_wins_polars}/22)`, c: COL.gold });
    }
    sumCards.push(
      { l: "WarpDB (FTLC 0.4.24)", v: `${fmt(s.ftlc_total_ms)} ms`, d: `${fmt(s.ftlc_geomean)}x vs DuckDB (${s.ftlc_wins}/22) · ${fmt(s.ftlc_vs_polars)}x Polars (${s.ftlc_wins_polars}/22)`, c: COL.teal },
      { l: `WarpDB (${fbLabel})`, v: `${fmt(s.fb_total_ms)} ms`, d: `${fmt(s.fb_geomean)}x vs DuckDB (${s.fb_wins}/22) · ${fmt(s.fb_compile_ms, 0)} ms compile`, c: "#7cb3ff" },
      { l: "DuckDB 2.0.1 / Polars", v: `${fmt(s.duckdb_total_ms)} ms`, d: `Polars 2.2.0: ${fmt(s.polars_total_ms)} ms (warm in-memory)`, c: "var(--text-primary)" },
      { l: "Compile Speedup", v: `${fmt(s.fb_compile_ms / pComp, 1)}x`, d: `${pName} ${fmt(pComp, 1)} ms vs ${fbLabel} ${fmt(s.fb_compile_ms, 0)} ms${s.storage_ratio ? ` · v3 ${fmt(s.storage_ratio, 2)}x comp` : ""}`, c: COL.green }
    );
    document.getElementById("tpch-summary").innerHTML = sumCards.map(x => `<div class="s-box"><div class="sl">${x.l}</div><div class="sv" style="color:${x.c}">${x.v}</div><div class="sd">${x.d}</div></div>`).join("");

    // Grouped bar chart per query
    const qs = sc.queries;
    const pMs = (q) => (hasWc ? q.warpcc_ms : q.ftlc_ms);
    const pCMs = (q) => (hasWc ? q.warpcc_compile_ms : q.ftlc_compile_ms);
    const maxSpeedup = Math.max(...qs.map(q => Math.max(q.duckdb_ms / pMs(q), q.duckdb_ms / q.fb_ms, 1)));

    document.getElementById("tpch-chart").innerHTML = qs.map(q => {
      let bars = [];
      let statHtml = "";
      if (state.tpchMetric === "throughput") {
        const vals = [q.ftlc_ms, q.fb_ms, q.duckdb_ms, q.polars_ms];
        if (hasWc) vals.push(q.warpcc_ms);
        const best = Math.min(...vals);
        if (hasWc) bars.push({ color: COL.gold, ratio: best / q.warpcc_ms });
        bars.push(
          { color: COL.teal, ratio: best / q.ftlc_ms },
          { color: COL.blue, ratio: best / q.fb_ms },
          { color: COL.slate, ratio: best / q.duckdb_ms },
          { color: COL.red, ratio: best / q.polars_ms },
        );
        const sp = q.duckdb_ms / pMs(q);
        statHtml = `<span class="win">${fmt(pMs(q))} ms</span><br>${fmt(sp)}x Duck`;
      } else if (state.tpchMetric === "speedup") {
        const spP = q.duckdb_ms / pMs(q);
        const spF = q.duckdb_ms / q.ftlc_ms;
        const spB = q.duckdb_ms / q.fb_ms;
        if (hasWc) bars.push({ color: COL.gold, ratio: spP / maxSpeedup });
        bars.push(
          { color: COL.teal, ratio: spF / maxSpeedup },
          { color: COL.blue, ratio: spB / maxSpeedup },
          { color: COL.slate, ratio: 1.0 / maxSpeedup },
        );
        statHtml = `<span class="win">${fmt(spP)}x</span><br>Polars ${fmt(q.polars_ms / pMs(q))}x`;
      } else {
        const bestC = hasWc ? Math.min(q.warpcc_compile_ms, q.ftlc_compile_ms) : q.ftlc_compile_ms;
        if (hasWc) bars.push({ color: COL.gold, ratio: bestC / q.warpcc_compile_ms });
        bars.push(
          { color: COL.teal, ratio: bestC / q.ftlc_compile_ms },
          { color: COL.blue, ratio: bestC / q.fb_compile_ms },
        );
        statHtml = `<span class="win">${fmt(pCMs(q), 1)} ms</span><br>${fmt(q.fb_compile_ms / pCMs(q), 1)}x faster`;
      }
      return `<div class="q-bar-row"><div class="q-id">${q.id}</div>${renderBarStack(bars)}<div class="q-stat">${statHtml}</div></div>`;
    }).join("");

    // Sortable table
    if (!hasWc && (state.sortKey === "warpcc_ms" || state.sortKey === "warpcc_compile_ms")) {
      state.sortKey = "id";
      state.sortDir = 1;
    }
    const sorted = [...qs].sort((a, b) => {
      const k = state.sortKey;
      let va, vb;
      if (k === "id") { va = a.id; vb = b.id; return state.sortDir * va.localeCompare(vb); }
      if (k === "vs_duck") { va = a.duckdb_ms / pMs(a); vb = b.duckdb_ms / pMs(b); }
      else if (k === "vs_pol") { va = a.polars_ms / pMs(a); vb = b.polars_ms / pMs(b); }
      else if (k === "vs_fb") { va = a.fb_ms / pMs(a); vb = b.fb_ms / pMs(b); }
      else { va = a[k]; vb = b[k]; }
      return state.sortDir * (va - vb);
    });

    const cols = [{ k: "id", l: "Query" }];
    if (hasWc) cols.push({ k: "warpcc_ms", l: "warpcc (ms)" });
    cols.push(
      { k: "ftlc_ms", l: "FTLC (ms)" },
      { k: "fb_ms", l: `${fbLabel} (ms)` },
      { k: "duckdb_ms", l: "DuckDB (ms)" },
      { k: "polars_ms", l: "Polars (ms)" },
      { k: hasWc ? "warpcc_compile_ms" : "ftlc_compile_ms", l: `${pName} Comp` },
      { k: "vs_duck", l: "vs DuckDB" },
      { k: "vs_pol", l: "vs Polars" },
      { k: "vs_fb", l: `vs ${fbLabel.split(" ")[0]}` },
    );

    const thead = `<thead><tr>${cols.map(c => {
      const arrow = state.sortKey === c.k ? (state.sortDir > 0 ? " ▲" : " ▼") : "";
      return `<th data-sort="${c.k}">${c.l}${arrow}</th>`;
    }).join("")}</tr></thead>`;

    const tbody = `<tbody>${sorted.map(q => {
      const pm = pMs(q);
      const vsDuck = q.duckdb_ms / pm;
      const vsPol = q.polars_ms / pm;
      const vsFb = q.fb_ms / pm;
      return `<tr>
        <td>${q.id}</td>
        ${hasWc ? `<td class="hl-gold">${fmt(q.warpcc_ms)}</td>` : ""}
        <td class="hl-teal">${fmt(q.ftlc_ms)}</td>
        <td class="hl-blue">${fmt(q.fb_ms)}</td>
        <td>${fmt(q.duckdb_ms)}</td>
        <td>${fmt(q.polars_ms)}</td>
        <td>${fmt(pCMs(q), 1)} ms</td>
        <td><span class="pill">${fmt(vsDuck)}x</span></td>
        <td><span class="pill teal">${fmt(vsPol)}x</span></td>
        <td><span class="pill ${vsFb >= 1.0 ? "" : "muted"}">${fmt(vsFb)}x</span></td>
      </tr>`;
    }).join("")}</tbody>`;

    const tbl = document.getElementById("tpch-table");
    tbl.innerHTML = thead + tbody;
    tbl.querySelectorAll("thead th").forEach(th => {
      th.addEventListener("click", () => {
        const k = th.dataset.sort;
        if (state.sortKey === k) state.sortDir *= -1;
        else { state.sortKey = k; state.sortDir = k === "id" ? 1 : -1; }
        renderTpch();
      });
    });

    const noteEl = document.getElementById("tpch-note");
    if (state.tpchPlat === "x64") {
      noteEl.innerHTML = `<strong>Native x86_64 Linux AVX2 (2c GitHub Runner) Highlight:</strong> Stock <code>FTLC 0.4.24</code> runs all 22 SF1 queries in <strong>${fmt(s.ftlc_total_ms)} ms</strong> warm (<strong>${fmt(s.ftlc_geomean)}x</strong> geomean vs. DuckDB 21/22, <strong>${fmt(s.ftlc_vs_polars)}x</strong> vs. Polars 22/22 sweep) while compiling <strong>${fmt(s.fb_compile_ms / s.ftlc_compile_ms, 1)}x faster</strong> than <code>GCC -O3</code> (${fmt(s.ftlc_compile_ms, 1)} vs. ${fmt(s.fb_compile_ms, 0)} ms).`;
    } else if (state.tpchPlat === "macos" && state.tpchScale === "sf10") {
      noteEl.innerHTML = `<strong>Idle Apple Silicon M5 Max SF10 Highlight:</strong> <code>WarpDB (warpcc)</code> sets a new idle record at <strong>${fmt(s.warpcc_total_ms)} ms</strong> warm (${fmt(s.warpcc_geomean)}x vs. DuckDB 21/22, ${fmt(s.warpcc_vs_polars)}x vs. Polars 22/22 sweep, ${fmt(s.fb_compile_ms / s.warpcc_compile_ms, 1)}x faster compile than Clang), while <code>Clang -O3</code> breaks 300 ms at <strong>${fmt(s.fb_total_ms)} ms</strong> (22/22 sweep).`;
    } else if (state.tpchPlat === "linux" && state.tpchScale === "sf10") {
      noteEl.innerHTML = `<strong>Idle ARM64 Linux SF10 Highlight:</strong> <code>WarpDB (warpcc)</code> completes all 22 SF10 queries in <strong>${fmt(s.warpcc_total_ms)} ms</strong> warm (${fmt(s.warpcc_wall_ms)} ms wall), sweeping <strong>22 / 22</strong> over DuckDB (${fmt(s.warpcc_geomean)}x geomean) and <strong>22 / 22</strong> over Polars (${fmt(s.warpcc_vs_polars)}x geomean), beating <code>GCC -O3</code> total time (${fmt(s.fb_total_ms)} ms) while compiling <strong>${fmt(s.fb_compile_ms / s.warpcc_compile_ms, 1)}x faster</strong> (${fmt(s.warpcc_compile_ms, 1)} vs. ${fmt(s.fb_compile_ms, 1)} ms).`;
    } else {
      noteEl.innerHTML = `<strong>SF1 Summary (${state.tpchPlat === "linux" ? "ARM64 Linux 20c" : "Apple Silicon macOS 18c"}):</strong> All 22 queries compile to single fused binaries in ${fmt(pComp, 1)} ms median (${fmt(s.fb_compile_ms / pComp, 1)}x faster than ${fbLabel}) with ${fmt(s.storage_v3_mb, 1)} MB compressed v3 footprint (${fmt(s.storage_ratio, 2)}x vs. uncompressed v2).`;
    }
  }

  // 4. Plugins Table
  function renderPlugins() {
    const p = DATA.plugins[state.plugPlat];
    const head = `<thead><tr>
      <th>Workload (10M Rows)</th>
      <th>warpcc re DFA</th>
      <th>warpcc Comp</th>
      <th>DuckDB (RE2)</th>
      <th>Polars</th>
      <th>FTLC (std::regex)</th>
      <th>${p.fallback_label}</th>
      <th>vs DuckDB</th>
      <th>vs Polars</th>
      <th>vs std::regex</th>
    </tr></thead>`;
    const body = `<tbody>${p.rows.map(r => `<tr>
      <td>${r.title}<div style="font-size:11px;color:var(--text-muted);font-weight:400">${r.subtitle}</div></td>
      <td class="hl-gold">${fmt(r.warpcc_ms)} ms</td>
      <td>${fmt(r.warpcc_compile_ms, 1)} ms</td>
      <td>${fmt(r.duckdb_ms)} ms</td>
      <td>${fmt(r.polars_ms)} ms</td>
      <td class="hl-teal">${fmt(r.ftlc_ms)} ms</td>
      <td class="hl-blue">${fmt(r.fb_ms)} ms</td>
      <td><span class="pill">${fmt(r.vs_duckdb)}x</span></td>
      <td><span class="pill teal">${fmt(r.vs_polars)}x</span></td>
      <td><span class="pill">${fmt(r.vs_std, 1)}x</span></td>
    </tr>`).join("")}</tbody>`;
    document.getElementById("plug-table").innerHTML = head + body;
  }

  // 5. Progression
  function renderProg() {
    const rows = DATA.progression[state.progPlat];
    const fbName = state.progPlat === "linux" ? "GCC -O3" : "Clang -O3";
    const maxMs = Math.max(...rows.map(r => Math.max(r.ftlc_ms || 0, r.warpcc_ms || 0, r.fb_ms || 0)));
    document.getElementById("prog-body").innerHTML = rows.map(r => {
      const bars = [];
      if (r.warpcc_ms != null) bars.push({ color: COL.gold, ratio: r.warpcc_ms / maxMs });
      bars.push({ color: COL.teal, ratio: r.ftlc_ms / maxMs });
      bars.push({ color: COL.blue, ratio: r.fb_ms / maxMs });
      const headline = r.warpcc_ms != null ? `${fmt(r.warpcc_ms)} ms` : `${fmt(r.ftlc_ms)} ms`;
      const det = r.warpcc_ms != null
        ? `FTLC ${fmt(r.ftlc_ms)} · ${fbName.split(" ")[0]} ${fmt(r.fb_ms)}`
        : `${fbName.split(" ")[0]} ${fmt(r.fb_ms)} ms`;
      return `<div class="prog-row">
        <div><div class="prog-ver">${r.ver}</div><div class="prog-note">${r.note}</div></div>
        ${renderBarStack(bars)}
        <div style="text-align:right;font-family:var(--mono);font-size:12.5px">
          <div class="hl-gold">${headline} (${fmt(r.geomean)}x)</div>
          <div style="font-size:11px;color:var(--text-muted)">${det}</div>
        </div>
      </div>`;
    }).join("");
    const first = rows[0];
    const last = rows[rows.length - 1];
    const bestLast = last.warpcc_ms || last.ftlc_ms;
    const drop = first.ftlc_ms - bestLast;
    const pct = (drop / first.ftlc_ms) * 100;
    document.getElementById("prog-note").innerHTML =
      `<strong>Shorter bar = lower total latency (ms).</strong> From <code>v1.0.0</code> to <code>v1.3.0</code>, SF10 total warm time dropped by <strong>${fmt(drop, 1)} ms (-${fmt(pct, 1)}%)</strong> on ${state.progPlat === "linux" ? "ARM64 Linux" : "Apple Silicon macOS"} (and ${fbName} dropped from ${fmt(first.fb_ms, 1)} ms to ${fmt(last.fb_ms, 1)} ms) with 0% regression after adding nested types, lakehouse readers, and ADBC.`;
  }

  // 6. NEON Table
  function renderNeon() {
    const n = DATA.neon[state.neonPlat];
    const head = `<thead><tr>
      <th>Kernel</th>
      <th>warpcc</th>
      <th>FTLC</th>
      <th>${n.sys_label.split(" ")[0]}</th>
      <th>vs FTLC</th>
      <th>vs ${n.sys_label.split(" ")[0]}</th>
    </tr></thead>`;
    const body = `<tbody>${n.rows.map(r => `<tr>
      <td>${r.name}</td>
      <td class="hl-gold">${fmt(r.warpcc_ms, 3)} ms</td>
      <td>${fmt(r.ftlc_ms, 3)} ms</td>
      <td class="hl-blue">${fmt(r.sys_ms, 3)} ms</td>
      <td><span class="pill">${fmt(r.vs_ftlc)}x</span></td>
      <td><span class="pill ${r.vs_sys >= 1.0 ? "teal" : "muted"}">${fmt(r.vs_sys)}x</span></td>
    </tr>`).join("")}</tbody>`;
    document.getElementById("neon-table").innerHTML = head + body;
    document.getElementById("neon-note").innerHTML =
      `<strong>Compile Speed:</strong> <code>warpcc</code> compiles the full 11-kernel suite in <strong>${fmt(n.compile_warpcc_ms)} ms</strong> vs. <code>${n.sys_label}</code> <strong>${fmt(n.compile_sys_ms)} ms</strong> (<strong>${fmt(n.compile_sys_ms / n.compile_warpcc_ms, 1)}x faster compile</strong>).`;
  }

  // 7. Ecosystem Table
  const eco = DATA.ecosystem;
  const ecoRows = [
    [
      "Inline C++23 UDAF wavg(x, w)",
      "20M rows, 64 groups",
      `${fmt(eco.udaf.macos.warpdb_exec_ms)} ms warm (${fmt(eco.udaf.macos.warpdb_compile_ms, 1)} ms compile, ${fmt(eco.udaf.macos.warpdb_rows_per_sec / 1e9)}B/s)`,
      `${fmt(eco.udaf.linux.warpdb_exec_ms)} ms warm (${fmt(eco.udaf.linux.warpdb_compile_ms, 1)} ms compile, ${fmt(eco.udaf.linux.warpdb_rows_per_sec / 1e9)}B/s)`,
      `${fmt(eco.udaf.macos.speedup_vs_duckdb_python_udf_x, 0)}x / ${fmt(eco.udaf.linux.speedup_vs_duckdb_python_udf_x, 0)}x vs DuckDB Python UDF`,
    ],
    [
      "ASOF JOIN (Time-Series)",
      "10M x 10M rows",
      `${fmt(eco.asof.macos.warpdb_clang.warm_exec_ms)} ms Clang / ${fmt(eco.asof.macos.warpdb_ftlc.warm_exec_ms)} ms FTLC`,
      `${fmt(eco.asof.linux.warpdb_ftlc.warm_exec_ms)} ms FTLC`,
      `${fmt(eco.asof.macos.duckdb_ms / eco.asof.macos.warpdb_clang.warm_exec_ms)}x macOS / ${fmt(eco.asof.linux.duckdb_ms / eco.asof.linux.warpdb_ftlc.warm_exec_ms)}x Linux vs DuckDB`,
    ],
    [
      "Zero-Disk SHM Arrow Scan",
      "10M rows, 0 B disk",
      `${fmt(eco.shm.macos.warpdb_ftlc_wall_ms)} ms wall (${fmt(eco.shm.macos.speedup_wall_vs_duckdb)}x)`,
      `${fmt(eco.shm.linux.warpdb_ftlc_wall_ms)} ms wall (${fmt(eco.shm.linux.speedup_wall_vs_duckdb)}x)`,
      `${fmt(eco.shm.macos.speedup_exec_vs_duckdb)}x macOS / ${fmt(eco.shm.linux.speedup_exec_vs_duckdb)}x Linux exec vs DuckDB`,
    ],
    [
      "Parallel NDJSON + json_extract",
      "100K rows",
      `${fmt(eco.ndjson.macos.warpdb_ms, 1)} ms (${fmt(eco.ndjson.macos.throughput_mb_s, 0)} MB/s)`,
      `${fmt(eco.ndjson.linux.warpdb_ms, 1)} ms (${fmt(eco.ndjson.linux.throughput_mb_s, 0)} MB/s)`,
      `${fmt(eco.ndjson.macos.duckdb_ms / eco.ndjson.macos.warpdb_ms)}x macOS / ${fmt(eco.ndjson.linux.duckdb_ms / eco.ndjson.linux.warpdb_ms)}x Linux vs DuckDB`,
    ],
    [
      "Remote S3 SigV4 Range Parquet",
      "23.2 MB file, 64 RGs",
      `${fmt(eco.s3.macos.s3_sigv4_selective_range.transfer_ratio_pct, 3)}% selective / ${fmt(eco.s3.macos.footer_count_star.transfer_ratio_pct, 3)}% COUNT(*)`,
      `${fmt(eco.s3.linux.s3_sigv4_selective_range.transfer_ratio_pct, 3)}% selective / ${fmt(eco.s3.linux.footer_count_star.transfer_ratio_pct, 3)}% COUNT(*)`,
      `5/5 SigV4 verified, 0 B LRU hit (${fmt(eco.s3.macos.http_selective_range.lru_cached_wall_ms, 3)} ms)`,
    ],
    [
      "pgwire v3 Extended Query ($1)",
      "1M rows, psycopg 3.3",
      `${fmt(eco.pgwire.macos.extended_param_100x.p50_ms, 3)} ms p50 (${fmt(eco.pgwire.macos.extended_param_100x.qps, 0)} QPS)`,
      `${fmt(eco.pgwire.linux.extended_param_100x.p50_ms, 3)} ms p50 (${fmt(eco.pgwire.linux.extended_param_100x.qps, 0)} QPS)`,
      `0 protocol errors, network C++ UDFs gated off by default`,
    ],
    [
      "16 MB Kernel SHM Output Slab",
      "Persistent --serve IPC",
      `${fmt(eco.shm_ipc.macos.shm_slab_ipc.shm_ipc_overhead_ms, 3)} ms IPC (${fmt(eco.shm_ipc.macos.shm_slab_ipc.wall_speedup_vs_oneshot_x)}x vs disk)`,
      `${fmt(eco.shm_ipc.linux.shm_slab_ipc.shm_ipc_overhead_ms, 3)} ms IPC (${fmt(eco.shm_ipc.linux.shm_slab_ipc.wall_speedup_vs_oneshot_x)}x vs disk)`,
      `Radix Top-K 100K groups: ${fmt(eco.shm_ipc.macos.radix_topk_100k_groups.speedup_vs_duckdb_x)}x macOS / ${fmt(eco.shm_ipc.linux.radix_topk_100k_groups.speedup_vs_duckdb_x)}x Linux`,
    ],
  ];

  document.getElementById("eco-table").innerHTML = `<thead><tr>
    <th>Benchmark</th><th>Scale</th><th>Apple Silicon macOS (18c)</th><th>ARM64 Linux (20c)</th><th>Headline Comparison</th>
  </tr></thead><tbody>${ecoRows.map(r => `<tr>
    <td>${r[0]}</td><td>${r[1]}</td><td class="hl-teal">${r[2]}</td><td class="hl-gold">${r[3]}</td><td>${r[4]}</td>
  </tr>`).join("")}</tbody>`;

  // 8. v1.4 Tiered Small-Table Cold Shootout
  state.dailyPlat = "linux";
  function renderDaily() {
    const d = DATA.daily[state.dailyPlat];
    const head = `<thead><tr>
      <th>ID</th><th>Query</th><th>Rows</th><th>WarpDB eval (cold)</th><th>DuckDB 2.0.1 (cold)</th><th>Forced Compile (cold)</th><th>vs DuckDB</th>
    </tr></thead>`;
    const body = `<tbody>${d.queries.map(q => `<tr>
      <td>${q.id}</td>
      <td>${q.label}</td>
      <td>${fmtInt(q.rows_in)}</td>
      <td class="hl-gold">${fmt(q.eval_cold_ms, 3)} ms</td>
      <td>${fmt(q.duckdb_cold_ms, 3)} ms</td>
      <td>${fmt(q.compiled_cold_ms, 1)} ms</td>
      <td><span class="pill ${q.speedup_eval_vs_duckdb >= 1.0 ? "teal" : "muted"}">${fmt(q.speedup_eval_vs_duckdb)}x</span></td>
    </tr>`).join("")}</tbody>`;
    document.getElementById("daily-table").innerHTML = head + body;
    const sm = d.summary;
    document.getElementById("daily-note").innerHTML =
      `<strong>10-Query Cold Total (${state.dailyPlat === "linux" ? "ARM64 Linux 20c" : "Apple Silicon macOS 18c"}):</strong> <code>eval</code> finishes in <strong>${fmt(sm.eval_total_cold_ms, 3)} ms</strong> (0 compiles) vs. <code>DuckDB 2.0.1</code> <strong>${fmt(sm.duckdb_total_cold_ms, 3)} ms</strong> (<strong>${fmt(sm.total_speedup_eval_vs_duckdb)}x faster</strong>) and forced compilation <strong>${fmt(sm.compiled_total_cold_ms, 1)} ms</strong> (<strong>${fmt(sm.total_speedup_eval_vs_compiled, 1)}x faster</strong>).`;
  }

  bindSeg("tpch-plat-seg", "tpchPlat", renderTpch);
  bindSeg("tpch-scale-seg", "tpchScale", renderTpch);
  bindSeg("tpch-metric-seg", "tpchMetric", renderTpch);
  bindSeg("plug-plat-seg", "plugPlat", renderPlugins);
  bindSeg("daily-plat-seg", "dailyPlat", renderDaily);
  bindSeg("prog-plat-seg", "progPlat", renderProg);
  bindSeg("neon-plat-seg", "neonPlat", renderNeon);

  renderTpch();
  renderPlugins();
  renderDaily();
  renderProg();
  renderNeon();
})();
</script>
</body>
</html>
"""


def main() -> int:
    DOCS_DIR.mkdir(parents=True, exist_ok=True)
    payload = build_payload()
    # Escape '</' inside embedded JSON so script tag can never break
    json_str = json.dumps(payload, separators=(",", ":")).replace("</", "<\\/")
    html_out = HTML_TEMPLATE.replace("__BENCH_JSON__", json_str)
    out_path = DOCS_DIR / "benchmarks.html"
    out_path.write_text(html_out, encoding="utf-8")
    print(f"Generated {out_path} ({out_path.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
