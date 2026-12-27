# WarpDB Milestone 2 Verdict (`v0.2.0`)

**Date:** 2026-12-25 | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley

**Overall Kill-Gate Verdict:** **PASS (`5/5` Kill Gates Passed on Both Apple Silicon macOS and ARM64 Linux)**

Milestone 2 replaced the Python `sqlglot` frontend, planner, and code generator with a zero-dependency C++23 core compiled by Rysana's **FTLC** into a standalone zero-Python CLI (`build/warpdb`) and a shared C library (`build/libwarpdb.{dylib,so}`) exporting results directly through the Apache Arrow C Data Interface. It also added Umbra 16-byte German strings, multi-way pipelined hash joins, `RIGHT`/`FULL`/`CROSS` joins, parallel partitioned window functions, parallel CSR `ASOF JOIN`, `UNION [ALL]`, non-correlated subqueries, and `DATE`/`INTERVAL`/`EXTRACT` expressions while preserving full Python API compatibility with Milestone 1.

---

## Kill-Gate Scorecard

| Gate | Requirement | Apple Silicon macOS (`18` cores) | ARM64 Linux (`20` cores) | Status |
| :--- | :--- | :--- | :--- | :--- |
| **M2-1: Native CLI & C++23 Core** | `ftlc -std=c++23 -O3 -Wall -Wextra -Werror` (`0` warnings, `< 2.0 s`), startup `< 5 ms`, C++ parse+plan+codegen `< 0.25 ms` | Build **`128.0 ms`** (`856.8 KB`), startup **`3.95 ms`**, parse+plan+codegen **`0.067 ms`** | Build **`159.4 ms`** (`793.1 KB`), startup **`0.33 ms`**, parse+plan+codegen **`0.086 ms`** | **PASS** |
| **M2-2: Cross-Platform Parity & UB** | `>= 150` tests passing `100%` on both platforms, `0` DuckDB mismatches, `0` `ftlc --diff-opt` UB diffs | **`183 / 183` PASS** (`0` DuckDB diffs, `0` UB diffs) | **`183 / 183` PASS** (`0` DuckDB diffs, `0` UB diffs) | **PASS** |
| **M2-3: M1 Non-Regression** | Preserve `5/5` warm sweep (`Q1`, `Q2a`, `Q2b`, `Q3`, `Q4`) on both platforms, median FTLC compile `<= 35 ms` | **`5 / 5` sweep**, median FTLC compile **`25.56 ms`** | **`5 / 5` sweep**, median FTLC compile **`26.55 ms`** | **PASS** |
| **M2-4: New M2 Operators (`Q5-Q8`)** | Beat at least one warm incumbent (`DuckDB 2.0.1` or `Polars 2.2.0`) on `>= 3/4` new queries on both platforms | **`3 / 4` beat >= 1 incumbent**, **`2 / 4` beat both** (`Q7`, `Q8` under FTLC; `Q5`, `Q7`, `Q8` under Clang) | **`4 / 4` beat >= 1 incumbent**, **`2 / 4` beat both** (`Q6`, `Q8` under FTLC) | **PASS** |
| **M2-5: C ABI, Arrow & Hygiene** | Zero-copy Arrow C Data Interface verified from standalone C client, `0` path leaks, `0` style violations, local-only repo | Standalone C client verified, `0` leaks, `0` remotes | Standalone C client verified, `0` leaks, `0` remotes | **PASS** |

---

## Native Compiler & Engine Telemetry

Building the full C++23 engine (`storage.cpp`, `parser.cpp`, `planner.cpp`, `codegen.cpp`, `runtime.cpp`, `cli_main.cpp`) with `-std=c++23 -O3 -Wall -Wextra -Werror` yields zero warnings on FTLC, Clang, and GCC:

- **Apple Silicon macOS (`18` cores):** `ftlc` compiles the entire standalone `build/warpdb` binary (`856.8 KB`) in **`128.0 ms`** (versus `~7.4 s` for `clang++` on `libwarpdb.dylib`), starts in **`3.95 ms`** with zero Python, and parses, optimizes, and generates C++23 code for Q1 through Q8 in a median of **`0.067 ms`** (`67 us`), down from `0.55 ms` under Python `sqlglot`.
- **ARM64 Linux (`20` cores):** `ftlc` compiles `build/warpdb` (`793.1 KB`) in **`159.4 ms`** (versus `~13.6 s` for `g++` on `libwarpdb.so`), starts in **`0.33 ms`**, and runs parse, plan, and codegen in a median of **`0.086 ms`** (`86 us`).
- **Per-Query Compile Latency (Q1-Q8):** Median FTLC query compile is **`25.56 ms`** on macOS (`24.0x` faster than `clang++ -O3` at `613.80 ms`) and **`26.55 ms`** on ARM64 Linux (`30.2x` faster than `g++ -O3` at `802.35 ms`). Generated standalone static binaries on ARM64 Linux range from `87.0 KB` (`Q1`) to `103.6 KB` (`Q4`).

---

## Part A: Milestone 1 Non-Regression (`50M` Rows `Q1-Q3`, `10M` Rows `Q4`)

All numbers below are locked in [results/m2_shootout_linux_a64.json](results/m2_shootout_linux_a64.json) and [results/m2_shootout_macos.json](results/m2_shootout_macos.json). Every query ran against warm in-memory `DuckDB 2.0.1` and `Polars 2.2.0` on identical datasets (`0.0` relative diff on `Q1-Q3`, `2.96e-7` on `Q4` due to floating-point associativity).

### ARM64 Linux (`20` Cores)

| Query | WarpDB (FTLC) Warm | WarpDB (FTLC) Cold Total | WarpDB (GCC) Warm | DuckDB 2.0.1 | Polars 2.2.0 | FTLC Warm vs. DuckDB / Polars |
| :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| **Q1** (`50M` scan+agg) | **`7.68 ms`** | `25.10 ms` | `7.76 ms` | `11.51 ms` | `12.56 ms` | **`1.50x`** / **`1.64x`** |
| **Q2a** (`50M` `GROUP BY 256`) | **`9.64 ms`** | `40.11 ms` | `12.68 ms` | `19.41 ms` | `21.19 ms` | **`2.01x`** / **`2.20x`** |
| **Q2b** (`50M` `GROUP BY 100K`) | **`37.08 ms`** | **`74.03 ms`** | `49.83 ms` | `113.70 ms` | `109.75 ms` | **`3.07x`** / **`2.96x`** (even cold beats both) |
| **Q3** (`50M x 1M` hash join) | **`11.42 ms`** | `29.61 ms` | `11.43 ms` | `16.49 ms` | `23.42 ms` | **`1.44x`** / **`2.05x`** |
| **Q4** (`10M` Black-Scholes UDF) | **`30.73 ms`** | **`48.84 ms`** | `19.11 ms` | `58.83 ms` (SQL) | N/A | **`1.91x`** warm / **`1.20x`** cold vs. DuckDB SQL |

### Apple Silicon macOS (`18` Cores)

| Query | WarpDB (FTLC) Warm | WarpDB (FTLC) Cold (Excl. `amfid` / Wall) | WarpDB (Clang) Warm | DuckDB 2.0.1 | Polars 2.2.0 | FTLC Warm vs. DuckDB / Polars |
| :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| **Q1** (`50M` scan+agg) | **`6.27 ms`** | `36.34 ms` / `163.98 ms` | `4.85 ms` | `9.80 ms` | `6.41 ms` | **`1.56x`** / **`1.02x`** |
| **Q2a** (`50M` `GROUP BY 256`) | **`8.47 ms`** | `40.08 ms` / `183.44 ms` | `6.60 ms` | `15.10 ms` | `20.55 ms` | **`1.78x`** / **`2.43x`** |
| **Q2b** (`50M` `GROUP BY 100K`) | **`18.92 ms`** | `58.57 ms` / `217.64 ms` | `15.95 ms` | `104.83 ms` | `85.93 ms` | **`5.54x`** / **`4.54x`** |
| **Q3** (`50M x 1M` hash join) | **`13.12 ms`** | `50.54 ms` / `203.94 ms` | `12.04 ms` | `13.87 ms` | `14.36 ms` | **`1.06x`** / **`1.09x`** |
| **Q4** (`10M` Black-Scholes UDF) | **`26.94 ms`** | `55.28 ms` / `198.05 ms` | `15.82 ms` | `50.64 ms` (SQL) | N/A | **`1.88x`** FTLC / **`3.20x`** Clang vs. DuckDB SQL |

