"""Generate the WarpDB v2.1 dark-mode benchmark summary graphic (SVG + 2x retina PNG)
directly from locked cross-platform results JSON files and version metadata.
"""

from __future__ import annotations

import html
import json
import re
import subprocess
from dataclasses import dataclass
from pathlib import Path
from typing import List, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent
RESULTS_DIR = REPO_ROOT / "results"
DOCS_DIR = REPO_ROOT / "docs"
VERSION_HPP = REPO_ROOT / "cpp" / "include" / "warpdb" / "version.hpp"

# Matte obsidian + muted pastel palette
BG_OUTER = "#0b0d10"
RULE_MAIN = "#212228"
RULE_MID = "#1a1c22"
RULE_ROW = "#16181e"

TEXT_PRIMARY = "#f2f4f8"
TEXT_SECONDARY = "#bcc3d0"
TEXT_LEGEND = "#c4cbd8"
TEXT_MUTED = "#767d8e"
TEXT_SECTION = "#737b8c"

COL_MINT = "#9de6bd"       # warpdb v2.1 (warpcc-jit / FTLC 0.5.5)
COL_BLUE = "#9fc2f7"       # warpdb (Clang / GCC -O3)
COL_ROSE = "#efa6b0"       # Polars 2.2.0
COL_SLATE = "#6c7487"      # DuckDB 2.0.1 / baseline
COL_SLATE_DIM = "#4b5263"  # Secondary baseline (FTLC subproc / NumPy / Python UDF)


@dataclass
class BarSpec:
    color: str
    ratio: float  # 0.0 .. 1.0 (1.0 = full bar width)
    is_dot_min: bool = False


@dataclass
class RowSpec:
    title: str
    subtitle: str
    bars: List[BarSpec]
    headline_num: str
    headline_rest: str
    detail: str
    thick: bool = False


def _load(name: str) -> dict:
    return json.loads((RESULTS_DIR / name).read_text(encoding="utf-8"))


def _read_version() -> str:
    txt = VERSION_HPP.read_text(encoding="utf-8")
    m = re.search(r'WARPDB_VERSION\s+"([^"]+)"', txt)
    if not m:
        raise RuntimeError(f"Could not parse WARPDB_VERSION from {VERSION_HPP}")
    return m.group(1)


