# WarpDB Milestone 4 + Milestone 5 Verdict (`v0.4.0`)

**Date:** 2026-12-26 | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley

**Overall Kill-Gate Verdict:** **PASS (`5/5` Kill Gates Passed Across Apple Silicon macOS and ARM64 Linux)**

Milestone 4 and Milestone 5 complete Track A of WarpDB: single-binary multi-stage in-RAM query fusion, algebraic optimizer upgrades (OR-disjunction single-table pushdown, equivalence-class transitive closure with full dimension-to-fact Yannakakis cascading, certified sorted streaming aggregation, functional-dependency group-key pruning, Pigeonhole Identity-Indexed Joins, and probe-first fused witness `SEMI`/`ANTI` execution), FTLC-native `PRFM` software prefetch pipelining with 32-bit compact payloads, and `.warpdb` v3 direct-on-compressed storage with late materialization. Every benchmark, storage measurement, and parity check below comes from locked runs on local Apple Silicon macOS (`18` cores) and ARM64 Linux (`20` cores) at `$0.00` cloud spend.

---

## Kill-Gate Scorecard

| Gate | Requirement | Apple Silicon macOS (`18` cores) | ARM64 Linux (`20` cores) | Status |
| :--- | :--- | :--- | :--- | :--- |
| **G1: `.warpdb` v3 Compression & Compat** | SF10 v3 size `<= 4.5 GB` (`>= 2.5x` vs `11.4 GB` v2), `0` precision loss, `100%` v2 backward compat | SF10 **`3,758.67 MB`** (`3.67 GiB`, **`3.04x`** vs v2, `1.394x` DuckDB); SF1 **`362.29 MB`** (**`3.049x`**); max rel diff `1.07e-13`; v2 compat PASS | SF10 **`3,758.67 MB`** (`3.67 GiB`, **`3.04x`** vs v2, `1.394x` DuckDB); SF1 **`362.29 MB`** (**`3.049x`**); max rel diff `9.41e-14`; v2 compat PASS | **PASS** |
| **G2: Single-Binary Multi-Stage Fusion** | `22/22` TPC-H queries compile as `1` fused binary (`num_compiles == 1`, `temp_dirs_used == 0`); `Q15` SF10 Linux wall/exec `< 1.15x`; `Q11` SF1 macOS wall `< 10 ms` | **`22/22`** fused (`compiles=1, temps=0`); `Q11` SF1 wall **`1.17 ms`** (down from `124.61 ms`, **`106.5x`** wall speedup) | **`22/22`** fused (`compiles=1, temps=0`); `Q15` SF10 wall **`21.65 ms`** vs exec `20.32 ms` (ratio **`1.065x`**, down from `119.31 ms`) | **PASS** |
| **G3: ARM64 Linux TPC-H under FTLC** | `22/22` parity (`<= 1e-6`), SF1 geomean `>= 2.2x`, SF10 geomean `>= 2.0x`, win total time & `>= 18/22` both scales; `Q05 < 45 ms`, `Q07 < 55 ms`, `Q18 < 95 ms`, `Q21 < 90 ms` | N/A (evaluated under G4) | SF1 **`2.907x`** (**`20/22`**, `169.43 ms` vs `310.87 ms`); SF10 **`2.407x`** (**`22/22` clean sweep**, `699.66 ms` vs `1,386.94 ms`); `Q05=22.35 ms`, `Q07=20.54 ms`, `Q18=25.06 ms`, `Q21=81.69 ms` | **PASS** |
| **G4: Apple Silicon macOS TPC-H under FTLC** | `22/22` parity (`<= 1e-6`), SF1 geomean `>= 1.8x`, SF10 geomean `>= 1.5x` | SF1 **`1.938x`** FTLC (**`21/22`**, `126.18 ms` vs `170.18 ms`; Clang **`2.377x`**, `21/22`); SF10 **`1.582x`** FTLC (**`17/22`**, `570.54 ms` vs `772.93 ms`; Clang **`1.939x`**, `20/22`, `480.22 ms`) | N/A (evaluated under G3) | **PASS** |
| **G5: Build, Tests, UB & Hygiene** | `ftlc -std=c++23 -O3 -Wall -Wextra -Werror` `0` warnings (`< 2.0 s`), `>= 290` tests PASS both platforms, `0` `--diff-opt` diffs, `0` leaks, `0` style violations, `0` git remotes | Build **`201.2 ms`** (`1,582.9 KB`, `0` warnings); **`291 / 291`** PASS (`0` regressions); `0` UB diffs; `0` spill slots across `22/22` queries; `0` leaks; `0` remotes | Build **`244.7 ms`** (`1,489.3 KB`, `0` warnings); **`291 / 291`** PASS (`0` regressions); `0` UB diffs; `0` leaks; `0` remotes | **PASS** |

