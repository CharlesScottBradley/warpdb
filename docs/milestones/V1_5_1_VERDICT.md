# WarpDB v1.5.1 Upgrade & FTLC 0.5.0 Cross-Architecture Verdict

**Version:** `1.5.1` | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)
**Verdict:** **PASS** (upstream `rysana-os/ftlc 0.5.0` integrated across stock `ftlc` and `warpcc`, verified bit-exact `stage2 == stage3` self-hosting on both ARM64 platforms, `0` warnings across all four compilers, `0` test regressions across 25 test modules, and locked symmetric end-to-end benchmarks across Apple Silicon macOS, ARM64 Linux, and x86_64 Linux AVX2).

---

## 1. Summary of Changes

Rysana released `ftlc 0.5.0` with native ARM64 NEON auto-vectorization, conditional-compare (`ccmp`) fusion, improved register allocation, precompiled runtime memoization (`rtmemo`), and three new upstream compile-time plugins (`layout`, `si`, `soa`).

1. **`warpcc` Clean Merge onto `FTLC 0.5.0` (MIT License, commit `5f66180`):** Merged upstream tag `0.5.0` (`cc98f0d`) cleanly without rewriting public git history. Dropped 17 superseded ARM64/IR backend customization files now covered natively by upstream `0.5.0` (reducing `src/arch/a64/codegen.cpp` to a 32-line diff) while retaining all orthogonal capabilities: 10 built-in compile-time plugins (8 upstream `0.5.0` plugins plus WarpDB's `udf_guard` and `warpdb_schema`), OpenMP 4.5 (`-fopenmp`), shared-library output (`-shared`/`-dynamiclib`), `dlopen`/`dlsym`, macOS `-framework` linking, glibc-safe indirect Linux TLS, and `4`-slot `__ftl_big_cache` tuning. Verified `stage2 == stage3` byte-exact self-hosting on both Apple Silicon macOS (`23,825,760 B`, `52/52` tests) and ARM64 Linux (`22,894,240 B`, `48/48` tests, `31/31` UDF capability checks).
2. **`WarpDB v1.5.1` Compatibility & Discovery:** Updated compiler resolution (`cpp/src/runtime_catalog.cpp`, `src/warpdb/compiler.py`) to locate `~/.ftlc/bin/warpcc` alongside `~/.ftlc/bin/ftlc`, bumped version metadata to `1.5.1` across C++, Python, Rust, Node.js, Homebrew, and GitHub Actions workflows, and verified `0` warnings under `-std=c++23 -O3 -Wall -Wextra -Werror` across `ftlc 0.5.0`, `warpcc (0.5.0 base)`, `clang++`, and `g++`.
3. **Locked 3-Architecture Symmetric Benchmarks:** Re-locked TPC-H, 20M-row inline C++23 UDAF, and 10M-row compile-time DFA regex benchmarks under `results/v1_5_1_*.json` (leaving all prior `results/*.json` artifacts untouched), regenerated `docs/warpdb_v1_5_1_benchmarks.{svg,png}` and `docs/benchmarks.html`, and refreshed both Vermilion 1080p60 showcase videos.

---

## 2. Exact `v1.5.0` (`FTLC 0.4.24` / `warpcc 0.4.28`) to `v1.5.1` (`FTLC 0.5.0` / `warpcc 0.5.0`) Deltas

All timings measure full symmetric `.fetchall()` end-to-end latency on idle hosts (`max_rel_diff <= 2.2e-16` across all 22 TPC-H queries).

### Apple Silicon M5 Max (18 Cores, Idle)

| Metric | v1.5.0 (`0.4.24` / `0.4.28`) | v1.5.1 (`0.5.0` / `0.5.0`) | Delta | Notes |
| :--- | ---: | ---: | ---: | :--- |
| **TPC-H SF10 Stock FTLC E2E (Exec)** | 442.42 ms (422.71 ms) | **394.01 ms (374.96 ms)** | **-10.9%** (-11.3% exec) | `22/22` exec wins vs. DuckDB (`21/22` e2e); `2.12x` geomean e2e |
| **TPC-H SF10 Stock FTLC Compile (Median)** | 22.85 ms | **19.77 ms** | **-13.5%** | Sub-20 ms median compile; `30.6x` faster than Clang (`605.57 ms`) |
| **TPC-H SF10 `warpcc` E2E (Exec)** | 421.49 ms (402.70 ms) | **384.87 ms (367.15 ms)** | **-8.7%** (-8.8% exec) | `2.168x` vs. DuckDB (`808.50 ms`, `21/22` e2e); `2.905x` vs. Polars (`1,130.69 ms`, `21/22`); `91.4%` of Clang (`349.82 ms`) |
| **TPC-H SF10 `warpcc` Compile (Median)** | 23.94 ms | **21.09 ms** | **-11.9%** | `28.7x` faster than Clang (`605.57 ms`) |
| **WarpDB CLI Full Build (`FTLC` / `warpcc`)** | 540 ms / 590 ms | **425.1 ms / 456.2 ms** | **-21.3%** / **-22.7%** | Complete 21-file C++23 CLI binary under `-O3 -Wall -Wextra -Werror` |
| **20M Inline C++23 UDAF `risk_wavg` E2E** | 5.05 ms (18.35 ms comp) | **4.80 ms (16.17 ms comp)** | **-5.0%** (-11.9% comp) | `4.17B rows/s` e2e (`4.50 ms` exec); `1.85x` SQL, `215.1x` PyArrow, `275.6x` Python |
| **10M Compile-Time DFA Regex (`filter`)** | 8.50 ms (20.99 ms comp) | **8.36 ms (19.70 ms comp)** | **-1.6%** (-6.1% comp) | `3.58x` vs. DuckDB RE2 (`29.91 ms`), `3.04x` vs. Polars (`25.41 ms`), `17.24x` vs. `std::regex` |

Note on Apple Silicon SF10 win count: `warpcc` wins `21/22` e2e queries against DuckDB (`Q02` measures `8.60 ms` e2e / `7.76 ms` exec vs. DuckDB `7.45 ms`, while stock `FTLC 0.5.0` finishes `Q02` in `7.29 ms` exec for a `22/22` exec sweep) and `21/22` against Polars (`Q15` measures `14.67 ms` vs. Polars `14.50 ms`). `Q19` reaches `3.12 ms` e2e (`2.50 ms` exec), beating Clang `-O3` (`3.97 ms`), DuckDB (`39.95 ms`, `12.80x`), and Polars (`48.78 ms`, `15.63x`).

### ARM64 Linux (20 Cores, Idle)

| Metric | v1.5.0 (`0.4.24` / `0.4.28`) | v1.5.1 (`0.5.0` / `0.5.0`) | Delta | Notes |
| :--- | ---: | ---: | ---: | :--- |
| **TPC-H SF10 Stock FTLC E2E (Exec)** | 551.37 ms (524.41 ms) | **522.54 ms (493.26 ms)** | **-5.2%** (-5.9% exec) | **22/22 sweep** vs. DuckDB (`2.972x`) and Polars (`4.034x`); beats `GCC -O3` (`560.26 ms` e2e / `501.99 ms` exec) |
| **TPC-H SF10 `warpcc` E2E (Exec)** | 526.36 ms (499.57 ms) | **517.04 ms (490.79 ms)** | **-1.8%** (-1.8% exec) | **22/22 sweep** vs. DuckDB (`1,405.12 ms`, `2.989x`) and Polars (`2,055.10 ms`, `4.038x`); beats `GCC -O3` (`1.023x` geomean) |
| **TPC-H SF10 `warpcc` Compile (Median)** | 27.13 ms | **23.74 ms** | **-12.5%** | **`42.5x`** faster compile than `GCC -O3` (`1,009.62 ms`); stock FTLC `25.21 ms` (`40.0x`) |
| **WarpDB CLI Full Build (`FTLC` / `warpcc`)** | 760 ms / 820 ms | **569.7 ms / 713.9 ms** | **-25.0%** / **-12.9%** | Complete 21-file C++23 CLI binary under `-O3 -Wall -Wextra -Werror` |
| **20M Inline C++23 UDAF `risk_wavg` E2E** | 6.70 ms (15.35 ms comp) | **6.20 ms (15.80 ms comp)** | **-7.5%** | `3.22B rows/s` e2e (`5.98 ms` exec, `26.31 ms` cold e2e); `1.89x` SQL, `262.6x` PyArrow, `477.9x` Python |
| **10M Compile-Time DFA Regex (`filter`)** | 13.65 ms (27.99 ms comp) | **11.50 ms (16.60 ms comp)** | **-15.8%** (-40.7% comp) | `4.25x` vs. DuckDB RE2 (`48.89 ms`), `3.15x` vs. Polars (`36.27 ms`), `17.82x` vs. `std::regex` |

### x86_64 Linux AVX2 (4-vCPU GitHub Actions Runner, `FTLC 0.5.0`)

Locked in `results/v1_5_1_tpch_linux_x64.json` (free `ubuntu-latest` 4-vCPU / 16 GB RAM runner supports SF1; SF10 Arrow export exceeds runner RAM). Note that the earlier `v1.3.0` x86_64 artifact ran on a 2-vCPU runner under `exec_ms` timing, so direct absolute ms comparisons reflect both the 4-vCPU runner and `v1.5.1` symmetric `.fetchall()` timing; same-run relative ratios against `GCC -O3`, `DuckDB 2.0.1`, and `Polars 2.2.0` provide the apples-to-apples check:

| Metric | WarpDB (`FTLC 0.5.0`) | WarpDB (`GCC -O3`) | DuckDB 2.0.1 | Polars 2.2.0 |
| :--- | ---: | ---: | ---: | ---: |
| **TPC-H SF1 Total E2E (Exec)** | **281.24 ms** (`253.97 ms` exec) | 264.60 ms (`236.83 ms` exec) | 606.43 ms | 689.39 ms |
| **Geomean Speedup vs. DuckDB (Wins)** | **2.443x** e2e / **2.966x** exec (`21/22`) | 2.670x e2e / 3.307x exec (`21/22`) | 1.00x | 0.88x |
| **Geomean Speedup vs. Polars (Wins)** | **2.743x** (`21/22`) | N/A | N/A | 1.00x |
| **Median Compile Latency** | **53.79 ms** (**`26.6x`** faster than GCC) | 1,432.62 ms | N/A | N/A |

---

## 3. Verification Matrix

- **Builds (`-std=c++23 -O3 -Wall -Wextra -Werror`):** `0` warnings across `ftlc 0.5.0`, `warpcc (0.5.0 base)`, `clang++`, and `g++` on both Apple Silicon macOS and ARM64 Linux, plus `ftlc 0.5.0` and `g++` on x86_64 Linux.
- **Test Suites:** `722 / 722` macOS pytest + Rust `cargo test` + Node.js `node --test` (`724` tests, `0` failures); `721 / 721` applicable ARM64 Linux pytest (`1` skipped for absent `psql`, `0` failures); `22/22` TPC-H parity and `FTLC 0.5.0 --diff-opt` on `x86_64` Linux.
- **Security & Immutability:** `31/31` `[[warpdb::udf]]` compile-time security vectors blocked on `warpcc (0.5.0 base)`; `0` prior locked `results/*.json` files modified; `0` personal path, hostname, IP, or credential leaks across all files, JSON artifacts, SVG/PNG graphics, and HTML.
- **Cloud Spend:** `$0.00`.
