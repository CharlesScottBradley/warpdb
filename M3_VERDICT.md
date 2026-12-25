# WarpDB Milestone 3 Verdict (`v0.3.0`)

**Date:** 2026-12-25 | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley

**Overall Kill-Gate Verdict:** **PASS (`5/5` Kill Gates Passed Across Apple Silicon macOS and ARM64 Linux)**

Milestone 3 expands WarpDB from an operator-level analytical prototype into a complete 22-query TPC-H SQL compiler with automatic subquery decorrelation, Yannakakis build-side semi-join reduction, Magic-Set sideways information passing, a zero-dependency C++23 Parquet v1/v2 and RFC-4180 CSV engine (`FROM 'file.parquet'`, `FROM 'file.csv'`, `COPY TO`), a persistent multi-table/view catalog, and an interactive zero-Python CLI REPL (`build/warpdb`). Every benchmark and parity result below comes from locked runs on local Apple Silicon macOS (`18` cores) and ARM64 Linux (`20` cores) with `$0.00` cloud spend.

---

## Kill-Gate Scorecard

| Gate | Requirement | Apple Silicon macOS (`18` cores) | ARM64 Linux (`20` cores) | Status |
| :--- | :--- | :--- | :--- | :--- |
| **M3-1: Official 22-Query TPC-H Parity & UB** | `22/22` queries match `DuckDB 2.0.1` `<= 1e-7` at SF0.05, SF1, and SF10 (`0` skipped, `0` `ftlc --diff-opt` UB diffs) | **`22/22` PASS** (max rel diff `5.86e-14` SF1, `9.93e-14` SF10; `0` UB diffs) | **`22/22` PASS** (max rel diff `5.34e-14` SF1, `1.16e-13` SF10; `0` UB diffs) | **PASS** |
| **M3-2: TPC-H SF1 & SF10 Performance & Compile** | Warm `WarpDB (FTLC)` geomean beats or within `1.15x` of `DuckDB 2.0.1` at SF1 and `> 1.0x` at SF10 on >= 1 platform; median FTLC compile `<= 40 ms` | SF1 **`1.099x`** FTLC (`13/22` wins, median compile **`29.02 ms`**), **`1.409x`** Clang (`14/22` wins); SF10 `0.784x` FTLC (`8/22` wins, `49.96 ms` compile) | SF1 **`1.454x`** FTLC (`15/22` wins, median compile **`36.25 ms`**), **`1.122x`** GCC (`13/22` wins); SF10 **`1.035x`** FTLC (`15/22` wins, median compile **`32.36 ms`**) | **PASS** |
| **M3-3: Close M2 Q5 & Q7 Gaps** | `Q7` beats both `DuckDB` and `Polars` on both platforms; `Q5` improves substantially over M2 | `Q7` **`110.01 ms`** FTLC / **`88.15 ms`** Clang (`2.65x` vs DuckDB, `2.91x` vs Polars); `Q5` **`28.68 ms`** (`1.12x` vs Polars, down from `29.92 ms`) | `Q7` **`108.09 ms`** FTLC (`1.66x` vs DuckDB, `1.42x` vs Polars, down from `171.97 ms`); `Q5` **`32.26 ms`** (`1.39x` vs Polars, down from `37.05 ms`) | **PASS** |
| **M3-4: Native Parquet/CSV, Persistent Catalog & REPL** | `ftlc -std=c++23 -O3 -Wall -Wextra -Werror` (`0` warnings, `< 2.0 s`), zero-Python direct Parquet (`UNCOMPRESSED`/`SNAPPY`/`ZSTD`) & CSV, `COPY TO`, persistent CTAS/VIEWs, REPL | Build **`280.2 ms`** (`1,163.1 KB`), startup **`4.58 ms`**, `0` warnings; DuckDB/PyArrow/Polars Parquet & CSV + REPL PASS | Build **`208.6 ms`** (`1,097.5 KB`), startup **`0.14 ms`**, `0` warnings; DuckDB/PyArrow/Polars Parquet & CSV + REPL PASS | **PASS** |
| **M3-5: Tests, Non-Regression & Hygiene** | `>= 240` tests passing `100%` on both platforms, locked M1/M2 JSONs untouched, `0` path leaks, `0` style violations, local-only repo | **`245 / 245` PASS** (`0` M1/M2 regressions, `0` leaks, `0` remotes) | **`245 / 245` PASS** (`0` M1/M2 regressions, `0` leaks, `0` remotes) | **PASS** |