---

## Track A Architectural Changes (`v0.3.1` to `v0.4.0`)

1. **Single-Binary Multi-Stage In-RAM Fusion (`cpp/include/warpdb/ir.hpp`, `cpp/src/{planner,codegen,runtime}.cpp`):**
   - `MultiStagePlan` compiles CTEs (`WITH`), non-merged derived tables, scalar subqueries (`WHERE` and `HAVING`), correlated scalar aggregate stages, and `IN`/`NOT IN` subquery stages into a single C++23 translation unit and a single binary.
   - Each stage runs inside a `static __attribute__((noinline))` function returning a contiguous in-RAM `StageTable` (or scalar value) passed directly by pointer into downstream probe and build stages, staying below FTLC's `4,000` IR-instruction `caller_cap` (`0` register spill slots across all 22 queries).
   - Common CTE subexpressions (`Q11`, `Q15`) execute once and reuse their in-RAM result. Because `temp_dirs_used == 0`, persistent `--serve` workers stay enabled across all 22 TPC-H queries and standalone `warpdb compile` exports multi-stage pipelines cleanly.
2. **Algebraic Optimizer & Join Execution Upgrades (`cpp/src/{planner,codegen,storage}.cpp`):**
   - **OR-Disjunction Single-Table Pushdown:** Projects per-table disjunctions across `OR`-of-`AND` branches, deriving `n1.n_name IN ('FRANCE', 'GERMANY')` and `n2.n_name IN ('FRANCE', 'GERMANY')` automatically in `Q07` (cutting SF10 Linux `Q07` from `191.37 ms` to `20.54 ms`, `9.32x`).
   - **Equivalence-Class Transitive Closure, Cyclic PK Split, & Cascading Yannakakis Semi-Join Reduction:** Union-find equality closure propagates cyclic edges (`c_nationkey = n_nationkey` in `Q05`, `o_orderkey IN _in_sub` in `Q18`), splits multi-key cyclic joins around unique primary keys, and cascades `build_semi_checks` bottom-up through small dimensions (`region -> nation -> supplier & customer -> orders`), cutting SF10 Linux `Q05` from `103.51 ms` to `22.35 ms` (`4.63x`) and `Q08` from `48.41 ms` to `18.14 ms` (`2.67x`).
   - **Certified Sorted Streaming `GROUP BY` & Functional-Dependency Key Pruning:** `is_sorted` metadata drives zero-hash-table per-morsel register-streaming aggregation with inline `HAVING` (`Q18` Stage 0, `Q02` Stage 0, `Q03`, `Q13`), while `is_unique` metadata prunes functionally dependent non-key `GROUP BY` columns (`Q03`, `Q10`, `Q18`), cutting SF10 Linux `Q18` from `313.58 ms` to `25.06 ms` (`12.51x`) and `Q10` from `157.70 ms` to `26.22 ms` (`6.01x`).
   - **Pigeonhole Identity-Indexed Join & Zero-Atomic Bitset Builds:** Whenever a non-null integer primary key satisfies `is_sorted && is_unique && (max - min + 1 == num_rows)`, `key[r] == min + r` holds identically. Unfiltered tables (`Q14` `part`, `Q10`/`Q18` `customer`, `Q08`/`Q09` `supplier`) require `0 ms` build time and `0` bytes; filtered tables store only a 1-bit-per-row bitset (`32x` smaller than `row_id[]`) built in parallel over 64-row word slices with zero atomics (`Q14` SF10 macOS dropped from `20.01 ms` to `4.19 ms`, `4.78x`). Small `BitsetOnlyPJ` tables (`Q22`) use L2-resident thread-local bitsets merged in parallel without atomics.
   - **Probe-First Fused Witness `SEMI`/`ANTI` Join with Sorted Run-Length Coalescing:** Executes selective inner joins first into a compact candidate set, scans count-inners and grouped `SEMI`/`ANTI` tables once with sorted-key run-length deduplication (`16` distinct keys per `WARP_PREFETCH` batch), skips orders killed by `count_inner == 0`, and tracks exact `(min_v, max_v)` witnesses in registers with one atomic flush per surviving key (cutting SF10 Linux `Q21` from `669.55 ms` to `81.69 ms`, `8.20x`, and macOS `Q21` from `385.30 ms` to `68.08 ms`, `5.66x`).