---

## Part B: New Milestone 2 Operators (`10M-20M` Rows `Q5-Q8`)

Every M2 benchmark query verified exact `0.0` relative difference against `DuckDB 2.0.1`.

### ARM64 Linux (`20` Cores)

| Query | WarpDB (FTLC) Warm | WarpDB (FTLC) Cold Total | WarpDB (GCC) Warm | DuckDB 2.0.1 | Polars 2.2.0 | Result vs. Incumbents |
| :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| **Q5** (`20M` Umbra German Strings `LIKE` + `GROUP BY 12.5K` + `TOP-20`) | **`37.05 ms`** | `64.74 ms` | `33.72 ms` | `23.13 ms` | `46.01 ms` | **`1.24x` faster than Polars**; `1.60x` slower than DuckDB |
| **Q6** (`20M x 1M x 100K` 3-way star join + `GROUP BY`) | **`10.25 ms`** | `41.57 ms` | `10.53 ms` | `12.22 ms` | `25.73 ms` | **#1 overall**: **`1.19x`** vs. DuckDB, **`2.51x`** vs. Polars |
| **Q7** (`10M` partitioned `ROW_NUMBER` + running `SUM`, 256 partitions) | **`171.97 ms`** | `206.70 ms` | `169.12 ms` | `179.23 ms` | `148.47 ms` | **`1.04x` faster than DuckDB**; `1.16x` slower than Polars |
| **Q8** (`10M` trades x `10M` quotes time-series `ASOF JOIN`) | **`58.10 ms`** | **`79.98 ms`** | `110.35 ms` | `230.49 ms` | `358.59 ms` | **#1 overall**: **`3.97x`** vs. DuckDB (`2.88x` cold), **`6.17x`** vs. Polars (`4.48x` cold) |

### Apple Silicon macOS (`18` Cores)

| Query | WarpDB (FTLC) Warm | WarpDB (FTLC) Cold (Excl. `amfid` / Wall) | WarpDB (Clang) Warm | DuckDB 2.0.1 | Polars 2.2.0 | Result vs. Incumbents |
| :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| **Q5** (`20M` Umbra German Strings) | `29.92 ms` | `65.71 ms` / `218.80 ms` | **`21.96 ms`** | `22.56 ms` | `29.48 ms` | FTLC near parity with Polars (`1.01x`); Clang **#1** (`1.03x` vs. DuckDB, `1.34x` vs. Polars) |
| **Q6** (`20M x 1M x 100K` 3-way star join) | **`8.64 ms`** | `39.40 ms` / `239.03 ms` | `8.25 ms` | `8.07 ms` | `17.46 ms` | **`2.02x` faster than Polars**; `0.57 ms` behind DuckDB |
| **Q7** (`10M` partitioned window) | **`143.51 ms`** | `177.78 ms` / `352.60 ms` | **`102.29 ms`** | `190.33 ms` | `175.06 ms` | **#1 overall**: **`1.33x`** vs. DuckDB, **`1.22x`** vs. Polars (`1.86x` / `1.71x` on Clang) |
| **Q8** (`10M x 10M` time-series `ASOF JOIN`) | **`63.06 ms`** | `108.21 ms` / `282.97 ms` | **`41.42 ms`** | `211.77 ms` | `304.24 ms` | **#1 overall**: **`3.36x`** vs. DuckDB, **`4.82x`** vs. Polars (`5.11x` / `7.35x` on Clang) |