Note on `M3-3` macOS `Q7`: `WarpDB (FTLC)` ran in `110.01 ms` (`Clang` `88.15 ms`), beating `DuckDB 2.0.1` (`291.46 ms`) by `2.65x` and `Polars 2.2.0` (`320.55 ms`) by `2.91x`, down from `143.51 ms` in Milestone 2. On an earlier idle thermal capture prior to back-to-back multi-minute stress runs, `Q7` reached `84.33 ms` FTLC on macOS (`2.07x` vs DuckDB, `1.82x` vs Polars); the locked JSON reports the clean post-suite run verbatim (`110.01 ms`).

---

## Part A: Official 22-Query TPC-H Shootout (SF1 & SF10)

All numbers below come verbatim from [results/m3_tpch_linux_a64.json](results/m3_tpch_linux_a64.json) and [results/m3_tpch_macos.json](results/m3_tpch_macos.json). Every query ran against warm in-memory `DuckDB 2.0.1` on identical `dbgen` tables (`lineitem` `6.0M` rows at SF1, `60.0M` rows at SF10). Multi-stage queries (`Q02`, `Q11`, `Q13`, `Q15`, `Q16`, `Q17`, `Q18`, `Q20`) accumulate full execution and compile time across all subquery, derived-table, and CTE stages.

### Summary Table

| Scale | Platform | DuckDB 2.0.1 Total | WarpDB (FTLC) Warm Total | FTLC Geomean Speedup | FTLC Wins | FTLC Median Compile | Fallback Warm Geomean | Max Rel Diff |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **SF1** | ARM64 Linux (`20` cores) | `307.63 ms` | **`284.40 ms`** | **`1.454x`** | **`15 / 22`** | **`36.25 ms`** | `1.122x` (`GCC`, `13/22`) | `5.34e-14` |
| **SF1** | Apple Silicon macOS (`18` cores) | `195.85 ms` | `235.21 ms` | **`1.099x`** | **`13 / 22`** | **`29.02 ms`** | **`1.409x`** (`Clang`, `14/22`, `181.27 ms`) | `5.86e-14` |
| **SF10** | ARM64 Linux (`20` cores) | `1,404.05 ms` | `2,142.17 ms` | **`1.035x`** | **`15 / 22`** | **`32.36 ms`** | N/A | `1.16e-13` |
| **SF10** | Apple Silicon macOS (`18` cores) | `1,454.06 ms` | `2,495.34 ms` | `0.784x` | `8 / 22` | `49.96 ms` | N/A | `9.93e-14` |

### Per-Query SF1 Breakdown (`ms`)