3. **FTLC-Native `PRFM` Prefetch Pipelining & Compact 32-Bit Payloads (`cpp/src/codegen.cpp`):**
   - Portable `WARP_PREFETCH(ptr)` emits `__builtin_ftl_vprefetch((ptr), 3)` under FTLC and `__builtin_prefetch((ptr), 0, 3)` under Clang/GCC.
   - Generalized 16-row 3-stage software-pipelined `WARP_PREFETCH` batch probing passes through leading unique `PerfectJoinTable` joins and pipelines Bloom prefetch, bucket prefetch, and probe for downstream 64-partition hash joins (`Q03`, `Q05`, `Q07`, `Q08`, `Q09`, `Q10`, `Q12`, `Q18`), plus `prev_k` run-length dedup and 2-stage prefetch on inverted `SEMI` (`Q04`).
   - Compact 32-bit `int32_t` row IDs across join tables, witness rows, and window buffers halve DRAM footprint for multi-million-row intermediates.
4. **`.warpdb` v3 Direct-on-Compressed Storage & Late Materialization (`cpp/include/warpdb/{lz4_mini,storage}.hpp`, `cpp/src/{storage,codegen}.cpp`, `src/warpdb/storage.py`):**
   - Lossless per-column physical codecs: `CONSTANT`, `DICT_U8`/`DICT_U16`, `FOR_U8`/`FOR_U16`/`FOR_U32`, exact integer-scaled `SCALED_U8`/`SCALED_I16`/`SCALED_I32` (reconstructed via exact IEEE-754 power-of-10 division `double(raw) / 10^s`), and parallel pure-C++23 `STR_LZ4` blocks (`65,536`-row RGs with compact `uint8_t` lengths and 15-bit LZ4 hash tables), while preserving `100%` backward compatibility with `.warpdb` v1/v2 `RAW` tables.
   - Constant-folded direct-on-compressed comparisons run directly in `uint8_t`/`uint16_t`/`uint32_t`/`int32_t` registers (`Q06` SF10 Linux `11.16 -> 4.90 ms`, `2.28x`), streaming RG-local `STR_LZ4` decode avoids whole-table materialization on filter-only string columns (`Q09`, `Q13`, `Q19`), and sorted-index lazy Top-K `STR_LZ4` decode decodes output strings only for surviving `LIMIT` rows (`Q02`, `Q10`).

---

## Part A: `.warpdb` v3 Storage Compression Audit

All sizes measured on identical DuckDB `tpch` `dbgen` tables at SF1 and SF10 (`results/m4_m5_tpch_{linux_a64,macos}.json`).

| Scale | `.warpdb` v2 (Uncompressed) | `.warpdb` v3 (Compressed) | v2 -> v3 Ratio | `DuckDB 2.0.1` File | v3 / DuckDB | SF10 v3 Encoding Mix (`61` cols) |
| :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| **SF1** | `1,104.54 MB` | **`362.29 MB`** | **`3.049x`** | `267.26 MB` | `1.356x` | `DICT_U8: 15`, `FOR_U16: 8`, `STR_LZ4: 8`, `FOR_U8: 7`, `FOR_U32: 7`, `SCALED_I32: 6`, `RAW: 5`, `SCALED_U8: 3`, `DICT_U16: 1`, `CONSTANT: 1` |
| **SF10** | `11,426.98 MB` | **`3,758.67 MB`** | **`3.040x`** | `2,695.76 MB` | `1.394x` | `DICT_U8: 15`, `STR_LZ4: 13`, `FOR_U32: 10`, `FOR_U8: 7`, `SCALED_I32: 6`, `FOR_U16: 5`, `SCALED_U8: 3`, `CONSTANT: 1`, `RAW: 1` |

