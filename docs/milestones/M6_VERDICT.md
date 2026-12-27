# WarpDB Milestone 6 Verdict (`v0.5.0`)

**Date:** 2026-12-26 | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley

**Overall Kill-Gate Verdict:** **PASS ON G6-1 & G6-2; STRONG GAIN / PARTIAL STRETCH TARGET ON G6-3 (`367/367` Tests PASS on Both Platforms, `ftlc 0.4.24`, `$0.00` Cloud Spend)**

Milestone 6 (`v0.5.0`) transitions WarpDB from a compiled TPC-H benchmark engine into a daily-driver analytical SQL database across Apple Silicon macOS (`18` cores) and ARM64 Linux (`20` cores). It delivers rich analytical types (`TIMESTAMP`, `TIMESTAMPTZ`, `TIME`, `DECIMAL64`, `DECIMAL128`), zero-disk kernel SHM Arrow registration and Python replacement scans, a zero-compile fast-path evaluator for interactive queries, pure-C++23 DEFLATE/GZIP and RFC-8878 ZSTD Parquet decoding inside standalone FTLC binaries (zero `dlopen`), streaming Parquet column projection, globbing, Hive partition pruning, native parallel JSON/NDJSON ingestion with compiled `json_extract*` scalar functions, a broad daily-driver SQL surface (`QUALIFY`, `FILTER`, `GROUP BY ALL`, `ORDER BY ALL`, `* EXCLUDE/REPLACE`, `JOIN USING`, `TRY_CAST`, `ROLLUP`/`CUBE`/`GROUPING SETS`, `PIVOT`/`UNPIVOT`, statistical and ordered aggregates), and Performance Hunt #1.

---

## Kill-Gate Scorecard

| Gate | Requirement | Apple Silicon macOS (`18` cores, `ftlc 0.4.24`) | ARM64 Linux (`20` cores, `ftlc 0.4.24`) | Status |
| :--- | :--- | :--- | :--- | :--- |
| **G6-1: Rich Types, Pure-C++23 Parquet/Hive, & Parallel NDJSON** | `100%` DuckDB parity on `TIMESTAMP`, `DECIMAL64`/`128`, JSON/NDJSON, Parquet globs, Hive partitions, and ZSTD/GZIP Parquet inside standalone FTLC `build/warpdb` (zero `dlopen`) | `100%` parity; standalone FTLC `build/warpdb` reads ZSTD and GZIP Parquet with `0` `dlopen`; footer `COUNT(*)` = `0` compiles; `100K` NDJSON + `json_extract*` **`10.33 ms`** (`607.2 MB/s`, **`4.94x`** faster than DuckDB `51.07 ms`) | `100%` parity; standalone FTLC `build/warpdb` reads ZSTD and GZIP Parquet with `0` `dlopen`; footer `COUNT(*)` = `0` compiles; `100K` NDJSON + `json_extract*` **`19.24 ms`** (`326.1 MB/s`, **`3.00x`** faster than DuckDB `57.72 ms`) | **PASS** |
| **G6-2: Zero-Compile Fast Path & Zero-Disk 10M SHM** | Cold `COUNT(*)` and `LIMIT 10` on SF10 `lineitem` (`60M` rows) `< 1.0 ms` (`0` compiles); `10M`-row Arrow SHM query writes `0` disk bytes and beats DuckDB warm | Cold `COUNT(*)` **`0.060 ms`** (`0.015 ms` med); cold `LIMIT 10` **`0.558 ms`** (`0.393 ms` med); `0` compiles; `10M` SHM **`0` disk bytes**, **`2.24 ms`** exec / **`3.34 ms`** wall vs. DuckDB `10.02 ms` (**`4.47x`** exec / **`3.00x`** wall) | Cold `COUNT(*)` **`0.043 ms`** (`0.016 ms` med); cold `LIMIT 10` **`0.455 ms`** (`0.085 ms` med); `0` compiles; `10M` SHM **`0` disk bytes**, **`2.08 ms`** exec / **`2.53 ms`** wall vs. DuckDB `8.65 ms` (**`4.16x`** exec / **`3.41x`** wall) | **PASS** |
| **G6-3: Performance Hunt #1, Build, & Suite Gate** | `>= 360/360` tests PASS both platforms, `0` warnings, `0` UB diffs; stretch TPC-H SF10 targets: Linux FTLC `>= 2.8x` (`22/22`, `< 560 ms`, `Q09 < 60 ms`, `Q10` wall `< 38 ms`), macOS FTLC `>= 1.9x` (`>= 19/22`, `< 460 ms`) | **`367 / 367`** PASS (`0` warnings, `0` UB diffs, CLI build `266.7 ms`); uncontested M6a baseline (`m6a_tpch_macos.json`): SF10 FTLC **`1.700x`** (**`19/22`**, `575.36 ms`, `Q10` wall **`30.22 ms`**, `Q09` `66.83 ms`), Clang **`2.201x`** (**`21/22`**, **`459.36 ms`**) | **`367 / 367`** PASS (`0` warnings, `0` UB diffs, CLI build `379.1 ms`); `m6_tpch_linux_a64.json`: SF1 **`3.084x`** (`19/22`), SF10 FTLC **`2.459x`** (**`21/22`**, `650.65 ms` warm / `717.41 ms` wall vs. DuckDB `1,430.09 ms`, beating GCC `2.368x` / `710.78 ms`; `Q10` wall **`32.05 ms`**, `Q09` `93.60 ms`) | **PARTIAL (Suite/Build/Q10/Wins PASS; FTLC SF10 stretch targets tracked for M7)** |

