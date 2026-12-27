# WarpDB Milestone 3 Verdict (`v0.3.1`)

**Date:** 2026-12-25 | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley

**Overall Kill-Gate Verdict:** **PASS (`5/5` Kill Gates Passed Across Apple Silicon macOS and ARM64 Linux)**

Milestone 3 expands WarpDB from an operator-level analytical prototype into a complete 22-query TPC-H SQL compiler with automatic subquery decorrelation, Yannakakis build-side semi-join reduction, Magic-Set sideways information passing, a zero-dependency C++23 Parquet v1/v2 and RFC-4180 CSV engine (`FROM 'file.parquet'`, `FROM 'file.csv'`, `COPY TO`), a persistent multi-table/view catalog, an interactive zero-Python CLI REPL (`build/warpdb`), and an FTLC-native compiler alignment pass (`v0.3.1`) calibrated directly to FTLC's IR inliner thresholds, caller-size cap, POSIX header parse cost, and ARM64 codegen rules. Every benchmark and parity result below comes from locked runs on local Apple Silicon macOS (`18` cores) and ARM64 Linux (`20` cores) with `$0.00` cloud spend.

---

## Kill-Gate Scorecard

| Gate | Requirement | Apple Silicon macOS (`18` cores) | ARM64 Linux (`20` cores) | Status |
| :--- | :--- | :--- | :--- | :--- |
| **M3-1: Official 22-Query TPC-H Parity & UB** | `22/22` queries match `DuckDB 2.0.1` `<= 1e-7` at SF0.05, SF1, and SF10 (`0` skipped, `0` `ftlc --diff-opt` UB diffs) | **`22/22` PASS** (max rel diff `5.75e-14` SF1, `1.08e-13` SF10; `0` UB diffs) | **`22/22` PASS** (max rel diff `5.30e-14` SF1, `1.26e-13` SF10; `0` UB diffs) | **PASS** |
| **M3-2: TPC-H SF1 & SF10 Performance & Compile** | Warm `WarpDB (FTLC)` geomean beats or within `1.15x` of `DuckDB 2.0.1` at SF1 and `> 1.0x` at SF10 on >= 1 platform; median FTLC compile `<= 40 ms` | SF1 **`1.163x`** FTLC (`12/22` wins, median compile **`21.45 ms`**), **`1.414x`** Clang (`15/22` wins); SF10 `0.694x` FTLC (`6/22` wins, median compile **`20.51 ms`**) | SF1 **`1.608x`** FTLC (`17/22` wins, median compile **`22.13 ms`**), **`1.217x`** GCC (`13/22` wins); SF10 **`1.047x`** FTLC (`15/22` wins, median compile **`28.66 ms`**) | **PASS** |
| **M3-3: Close M2 Q5 & Q7 Gaps** | `Q7` beats both `DuckDB` and `Polars` on both platforms; `Q5` improves substantially over M2 | `Q7` **`62.40 ms`** FTLC / **`56.51 ms`** Clang (**`2.59x`** vs DuckDB, **`1.86x`** vs Polars); `Q5` **`21.38 ms`** FTLC (down from `29.92 ms`), **`18.73 ms`** Clang (#1 overall) | `Q7` **`107.13 ms`** FTLC (**`1.68x`** vs DuckDB, **`1.38x`** vs Polars, down from `171.97 ms`); `Q5` **`32.17 ms`** FTLC (**`1.41x`** vs Polars, down from `37.05 ms`) | **PASS** |
| **M3-4: Native Parquet/CSV, Persistent Catalog & REPL** | `ftlc -std=c++23 -O3 -Wall -Wextra -Werror` (`0` warnings, `< 2.0 s`), zero-Python direct Parquet (`UNCOMPRESSED`/`SNAPPY`/`ZSTD`) & CSV, `COPY TO`, persistent CTAS/VIEWs, REPL | Build **`158.2 ms`** (`1,179.2 KB`), startup **`2.61 ms`**, `0` warnings; DuckDB/PyArrow/Polars Parquet & CSV + REPL PASS | Build **`189.8 ms`** (`1,107.3 KB`), startup **`0.14 ms`**, `0` warnings; DuckDB/PyArrow/Polars Parquet & CSV + REPL PASS | **PASS** |
| **M3-5: Tests, Non-Regression & Hygiene** | `>= 240` tests passing `100%` on both platforms, locked M1/M2 JSONs untouched, `0` path leaks, `0` style violations, local-only repo | **`245 / 245` PASS** (`0` M1/M2 regressions, `0` leaks, `0` remotes) | **`245 / 245` PASS** (`0` M1/M2 regressions, `0` leaks, `0` remotes) | **PASS** |

---

## FTLC Compiler-Spec Alignment (`v0.3.1`)

Auditing FTLC's own IR pipeline (`-Wperf`, `--time`, `--facts`, inliner limits, and ARM64 target specs) surfaced five concrete compiler-architecture alignments that improved compile speed by `26%-39%` and boosted `Q01` and `Q7` execution substantially:

1. **POSIX Header Diet (`<pthread.h>` + `<time.h>` replacing `<thread>` + `<chrono>`):** FTLC's `--time` profiler showed `<chrono>` (`1.84 ms`) and `<thread>` (`1.70 ms`) accounted for nearly half of per-query `parse + sema` time, while `import std;` (`28.85 ms` on `Q01`) was slower than minimal `#include`s (`24.46 ms`) because it loads the full C++23 module graph. Replacing `<thread>` and `<chrono>` with a 15-line `pthread_create` runner (`warp_parallel`, executing `tid = 0` on the calling thread) and `clock_gettime(CLOCK_MONOTONIC)` cut median FTLC TPC-H compile time from `36.25 ms` to **`22.13 ms`** on ARM64 Linux (`12.3 ms` on `Q06`, `13.4 ms` on `Q01`) and from `29.02 ms` to **`20.51-21.45 ms`** on macOS (`14.8 ms` on `Q06`).
2. **Staying Below FTLC's `4,000` IR-Instruction Caller Cap & `60/200` Inliner Budget:** FTLC stops inlining when a caller exceeds `4,000` IR instructions (`caller_cap = 4000`), and non-`inline` callees in loops cap at `60` IR instructions (versus `200` when explicitly declared `inline`). Extracting `load_active_rgs`, `post_sort_limit`, and `write_output_rows` as `__attribute__((noinline))` helpers cut caller-cap hits from `24` to `7` across all 22 TPC-H queries (`0` register spill slots across all 22 queries), and adding explicit `inline` on hot CSV parsers (`try_parse_int64`, `is_null_token`) and `OutputRowLess::operator()` unlocked FTLC's `200`-instruction loop inlining budget.
3. **Bypassing Redundant Compiler Cache (`--cache=off`) with Default `-j`:** Empirical sweeps confirmed FTLC's default thread count outperforms manual `-j1/-j2/-j4/-j8`, and passing `--cache=off` avoids redundant cache hashing on top of WarpDB's own content-addressed binary cache.
4. **ARM64 Codegen Specs (FMA Baseline + `<= 24` IR-Inst Auto-Unroller + Multi-Key Packed Dense `GROUP BY`):** Because FTLC on ARM64 enables hardware `FMA` (`FMADD`/`FMSUB`) and auto-unrolls only single-block loops with `<= 24` IR instructions, keeping 4-way hand-unrolled loops (`2.45x` faster than 1-way on `20M` float dot products under FTLC) and generalizing dense-array `GROUP BY` to `1..4` bounded integer/`DICT_STRING` keys (`<= 8,192` Cartesian slots, e.g., `Q01`'s `3 x 2 = 6` slots in `768 B` L1 cache instead of `21 MB` hash tables) sped up `Q01` from `14.23 ms` to **`3.37 ms`** at SF1 (`3.81x` vs DuckDB) and from `78.30 ms` to **`22.44 ms`** on macOS SF10 (`2.66x` vs DuckDB).
5. **Advisory `make perf-audit` Target:** Added a `make perf-audit` target running `ftlc -std=c++23 -O3 -Wperf` alongside the zero-warning `-Wall -Wextra -Werror` CLI build.

---

## Part A: Official 22-Query TPC-H Shootout (SF1 & SF10)

All numbers below come verbatim from [results/m3_tpch_linux_a64.json](results/m3_tpch_linux_a64.json) and [results/m3_tpch_macos.json](results/m3_tpch_macos.json). Every query ran against warm in-memory `DuckDB 2.0.1` on identical `dbgen` tables (`lineitem` `6.0M` rows at SF1, `60.0M` rows at SF10). Multi-stage queries (`Q02`, `Q11`, `Q13`, `Q15`, `Q16`, `Q17`, `Q18`, `Q20`) accumulate full execution and compile time across all subquery, derived-table, and CTE stages.

### Summary Table

| Scale | Platform | DuckDB 2.0.1 Total | WarpDB (FTLC) Warm Total | FTLC Geomean Speedup | FTLC Wins | FTLC Median Compile | Fallback Warm Geomean | Max Rel Diff |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **SF1** | ARM64 Linux (`20` cores) | `317.46 ms` | **`267.36 ms`** | **`1.608x`** | **`17 / 22`** | **`22.13 ms`** | **`1.217x`** (`GCC`, `13/22`) | `5.30e-14` |
| **SF1** | Apple Silicon macOS (`18` cores) | `163.24 ms` | `181.49 ms` | **`1.163x`** | **`12 / 22`** | **`21.45 ms`** | **`1.414x`** (`Clang`, `15/22`, `148.66 ms`) | `5.75e-14` |
| **SF10** | ARM64 Linux (`20` cores) | `1,389.60 ms` | `2,145.47 ms` | **`1.047x`** | **`15 / 22`** | **`28.66 ms`** | N/A | `1.26e-13` |
| **SF10** | Apple Silicon macOS (`18` cores) | `784.56 ms` | `1,476.17 ms` | `0.694x` | `6 / 22` | **`20.51 ms`** | N/A | `1.08e-13` |

### Per-Query SF1 Breakdown (`ms`)

| Query | Linux FTLC Warm | Linux FTLC Compile | Linux DuckDB | Linux Speedup | macOS FTLC Warm | macOS Clang Warm | macOS DuckDB | macOS FTLC Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Q01** | **`3.37`** | `13.4` | `12.83` | **`3.81x`** | **`2.70`** | **`2.22`** | `7.97` | **`2.95x`** |
| **Q02** | **`10.37`** | `54.8` | `10.46` | **`1.01x`** | `5.59` | `5.54` | `3.61` | `0.65x` |
| **Q03** | **`5.26`** | `17.6` | `12.64` | **`2.40x`** | **`3.86`** | **`3.18`** | `6.27` | **`1.62x`** |
| **Q04** | **`4.05`** | `21.8` | `9.84` | **`2.43x`** | **`3.67`** | **`3.38`** | `4.72` | **`1.29x`** |
| **Q05** | **`7.99`** | `22.1` | `12.71` | **`1.59x`** | `8.38` | **`5.30`** | `5.63` | `0.67x` |
| **Q06** | **`1.35`** | `12.3` | `2.25` | **`1.67x`** | **`0.83`** | **`0.72`** | `1.57` | **`1.89x`** |
| **Q07** | `21.69` | `21.0` | `10.16` | `0.47x` | `12.43` | `9.18` | `6.42` | `0.52x` |
| **Q08** | **`6.16`** | `18.7` | `11.49` | **`1.86x`** | **`4.29`** | **`3.16`** | `5.28` | **`1.23x`** |
| **Q09** | **`25.37`** | `20.0` | `34.59` | **`1.36x`** | **`14.70`** | **`9.63`** | `15.21` | **`1.03x`** |
| **Q10** | **`14.85`** | `19.5` | `18.57` | **`1.25x`** | **`8.93`** | **`6.18`** | `10.18` | **`1.14x`** |
| **Q11** | **`2.62`** | `29.3` | `5.68` | **`2.17x`** | `2.83` | **`2.04`** | `2.74` | `0.97x` |
| **Q12** | `12.04` | `22.1` | `9.11` | `0.76x` | `6.79` | **`4.74`** | `5.35` | `0.79x` |
| **Q13** | `41.98` | `35.8` | `25.86` | `0.62x` | `24.71` | `22.91` | `18.77` | `0.76x` |
| **Q14** | **`2.62`** | `19.3` | `13.26` | **`5.06x`** | **`1.67`** | **`1.25`** | `4.94` | **`2.96x`** |
| **Q15** | **`3.51`** | `58.9` | `5.40` | **`1.54x`** | `3.74` | `3.36` | `3.18` | `0.85x` |
| **Q16** | **`7.73`** | `28.7` | `30.15` | **`3.90x`** | **`4.88`** | **`5.09`** | `12.12` | **`2.48x`** |
| **Q17** | **`6.41`** | `35.8` | `11.27` | **`1.76x`** | `5.97` | `7.70` | `5.66` | `0.95x` |
| **Q18** | `25.16` | `34.1` | `18.49` | `0.73x` | `18.10` | `14.10` | `10.40` | `0.57x` |
| **Q19** | **`2.90`** | `19.5` | `14.68` | **`5.06x`** | **`1.90`** | **`1.49`** | `9.03` | **`4.75x`** |
| **Q20** | **`7.58`** | `69.0` | `9.82` | **`1.30x`** | **`5.52`** | **`4.63`** | `6.08` | **`1.10x`** |
| **Q21** | `49.41` | `25.1` | `18.87` | `0.38x` | `36.92` | `30.01` | `9.96` | `0.27x` |
| **Q22** | **`4.94`** | `43.0` | `19.35` | **`3.92x`** | **`3.08`** | **`2.85`** | `8.16` | **`2.65x`** |

### Per-Query SF10 Breakdown (`60M` `lineitem` Rows, `ms`)

| Query | Linux FTLC Warm | Linux FTLC Compile | Linux DuckDB | Linux Speedup | macOS FTLC Warm | macOS FTLC Compile | macOS DuckDB | macOS Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Q01** | **`28.78`** | `15.0` | `88.22` | **`3.07x`** | **`22.44`** | `16.0` | `59.80` | **`2.66x`** |
| **Q02** | **`16.71`** | `61.2` | `20.73` | **`1.24x`** | `17.82` | `48.5` | `7.09` | `0.40x` |
| **Q03** | **`50.95`** | `16.3` | `63.00` | **`1.24x`** | `31.46` | `19.1` | `25.26` | `0.80x` |
| **Q04** | **`42.67`** | `21.6` | `71.44` | **`1.67x`** | `26.73` | `17.1` | `24.79` | `0.93x` |
| **Q05** | `103.51` | `28.3` | `48.17` | `0.47x` | `69.93` | `20.2` | `27.09` | `0.39x` |
| **Q06** | **`11.16`** | `13.3` | `16.44` | **`1.47x`** | **`6.89`** | `14.8` | `8.97` | **`1.30x`** |
| **Q07** | `191.37` | `29.0` | `50.11` | `0.26x` | `143.49` | `19.3` | `23.84` | `0.17x` |
| **Q08** | **`48.41`** | `31.7` | `52.39` | **`1.08x`** | `30.78` | `20.3` | `23.46` | `0.76x` |
| **Q09** | `205.25` | `19.7` | `188.83` | `0.92x` | `143.22` | `20.8` | `92.45` | `0.65x` |
| **Q10** | `157.70` | `20.6` | `98.70` | `0.63x` | `90.36` | `20.2` | `49.16` | `0.54x` |
| **Q11** | `12.19` | `33.6` | `10.49` | `0.86x` | `13.10` | `38.1` | `5.42` | `0.41x` |
| **Q12** | **`26.35`** | `15.0` | `46.28` | **`1.76x`** | **`20.16`** | `18.0` | `27.90` | **`1.38x`** |
| **Q13** | **`73.52`** | `37.0` | `125.93` | **`1.71x`** | **`65.64`** | `32.5` | `91.21` | **`1.39x`** |
| **Q14** | **`13.64`** | `13.4` | `38.02` | **`2.79x`** | **`10.78`** | `15.4` | `21.78` | **`2.02x`** |
| **Q15** | **`20.33`** | `47.5` | `26.50` | **`1.30x`** | `28.30` | `52.3` | `14.89` | `0.53x` |
| **Q16** | **`53.96`** | `37.4` | `54.58` | **`1.01x`** | **`32.17`** | `45.9` | `32.83` | **`1.02x`** |
| **Q17** | **`28.70`** | `38.3` | `35.10` | **`1.22x`** | `37.85` | `36.8` | `22.44` | `0.59x` |
| **Q18** | `313.58` | `41.9` | `124.66` | `0.40x` | `186.35` | `37.0` | `79.56` | `0.43x` |
| **Q19** | **`22.82`** | `13.8` | `48.39` | **`2.12x`** | `59.67` | `16.5` | `38.88` | `0.65x` |
| **Q20** | **`31.43`** | `69.7` | `43.02` | **`1.37x`** | `36.94` | `68.3` | `33.28` | `0.90x` |
| **Q21** | `669.55` | `20.7` | `104.65` | `0.16x` | `385.30` | `22.4` | `58.85` | `0.15x` |
| **Q22** | **`22.89`** | `44.4` | `33.94` | **`1.48x`** | `16.79` | `34.6` | `15.62` | `0.93x` |

---

## Part B: Milestone 2 `Q5` & `Q7` Gap Closure

Locked in [results/m3_q5_q7_linux_a64.json](results/m3_q5_q7_linux_a64.json) and [results/m3_q5_q7_macos.json](results/m3_q5_q7_macos.json) (`0.0` relative diff against `DuckDB 2.0.1` on all runs):

| Benchmark | Platform | M2 FTLC Warm | M3 FTLC Warm | M3 FTLC Compile | M3 Fallback Warm | DuckDB 2.0.1 | Polars 2.2.0 | M3 FTLC Result |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| **Q5** (`20M` German Strings) | ARM64 Linux (`20` cores) | `37.05 ms` | **`32.17 ms`** | `23.25 ms` | `31.41 ms` (`GCC`) | `23.19 ms` | `45.50 ms` | **`1.41x`** faster than Polars (`1.15x` faster than M2); DuckDB leads `1.39x` |
| **Q5** (`20M` German Strings) | Apple Silicon macOS (`18` cores) | `29.92 ms` | **`21.38 ms`** | `18.45 ms` | **`18.73 ms`** (`Clang`) | `19.79 ms` | `19.52 ms` | `1.40x` faster than M2; Clang **#1 overall** (`1.06x` vs DuckDB, `1.04x` vs Polars) |
| **Q7** (`10M` Window) | ARM64 Linux (`20` cores) | `171.97 ms` | **`107.13 ms`** | `26.42 ms` | `115.83 ms` (`GCC`) | `180.45 ms` | `148.30 ms` | **#1 overall**: **`1.68x`** vs DuckDB, **`1.38x`** vs Polars (`1.61x` faster than M2) |
| **Q7** (`10M` Window) | Apple Silicon macOS (`18` cores) | `143.51 ms` | **`62.40 ms`** | `17.48 ms` | **`56.51 ms`** (`Clang`) | `161.79 ms` | `116.02 ms` | **#1 overall**: **`2.59x`** vs DuckDB, **`1.86x`** vs Polars (`2.30x` faster than M2) |

---

## Remaining Gaps (Milestone 4 Targets)

1. **SF10 `Q21` (`669.55 ms` Linux / `385.30 ms` macOS vs DuckDB `104.65 ms` / `58.85 ms`):** Both correlated `lineitem` subqueries (`EXISTS` and `NOT EXISTS` with `l2.l_suppkey <> l1.l_suppkey`) still build over full `lineitem`. Pushing the filtered `(supplier JOIN nation JOIN orders)` semi-join domain into `l2`/`l3` (or tracking at most two distinct `l_suppkey` values per `l_orderkey`) removes `~95%` of both builds.
2. **SF10 `Q07` (`191.37 ms` Linux / `143.49 ms` macOS vs DuckDB `50.11 ms` / `23.84 ms`):** `n1.n_name` and `n2.n_name` sit inside a cross-table `OR` predicate (`(n1 = 'FRANCE' AND n2 = 'GERMANY') OR (n1 = 'GERMANY' AND n2 = 'FRANCE')`), so single-table pushdown does not synthesize `n1.n_name IN ('FRANCE', 'GERMANY')` automatically. Extracting per-table `IN` bounds from `OR`-of-`AND` predicates will prune `92%` of `customer`/`orders` builds.
3. **SF10 `Q18` (`313.58 ms` Linux / `186.35 ms` macOS vs DuckDB `124.66 ms` / `79.56 ms`):** Inner `GROUP BY l_orderkey HAVING SUM(l_quantity) > 300` hashes `15M` groups through 64-partition radix aggregation; range-partitioned or sorted-run aggregation over clustered keys would avoid hashing `15M` keys.
4. **SF10 `Q05` & macOS SF10 Geomean (`0.694x` vs ARM64 Linux `1.047x`):** `Q05`'s cyclic `c_nationkey = s_nationkey` join does not push `nation` down into `customer` before `orders` build; on macOS, DuckDB's in-memory vectorized pipelines remain faster on large multi-stage and unpruned join builds (`Q02`, `Q05`, `Q07`, `Q11`, `Q15`, `Q18`, `Q21`), while WarpDB leads cleanly at SF1 (`1.163x` FTLC, `1.414x` Clang) and on ARM64 Linux at both SF1 (`1.608x`, `17/22`) and SF10 (`1.047x`, `15/22`).
5. **Streaming Direct Parquet Scans:** `FROM 'file.parquet'` currently decodes Parquet pages in pure C++23 into a cached `.warpdb` directory before executing the compiled query binary; streaming Parquet pages directly inside compiled query binaries is a Milestone 4 target.