SF10 per-table `.warpdb` v3 breakdown: `lineitem` `2,474.19 MB`, `orders` `584.21 MB`, `partsupp` `473.23 MB`, `customer` `115.32 MB`, `part` `104.48 MB`, `supplier` `7.24 MB`, `nation` `< 0.01 MB`, `region` `< 0.01 MB`.

---

## Part B: Official 22-Query TPC-H Shootout (SF1 & SF10)

All numbers below come verbatim from [results/m4_m5_tpch_linux_a64.json](results/m4_m5_tpch_linux_a64.json) and [results/m4_m5_tpch_macos.json](results/m4_m5_tpch_macos.json), compared against warm in-memory `DuckDB 2.0.1` (`3` timed repeats after warmup). All `22/22` queries on both scales and both platforms report `num_compiles = 1` and `temp_dirs_used = 0`.

### Summary Progression (`M3 v0.3.1` to `M4+M5 v0.4.0`)

| Scale | Platform | DuckDB 2.0.1 Total | M3 FTLC Warm Total | v0.4.0 FTLC Warm Total | v0.4.0 FTLC Wall Total | M3 -> v0.4.0 Geomean | FTLC Wins | FTLC Median Compile | Fallback Warm Total & Geomean | Max Rel Diff |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **SF1** | ARM64 Linux (`20` cores) | `310.87 ms` | `267.36 ms` | **`169.43 ms`** | **`217.02 ms`** | `1.608x` -> **`2.907x`** | **`20 / 22`** | **`21.29 ms`** | `GCC`: **`208.21 ms`** (**`2.375x`**, `18/22`) | `5.30e-14` |
| **SF1** | Apple Silicon macOS (`18` cores) | `170.18 ms` | `181.49 ms` | **`126.18 ms`** | **`149.44 ms`** | `1.163x` -> **`1.938x`** | **`21 / 22`** | **`19.95 ms`** | `Clang`: **`118.36 ms`** (**`2.377x`**, `21/22`) | `5.77e-14` |
| **SF10** | ARM64 Linux (`20` cores) | `1,386.94 ms` | `2,145.47 ms` | **`699.66 ms`** | **`805.31 ms`** | `1.047x` -> **`2.407x`** | **`22 / 22`** | **`26.63 ms`** | `GCC`: **`744.41 ms`** (**`2.450x`**, `21/22`) | `9.41e-14` |
| **SF10** | Apple Silicon macOS (`18` cores) | `772.93 ms` | `1,476.17 ms` | **`570.54 ms`** | **`643.12 ms`** | `0.694x` -> **`1.582x`** | **`17 / 22`** | **`19.44 ms`** | `Clang`: **`480.22 ms`** (**`1.939x`**, `20/22`) | `1.07e-13` |

### Per-Query SF1 Breakdown (`ms`)

