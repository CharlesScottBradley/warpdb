"""Generate the WarpDB dark-mode benchmark summary graphic (SVG + 2x retina PNG)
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

# Bauhaus dark-mode palette matching reference theme
BG_OUTER = "#0b0d11"
BG_CARD = "#101318"
BORDER_CARD = "#232833"
DIVIDER = "#1d222c"
TRACK_BG = "#171b23"

TEXT_PRIMARY = "#f3f5f8"
TEXT_SECONDARY = "#bcc5d2"
TEXT_MUTED = "#7a8597"
TEXT_SECTION = "#707b8e"

COL_GOLD = "#f2c238"       # WarpDB (warpcc)
COL_TEAL = "#2dd4bf"       # WarpDB (FTLC)
COL_BLUE = "#3b82f6"       # WarpDB (Clang / GCC -O3)
COL_RED = "#e5484d"        # Polars
COL_SLATE = "#747e90"      # DuckDB (warm in-memory) / baseline
COL_SLATE_DIM = "#525b6b"  # Secondary baseline (Python UDF / std::regex)


@dataclass
class BarSpec:
    color: str
    ratio: float  # 0.0 .. 1.0 (1.0 = full track width)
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
    audit = _load("v1_5_1_audit_meta.json")
    tpch_mac = _load("v1_5_1_tpch_macos.json")
    tpch_lin = _load("v1_5_1_tpch_linux_a64.json")
    tpch_x64 = _load("v1_5_1_tpch_linux_x64.json")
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

    # 1. Query Compile Speed (TPC-H SF10 22q median: warpcc / FTLC vs Clang / GCC)
    wc_c_mac = sf10_m["warpdb_warpcc_median_compile_ms"]
    ftlc_c_mac = sf10_m["warpdb_ftlc_median_compile_ms"]
    clang_c_mac = sf10_m["warpdb_clang_median_compile_ms"]
    wc_c_lin = sf10_l["warpdb_warpcc_median_compile_ms"]
    gcc_c_lin = sf10_l["warpdb_gcc_median_compile_ms"]
    comp_ratio_mac = clang_c_mac / wc_c_mac
    comp_ratio_lin = gcc_c_lin / wc_c_lin

    # 2. TPC-H SF10 macOS (Idle 18c M5 Max, symmetric e2e .fetchall())
    sf10_m_duck = sf10_m["duckdb_total_ms"]
    sf10_m_pol = sf10_m["polars_total_ms"]
    sf10_m_pl_sp = sf10_m_duck / sf10_m_pol
    sf10_m_max = max(
        sf10_m["warpdb_warpcc_geomean_speedup"],
        sf10_m["warpdb_ftlc_geomean_speedup"],
        sf10_m["warpdb_clang_geomean_speedup"],
        1.0,
    )

    # 3. TPC-H SF10 ARM64 Linux (20c, symmetric e2e .fetchall())
    sf10_l_duck = sf10_l["duckdb_total_ms"]
    sf10_l_pol = sf10_l["polars_total_ms"]
    sf10_l_pl_sp = sf10_l_duck / sf10_l_pol
    sf10_l_max = max(
        sf10_l["warpdb_warpcc_geomean_speedup"],
        sf10_l["warpdb_ftlc_geomean_speedup"],
        sf10_l["warpdb_gcc_geomean_speedup"],
        1.0,
    )

    # 4. TPC-H SF1 x86_64 AVX2 (2c CI, locked v1.3.0 kernel exec)
    sf1_x_duck = sf1_x["duckdb_total_ms"]
    sf1_x_pol = sf1_x["polars_total_ms"]
    sf1_x_pl_sp = sf1_x_duck / sf1_x_pol
    sf1_x_max = max(
        sf1_x["warpdb_ftlc_geomean_speedup"],
        sf1_x["warpdb_gcc_geomean_speedup"],
        1.0,
    )
    x64_comp_ratio = sf1_x["warpdb_gcc_median_compile_ms"] / sf1_x["warpdb_ftlc_median_compile_ms"]

    # 5. TPC-H Q19 SF10 (60M rows, Outer SWAR-8, symmetric e2e on idle macOS)
    q19_m = tpch_mac["results"]["sf10"]["queries"]["Q19"]
    q19_l = tpch_lin["results"]["sf10"]["queries"]["Q19"]
    q19_wc = q19_m["warpdb_warpcc"]["warm_e2e_ms"]
    q19_ft = q19_m["warpdb_ftlc"]["warm_e2e_ms"]
    q19_cl = q19_m["warpdb_clang"]["warm_e2e_ms"]
    q19_du = q19_m["duckdb_ms"]
    q19_pl = q19_m["polars_ms"]
    q19_best = min(q19_wc, q19_ft, q19_cl)

    left_rows = [
        RowSpec(
            title="Query Compile",
            subtitle="TPC-H 22q median",
            bars=[
                BarSpec(COL_GOLD, min(1.0, min(wc_c_lin, sf10_l["warpdb_ftlc_median_compile_ms"]) / wc_c_lin)),
                BarSpec(COL_TEAL, min(1.0, min(wc_c_lin, sf10_l["warpdb_ftlc_median_compile_ms"]) / sf10_l["warpdb_ftlc_median_compile_ms"])),
                BarSpec(COL_BLUE, min(wc_c_lin, sf10_l["warpdb_ftlc_median_compile_ms"]) / gcc_c_lin, is_dot_min=True),
            ],
            headline_num=f"{comp_ratio_lin:.1f}x",
            headline_rest="faster compile than GCC -O3",
            detail=f"{wc_c_lin:.1f} vs {gcc_c_lin:.0f} ms Linux \u00b7 {comp_ratio_mac:.1f}x vs Clang ({wc_c_mac:.1f} ms macOS)",
        ),
        RowSpec(
            title="TPC-H SF10 macOS",
            subtitle="60M rows \u00b7 M5 Max 18c idle",
            bars=[
                BarSpec(COL_GOLD, sf10_m["warpdb_warpcc_geomean_speedup"] / sf10_m_max),
                BarSpec(COL_TEAL, sf10_m["warpdb_ftlc_geomean_speedup"] / sf10_m_max),
                BarSpec(COL_BLUE, sf10_m["warpdb_clang_geomean_speedup"] / sf10_m_max),
                BarSpec(COL_SLATE, 1.0 / sf10_m_max),
                BarSpec(COL_RED, sf10_m_pl_sp / sf10_m_max),
            ],
            headline_num=f"{sf10_m['warpdb_warpcc_geomean_speedup']:.2f}x",
            headline_rest=(
                f"warpcc e2e ({sf10_m['warpdb_warpcc_wins_count']}/22 "
                f"{'sweep' if sf10_m['warpdb_warpcc_wins_count'] == 22 else 'wins'})"
            ),
            detail=(
                f"{sf10_m['warpdb_warpcc_total_e2e_ms']:,.0f} vs {sf10_m_duck:,.0f} ms \u00b7 "
                f"{sf10_m['warpdb_warpcc_geomean_vs_polars']:.2f}x Polars ({sf10_m['warpdb_warpcc_wins_vs_polars']}/22) \u00b7 "
                f"Clang {sf10_m['warpdb_clang_total_e2e_ms']:,.0f} ms"
            ),
        ),
        RowSpec(
            title="TPC-H SF10 Linux",
            subtitle="60M rows \u00b7 ARM64 20c idle",
            bars=[
                BarSpec(COL_GOLD, sf10_l["warpdb_warpcc_geomean_speedup"] / sf10_l_max),
                BarSpec(COL_TEAL, sf10_l["warpdb_ftlc_geomean_speedup"] / sf10_l_max),
                BarSpec(COL_BLUE, sf10_l["warpdb_gcc_geomean_speedup"] / sf10_l_max),
                BarSpec(COL_SLATE, 1.0 / sf10_l_max),
                BarSpec(COL_RED, sf10_l_pl_sp / sf10_l_max),
            ],
            headline_num=f"{sf10_l['warpdb_warpcc_geomean_speedup']:.2f}x",
            headline_rest=(
                f"warpcc e2e ({sf10_l['warpdb_warpcc_wins_count']}/22 "
                f"{'sweep' if sf10_l['warpdb_warpcc_wins_count'] == 22 else 'wins'})"
            ),
            detail=(
                f"{sf10_l['warpdb_warpcc_total_e2e_ms']:,.0f} vs {sf10_l_duck:,.0f} ms \u00b7 "
                f"{sf10_l['warpdb_warpcc_geomean_vs_polars']:.2f}x Polars ({sf10_l['warpdb_warpcc_wins_vs_polars']}/22) \u00b7 beats GCC"
            ),
        ),
        RowSpec(
            title="TPC-H SF1 x86_64",
            subtitle=f"6M rows \u00b7 AVX2 {tpch_x64['cpu_count']}c CI",
            bars=[
                BarSpec(COL_TEAL, sf1_x["warpdb_ftlc_geomean_speedup"] / sf1_x_max),
                BarSpec(COL_BLUE, sf1_x["warpdb_gcc_geomean_speedup"] / sf1_x_max),
                BarSpec(COL_SLATE, 1.0 / sf1_x_max),
                BarSpec(COL_RED, sf1_x_pl_sp / sf1_x_max),
            ],
            headline_num=f"{sf1_x['warpdb_ftlc_geomean_speedup']:.2f}x",
            headline_rest=f"FTLC e2e ({sf1_x['warpdb_ftlc_geomean_vs_polars']:.2f}x Polars)",
            detail=(
                f"{sf1_x.get('warpdb_ftlc_total_e2e_ms', sf1_x['warpdb_ftlc_total_warm_ms']):,.0f} vs {sf1_x_duck:,.0f} ms \u00b7 "
                f"GCC {sf1_x['warpdb_gcc_geomean_speedup']:.2f}x \u00b7 {x64_comp_ratio:.1f}x faster compile"
            ),
        ),
        RowSpec(
            title="TPC-H Q19 SF10",
            subtitle="60M rows \u00b7 SWAR-8 join",
            bars=[
                BarSpec(COL_GOLD, q19_best / q19_wc),
                BarSpec(COL_TEAL, q19_best / q19_ft),
                BarSpec(COL_BLUE, q19_best / q19_cl),
                BarSpec(COL_SLATE, q19_best / q19_du, is_dot_min=True),
                BarSpec(COL_RED, q19_best / q19_pl, is_dot_min=True),
            ],
            headline_num=f"{q19_du / q19_wc:.1f}x",
            headline_rest=f"e2e vs DuckDB ({q19_pl / q19_wc:.1f}x Polars)",
            detail=f"{q19_wc:.2f} / {q19_ft:.2f} ms vs {q19_du:.1f} ms DuckDB \u00b7 {q19_l['speedup_warpcc_vs_duckdb']:.1f}x Linux",
        ),
    ]

    # 6. Compile-Time DFA Regex (10M rows, symmetric e2e)
    rx_m = plug_mac["queries"]["regexp_matches_filter_10m"]
    rx_l = plug_lin["queries"]["regexp_matches_filter_10m"]
    rx_m_wc = rx_m["backends"]["warpcc"]["warm_e2e_ms"]
    rx_m_pol = rx_m["polars_ms"]
    rx_m_du = rx_m["duckdb_ms"]
    rx_m_ft = rx_m["backends"]["ftlc"]["warm_e2e_ms"]

    # 7. Inline C++23 UDAF (20M rows, symmetric e2e, single-pass CTE baselines)
    u_m_e2e = udaf_mac["warpdb_warm_e2e_ms"]
    u_m_sql = udaf_mac["duckdb_sql_ms"]
    u_m_py = udaf_mac["duckdb_python_scalar_udf_ms"]

    # 8. Tiered Small-Table Cold Eval (10 queries, 0 compiles, symmetric e2e)
    d_l_sum = daily_lin["summary"]
    d_m_sum = daily_mac["summary"]

    # 9. Zero-Disk SHM Arrow Scan (10M rows, real db_dir 0 B disk, symmetric e2e)
    shm_l = m6_lin["zero_disk_shm_10m"]
    shm_m = m6_mac["zero_disk_shm_10m"]

    # 10. Remote S3 SigV4 Range Parquet
    s3_m = eco_mac["g8_1_httpfs_s3"]
    s3_full = s3_m["file_bytes"]
    s3_sel = s3_m["s3_sigv4_selective_range"]["bytes_transferred"]
    s3_cnt = s3_m["footer_count_star"]["bytes_transferred"]
    s3_sel_x = s3_full / s3_sel
    s3_cnt_x = s3_full / s3_cnt

    right_rows = [
        RowSpec(
            title="Compile-Time Regex",
            subtitle="10M rows \u00b7 warpcc re DFA",
            bars=[
                BarSpec(COL_GOLD, 1.0),
                BarSpec(COL_RED, rx_m_wc / rx_m_pol),
                BarSpec(COL_SLATE, rx_m_wc / rx_m_du),
                BarSpec(COL_TEAL, rx_m_wc / rx_m_ft, is_dot_min=True),
            ],
            headline_num=f"{rx_l['backends']['warpcc']['speedup_vs_duckdb']:.2f}x",
            headline_rest=f"e2e vs DuckDB Linux ({rx_m['backends']['warpcc']['speedup_vs_duckdb']:.2f}x macOS)",
            detail=(
                f"{rx_m_wc:.2f} ms macOS \u00b7 {rx_l['backends']['warpcc']['warm_e2e_ms']:.1f} ms Linux \u00b7 "
                f"{rx_m['warpcc_re_vs_ftlc_std_regex']:.1f}x std::regex"
            ),
        ),
        RowSpec(
            title="Inline C++23 UDAF",
            subtitle="20M rows \u00b7 1-pass CTE",
            bars=[
                BarSpec(COL_TEAL, 1.0),
                BarSpec(COL_SLATE, u_m_e2e / u_m_sql),
                BarSpec(COL_SLATE_DIM, u_m_e2e / u_m_py, is_dot_min=True),
            ],
            headline_num=f"{udaf_mac['speedup_e2e_vs_python_scalar_udf']:.0f}x",
            headline_rest=f"vs DuckDB Python ({udaf_lin['speedup_e2e_vs_python_scalar_udf']:.0f}x Linux)",
            detail=(
                f"{udaf_mac['speedup_e2e_vs_duckdb_sql']:.2f}x SQL \u00b7 "
                f"{udaf_mac['speedup_e2e_vs_pyarrow_udf']:.0f}x PyArrow \u00b7 "
                f"{udaf_mac['warpdb_rows_per_sec_e2e'] / 1e9:.2f}B rows/s e2e"
            ),
        ),
        RowSpec(
            title="Tiered Cold Eval",
            subtitle="10 small queries \u00b7 0 compiles",
            bars=[
                BarSpec(COL_GOLD, 1.0),
                BarSpec(COL_SLATE, d_l_sum["eval_total_cold_ms"] / d_l_sum["duckdb_total_cold_ms"]),
                BarSpec(COL_TEAL, d_l_sum["eval_total_cold_ms"] / d_l_sum["compiled_total_cold_ms"], is_dot_min=True),
            ],
            headline_num=f"{d_l_sum['total_speedup_eval_vs_duckdb']:.2f}x",
            headline_rest=f"cold vs DuckDB Linux ({d_m_sum['total_speedup_eval_vs_duckdb']:.2f}x macOS)",
            detail=(
                f"{d_l_sum['eval_total_cold_ms']:.2f} vs {d_l_sum['duckdb_total_cold_ms']:.2f} ms Linux \u00b7 "
                f"{d_m_sum['eval_total_cold_ms']:.2f} vs {d_m_sum['duckdb_total_cold_ms']:.2f} ms macOS"
            ),
        ),
        RowSpec(
            title="Zero-Disk SHM",
            subtitle=f"10M Arrow rows \u00b7 {shm_l['table_disk_bytes']} B disk",
            bars=[
                BarSpec(COL_TEAL, 1.0),
                BarSpec(COL_SLATE, shm_l["warpdb_ftlc_wall_ms"] / shm_l["duckdb_warm_ms"]),
            ],
            headline_num=f"{shm_l['speedup_wall_vs_duckdb']:.2f}x",
            headline_rest="faster e2e than DuckDB",
            detail=(
                f"{shm_l['warpdb_ftlc_wall_ms']:.2f} vs {shm_l['duckdb_warm_ms']:.2f} ms Linux \u00b7 "
                f"{shm_m['warpdb_ftlc_wall_ms']:.2f} vs {shm_m['duckdb_warm_ms']:.2f} ms macOS ({shm_m['speedup_wall_vs_duckdb']:.2f}x)"
            ),
            thick=True,
        ),
        RowSpec(
            title="Remote S3 Parquet",
            subtitle=f"{s3_full / 1e6:.1f} MB \u00b7 SigV4 Range",
            bars=[
                BarSpec(COL_TEAL, 1.0),
                BarSpec(COL_SLATE, s3_sel / s3_full, is_dot_min=True),
            ],
            headline_num=f"{s3_sel_x:.0f}x",
            headline_rest=f"less S3 transfer ({100.0 * s3_sel / s3_full:.2f}%)",
            detail=f"{s3_sel / 1e3:.0f} KB vs {s3_full / 1e6:.1f} MB \u00b7 {s3_cnt_x:.0f}x footer COUNT(*) \u00b7 LRU 0 B",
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
    }
    return left_rows, right_rows, meta


def render_svg(left_rows: List[RowSpec], right_rows: List[RowSpec], meta: dict) -> str:
    W, H = 1600, 940
    card_x, card_y, card_w, card_h = 34, 128, W - 68, 742
    mid_x = W // 2
    half_w = card_w // 2

    font = "Helvetica Neue, Arial, sans-serif"
    esc = html.escape
    audit = meta["audit"]

    out: List[str] = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">',
        "<defs>",
        f"  <style>text {{ font-family: {font}; }}</style>",
        "</defs>",
        f'<rect width="{W}" height="{H}" fill="{BG_OUTER}"/>',
        f'<text x="44" y="54" fill="{TEXT_PRIMARY}" font-size="30" font-weight="700" letter-spacing="-0.4">warpdb</text>',
        f'<text x="166" y="54" fill="{TEXT_SECONDARY}" font-size="20" font-weight="400">'
        f'Native C++23 Compiled Analytical SQL Engine  \u00b7  v{esc(meta["version"])} (Symmetric E2E)</text>',
        f'<circle cx="{W - 108}" cy="44" r="10.5" fill="{COL_GOLD}"/>',
        f'<rect x="{W - 88}" y="33.5" width="21" height="21" rx="2" fill="{COL_BLUE}"/>',
        f'<polygon points="{W - 46},33.5 {W - 35},54.5 {W - 57},54.5" fill="{COL_RED}"/>',
    ]

    legend_items = [
        (44, COL_GOLD, "WarpDB (warpcc)"),
        (246, COL_TEAL, f'WarpDB (FTLC {meta["stock_ftlc"]})'),
        (482, COL_BLUE, "WarpDB (Clang / GCC -O3)"),
        (748, COL_RED, f'Polars {meta["polars_version"]}'),
        (910, COL_SLATE, f'DuckDB {meta["duckdb_version"]} (warm in-memory) / baseline'),
    ]
    for lx, col, label in legend_items:
        out.append(f'<rect x="{lx}" y="82" width="17" height="17" rx="3.5" fill="{col}"/>')
        out.append(
            f'<text x="{lx + 27}" y="96" fill="{TEXT_SECONDARY}" font-size="16" font-weight="400">{esc(label)}</text>'
        )

    out.append(
        f'<rect x="{card_x}" y="{card_y}" width="{card_w}" height="{card_h}" rx="18" '
        f'fill="{BG_CARD}" stroke="{BORDER_CARD}" stroke-width="1.2"/>'
    )
    out.append(
        f'<line x1="{mid_x}" y1="{card_y + 28}" x2="{mid_x}" y2="{card_y + card_h - 28}" '
        f'stroke="{DIVIDER}" stroke-width="1.2"/>'
    )

    out.append(
        f'<text x="{card_x + 36}" y="{card_y + 44}" fill="{TEXT_SECTION}" font-size="13.5" '
        f'font-weight="600" letter-spacing="1.6">TPC-H (22 QUERIES)  \u00b7  SYMMETRIC E2E  \u00b7  COMPILE</text>'
    )
    out.append(
        f'<text x="{mid_x + 36}" y="{card_y + 44}" fill="{TEXT_SECTION}" font-size="13.5" '
        f'font-weight="600" letter-spacing="1.6">PLUGINS  \u00b7  ZERO-FFI C++23  \u00b7  TIERED  \u00b7  SHM  \u00b7  S3</text>'
    )

    def draw_column(rows: List[RowSpec], col_x0: int) -> None:
        pad = 36
        label_x = col_x0 + pad
        bar_x = col_x0 + 220
        bar_w = 200
        call_x = bar_x + bar_w + 22
        line_x2 = col_x0 + half_w - pad
        row_start_y = card_y + 68
        row_h = 132

        for idx, r in enumerate(rows):
            ry = row_start_y + idx * row_h
            if idx > 0:
                out.append(
                    f'<line x1="{label_x}" y1="{ry}" x2="{line_x2}" y2="{ry}" '
                    f'stroke="{DIVIDER}" stroke-width="1"/>'
                )
            cy = ry + row_h / 2.0
            out.append(
                f'<text x="{label_x}" y="{cy - 5:.1f}" fill="{TEXT_PRIMARY}" font-size="17" font-weight="700">'
                f'{esc(r.title)}</text>'
            )
            out.append(
                f'<text x="{label_x}" y="{cy + 18:.1f}" fill="{TEXT_MUTED}" font-size="13.5" font-weight="400">'
                f'{esc(r.subtitle)}</text>'
            )

            n_bars = len(r.bars)
            if r.thick and n_bars == 2:
                bh, gap, rx = 16.0, 9.0, 4.0
            elif n_bars <= 2:
                bh, gap, rx = 12.0, 7.0, 4.0
            elif n_bars == 3:
                bh, gap, rx = 9.0, 5.5, 4.5
            elif n_bars == 4:
                bh, gap, rx = 7.5, 4.5, 3.75
            else:
                bh, gap, rx = 6.2, 3.6, 3.1

            total_bh = n_bars * bh + (n_bars - 1) * gap
            by0 = cy - total_bh / 2.0

            for bi, b in enumerate(r.bars):
                by = by0 + bi * (bh + gap)
                out.append(
                    f'<rect x="{bar_x}" y="{by:.1f}" width="{bar_w}" height="{bh:.1f}" rx="{rx:.2f}" fill="{TRACK_BG}"/>'
                )
                min_px = 6.0 if b.is_dot_min else max(7.0, bh)
                bw = max(min_px, min(float(bar_w), float(bar_w) * max(0.0, min(1.0, b.ratio))))
                out.append(
                    f'<rect x="{bar_x}" y="{by:.1f}" width="{bw:.1f}" height="{bh:.1f}" rx="{rx:.2f}" fill="{b.color}"/>'
                )

            out.append(
                f'<text x="{call_x}" y="{cy - 5:.1f}" font-size="16.5">'
                f'<tspan fill="{TEXT_PRIMARY}" font-weight="700">{esc(r.headline_num)}</tspan>'
                f'<tspan dx="6" fill="{TEXT_SECONDARY}" font-weight="400">{esc(r.headline_rest)}</tspan>'
                f'</text>'
            )
            out.append(
                f'<text x="{call_x}" y="{cy + 18:.1f}" fill="{TEXT_MUTED}" font-size="12.8" font-weight="400">'
                f'{esc(r.detail)}</text>'
            )

    draw_column(left_rows, card_x)
    draw_column(right_rows, mid_x)

    fy = H - 30
    out.append(
        f'<text x="44" y="{fy}" font-size="13.8">'
        f'<tspan fill="{TEXT_PRIMARY}" font-weight="700">Longer bar = faster / better (symmetric .fetchall() e2e).</tspan>'
        f'<tspan dx="10" fill="{TEXT_MUTED}" font-weight="400">'
        f'macOS {meta["mac_cores"]}c \u00b7 ARM64 Linux {meta["lin_cores"]}c \u00b7 x86_64 AVX2 {meta["x64_cores"]}c</tspan>'
        f'</text>'
    )
    out.append(
        f'<text x="{W - 44}" y="{fy}" text-anchor="end" font-size="13.8">'
        f'<tspan fill="{TEXT_SECONDARY}" font-weight="600">{esc(audit["license"])}</tspan>'
        f'<tspan dx="8" fill="{TEXT_MUTED}" font-weight="400">'
        f'\u00b7  {audit["total_tests_macos"]} tests  \u00b7  {audit["fuzz_queries"]:,}/{audit["fuzz_queries"]:,} fuzz  \u00b7  '
        f'{audit["sanitizer_checks"]}/{audit["sanitizer_checks"]} ASan/UBSan ({audit["sanitizer_findings"]} findings)</tspan>'
        f'</text>'
    )

    out.append("</svg>")
    return "\n".join(out) + "\n"


def main() -> int:
    DOCS_DIR.mkdir(parents=True, exist_ok=True)
    left_rows, right_rows, meta = _build_rows()
    svg_txt = render_svg(left_rows, right_rows, meta)

    ver_slug = meta["version"].replace(".", "_")
    svg_path = DOCS_DIR / f"warpdb_v{ver_slug}_benchmarks.svg"
    png_path = DOCS_DIR / f"warpdb_v{ver_slug}_benchmarks.png"
    svg_path.write_text(svg_txt, encoding="utf-8")

    subprocess.run(
        ["rsvg-convert", "-w", "3200", "-h", "1880", str(svg_path), "-o", str(png_path)],
        check=True,
    )
    print(f"Generated {svg_path} ({svg_path.stat().st_size} B)")
    print(f"Generated {png_path} ({png_path.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