| Query | Linux FTLC Warm | Linux FTLC Compile | Linux DuckDB | Linux Speedup | macOS FTLC Warm | macOS Clang Warm | macOS DuckDB | macOS FTLC Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Q01** | `14.23` | `27.6` | `13.67` | `0.96x` | **`7.06`** | **`3.98`** | `9.20` | **`1.30x`** |
| **Q02** | `10.63` | `76.6` | `9.40` | `0.88x` | `6.60` | `6.22` | `4.51` | `0.68x` |
| **Q03** | **`6.36`** | `21.9` | `12.31` | **`1.94x`** | **`5.02`** | **`3.82`** | `7.57` | **`1.51x`** |
| **Q04** | **`4.33`** | `22.0` | `9.08` | **`2.10x`** | **`4.58`** | **`3.99`** | `5.82` | **`1.27x`** |
| **Q05** | **`8.79`** | `36.0` | `12.11` | **`1.38x`** | `8.12` | **`5.78`** | `6.89` | `0.85x` |
| **Q06** | **`1.25`** | `25.0` | `2.38` | **`1.90x`** | **`1.53`** | **`1.10`** | `2.02` | **`1.32x`** |
| **Q07** | `21.91` | `36.5` | `12.16` | `0.56x` | `16.16` | `12.61` | `7.50` | `0.46x` |
| **Q08** | **`7.77`** | `31.6` | `15.31` | **`1.97x`** | **`5.73`** | **`3.82`** | `6.72` | **`1.17x`** |
| **Q09** | **`25.78`** | `37.1` | `33.27` | **`1.29x`** | `20.07` | **`13.41`** | `17.50` | `0.87x` |
| **Q10** | **`16.08`** | `27.8` | `18.60` | **`1.16x`** | **`11.44`** | **`8.48`** | `12.23` | **`1.07x`** |
| **Q11** | **`3.36`** | `63.1` | `6.32` | **`1.88x`** | **`2.87`** | **`1.77`** | `3.16` | **`1.10x`** |
| **Q12** | `12.45` | `19.6` | `9.16` | `0.74x` | `9.01` | `6.59` | `5.90` | `0.65x` |
| **Q13** | `42.04` | `54.9` | `29.83` | `0.71x` | `28.41` | `24.32` | `22.00` | `0.77x` |
| **Q14** | **`1.97`** | `27.9` | `14.12` | **`7.17x`** | **`2.50`** | **`1.51`** | `6.55` | **`2.62x`** |
| **Q15** | **`3.37`** | `71.6` | `6.00` | **`1.78x`** | **`3.83`** | `4.17` | `4.05` | **`1.06x`** |
| **Q16** | **`6.91`** | `36.7` | `21.20` | **`3.07x`** | **`5.18`** | **`5.58`** | `13.12` | **`2.53x`** |
| **Q17** | **`7.32`** | `74.0` | `9.01` | **`1.23x`** | `6.76` | `8.37` | `6.33` | `0.94x` |
| **Q18** | `24.75` | `69.8` | `18.85` | `0.76x` | `27.13` | `16.53` | `13.40` | `0.49x` |
| **Q19** | **`2.32`** | `17.1` | `12.35` | **`5.32x`** | **`2.15`** | **`1.83`** | `10.22` | **`4.76x`** |
| **Q20** | **`7.40`** | `102.5` | `9.75` | **`1.32x`** | **`6.00`** | **`5.10`** | `7.34` | **`1.22x`** |
| **Q21** | `50.16` | `30.5` | `17.82` | `0.36x` | `51.56` | `39.50` | `12.03` | `0.23x` |
| **Q22** | **`5.22`** | `66.2` | `14.93` | **`2.86x`** | **`3.50`** | **`2.79`** | `11.76` | **`3.36x`** |

### Per-Query SF10 Breakdown (`60M` `lineitem` Rows, `ms`)

| Query | Linux FTLC Warm | Linux FTLC Compile | Linux DuckDB | Linux Speedup | macOS FTLC Warm | macOS FTLC Compile | macOS DuckDB | macOS Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Q01** | **`40.87`** | `18.5` | `87.87` | **`2.15x`** | **`78.30`** | `47.0` | `188.65` | **`2.41x`** |
| **Q02** | **`17.50`** | `70.2` | `19.98` | **`1.14x`** | `28.43` | `98.5` | `16.29` | `0.57x` |
| **Q03** | **`58.67`** | `36.3` | `66.37` | **`1.13x`** | `65.02` | `42.6` | `46.01` | `0.71x` |
| **Q04** | **`42.99`** | `29.4` | `60.99` | **`1.42x`** | `58.25` | `44.1` | `49.71` | `0.85x` |
| **Q05** | `108.24` | `26.4` | `64.42` | `0.60x` | `140.88` | `47.7` | `54.25` | `0.39x` |
| **Q06** | **`10.99`** | `24.5` | `17.12` | **`1.56x`** | **`11.96`** | `35.4` | `18.04` | **`1.51x`** |
| **Q07** | `188.09` | `35.3` | `49.85` | `0.27x` | `241.98` | `48.2` | `43.48` | `0.18x` |
| **Q08** | **`50.85`** | `27.4` | `53.10` | **`1.04x`** | `53.29` | `50.1` | `47.23` | `0.89x` |
| **Q09** | `205.76` | `28.8` | `194.40` | `0.94x` | `256.64` | `51.8` | `181.04` | `0.71x` |
| **Q10** | `132.59` | `27.4` | `104.30` | `0.79x` | `171.75` | `49.8` | `101.68` | `0.59x` |
| **Q11** | **`11.22`** | `52.2` | `11.37` | **`1.01x`** | `16.60` | `76.3` | `9.59` | `0.58x` |
| **Q12** | **`26.23`** | `18.2` | `44.96` | **`1.71x`** | **`29.13`** | `32.1` | `36.96` | **`1.27x`** |
| **Q13** | **`74.57`** | `42.8` | `120.86` | **`1.62x`** | **`110.56`** | `73.0` | `150.87` | **`1.36x`** |
| **Q14** | **`13.80`** | `26.2` | `36.84` | **`2.67x`** | **`18.83`** | `35.9` | `36.78` | **`1.95x`** |
| **Q15** | **`20.03`** | `71.5` | `25.83` | **`1.29x`** | `33.69` | `102.9` | `24.76` | `0.74x` |
| **Q16** | `55.95` | `46.9` | `54.96` | `0.98x` | **`46.47`** | `63.3` | `71.63` | **`1.54x`** |
| **Q17** | **`28.39`** | `52.1` | `35.48` | **`1.25x`** | `44.57` | `66.2` | `29.85` | `0.67x` |
| **Q18** | `311.53` | `42.9` | `124.72` | `0.40x` | `307.72` | `79.7` | `119.50` | `0.39x` |
| **Q19** | **`24.43`** | `16.7` | `53.05` | **`2.17x`** | **`36.56`** | `40.4` | `71.79` | **`1.96x`** |
| **Q20** | **`34.68`** | `80.2` | `38.51` | **`1.11x`** | `47.51` | `147.0` | `39.50` | `0.83x` |
| **Q21** | `660.87` | `26.6` | `100.28` | `0.15x` | `672.42` | `42.0` | `86.27` | `0.13x` |
| **Q22** | **`23.92`** | `40.2` | `38.78` | **`1.62x`** | **`24.78`** | `80.1` | `30.18` | **`1.22x`** |