| Query | Stages | Linux FTLC Warm | Linux FTLC Wall | Linux DuckDB | Linux FTLC Speedup | macOS FTLC Warm | macOS FTLC Wall | macOS Clang Warm | macOS DuckDB | macOS FTLC Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Q01** | `1` | **`3.54`** | `3.72` | `12.88` | **`3.64x`** | **`3.15`** | `4.14` | **`2.09`** | `8.35` | **`2.65x`** |
| **Q02** | `2` | **`2.10`** | `2.35` | `9.06` | **`4.31x`** | **`1.72`** | `2.66` | **`1.06`** | `3.87` | **`2.25x`** |
| **Q03** | `1` | **`4.71`** | `4.95` | `15.27` | **`3.24x`** | **`3.55`** | `3.93` | **`2.65`** | `6.27` | **`1.77x`** |
| **Q04** | `1` | **`4.84`** | `5.03` | `8.82` | **`1.82x`** | **`4.71`** | `4.95` | **`4.60`** | `5.17` | **`1.10x`** |
| **Q05** | `1` | **`3.04`** | `3.20` | `13.61` | **`4.48x`** | **`3.06`** | `3.36` | **`2.48`** | `6.14` | **`2.01x`** |
| **Q06** | `1` | **`0.86`** | `0.98` | `2.54` | **`2.95x`** | **`1.07`** | `1.36` | **`1.45`** | `1.72` | **`1.61x`** |
| **Q07** | `1` | **`4.10`** | `4.32` | `13.78` | **`3.36x`** | **`3.77`** | `4.31` | **`2.47`** | `6.19` | **`1.64x`** |
| **Q08** | `1` | **`4.29`** | `4.48` | `11.05` | **`2.58x`** | **`3.13`** | `3.56` | **`1.88`** | `6.01` | **`1.92x`** |
| **Q09** | `1` | **`20.48`** | `31.95` | `31.81` | **`1.55x`** | **`12.09`** | `13.97` | **`10.83`** | `15.39` | **`1.27x`** |
| **Q10** | `1` | **`11.89`** | `25.49` | `19.82` | **`1.67x`** | **`7.00`** | `17.04` | **`4.01`** | `10.12` | **`1.45x`** |
| **Q11** | `2` | **`0.67`** | `0.74` | `7.21` | **`10.76x`** | **`0.67`** | **`1.17`** | **`0.69`** | `3.34` | **`4.99x`** |
| **Q12** | `1` | `10.09` | `28.07` | `8.13` | `0.81x` | **`5.75`** | `7.67` | **`3.98`** | `6.14` | **`1.07x`** |
| **Q13** | `2` | `50.98` | `51.48` | `26.34` | `0.52x` | `41.35` | `41.64` | `49.48` | `18.42` | `0.45x` |
| **Q14** | `1` | **`0.79`** | `0.89` | `10.31` | **`13.05x`** | **`0.73`** | `1.04` | **`0.54`** | `5.16` | **`7.07x`** |
| **Q15** | `3` | **`1.18`** | `1.30` | `5.10` | **`4.32x`** | **`1.26`** | `1.97` | **`1.14`** | `3.67` | **`2.91x`** |
| **Q16** | `2` | **`7.59`** | `8.29` | `26.40` | **`3.48x`** | **`4.12`** | `4.69` | **`5.21`** | `13.82` | **`3.35x`** |
| **Q17** | `2` | **`4.70`** | `4.79` | `9.54` | **`2.03x`** | **`3.24`** | `3.51` | **`2.42`** | `5.43` | **`1.68x`** |
| **Q18** | `2` | **`3.98`** | `4.95` | `19.54` | **`4.91x`** | **`4.65`** | `5.88` | **`3.69`** | `10.36` | **`2.23x`** |
| **Q19** | `1` | **`1.27`** | `1.32` | `11.61` | **`9.14x`** | **`1.28`** | `1.47` | **`0.80`** | `9.09` | **`7.10x`** |
| **Q20** | `4` | **`4.82`** | `4.92` | `11.62` | **`2.41x`** | **`5.24`** | `5.68` | **`4.19`** | `6.65` | **`1.27x`** |
| **Q21** | `1` | **`17.06`** | `17.27` | `20.94` | **`1.23x`** | **`9.15`** | `9.50` | **`7.13`** | `10.30` | **`1.13x`** |
| **Q22** | `2` | **`6.45`** | `6.53` | `15.51` | **`2.40x`** | **`5.49`** | `5.94` | **`5.57`** | `8.58` | **`1.56x`** |

### Per-Query SF10 Breakdown (`60M` `lineitem` Rows, `ms`)