Note on macOS `v0.5.0` TPC-H timing: `22/22` SF1 and SF10 queries passed exact numerical parity (`<= 2.1e-16` max relative diff) under `ftlc 0.4.24` on Apple Silicon macOS, and controlled 4-thread `Q01`/`Q06` runs confirmed unchanged `1.35x` FTLC-to-Clang codegen parity. Because an unrelated 12-core process saturated the macOS host during the full 18-core SF10 sweep, uncontested macOS TPC-H timings remain locked at [results/m6a_tpch_macos.json](results/m6a_tpch_macos.json) (identical TPC-H hot-path codegen).

---

## Milestone 6 Architecture & Feature Delivery (`v0.4.0` to `v0.5.0`)

1. **Modular C++23 Engine Refactor:** Split monolithic `codegen.cpp` into 5 compilation units (`codegen_{core,expr,join,agg,stage}.cpp`) and `runtime.cpp` into 3 units (`runtime_{catalog,exec,fastpath}.cpp`), keeping `ftlc 0.4.24 -std=c++23 -O3 -Wall -Wextra -Werror` CLI builds at `266.7 ms` (macOS, `2,163.6 KB`) and `379.1 ms` (ARM64 Linux, `2,050.4 KB`, `0.25 ms` startup) with `0` warnings.
2. **Rich Analytical Types (`TIMESTAMP`, `TIMESTAMPTZ`, `TIME`, `DECIMAL64`, `DECIMAL128`):** End-to-end support across `.warpdb` v3 storage, zone-map pruning, Parquet v1/v2 and CSV readers/writers (including fixed Thrift `LogicalType` nesting on Parquet timestamp export verified by DuckDB round-trip), SQL parser/planner, C++23 codegen, Arrow C Data Interface export/import, CLI formatting, and Python client.
3. **Zero-Disk Packed Kernel SHM FD & Python Replacement Scans:** `warpdb_register_arrow` (`con.register_arrow(...)`) packs Arrow buffers into an immediately-unlinked 64-byte-aligned kernel SHM FD (`@shmfd:<fd>/<col><d|v|b>`) inherited across `posix_spawn` with `0` bytes written to disk and automatic OS reclamation. Caller-frame inspection enables DuckDB-style `warpdb.sql("SELECT ... FROM my_df")` over PyArrow, Polars, Pandas, and NumPy dicts.
4. **Zero-Compile Fast-Path Evaluator (`cpp/src/runtime_fastpath.cpp`):** Intercepts constant-only `SELECT`, unfiltered `SELECT COUNT(*)`, and unfiltered `SELECT ... LIMIT k` (`k <= 1024`, using prefix LZ4 decompression `lz4_decompress_prefix` on `STR_LZ4` columns) across `.warpdb` v1/v2/v3 tables, SHM tables, and Parquet footers with `num_compiles = 0`.
5. **Pure-C++23 DEFLATE/GZIP + RFC-8878 ZSTD Parquet, Globs, & Hive Partitioning (`cpp/include/warpdb/{deflate_mini,zstd_mini}.hpp`, `cpp/src/parquet_io.cpp`):** Eliminates the `dlopen` dependency for `ZSTD` and `GZIP` Parquet files inside static FTLC `build/warpdb` executables, adds metadata-only footer `COUNT(*)`, streaming column projection, row-group statistics pruning, recursive `**` globs, and Hive `key=val` virtual partition columns with partition pruning.
6. **Native Parallel JSON / NDJSON Engine (`cpp/include/warpdb/json_io.hpp`, `cpp/src/json_io.cpp`):** Multi-threaded chunked NDJSON/JSON reader (`read_json`, `read_ndjson`, globbing, schema inference), `COPY TO JSON`, and compiled zero-allocation `json_extract`, `json_extract_string`, `json_extract_int`, `json_extract_double`, `->`, and `->>` operators.
7. **Daily-Driver SQL Surface & Statistical/Ordered Aggregates:** Added `QUALIFY`, `AGG(...) FILTER (WHERE pred)`, `GROUP BY ALL`, `ORDER BY ALL`, `SELECT * EXCLUDE (...)` / `REPLACE (...)`, `JOIN ... USING (...)`, `TRY_CAST` (matching DuckDB's rounded decimal-string integer semantics), `ROLLUP`/`CUBE`/`GROUPING SETS`, `PIVOT`/`UNPIVOT`, strict NULL-propagating `||` vs. NULL-skipping `CONCAT`, `STRFTIME`/`STRPTIME`/`NOW()`/`CURRENT_DATE`, `REPLACE`/`SPLIT_PART`/`STRPOS`/`INSTR`/`LEFT`/`RIGHT`/`LPAD`/`RPAD`/`CONCAT_WS`, conditional-header `REGEXP_MATCHES`/`REGEXP_REPLACE` (`#include <regex>` emitted only when referenced), `NULLIF`/`IF`/`GREATEST`/`LEAST`/`ROUND(x, d)`, and `STRING_AGG`/`STDDEV_SAMP`/`STDDEV_POP`/`VAR_SAMP`/`VAR_POP`/`MEDIAN`/`QUANTILE`/`PERCENTILE_CONT`/`ARG_MAX`/`ARG_MIN`/`FIRST`/`LAST`, plus top-level `warpdb.read_parquet`/`read_csv`/`read_json`.
8. **Performance Hunt #1:** Scaled `__int128` accumulation, 64-bit SWAR compressed predicate scans (`FOR_U8`/`DICT_U8`/`SCALED_U8`/`FOR_U16`), late-build bushy join inversion (`Q09`), parallel partial-prefix `STR_LZ4` output decode (`Q10` wall), and wild-copy LZ4 + SWAR 2-byte `warp_memmem` with 4-slot RG `LikeCache` (`Q13`).

---

## Part A: Usability, Fast-Path, SHM, & I/O Benchmarks

All numbers verbatim from [results/m6_usability_macos.json](results/m6_usability_macos.json) and [results/m6_usability_linux_a64.json](results/m6_usability_linux_a64.json) against `DuckDB 2.0.1`.

| Benchmark | Apple Silicon macOS (`18` cores) | ARM64 Linux (`20` cores) | Parity / Compiles |
| :--- | :--- | :--- | :--- |
| **Cold `SELECT COUNT(*)` (`60M` SF10 `lineitem`)** | **`0.060 ms`** cold (`0.015 ms` med) | **`0.043 ms`** cold (`0.016 ms` med) | Exact (`59,986,052`), `0` compiles |
| **Cold `SELECT * LIMIT 10` (`60M` SF10 `lineitem` v3)** | **`0.558 ms`** cold (`0.393 ms` med) | **`0.455 ms`** cold (`0.085 ms` med) | Exact (`10` rows), `0` compiles |
| **Cold Constant `SELECT`** | **`0.342 ms`** cold (`0.015 ms` med) | **`0.271 ms`** cold (`0.017 ms` med) | Exact, `0` compiles |
| **Zero-Disk `10M` Arrow SHM `GROUP BY` (vs. DuckDB warm)** | **`2.24 ms`** exec / `3.34 ms` wall vs. `10.02 ms` (**`4.47x`** / **`3.00x`**) | **`2.08 ms`** exec / `2.53 ms` wall vs. `8.65 ms` (**`4.16x`** / **`3.41x`**) | `0` disk bytes, replacement scan PASS |
| **Standalone FTLC CLI ZSTD & GZIP Parquet (zero `dlopen`)** | ZSTD PASS, GZIP PASS, footer `COUNT(*)` `0` compiles | ZSTD PASS, GZIP PASS, footer `COUNT(*)` `0` compiles | `100%` DuckDB parity |
| **Hive + Row-Group Pruning (`4` parts, `16` RGs -> `1` RG)** | `1.90 ms` -> **`1.43 ms`** (`1.34x`) | `0.47 ms` -> **`0.28 ms`** (`1.68x`) | `100%` DuckDB parity |
| **Parallel NDJSON + `json_extract*` (`100K` rows, `6.27 MB`)** | **`10.33 ms`** (`607.2 MB/s`) vs. DuckDB `51.07 ms` (**`4.94x`**) | **`19.24 ms`** (`326.1 MB/s`) vs. DuckDB `57.72 ms` (**`3.00x`**) | `100%` DuckDB parity |

---

## Part B: Official 22-Query TPC-H Shootout (SF1 & SF10)

ARM64 Linux numbers come verbatim from [results/m6_tpch_linux_a64.json](results/m6_tpch_linux_a64.json) (`ftlc 0.4.24`); uncontested Apple Silicon macOS numbers come verbatim from [results/m6a_tpch_macos.json](results/m6a_tpch_macos.json). All `22/22` queries on both scales execute as a single fused binary (`num_compiles = 1`, `temp_dirs_used = 0`) with `<= 2.2e-16` max relative diff vs. `DuckDB 2.0.1`.

### Summary Progression (`v0.4.0` to `v0.5.0`)

| Scale | Platform | DuckDB 2.0.1 Total | v0.4.0 FTLC Warm | v0.5.0 FTLC Warm | v0.5.0 FTLC Wall | v0.4.0 -> v0.5.0 Geomean | FTLC Wins | Median Compile | Fallback Warm Total & Geomean |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **SF1** | ARM64 Linux (`20` cores) | `301.03 ms` | `169.43 ms` | **`138.71 ms`** | **`169.18 ms`** | `2.907x` -> **`3.084x`** | **`19 / 22`** | **`22.66 ms`** | `GCC`: `211.46 ms` (`2.261x`, `20/22`) |
| **SF1** | Apple Silicon macOS (`18` cores, M6a) | `172.57 ms` | `126.18 ms` | **`106.31 ms`** | **`120.21 ms`** | `1.938x` -> **`2.145x`** | **`18 / 22`** | **`20.38 ms`** | `Clang`: **`77.08 ms`** (**`3.097x`**, `21/22`) |
| **SF10** | ARM64 Linux (`20` cores) | `1,430.09 ms` | `699.66 ms` | **`650.65 ms`** | **`717.41 ms`** | `2.407x` -> **`2.459x`** | **`21 / 22`** | **`27.98 ms`** | `GCC`: `710.78 ms` (`2.368x`, `20/22`) |
| **SF10** | Apple Silicon macOS (`18` cores, M6a) | `899.49 ms` | `570.54 ms` | **`575.36 ms`** | **`599.59 ms`** | `1.582x` -> **`1.700x`** | **`19 / 22`** | **`20.18 ms`** | `Clang`: **`459.36 ms`** (**`2.201x`**, `21/22`) |

### Per-Query SF10 Highlights (`60M` `lineitem` Rows, `ms`)

| Query | Linux FTLC Warm | Linux FTLC Wall | Linux GCC | Linux DuckDB | Linux FTLC Speedup | macOS FTLC Warm (M6a) | macOS FTLC Wall (M6a) | macOS Clang (M6a) | macOS DuckDB (M6a) | macOS FTLC Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Q01** | **`33.57`** | `33.97` | `29.92` | `101.39` | **`3.02x`** | **`25.81`** | `26.72` | `18.32` | `73.65` | **`2.85x`** |
| **Q06** | **`4.03`** | `4.28` | `3.79` | `15.63` | **`3.88x`** | **`3.06`** | `3.30` | `2.34` | `12.19` | **`3.99x`** |
| **Q09** | **`93.60`** | `105.43` | `77.34` | `209.88` | **`2.24x`** | **`66.83`** | `69.15` | `57.57` | `105.84` | **`1.58x`** |
| **Q10** | **`26.22`** | **`32.05`** | `29.98` | `99.28` | **`3.79x`** | **`25.60`** | **`30.22`** | `18.82` | `63.15` | **`2.47x`** |
| **Q13** | **`66.11`** | `66.28` | `91.21` | `122.64` | **`1.86x`** | **`67.95`** | `68.42` | `50.53` | `108.30` | **`1.59x`** |
| **Q14** | **`4.85`** | `4.93` | `4.95` | `39.21` | **`8.09x`** | **`4.41`** | `4.66` | `3.55` | `26.05` | **`5.91x`** |
| **Q18** | **`27.35`** | `31.18` | `42.19` | `125.26` | **`4.58x`** | **`34.01`** | `35.49` | `26.76` | `94.38` | **`2.77x`** |
| **Q19** | **`7.09`** | `7.16` | `5.30` | `45.50` | **`6.42x`** | **`7.40`** | `7.59` | `3.32` | `43.74` | **`5.91x`** |

---

## Remaining Headroom (Tracked for Milestone 7 / `v0.6.0`)

1. **Performance Hunt #2:** Closing the remaining SF10 FTLC gap on `Q09` (`93.60 ms` Linux / `66.83 ms` macOS) and `Q21` (`82.67 ms` / `74.96 ms`) via adaptive stage-intermediate dictionary/bitpack re-encoding and segment-level sorted clustering.
2. **Stateful DML, Crash-Safe WAL, & Out-of-Core Execution:** Multi-segment `.warpdb` v4 tables (`INSERT`/`UPDATE`/`DELETE`/`ALTER`/`VACUUM`), atomic manifest + WAL crash recovery, Grace Hash Join / radix aggregation / external merge sort spilling under `SET memory_limit`, and cooperative query cancellation (`SIGINT` / `warpdb_cancel`).