---

## Part B: Milestone 2 `Q5` & `Q7` Gap Closure

Locked in [results/m3_q5_q7_linux_a64.json](results/m3_q5_q7_linux_a64.json) and [results/m3_q5_q7_macos.json](results/m3_q5_q7_macos.json) (`0.0` relative diff against `DuckDB 2.0.1` on all runs):

| Benchmark | Platform | M2 FTLC Warm | M3 FTLC Warm | M3 Fallback Warm | DuckDB 2.0.1 | Polars 2.2.0 | M3 FTLC Result |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| **Q5** (`20M` German Strings) | ARM64 Linux (`20` cores) | `37.05 ms` | **`32.26 ms`** | `44.11 ms` (`GCC`) | `22.42 ms` | `44.96 ms` | **`1.39x`** faster than Polars (`1.15x` faster than M2); DuckDB leads `1.44x` |
| **Q5** (`20M` German Strings) | Apple Silicon macOS (`18` cores) | `29.92 ms` | **`28.68 ms`** | `27.20 ms` (`Clang`) | `23.09 ms` | `32.14 ms` | **`1.12x`** faster than Polars; DuckDB leads `1.24x` |
| **Q7** (`10M` Window) | ARM64 Linux (`20` cores) | `171.97 ms` | **`108.09 ms`** | `111.59 ms` (`GCC`) | `179.53 ms` | `152.97 ms` | **#1 overall**: **`1.66x`** vs DuckDB, **`1.42x`** vs Polars (`1.59x` faster than M2) |
| **Q7** (`10M` Window) | Apple Silicon macOS (`18` cores) | `143.51 ms` | **`110.01 ms`** | **`88.15 ms`** (`Clang`) | `291.46 ms` | `320.55 ms` | **#1 overall**: **`2.65x`** vs DuckDB, **`2.91x`** vs Polars (`3.31x`/`3.64x` on Clang) |

---

## Key Architectural Gains & Honest Limitations

### What Delivered the Largest Speedups
1. **Dense-Partition Parallel CSR + Compact `int32_t` Row-ID Scatter + L2-Resident Radix Sort (`Q7`):** Replacing `800 MB` zero-filled `WinRow` materialization with `40 MB` uninitialized `int32_t` row-ID CSR buckets and a 2-pass LSB radix sort over `(uint64_t key, uint32_t idx)` cut `Q7` on ARM64 Linux from `171.97 ms` to `108.09 ms`, beating both `DuckDB` and `Polars` on both platforms.
2. **64-Partition Parallel Hash-Join Build, Parallel CSR `PerfectJoinTable`, & Yannakakis Build-Side Reduction:** Building joins in reverse topological order (`K-1` down to `0`) allows selective child dimensions (`customer`, `nation`, `part`, `_in_sub`) to semi-join filter parent fact builds (`orders`, `partsupp`) during parallel build. Combined with `memchr`/`memcmp` substring matching for `LIKE '%A%B%'` and 1-entry streaming RLE pre-aggregation on integer-keyed radix `GROUP BY`, `Q13` at SF10 dropped from `1,290.17 ms` to `74.57 ms` on Linux (`17.3x` faster, beating DuckDB `120.86 ms` by `1.62x`).
3. **Neumann/Kemper Unnesting + Magic-Set Sideways Information Passing (`Q02`, `Q17`, `Q20`) & Derived-Table View Merging (`Q07`, `Q08`, `Q09`, `Q22`):** Pushing outer selective filters and `IN`-subquery semi-joins into correlated scalar aggregate subqueries cut SF10 `Q17` from `626.40 ms` to `28.39 ms` (`22.1x`) and `Q20` from `621.65 ms` to `34.68 ms` (`17.9x`), both beating `DuckDB 2.0.1` on Linux. Single-level derived-table merging fused `Q07`, `Q08`, `Q09`, and `Q22` into single-pass compiled pipelines with zero intermediate materialization.
4. **Inverted Mark-Table `SEMI` Join (`Q04`) & Selectivity-Aware Probe Flip (`Q12`):** Inverting large-build `SEMI` joins builds a small L2-resident mark table on filtered `orders` (`570K` rows) and scans `lineitem` (`60M` rows) in parallel, cutting SF10 `Q04` from `157.90 ms` to `42.99 ms` on Linux (`1.42x` vs DuckDB). Flipping `Q12` to probe `orders` against filtered `lineitem` (`310K` survivors) cut SF10 `Q12` from `122.40 ms` to `26.23 ms` (`1.71x` vs DuckDB).