| Query | Linux M3 FTLC | Linux v0.4.0 FTLC | Linux GCC | Linux DuckDB | Linux FTLC Speedup | macOS M3 FTLC | macOS v0.4.0 FTLC | macOS Clang | macOS DuckDB | macOS FTLC Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **Q01** | `28.78` | **`29.73`** | **`25.14`** | `87.90` | **`2.96x`** | `22.44` | **`24.93`** | **`16.32`** | `59.84` | **`2.40x`** |
| **Q02** | `16.71` | **`7.27`** | **`9.79`** | `21.96` | **`3.02x`** | `17.82` | **`5.79`** | **`4.65`** | `7.24` | **`1.25x`** |
| **Q03** | `50.95` | **`33.23`** | **`30.67`** | `82.37` | **`2.48x`** | `31.46` | `29.38` | **`19.46`** | `25.13` | `0.86x` |
| **Q04** | `42.67` | **`36.78`** | **`37.92`** | `55.74` | **`1.52x`** | `26.73` | `32.68` | `25.38` | `23.97` | `0.73x` |
| **Q05** | `103.51` | **`22.35`** | **`18.68`** | `52.84` | **`2.36x`** | `69.93` | **`20.95`** | **`17.14`** | `27.65` | **`1.32x`** |
| **Q06** | `11.16` | **`4.90`** | **`4.22`** | `16.79` | **`3.43x`** | `6.89` | **`4.28`** | `9.82` | `8.74` | **`2.04x`** |
| **Q07** | `191.37` | **`20.54`** | **`18.89`** | `51.85` | **`2.52x`** | `143.49` | **`19.10`** | **`12.62`** | `24.00` | **`1.26x`** |
| **Q08** | `48.41` | **`18.14`** | **`15.36`** | `50.84` | **`2.80x`** | `30.78` | **`14.76`** | **`10.67`** | `24.41` | **`1.65x`** |
| **Q09** | `205.25` | **`137.04`** | **`133.41`** | `188.22` | **`1.37x`** | `143.22` | `99.96` | **`86.33`** | `93.75` | `0.94x` |
| **Q10** | `157.70` | **`26.22`** | **`31.66`** | `92.72` | **`3.54x`** | `90.36` | **`21.55`** | **`17.10`** | `47.23` | **`2.19x`** |
| **Q11** | `12.19` | **`3.91`** | **`2.89`** | `10.68` | **`2.73x`** | `13.10` | **`2.79`** | **`1.85`** | `5.25` | **`1.88x`** |
| **Q12** | `26.35` | **`23.18`** | **`22.86`** | `41.52` | **`1.79x`** | `20.16` | **`19.00`** | **`18.21`** | `26.35` | **`1.39x`** |
| **Q13** | `73.52` | **`90.82`** | **`102.37`** | `126.11` | **`1.39x`** | `65.64` | **`85.92`** | **`89.57`** | `93.14` | **`1.08x`** |
| **Q14** | `13.64` | **`4.97`** | **`4.70`** | `38.07` | **`7.66x`** | `10.78` | **`4.19`** | **`3.38`** | `21.51` | **`5.13x`** |
| **Q15** | `20.33` | **`20.32`** | **`21.69`** | `25.10` | **`1.24x`** | `28.30` | **`9.13`** | **`8.84`** | `14.88` | **`1.63x`** |
| **Q16** | `53.96` | **`45.46`** | **`46.55`** | `55.81` | **`1.23x`** | `32.17` | `35.00` | **`31.79`** | `32.23` | `0.92x` |
| **Q17** | `28.70` | **`13.54`** | **`11.35`** | `36.07` | **`2.66x`** | `37.85` | **`10.96`** | **`7.84`** | `24.30` | **`2.22x`** |
| **Q18** | `313.58` | **`25.06`** | **`27.79`** | `123.95` | **`4.95x`** | `186.35` | **`22.35`** | **`18.91`** | `82.48` | **`3.69x`** |
| **Q19** | `22.82` | **`7.03`** | **`4.59`** | `53.57` | **`7.62x`** | `59.67` | **`6.36`** | **`2.80`** | `38.69` | **`6.08x`** |
| **Q20** | `31.43` | **`28.56`** | **`27.63`** | `42.78` | **`1.50x`** | `36.94` | **`20.91`** | **`18.87`** | `21.48` | **`1.03x`** |
| **Q21** | `669.55` | **`81.69`** | `122.19` | `96.42` | **`1.18x`** | `385.30` | `68.08` | **`48.04`** | `55.43` | `0.81x` |
| **Q22** | `22.89` | **`18.92`** | **`24.06`** | `35.60` | **`1.88x`** | `16.79` | **`12.47`** | **`10.63`** | `15.25` | **`1.22x`** |

---

## Part C: `Q5` & `Q7` Non-Regression, Compiler Telemetry, & Trade-Offs

### `Q5` (`20M` Umbra German Strings) & `Q7` (`10M` Partitioned Window)

