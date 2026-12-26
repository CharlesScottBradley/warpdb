# WarpDB v1.1.0 & `warpcc` ARM64 Backend Verdict

**Version:** `1.1.0` | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`, Copyright 2026 Charles Scott Bradley) | **Compiler Fork:** `warpcc` (independent MIT fork of FTLC `0.4.24`) | **Cloud Spend:** `$0.00`

## Executive Verdict: PASS (Ready for Fix D ARM64 NEON Auto-Vectorization)

Both stages of this run landed cleanly on Apple Silicon macOS (18 cores) and ARM64 Linux (20 cores) with zero regressions across `660` macOS / `659` Linux tests, `2,100 / 2,100` differential SQL fuzz queries (`1,050` on `ftlc` + `1,050` on `warpcc`), `200 / 200` `sqllogictest` cases, `44 / 44` TPC-H `--diff-opt` O0-vs-O3 UB checks (`22` on `ftlc` + `22` on `warpcc`), and `0` findings under macOS `UBSan` and ARM64 Linux `ASan + UBSan + LSan`.

On Apple Silicon macOS SF10 (60M `lineitem` rows, idle host, 22 official TPC-H queries), total warm execution dropped by `109.02 ms` (`25.4%` faster) from `538.34 ms` (`v1.0.0` FTLC) to **`429.32 ms`** (`v1.1.0` `warpcc`), beating `v1.0.0` `Clang -O3` (`438.93 ms`), outrunning warm in-memory `DuckDB 2.0.1` by **`2.018x` geomean** (`19 / 22` wins) and `Polars 2.2.0` by **`2.711x` geomean** (`20 / 22` wins), and closing the gap to `v1.1.0` `Clang -O3` (`365.66 ms`) from `0.78x` to **`0.849x`** while compiling **`29.2x` faster** (`22.3 ms` vs. `650.8 ms` median). On ARM64 Linux SF10, `warpcc` swept **`22 / 22`** over `DuckDB` (**`2.929x` geomean**) and **`21 / 22`** over `Polars` (**`3.520x` geomean**) at **`0.947x` of `GCC -O3`** (`1,099.76 ms` vs. `1,073.50 ms`, beating `GCC` on `10 / 22` queries) while compiling **`32.1x` faster** (`39.2 ms` vs. `1,257.2 ms`).

---

## Part 1 Summary: `warpcc` ARM64 (`a64`) Backend Upgrades (`pr/a64-perf` -> `warpcc-main`)

Three surgical ARM64 backend improvements were implemented, self-hosted, and verified across both platforms (MIT License, all upstream Rysana MIT notices preserved):

1. **Fix A (Non-Clobbering Native ARM64 Atomics & Real `memory_order`):** Encoded 2-bit memory ordering (`relaxed`, `release`, `acquire`, `acq_rel`) from `<atomic>` and `__atomic_*` builtins through IR lowering into parameterized ARM64 LSE (`ldadd`/`cas`/`swp` acquire/release bits) and `ldr`/`ldar`/`str`/`stlr` instructions, eliminating spurious full-register clobbers around single-instruction atomics and barriers.
2. **Fix B (128-Bit Carry/Borrow Fusion, Shifted Add/Sub, `csinc`/`cinc`, & 5 Un-Gated Pipeline Passes):** Added ARM64 `adds`/`adc` and `subs`/`sbc` 128-bit arithmetic fusion, sign-bit shifted add/sub, conditional increment `csinc`/`cinc`, and enabled 5 previously un-gated optimization passes on `a64` in `pipeline.cpp`.
3. **Fix C (Cold-Call Register Residency, 4-Slot Best-Fit `__ftl_big_cache`, & Linux `DF_1_NODELETE`):** Prevented cold runtime calls from forcing hot loop register spills (`0` spills), upgraded `__ftl_big_cache` to a 4-slot best-fit cache (`2.01x` churn speedup and `24.5%` lower peak RSS), and emitted `DF_1_NODELETE` on Linux `-shared -fopenmp` artifacts.
4. **Compiler Verification Gate:** Passed `37 / 37` macOS tests, `33 / 33` Linux tests, `50 / 50` OpenMP/dynamic-link stress iterations, and bit-exact `stage2 == stage3` self-hosting on both Apple Silicon macOS and ARM64 Linux.

---

## Part 2 Summary: `WarpDB v1.1.0` FTLC-Native Codegen & Planner Upgrades

All 7 general codegen and optimizer upgrades live in `cpp/src/{planner,codegen_core,codegen_expr,codegen_join,codegen_agg,codegen_stage,runtime_catalog,runtime_exec,cli_main}.cpp` and `src/warpdb/{compiler,cli}.py`, improving all compiler backends (`ftlc`, `warpcc`, `clang`, `gcc`) simultaneously:

1. **Worker Pointer Hoisting, Per-Row CSE, & TBAA-Clean `int32_t` Flags:** Hoists `const T* __restrict` column pointers and `_ar_p`/`_ar_n`/`_tr0`/`_rgsz` into worker registers, deduplicates repeated column/scaled sub-expressions per row, converts hot `uint8_t` aggregate flags (`d_seen`, `a*_has`) to `int32_t`, and elides `a*_has` on non-null `SUM` when a canonical `COUNT` exists.
2. **Overflow-Certified Per-Morsel `int64_t` Accumulators & Aggregate CSE:** Proves `morsel_rows * max_abs_row <= 2.0e18 < INT64_MAX / 4` (with zero-fanout join certification) to accumulate scaled `SUM`/`AVG` in per-morsel `int64_t` `MorselDense` structs flushed once per `65,536`-row morsel to `__int128`, falling back to exact `__int128` whenever unbounded or fan-out joins exist; deduplicates identical `SUM`/`AVG` numerators and `COUNT*`/`AVG` counters.
3. **Constant Folding, `OR`-Interval Coalescing, & Outer SWAR-8 Join Filtering:** Folds constant expressions before compressed comparison rewriting, coalesces contiguous/overlapping single-column `OR` range intervals and `DICT_STRING` `OR` equalities into `InList` (preserving 3VL `NULL` semantics), strips redundant `uint8_t` boolean-cast wrappers, and extends portable 64-bit SWAR-8 filtering to `InList <= 4` and outer probe filtering before joins on `>= 1M`-row probes with direct `__builtin_ctzll(_m8) >> 3`.
4. **Compact Zero-Init Hash Tables & 64-Row Prefetch Batches:** Shrinks single-int `JoinBuildTable` and `LateProbeHashTable` buckets to `8 B` (`int32_t` keys) or `16 B` (`int64_t` keys) with all-zero `head1` initialization, aligns 64-way `Part` structs to `alignas(64)`, switches single-int keys to `warp_mix_i64`, widens prefetch batches from `16` to `64`, reuses `FlatGroupMap` across radix partitions, and avoids `.swap()` reallocations in unconstrained mode.
5. **Key-Aligned Zero-Atomic Sorted Witness Scans:** Aligns thread boundaries `[rlo, rhi)` to sorted key runs in `WitnessCandMap`, shrinks `Entry` to `32 B` (`std::calloc` zero-init) with plain `int32_t`/`uint8_t` fields for sorted checks and unique `count_inner` joins, and automatically falls back to `std::atomic` `atomic_min`/`atomic_max` on unsorted witness tables.
6. **`EXTRACT(YEAR)` Dense `GROUP BY` Bounds & Late-Build Outer Hoisting:** Derives exact `[min_year, max_year]` bounds from `DATE32`/`TIMESTAMP` zone maps in `planner.cpp` so `GROUP BY ..., EXTRACT(YEAR FROM o_orderdate)` uses direct-indexed dense arrays, and hoists outer-slot expressions (such as `warp_date_year`) out of the inner `LateProbeHashTable` chain loop.
7. **RG-Hoisted `STR_LZ4` Substring Masks & First-Class `--backend warpcc`:** Hoists `StrLz4Rg::build_contains_mask` once per row group in build-side `STR_LZ4` loops (fixing `outer_n` for `LEFT JOIN` build filters such as Q13) and adds `warpcc` across `runtime_catalog.cpp`, `runtime_exec.cpp`, `cli_main.cpp`, `src/warpdb/compiler.py`, and `src/warpdb/cli.py`, keeping stock `ftlc` as default.

---

## Before vs. After: 22-Query TPC-H SF1 & SF10 Shootout

Locked artifacts: [results/v1_1_tpch_macos.json](results/v1_1_tpch_macos.json) and [results/v1_1_tpch_linux_a64.json](results/v1_1_tpch_linux_a64.json). Prior `v1.0.0` baselines remain untouched in [results/v1_tpch_macos.json](results/v1_tpch_macos.json) and [results/v1_tpch_linux_a64.json](results/v1_tpch_linux_a64.json). Every query verified `<= 2.2e-16` max relative numeric diff against warm in-memory `DuckDB 2.0.1` and `Polars 2.2.0` (`all_single_binary_fused = true`, `temp_dirs_used = 0`).

### Summary Table (Apple Silicon macOS 18c, Idle Host)

| Scale | Engine / Backend | Total Warm (ms) | Geomean vs. DuckDB | Wins vs. DuckDB | Geomean vs. Polars | Median Compile (ms) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: |
| **SF1** | `v1.0.0` WarpDB (`ftlc 0.4.24`) | `98.97` | `2.415x` | `19 / 22` | n/a | `22.6` |
| **SF1** | `v1.1.0` WarpDB (`ftlc 0.4.24`) | **`92.24`** | `2.306x` | `20 / 22` | **`2.487x`** (`20/22`) | **`22.0`** |
| **SF1** | `v1.1.0` WarpDB (`warpcc`) | **`92.45`** | `2.081x` | `19 / 22` | **`2.245x`** (`19/22`) | **`24.5`** |
| **SF1** | `v1.1.0` WarpDB (`clang++ -O3`) | `77.26` | `2.880x` | `21 / 22` | n/a | `605.9` |
| **SF1** | `DuckDB 2.0.1` (warm in-memory) | `165.14` | `1.000x` | baseline | `1.07x` | `0.0` |
| **SF1** | `Polars 2.2.0` (`SQLContext`) | `176.13` | `0.938x` | baseline | `1.000x` | `0.0` |
| **SF10** | `v1.0.0` WarpDB (`ftlc 0.4.24`) | `538.34` | `1.827x` | `18 / 22` | n/a | `21.2` |
| **SF10** | `v1.0.0` WarpDB (`clang++ -O3`) | `438.93` | `2.271x` | `22 / 22` | n/a | `650.0` |
| **SF10** | `v1.1.0` WarpDB (`ftlc 0.4.24`) | **`451.99`** | **`1.934x`** | `18 / 22` | **`2.597x`** (`20/22`) | **`21.2`** |
| **SF10** | `v1.1.0` WarpDB (`warpcc`) | **`429.32`** | **`2.018x`** | **`19 / 22`** | **`2.711x`** (`20/22`) | **`22.3`** (`29.2x` vs Clang) |
| **SF10** | `v1.1.0` WarpDB (`clang++ -O3`) | **`365.66`** | **`2.378x`** | **`21 / 22`** | n/a | `650.8` |
| **SF10** | `DuckDB 2.0.1` (warm in-memory) | `806.24` | `1.000x` | baseline | `1.43x` | `0.0` |
| **SF10** | `Polars 2.2.0` (`SQLContext`) | `1,156.50` | `0.697x` | baseline | `1.000x` | `0.0` |

### Summary Table (ARM64 Linux 20c)

*Measurement condition note:* During the `v1.1.0` ARM64 Linux capture, an unrelated GPU/CPU training job ran concurrently on the shared unified-memory Linux host (load average `2.5` to `4.8`), scaling absolute latencies by roughly `1.8x` to `2.0x` across all 5 engines equally (for example, `DuckDB` SF10 moved from `1,372.60 ms` idle in `v1.0.0` to `2,694.65 ms`). Within-run speedups across `FTLC`, `warpcc`, `GCC`, `DuckDB`, and `Polars` remain apples-to-apples and show strong gains.

| Scale | Engine / Backend | Total Warm (ms) | Geomean vs. DuckDB | Wins vs. DuckDB | Geomean vs. Polars | Median Compile (ms) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: |
| **SF1** | `v1.0.0` WarpDB (`ftlc 0.4.24`, idle) | `128.50` | `3.391x` | `21 / 22` | n/a | `29.4` |
| **SF1** | `v1.1.0` WarpDB (`ftlc 0.4.24`, shared host) | `182.89` | **`4.324x`** | **`22 / 22`** | **`4.702x`** (`21/22`) | **`33.0`** |
| **SF1** | `v1.1.0` WarpDB (`warpcc`, shared host) | `190.01` | **`4.197x`** | **`22 / 22`** | **`4.564x`** (`21/22`) | **`33.5`** (`33.1x` vs GCC) |
| **SF1** | `v1.1.0` WarpDB (`g++ -O3`, shared host) | `216.38` | `3.508x` | `22 / 22` | n/a | `1,107.2` |
| **SF1** | `DuckDB 2.0.1` / `Polars 2.2.0` (shared host) | `570.51` / `634.60` | `1.000x` | baseline | `1.000x` | `0.0` |
| **SF10** | `v1.0.0` WarpDB (`ftlc 0.4.24`, idle) | `615.10` | `2.486x` | `22 / 22` | n/a | `32.8` |
| **SF10** | `v1.1.0` WarpDB (`ftlc 0.4.24`, shared host) | `1,104.61` | **`2.915x`** | **`22 / 22`** | **`3.503x`** (`21/22`) | **`39.6`** |
| **SF10** | `v1.1.0` WarpDB (`warpcc`, shared host) | `1,099.76` | **`2.929x`** | **`22 / 22`** | **`3.520x`** (`21/22`) | **`39.2`** (`32.1x` vs GCC) |
| **SF10** | `v1.1.0` WarpDB (`g++ -O3`, shared host) | `1,073.50` | `3.094x` | `21 / 22` | n/a | `1,257.2` |
| **SF10** | `DuckDB 2.0.1` / `Polars 2.2.0` (shared host) | `2,694.65` / `3,643.34` | `1.000x` | baseline | `1.000x` | `0.0` |

### Per-Query TPC-H SF10 Breakdown (Apple Silicon macOS 18c, Idle)

| Query | `v1.0.0` FTLC | `v1.1.0` FTLC | `v1.1.0` `warpcc` | `v1.1.0` Clang | DuckDB | Polars | `v1.0 -> warpcc` | `warpcc / Clang` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Q01 | `22.64` | **`8.28`** | **`8.59`** | `9.52` | `59.78` | `111.39` | **`2.64x`** | **`1.11x`** (beats Clang) |
| Q02 | `8.58` | `6.99` | `7.61` | `7.08` | `7.15` | `8.80` | `1.13x` | `0.93x` |
| Q03 | `28.21` | `25.61` | **`23.04`** | `23.80` | `24.93` | `50.33` | **`1.22x`** | **`1.03x`** (beats Clang) |
| Q04 | `26.23` | `31.50` | `29.69` | `28.03` | `25.02` | `23.43` | `0.88x` | `0.94x` |
| Q05 | `23.16` | `17.60` | `17.65` | `14.27` | `26.48` | `48.92` | **`1.31x`** | `0.81x` |
| Q06 | `2.79` | `2.60` | **`2.47`** | `2.74` | `8.64` | `13.75` | **`1.13x`** | **`1.11x`** (beats Clang) |
| Q07 | `16.97` | `14.72` | `14.52` | `11.03` | `28.85` | `63.35` | `1.17x` | `0.76x` |
| Q08 | `15.36` | `13.95` | `13.72` | `9.32` | `25.43` | `55.94` | `1.12x` | `0.68x` |
| Q09 | `71.34` | `47.10` | **`45.55`** | `39.16` | `91.52` | `161.24` | **`1.57x`** | `0.86x` |
| Q10 | `27.09` | `21.68` | `20.62` | `16.61` | `52.53` | `58.38` | **`1.31x`** | `0.81x` |
| Q11 | `2.36` | `2.33` | `2.48` | `1.75` | `5.67` | `10.57` | `0.95x` | `0.71x` |
| Q12 | `19.76` | `23.25` | `24.08` | `16.70` | `28.39` | `38.41` | `0.82x` | `0.69x` |
| Q13 | `56.49` | `49.99` | **`47.71`** | `43.57` | `99.23` | `63.25` | **`1.18x`** | `0.91x` |
| Q14 | `4.83` | `4.33` | `4.03` | `3.56` | `23.69` | `13.08` | `1.20x` | `0.88x` |
| Q15 | `15.76` | `14.50` | `14.29` | `12.80` | `15.22` | `15.57` | `1.10x` | `0.90x` |
| Q16 | `39.37` | `35.09` | `33.63` | `32.07` | `32.55` | `19.93` | `1.17x` | `0.95x` |
| Q17 | `11.21` | `17.07` | **`10.41`** | `7.73` | `23.29` | `36.52` | `1.08x` | `0.74x` (`1.64x` vs FTLC) |
| Q18 | `27.03` | `21.67` | **`21.17`** | `17.02` | `87.97` | `135.17` | **`1.28x`** | `0.80x` |
| Q19 | `6.18` | **`2.75`** | **`2.79`** | `2.29` | `42.05` | `46.40` | **`2.22x`** | `0.82x` (`15.3x` vs DuckDB) |
| Q20 | `23.36` | `19.45` | `18.80` | `16.24` | `21.83` | `29.28` | `1.24x` | `0.86x` |
| Q21 | `77.44` | `59.75` | **`55.13`** | `41.47` | `59.51` | `132.38` | **`1.40x`** | `0.75x` |
| Q22 | `12.18` | `11.78` | `11.34` | `8.90` | `16.55` | `20.44` | `1.07x` | `0.78x` |
| **Total** | `538.34` | `451.99` | **`429.32`** | `365.66` | `806.24` | `1,156.50` | **`1.25x`** | `0.849x` (geomean) |

---

## Verification & Sanitizer Matrix

| Check | Apple Silicon macOS (18c) | ARM64 Linux (20c) |
| :--- | :--- | :--- |
| Zero-warning `-std=c++23 -O3 -Wall -Wextra -Werror` (`ftlc`, `warpcc`, `clang++`/`g++`) | PASS (`0` warnings) | PASS (`0` warnings) |
| Full `pytest` suite (including M1-M9 + `v1.1.0` tests) | **`660 / 660` PASS** | **`659 / 659` applicable PASS** (`1` skip: no `psql`) |
| `sqllogictest` (`tests/test_sqllogictest.py`) | **`200 / 200` PASS** | **`200 / 200` PASS** |
| Differential SQL fuzzer vs. `DuckDB` (`ftlc` + `warpcc`) | **`2,100 / 2,100` PASS** | **`2,100 / 2,100` PASS** |
| `ftlc --diff-opt` & `warpcc --diff-opt` on all 22 TPC-H queries | **`44 / 44` PASS** (`0` mismatches) | **`44 / 44` PASS** (`0` mismatches) |
| C++23 Sanitizer audit (`UBSan` macOS; `ASan + UBSan + LSan` Linux) | **`5 / 5` PASS** (`0` findings) | **`5 / 5` PASS** (`0` findings) |

---

## Next Phase Readiness Handoff: Fix D (ARM64 NEON Auto-Vectorization in `warpcc`)

With scalar codegen, atomic lowering, 128-bit arithmetic, and memory layout now optimized, the remaining `0.849x` gap between `warpcc` (`429.32 ms`) and `Clang -O3` (`365.66 ms`) on Apple Silicon SF10 concentrates in four specific inner loops where Clang emits ARM64 NEON vector instructions (`ld1`/`cmeq`/`cmgt`/`cmge`/`smlal`/`fmla`/`umaxv`/`addv`) while `warpcc` emits scalar instructions:

1. **Predicated numeric scan + hash probe loops (`Q08` `0.68x`, `Q12` `0.69x`, `Q07` `0.76x`):** Dense filter evaluation over `FOR_U8`/`FOR_U16`/`SCALED_I32` arrays and branchless `CASE` aggregation inside 64-row batches.
2. **Filtered inner-loop hash probe + AVG/SUM accumulation (`Q17` `0.74x`, `Q18` `0.80x`, `Q05` `0.81x`):** Vectorized `int32`/`int64`/`double` multiply-add (`fmla` / `smlal`) and lane reductions.
3. **Sorted run-length key scanning (`Q21` `0.75x`):** NEON `cmeq` run-boundary detection over sorted `l_orderkey` arrays (`16` bytes / `4` keys per instruction) and vectorized `min`/`max` (`smin`/`smax`) over `l_suppkey` runs.
4. **Compressed byte / string scanning (`Q13` `0.91x`, `Q09` `0.86x`):** NEON `cmeq` 16-byte substring scanning in `warp_memmem` and `STR_LZ4` length prefix sums.

Adding targeted ARM64 NEON auto-vectorization (Fix D) in `warpcc/src/arch/a64/` directly addresses all four classes and is the clean path to parity with or wins over `Clang -O3` across the full 22-query SF10 suite at `29x` faster compile times.