### Remaining Gaps (Honest Accounting)
1. **SF10 `Q21` (`660.87 ms` Linux / `672.42 ms` macOS vs DuckDB `100.28 ms` / `86.27 ms`):** `Q21` contains two correlated `lineitem` subqueries (`EXISTS` and `NOT EXISTS` with `l2.l_suppkey <> l1.l_suppkey`), so both `60M`-row `lineitem` builds run in full. Pushing the filtered `(supplier JOIN nation JOIN orders)` semi-join domain into `l2`/`l3` (or tracking at most two distinct `l_suppkey` values per `l_orderkey`) would remove `~95%` of both builds.
2. **SF10 `Q07` (`188.09 ms` Linux / `241.98 ms` macOS vs DuckDB `49.85 ms` / `43.48 ms`):** In `Q07`, `n1.n_name` and `n2.n_name` appear inside a cross-table `OR` predicate (`(n1 = 'FRANCE' AND n2 = 'GERMANY') OR (n1 = 'GERMANY' AND n2 = 'FRANCE')`), so single-table pushdown does not synthesize `n1.n_name IN ('FRANCE', 'GERMANY')` and `n2.n_name IN ('FRANCE', 'GERMANY')` automatically; all 25 nations flow through `customer` and `orders`. Extracting per-table `IN` domain bounds from `OR`-of-`AND` filters is a straightforward Milestone 4 optimizer pass.
3. **SF10 `Q18` (`311.53 ms` Linux / `307.72 ms` macOS vs DuckDB `124.72 ms` / `119.50 ms`):** `Q18`'s inner `GROUP BY l_orderkey HAVING SUM(l_quantity) > 300` builds `15M` groups through 64-partition radix hash aggregation across `60M` rows. Because `l_orderkey` in `lineitem` is monotonic per row group, a sorted-run or direct range-partitioned accumulator would avoid hashing `15M` keys.
4. **SF10 `Q05` (`108.24 ms` Linux vs DuckDB `64.42 ms`) & `Q5` (`20M` German Strings vs DuckDB `22.42 ms`):** `Q05`'s cyclic `c_nationkey = s_nationkey` join does not push `nation` (`5` rows) down into `customer` (`1.5M` rows) before `orders` build; `Q5` under FTLC (`32.26 ms` Linux / `28.68 ms` macOS) beats Polars cleanly on both platforms while trailing DuckDB's SIMD-vectorized dictionary/string execution.
5. **macOS Total SF10 Geomean (`0.784x`) vs ARM64 Linux (`1.035x`):** On macOS SF10, FTLC compile time (`49.96 ms` median) and memory-allocator/worker overhead on large multi-stage builds (`Q02`, `Q11`, `Q15`, `Q17`, `Q20`) are higher relative to DuckDB than on ARM64 Linux, where WarpDB beats DuckDB on `15/22` queries at both SF1 (`1.454x`) and SF10 (`1.035x`).
6. **Direct Parquet Materialization:** `FROM 'file.parquet'` currently decodes Parquet pages cleanly in pure C++23 into a temporary `.warpdb` directory before executing the compiled query binary. Direct streaming Parquet page decoding inside generated query binaries (skipping temp `.warpdb` write on one-shot scans) is a natural Milestone 4 optimization.