Locked in [results/m4_m5_q5_q7_linux_a64.json](results/m4_m5_q5_q7_linux_a64.json) and [results/m4_m5_q5_q7_macos.json](results/m4_m5_q5_q7_macos.json):

| Benchmark | Platform | WarpDB (FTLC) Warm | WarpDB (Fallback) Warm | DuckDB 2.0.1 | Polars 2.2.0 | FTLC Compile | Max Rel Diff |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Q5 (`20M` German Strings)** | ARM64 Linux (`20` cores) | `32.64 ms` | `29.82 ms` (`GCC`) | `22.89 ms` | `44.61 ms` | `24.73 ms` | `0.0` |
| **Q5 (`20M` German Strings)** | Apple Silicon macOS (`18` cores) | `22.12 ms` | **`17.29 ms`** (`Clang`) | `18.45 ms` | `19.28 ms` | `18.85 ms` | `0.0` |
| **Q7 (`10M` Window)** | ARM64 Linux (`20` cores) | **`113.58 ms`** | **`115.33 ms`** (`GCC`) | `179.64 ms` | `149.36 ms` | `25.43 ms` | `0.0` |
| **Q7 (`10M` Window)** | Apple Silicon macOS (`18` cores) | **`63.62 ms`** | **`55.18 ms`** (`Clang`) | `155.09 ms` | `115.12 ms` | `18.24 ms` | `0.0` |

### FTLC `--facts`, `--diff-opt`, & CLI Telemetry

- **FTLC Register-Spill Audit (`--facts` across all 22 SF10 TPC-H queries):** `0` register spill slots across all `22/22` queries (`user_fns` range `9` to `51`, `code_bytes` range `10,388 B` on `Q06` to `64,552 B` on `Q20`).
- **FTLC UB Verification (`--diff-opt`):** `0` diffs across all Track A code paths (compressed numeric codecs, `STR_LZ4`, multi-stage fusion, sorted streaming aggregation, witness `SEMI`/`ANTI`, and `WARP_PREFETCH`).
- **Standalone CLI (`build/warpdb`):** Compiles cleanly under `ftlc -std=c++23 -O3 -Wall -Wextra -Werror` (`0` warnings) in `201.2 ms` on macOS (`1,582.9 KB`, `4.01 ms` startup) and `244.7 ms` on ARM64 Linux (`1,489.3 KB`, `0.13 ms` startup).

### Remaining Trade-Offs

1. **`Q13` (`orders.o_comment NOT LIKE '%special%requests%'`):** Decompressing `STR_LZ4` comment blocks on all `1.5M` SF1 / `15M` SF10 rows adds `~15-20 ms` over uncompressed v2 `Q13` (`65.64 -> 85.92 ms` macOS SF10, `73.52 -> 90.82 ms` Linux SF10). WarpDB still beats DuckDB on SF10 (`1.39x` Linux, `1.08x` macOS), while SF1 `Q13` trails DuckDB (`0.52x` Linux, `0.45x` macOS) because SF1 `o_comment` stays resident in cache uncompressed in DuckDB.
2. **`Q10` Output Serialization Wall Gap:** `Q10` SF10 executes in `26.22 ms` Linux / `21.55 ms` macOS, while wall time reaches `78.72 ms` / `63.11 ms` because `write_output_rows` serially decodes up to `20` distinct `65,536`-row `STR_LZ4` row groups across `4` customer text columns (`c_name`, `c_address`, `c_phone`, `c_comment`) to materialize `20` output rows. Partial LZ4 prefix decompression or parallel output-RG decoding would close that gap in a future pass.
3. **Apple Silicon FTLC vs. Clang Codegen Margin (`1.582x` vs. `1.939x` SF10):** On Apple Silicon, Clang's vectorization and instruction scheduling still lead FTLC by `~19%` on SF10 total warm time (`480.22 ms` vs. `570.54 ms`, notably on `Q03`, `Q04`, `Q09`, `Q19`, `Q21`), while FTLC compiles `~28x` faster (`19.44 ms` median vs. `550-700 ms`). On ARM64 Linux, FTLC actually beats GCC on total SF10 warm time (`699.66 ms` vs. `744.41 ms`) while compiling `~27x` faster.