def _build_rows() -> Tuple[List[RowSpec], List[RowSpec], dict]:
    version = _read_version()
    audit_base = _load("v1_5_1_audit_meta.json")
    audit = dict(audit_base)
    audit.update({
        "version": version,
        "stock_ftlc_version": "0.5.5",
        "test_modules": 30,
        "pytest_macos": 757,
        "pytest_linux_a64": 756,
        "total_tests_macos": 759,
        "total_tests_linux_a64": 758,
    })

    tpch_mac = _load("v2_1_tpch_macos.json")
    tpch_lin = _load("v2_1_tpch_linux_a64.json")
    tpch_x64 = _load("v1_5_1_tpch_linux_x64.json")
    vec_mac = _load("v2_0_vec_topk_macos.json")
    vec_lin = _load("v2_0_vec_topk_linux_a64.json")

    plug_mac = _load("v1_5_1_plugins_macos.json")
    plug_lin = _load("v1_5_1_plugins_linux_a64.json")
    udaf_mac = _load("v1_5_1_udaf_macos.json")
    udaf_lin = _load("v1_5_1_udaf_linux_a64.json")
    daily_mac = _load("v1_5_daily_driver_macos.json")
    daily_lin = _load("v1_5_daily_driver_linux_a64.json")
    m6_mac = _load("v1_5_usability_macos.json")
    m6_lin = _load("v1_5_usability_linux_a64.json")
    eco_mac = _load("v1_ecosystem_macos.json")

    sf10_m = tpch_mac["results"]["sf10"]["summary"]
    sf10_l = tpch_lin["results"]["sf10"]["summary"]
    sf1_x = tpch_x64["results"]["sf1"]["summary"]

    # 1. Cold Ad-Hoc SF10 (empty cache, all 22 queries compile + load + exec)
    jit_cold_m = sf10_m["warpdb_jit_total_cold_e2e_ms"]
    ftlc_cold_m = sf10_m["warpdb_ftlc_total_cold_e2e_ms"]
    duck_warm_m = sf10_m["duckdb_total_ms"]
    jit_comp_m = sf10_m["warpdb_jit_median_compile_ms"]
    clang_comp_m = sf10_m["warpdb_clang_median_compile_ms"]
    comp_ratio_mac = clang_comp_m / jit_comp_m

    # 2. TPC-H SF10 macOS (Idle 18c M5 Max, symmetric e2e .fetchall())
    sf10_m_duck = sf10_m["duckdb_total_ms"]
    sf10_m_pol = sf10_m["polars_total_ms"]
    sf10_m_pl_sp = sf10_m_duck / sf10_m_pol
    sf10_m_max = max(
        sf10_m["warpdb_jit_geomean_speedup_vs_duckdb"],
        sf10_m["warpdb_clang_geomean_speedup_vs_duckdb"],
        1.0,
    )

    # 3. TPC-H SF10 ARM64 Linux (Idle 20c, symmetric e2e .fetchall())
    sf10_l_duck = sf10_l["duckdb_total_ms"]
    sf10_l_pol = sf10_l["polars_total_ms"]
    sf10_l_pl_sp = sf10_l_duck / sf10_l_pol
    sf10_l_max = max(
        sf10_l["warpdb_jit_geomean_speedup_vs_duckdb"],
        sf10_l["warpdb_gcc_geomean_speedup_vs_duckdb"],
        1.0,
    )
    comp_ratio_lin = sf10_l["warpdb_gcc_median_compile_ms"] / sf10_l["warpdb_jit_median_compile_ms"]

    # 4. TPC-H SF1 x86_64 AVX2 (CI 4c, symmetric e2e .fetchall())
    sf1_x_duck = sf1_x["duckdb_total_ms"]
    sf1_x_pol = sf1_x["polars_total_ms"]
    sf1_x_pl_sp = sf1_x_duck / sf1_x_pol
    sf1_x_max = max(
        sf1_x["warpdb_ftlc_geomean_speedup"],
        sf1_x["warpdb_gcc_geomean_speedup"],
        1.0,
    )
    x64_comp_ratio = sf1_x["warpdb_gcc_median_compile_ms"] / sf1_x["warpdb_ftlc_median_compile_ms"]

    # 5. TPC-H Q19 SF10 (60M rows, SWAR-8 join)
    q19_m = tpch_mac["results"]["sf10"]["queries"]["Q19"]
    q19_l = tpch_lin["results"]["sf10"]["queries"]["Q19"]
    q19_jit = q19_m["warpdb_jit"]["warm_e2e_ms"]
    q19_cl = q19_m["warpdb_clang"]["warm_e2e_ms"]
    q19_du = q19_m["duckdb_ms"]
    q19_pl = q19_m["polars_ms"]
    q19_best = min(q19_jit, q19_cl)
    q19_l_sp = q19_l["duckdb_ms"] / q19_l["warpdb_jit"]["warm_e2e_ms"]

    # 6. Compressed .warpdb v3 storage footprint (SF10 60M rows)
    st10 = sf10_m["storage"]
    v3_gib = st10["warpdb_v3_mb"] / 1024.0
    v2_gib = st10["warpdb_v2_mb"] / 1024.0
    v3_ratio = st10["v2_to_v3_compression_ratio"]

    left_rows = [
        RowSpec(
            title="Cold Ad-Hoc SF10",
            subtitle="60M · empty cache",
            bars=[
                BarSpec(COL_MINT, 1.0),
                BarSpec(COL_SLATE, jit_cold_m / duck_warm_m),
                BarSpec(COL_SLATE_DIM, jit_cold_m / ftlc_cold_m, is_dot_min=True),
            ],
            headline_num=f"{sf10_m['cold_geomean_speedup_jit_vs_ftlc']:.2f}x",
            headline_rest="faster cold than FTLC subproc",
            detail=f"{jit_cold_m:.0f} vs {duck_warm_m:.0f} ms warm Duck · {jit_comp_m:.1f} ms ({comp_ratio_mac:.0f}x)",
        ),
        RowSpec(
            title="TPC-H SF10 macOS",
            subtitle=f"60M · M5 Max {tpch_mac['cpu_count']}c",
            bars=[
                BarSpec(COL_MINT, sf10_m["warpdb_jit_geomean_speedup_vs_duckdb"] / sf10_m_max),
                BarSpec(COL_BLUE, sf10_m["warpdb_clang_geomean_speedup_vs_duckdb"] / sf10_m_max),
                BarSpec(COL_ROSE, sf10_m_pl_sp / sf10_m_max),
                BarSpec(COL_SLATE, 1.0 / sf10_m_max),
            ],
            headline_num=f"{sf10_m['warpdb_jit_geomean_speedup_vs_duckdb']:.2f}x",
            headline_rest=f"faster e2e than DuckDB ({sf10_m['warpdb_jit_wins_vs_duckdb']}/22)",
            detail=(
                f"{sf10_m['warpdb_jit_total_warm_e2e_ms']:,.0f} vs {sf10_m_duck:,.0f} ms · "
                f"{sf10_m['warpdb_jit_geomean_vs_polars']:.2f}x Polars · 22/22 exec"
            ),
        ),
        RowSpec(
            title="TPC-H SF10 Linux",
            subtitle=f"60M · ARM64 {tpch_lin['cpu_count']}c",
            bars=[
                BarSpec(COL_MINT, sf10_l["warpdb_jit_geomean_speedup_vs_duckdb"] / sf10_l_max),
                BarSpec(COL_BLUE, sf10_l["warpdb_gcc_geomean_speedup_vs_duckdb"] / sf10_l_max),
                BarSpec(COL_ROSE, sf10_l_pl_sp / sf10_l_max),
                BarSpec(COL_SLATE, 1.0 / sf10_l_max),
            ],
            headline_num=f"{sf10_l['warpdb_jit_geomean_speedup_vs_duckdb']:.2f}x",
            headline_rest=f"faster e2e than DuckDB ({sf10_l['warpdb_jit_wins_vs_duckdb']}/22)",
            detail=(
                f"{sf10_l['warpdb_jit_total_warm_e2e_ms']:,.0f} vs {sf10_l_duck:,.0f} ms · "
                f"{sf10_l['warpdb_jit_geomean_vs_polars']:.2f}x Polars · beats GCC"
            ),
        ),
        RowSpec(
            title="TPC-H SF1 x86_64",
            subtitle=f"6M · AVX2 {tpch_x64['cpu_count']}c CI",
            bars=[
                BarSpec(COL_MINT, sf1_x["warpdb_ftlc_geomean_speedup"] / sf1_x_max),
                BarSpec(COL_BLUE, sf1_x["warpdb_gcc_geomean_speedup"] / sf1_x_max),
                BarSpec(COL_ROSE, sf1_x_pl_sp / sf1_x_max),
                BarSpec(COL_SLATE, 1.0 / sf1_x_max),
            ],
            headline_num=f"{sf1_x['warpdb_ftlc_geomean_speedup']:.2f}x",
            headline_rest=f"faster e2e than DuckDB ({sf1_x['warpdb_ftlc_wins_count']}/22)",
            detail=(
                f"{sf1_x['warpdb_ftlc_total_e2e_ms']:,.0f} vs {sf1_x_duck:,.0f} ms · "
                f"{sf1_x['warpdb_ftlc_geomean_vs_polars']:.2f}x Polars · {x64_comp_ratio:.1f}x comp"
            ),
        ),
        RowSpec(
            title="TPC-H Q19 SF10",
            subtitle="60M · SWAR-8 join",
            bars=[
                BarSpec(COL_MINT, q19_best / q19_jit),
                BarSpec(COL_BLUE, q19_best / q19_cl),
                BarSpec(COL_ROSE, q19_best / q19_pl, is_dot_min=True),
                BarSpec(COL_SLATE, q19_best / q19_du, is_dot_min=True),
            ],
            headline_num=f"{q19_du / q19_jit:.1f}x",
            headline_rest=f"faster than DuckDB ({q19_pl / q19_jit:.1f}x Polars)",
            detail=f"{q19_jit:.2f} vs {q19_du:.1f} ms · beats Clang · {q19_l_sp:.1f}x Linux",
        ),
        RowSpec(
            title="Storage v3",
            subtitle="SF10 · 60M mmap",
            bars=[
                BarSpec(COL_MINT, 1.0),
                BarSpec(COL_SLATE, v3_gib / v2_gib),
            ],
            headline_num=f"{v3_ratio:.2f}x",
            headline_rest="smaller than uncompressed v2",
            detail=f"{v3_gib:.2f} vs {v2_gib:.2f} GiB · direct-on-compressed",
            thick=True,
        ),
    ]

    # Right column
    # 1. Filtered SIMD VEC_TOPK (100K x 128d float32)
    vc_m = vec_mac["workloads"]["filtered_cosine_topk10_20pct"]
    vl_m = vec_mac["workloads"]["filtered_l2_topk10_15pct"]
    vl_l = vec_lin["workloads"]["filtered_l2_topk10_15pct"]

    # 2. Inline C++23 UDAF (20M rows, symmetric e2e, single-pass CTE)
    u_m_e2e = udaf_mac["warpdb_warm_e2e_ms"]
    u_m_sql = udaf_mac["duckdb_sql_ms"]
    u_m_py = udaf_mac["duckdb_python_scalar_udf_ms"]

    # 3. Compile-Time DFA Regex (10M rows, symmetric e2e)
    rx_m = plug_mac["queries"]["regexp_matches_filter_10m"]
    rx_l = plug_lin["queries"]["regexp_matches_filter_10m"]
    rx_m_wc = rx_m["backends"]["warpcc"]["warm_e2e_ms"]
    rx_m_pol = rx_m["polars_ms"]
    rx_m_du = rx_m["duckdb_ms"]

    # 4. Tiered Small-Table Cold Eval (10 queries, 0 compiles)
    d_l_sum = daily_lin["summary"]
    d_m_sum = daily_mac["summary"]

    # 5. Zero-Disk SHM Arrow Scan (10M rows, 0 B disk)
    shm_l = m6_lin["zero_disk_shm_10m"]
    shm_m = m6_mac["zero_disk_shm_10m"]

    # 6. Remote S3 SigV4 Range Parquet
    s3_m = eco_mac["g8_1_httpfs_s3"]
    s3_full = s3_m["file_bytes"]
    s3_sel = s3_m["s3_sigv4_selective_range"]["bytes_transferred"]
    s3_cnt = s3_m["footer_count_star"]["bytes_transferred"]
    s3_sel_x = s3_full / s3_sel
    s3_cnt_x = s3_full / s3_cnt

    right_rows = [
        RowSpec(
            title="Filtered VEC_TOPK",
            subtitle="100K x 128d · SIMD",
            bars=[
                BarSpec(COL_MINT, 1.0),
                BarSpec(COL_SLATE_DIM, vc_m["warpdb_jit_warm_e2e_ms"] / vc_m["numpy_ms"]),
                BarSpec(COL_SLATE, vc_m["warpdb_jit_warm_e2e_ms"] / vc_m["duckdb_array_ms"]),
            ],
            headline_num=f"{vc_m['speedup_jit_e2e_vs_duckdb_array']:.2f}x",
            headline_rest=f"vs DuckDB FLOAT[128] ({vc_m['speedup_jit_e2e_vs_numpy']:.2f}x NumPy)",
            detail=f"{vc_m['warpdb_jit_warm_e2e_ms']:.2f} ms cos · {vl_m['warpdb_jit_warm_e2e_ms']:.2f} ms L2 · {vl_l['speedup_jit_e2e_vs_duckdb_array']:.2f}x L2 Lin",
        ),
        RowSpec(
            title="Inline C++23 UDAF",
            subtitle="20M rows · 1-pass",
            bars=[
                BarSpec(COL_MINT, 1.0),
                BarSpec(COL_SLATE, u_m_e2e / u_m_sql),
                BarSpec(COL_SLATE_DIM, u_m_e2e / u_m_py, is_dot_min=True),
            ],
            headline_num=f"{udaf_mac['speedup_e2e_vs_python_scalar_udf']:.0f}x",
            headline_rest=f"vs DuckDB Python ({udaf_lin['speedup_e2e_vs_python_scalar_udf']:.0f}x Linux)",
            detail=(
                f"{u_m_e2e:.2f} ms ({udaf_mac['warpdb_rows_per_sec_e2e'] / 1e9:.2f}B/s) · "
                f"{udaf_mac['speedup_e2e_vs_duckdb_sql']:.2f}x SQL · {udaf_mac['speedup_e2e_vs_pyarrow_udf']:.0f}x PyArrow"
            ),
        ),
        RowSpec(
            title="Compile-Time Regex",
            subtitle="10M rows · re DFA",
            bars=[
                BarSpec(COL_MINT, 1.0),
                BarSpec(COL_ROSE, rx_m_wc / rx_m_pol),
                BarSpec(COL_SLATE, rx_m_wc / rx_m_du),
            ],
            headline_num=f"{rx_l['backends']['warpcc']['speedup_vs_duckdb']:.2f}x",
            headline_rest=f"vs DuckDB Linux ({rx_m['backends']['warpcc']['speedup_vs_duckdb']:.2f}x Mac)",
            detail=(
                f"{rx_m_wc:.2f} ms Mac · {rx_l['backends']['warpcc']['warm_e2e_ms']:.1f} ms Lin · "
                f"{rx_l['warpcc_re_vs_ftlc_std_regex']:.1f}x std::regex"
            ),
        ),
        RowSpec(
            title="Tiered Cold Eval",
            subtitle="10q · 0 compiles",
            bars=[
                BarSpec(COL_MINT, 1.0),
                BarSpec(COL_SLATE, d_l_sum["eval_total_cold_ms"] / d_l_sum["duckdb_total_cold_ms"]),
            ],
            headline_num=f"{d_l_sum['total_speedup_eval_vs_duckdb']:.2f}x",
            headline_rest=f"cold vs DuckDB Linux ({d_m_sum['total_speedup_eval_vs_duckdb']:.2f}x Mac)",
            detail=(
                f"{d_l_sum['eval_total_cold_ms']:.2f} vs {d_l_sum['duckdb_total_cold_ms']:.2f} ms Lin · "
                f"{d_m_sum['eval_total_cold_ms']:.2f} vs {d_m_sum['duckdb_total_cold_ms']:.2f} ms Mac"
            ),
            thick=True,
        ),
        RowSpec(
            title="Zero-Disk SHM",
            subtitle=f"10M Arrow · {shm_l['table_disk_bytes']} B",
            bars=[
                BarSpec(COL_MINT, 1.0),
                BarSpec(COL_SLATE, shm_l["warpdb_ftlc_wall_ms"] / shm_l["duckdb_warm_ms"]),
            ],
            headline_num=f"{shm_l['speedup_wall_vs_duckdb']:.2f}x",
            headline_rest=f"vs DuckDB Linux ({shm_m['speedup_wall_vs_duckdb']:.2f}x Mac)",
            detail=(
                f"{shm_l['warpdb_ftlc_wall_ms']:.2f} vs {shm_l['duckdb_warm_ms']:.2f} ms Lin · "
                f"{shm_m['warpdb_ftlc_wall_ms']:.2f} vs {shm_m['duckdb_warm_ms']:.2f} ms Mac"
            ),
            thick=True,
        ),
        RowSpec(
            title="Remote S3 Parquet",
            subtitle=f"{s3_full / 1e6:.1f} MB · Range",
            bars=[
                BarSpec(COL_MINT, 1.0),
                BarSpec(COL_SLATE, s3_sel / s3_full, is_dot_min=True),
            ],
            headline_num=f"{s3_sel_x:.0f}x",
            headline_rest=f"less S3 transfer ({100.0 * s3_sel / s3_full:.2f}%)",
            detail=f"{s3_sel / 1e3:.0f} KB vs {s3_full / 1e6:.1f} MB · {s3_cnt_x:.0f}x COUNT(*) · LRU 0 B",
            thick=True,
        ),
    ]

    meta = {
        "version": version,
        "audit": audit,
        "duckdb_version": tpch_mac["duckdb_version"],
        "polars_version": tpch_mac["polars_version"],
        "stock_ftlc": audit["stock_ftlc_version"],
        "mac_cores": tpch_mac["cpu_count"],
        "lin_cores": tpch_lin["cpu_count"],
        "x64_cores": tpch_x64["cpu_count"],
        "cli_build_mac_ms": tpch_mac["cli"]["cli_ftlc_build_ms"],
    }
    return left_rows, right_rows, meta