---

## Engineering Findings & Honest Limitations

1. **Parallel 2-Pass CSR `ASOF JOIN` Dominates Both Incumbents:** For dense integer partition keys (such as `sym` in tick-to-quote matching), WarpDB counts per-symbol quotes across hardware threads in Pass 1, builds a flat CSR `offsets` + `entries` table in Pass 2 while preserving existing timestamp order, skips sorting on pre-sorted partitions, and runs branch-tight binary search over contiguous slices during the probe loop. On ARM64 Linux, `WarpDB (FTLC)` finishes the entire `10M x 10M` `ASOF JOIN` in `58.10 ms` warm and `79.98 ms` cold (compile plus execution), beating warm `DuckDB` (`230.49 ms`) by `2.88x` even from a cold compile and beating `WarpDB (GCC 13)` (`110.35 ms`) by `1.90x`.
2. **Window Sort Deduplication + Partition Top-K Pushdown:** The first M2 draft ran `std::sort` twice on all `10M` `WinRow` records when two window functions shared `(PARTITION BY, ORDER BY)` and materialized all `10M` `OutputRow` records (`~320 MB`) before running a single-threaded Top-20 heap. Detecting identical `(PARTITION BY, ORDER BY)` clauses across consecutive window specs and pushing the Top-K heap into each of the 64 parallel window workers cut `Q7` from `259.16 ms` to `143.51 ms` on macOS (`1.81x` speedup, beating both DuckDB and Polars) and from `225.39 ms` to `171.97 ms` on ARM64 Linux (beating DuckDB).
3. **Where Incumbents Still Lead (Milestone 3 Targets):**
   - **Q5 (`20M` German String `LIKE` + `GROUP BY 12.5K`):** `DuckDB` (`22.56 ms` macOS, `23.13 ms` Linux) leads `WarpDB (FTLC)` (`29.92 ms` macOS, `37.05 ms` Linux). Our radix aggregation hashes and copies 16-byte `GSView` values into 64 partition buffers before merging, whereas `DuckDB` benefits from vectorized prefix filtering and tighter cache residency on 12.5K groups (notice `WarpDB (Clang)` already reaches `21.96 ms` on macOS, beating `DuckDB`, so the gap under FTLC is mainly loop codegen + intermediate radix buffering for medium-cardinality string groups).
   - **Q7 on ARM64 Linux (`10M` Window):** `Polars` (`148.47 ms`) still edges out `WarpDB (FTLC)` (`171.97 ms`) and `DuckDB` (`179.23 ms`) on Linux because our window worker uses `std::sort` on `WinRow` structs rather than a radix sort on integer `(acct_id, ts)` keys.
   - **macOS `amfid` First-Launch Scan:** Unchanged from M1 by OS policy: launching a newly compiled Mach-O binary for the first time incurs `~128-175 ms` inside macOS `amfid` unless Developer Tools is enabled for the terminal. Persistent `--serve` workers eliminate this on all warm and parameterized queries (`0.3-2.5 ms` overhead).
   - **Transcendental Math Under FTLC (`Q4`):** FTLC calls scalar `libm` (`std::erfc`, `std::log`, `std::exp`), leaving `Q4` warm at `26.94 ms` macOS / `30.73 ms` Linux compared to `15.82 ms` Clang / `19.11 ms` GCC, though FTLC still beats DuckDB pure SQL by `1.88x-1.91x` and DuckDB/Polars Python UDFs by `80x-116x`.
   - **SQL Scope Still Pending for Milestone 3:** Correlated subqueries, `INTERSECT`/`EXCEPT`, `DECIMAL(p,s)`, full `RANGE BETWEEN` sliding frames (beyond default peer-aware running frames), direct native Parquet reading inside C++ (without Python ingestion), and SIMD-accelerated string scanning.