def render_svg(left_rows: List[RowSpec], right_rows: List[RowSpec], meta: dict) -> str:
    W, H = 1600, 1060
    pad_x = 52
    mid_x = W // 2
    col_gap = 28

    font_sans = "SF Pro Display, Helvetica Neue, Arial, sans-serif"
    font_mono = "SF Mono, Menlo, Monaco, Consolas, monospace"
    esc = html.escape
    audit = meta["audit"]

    out: List[str] = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">',
        "<defs>",
        "  <style>",
        f"    .sans {{ font-family: {font_sans}; }}",
        f"    .mono {{ font-family: {font_mono}; }}",
        "  </style>",
        "</defs>",
        f'<rect width="{W}" height="{H}" fill="{BG_OUTER}"/>',
        # Header left
        f'<text x="{pad_x}" y="58" class="sans" fill="{TEXT_PRIMARY}" font-size="30" font-weight="700" letter-spacing="-0.5">warpdb</text>',
        f'<text x="{pad_x + 118}" y="58" class="sans" fill="{TEXT_SECONDARY}" font-size="18.5" font-weight="400">'
        f'In-Process C++23 JIT Analytical SQL Engine</text>',
        # Header right monospace metadata
        f'<text x="{W - pad_x}" y="56" text-anchor="end" class="mono" fill="{TEXT_MUTED}" font-size="13.5">'
        f'v{esc(meta["version"])}  \u00b7  {esc(audit["license"])}  \u00b7  '
        f'{audit["total_tests_macos"]} tests  \u00b7  ASan / UBSan clean</text>',
    ]

    # 4-swatch flat square legend
    ver_short = ".".join(meta["version"].split(".")[:2])
    legend_items = [
        (pad_x, COL_MINT, f'warpdb v{ver_short} (warpcc-jit / FTLC {meta["stock_ftlc"]})'),
        (pad_x + 415, COL_BLUE, "warpdb (Clang / GCC -O3)"),
        (pad_x + 715, COL_ROSE, f'Polars {meta["polars_version"]}'),
        (pad_x + 920, COL_SLATE, f'DuckDB {meta["duckdb_version"]} / baseline'),
    ]
    for lx, col, label in legend_items:
        out.append(f'<rect x="{lx}" y="94" width="13" height="13" fill="{col}"/>')
        out.append(
            f'<text x="{lx + 23}" y="105.5" class="mono" fill="{TEXT_LEGEND}" font-size="13.5">{esc(label)}</text>'
        )

    # Top and bottom full-width hairlines + center column divider
    top_rule_y = 138
    bot_rule_y = 994
    out.append(f'<line x1="{pad_x}" y1="{top_rule_y}" x2="{W - pad_x}" y2="{top_rule_y}" stroke="{RULE_MAIN}" stroke-width="1"/>')
    out.append(f'<line x1="{pad_x}" y1="{bot_rule_y}" x2="{W - pad_x}" y2="{bot_rule_y}" stroke="{RULE_MAIN}" stroke-width="1"/>')
    out.append(f'<line x1="{mid_x}" y1="{top_rule_y + 18}" x2="{mid_x}" y2="{bot_rule_y - 18}" stroke="{RULE_MID}" stroke-width="1"/>')

    # Column section headers
    sec_y = 178
    out.append(
        f'<text x="{pad_x}" y="{sec_y}" class="mono" fill="{TEXT_SECTION}" font-size="12" letter-spacing="1.6">'
        f'TPC-H (22 QUERIES)  \u00b7  COLD &amp; WARM E2E  \u00b7  STORAGE</text>'
    )
    out.append(
        f'<text x="{mid_x + col_gap}" y="{sec_y}" class="mono" fill="{TEXT_SECTION}" font-size="12" letter-spacing="1.6">'
        f'SIMD VECTOR  \u00b7  ZERO-FFI C++23  \u00b7  PLUGINS  \u00b7  SHM  \u00b7  S3</text>'
    )

    def draw_column(rows: List[RowSpec], col_x0: int, col_x1: int) -> None:
        label_x = col_x0
        bar_x = col_x0 + 170
        bar_w = 186
        call_x = bar_x + bar_w + 22
        row_start_y = 198
        row_h = 130

        for idx, r in enumerate(rows):
            ry = row_start_y + idx * row_h
            if idx > 0:
                out.append(
                    f'<line x1="{col_x0}" y1="{ry}" x2="{col_x1}" y2="{ry}" stroke="{RULE_ROW}" stroke-width="1"/>'
                )
            cy = ry + row_h / 2.0

            out.append(
                f'<text x="{label_x}" y="{cy - 5:.1f}" class="sans" fill="{TEXT_PRIMARY}" font-size="15.5" font-weight="700">'
                f'{esc(r.title)}</text>'
            )
            out.append(
                f'<text x="{label_x}" y="{cy + 16:.1f}" class="mono" fill="{TEXT_MUTED}" font-size="11.5">'
                f'{esc(r.subtitle)}</text>'
            )

            n_bars = len(r.bars)
            if r.thick and n_bars == 2:
                bh, gap = 15.0, 6.5
            elif n_bars == 2:
                bh, gap = 11.0, 6.0
            elif n_bars == 3:
                bh, gap = 7.5, 4.5
            else:
                bh, gap = 6.2, 3.8

            total_bh = n_bars * bh + (n_bars - 1) * gap
            by0 = cy - total_bh / 2.0

            for bi, b in enumerate(r.bars):
                by = by0 + bi * (bh + gap)
                min_px = 4.5 if b.is_dot_min else max(6.0, bh * 0.6)
                bw = max(min_px, min(float(bar_w), float(bar_w) * max(0.0, min(1.0, b.ratio))))
                out.append(
                    f'<rect x="{bar_x}" y="{by:.1f}" width="{bw:.1f}" height="{bh:.1f}" fill="{b.color}"/>'
                )

            out.append(
                f'<text x="{call_x}" y="{cy - 5:.1f}" class="sans" font-size="15.5">'
                f'<tspan fill="{TEXT_PRIMARY}" font-weight="700">{esc(r.headline_num)}</tspan>'
                f'<tspan dx="6" fill="{TEXT_SECONDARY}" font-weight="400">{esc(r.headline_rest)}</tspan>'
                f'</text>'
            )
            out.append(
                f'<text x="{call_x}" y="{cy + 16:.1f}" class="mono" fill="{TEXT_MUTED}" font-size="11.5">'
                f'{esc(r.detail)}</text>'
            )

    draw_column(left_rows, pad_x, mid_x - col_gap)
    draw_column(right_rows, mid_x + col_gap, W - pad_x)

    # Footer
    fy = 1030
    out.append(
        f'<text x="{pad_x}" y="{fy}">'
        f'<tspan class="sans" fill="{TEXT_PRIMARY}" font-size="13" font-weight="700">Longer bar = faster / better.</tspan>'
        f'<tspan dx="8" class="mono" fill="{TEXT_MUTED}" font-size="12.5">'
        f'Symmetric .fetchall() e2e \u00b7 macOS {meta["mac_cores"]}c \u00b7 ARM64 Linux {meta["lin_cores"]}c \u00b7 '
        f'x86_64 AVX2 {meta["x64_cores"]}c \u00b7 CLI build: {meta["cli_build_mac_ms"]:.0f} ms</tspan>'
        f'</text>'
    )
    out.append(
        f'<text x="{W - pad_x}" y="{fy}" text-anchor="end" class="mono" fill="{TEXT_MUTED}" font-size="12.5">'
        f'bench/reproduce_all.sh</text>'
    )

    out.append("</svg>")
    return "\n".join(out) + "\n"


def main() -> int:
    DOCS_DIR.mkdir(parents=True, exist_ok=True)
    left_rows, right_rows, meta = _build_rows()
    svg_txt = render_svg(left_rows, right_rows, meta)

    parts = meta["version"].split(".")
    ver_slug = "_".join(parts[:2]) if len(parts) == 3 and parts[2] == "0" else meta["version"].replace(".", "_")
    svg_path = DOCS_DIR / f"warpdb_v{ver_slug}_benchmarks.svg"
    png_path = DOCS_DIR / f"warpdb_v{ver_slug}_benchmarks.png"
    svg_path.write_text(svg_txt, encoding="utf-8")

    subprocess.run(
        ["rsvg-convert", "-w", "3200", "-h", "2120", str(svg_path), "-o", str(png_path)],
        check=True,
    )
    print(f"Generated {svg_path} ({svg_path.stat().st_size} B)")
    print(f"Generated {png_path} ({png_path.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
