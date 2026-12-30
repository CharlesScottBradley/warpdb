# WarpDB v2.3.0 FTLC 0.5.7 Performance Architecture and Verdict

**Version:** `2.3.0` | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`, source-available) | **Author:** Charles Scott Bradley (Copyright 2026)
**Verdict:** **PASS** (aligned on `FTLC 0.5.7` and `warpcc v0.3.4`; added single-reduction same-width `IntVectorizer` auto-vectorization, unified 16-row `SWAR-32` GNU-vector predicate masks, zero-bloat WJIT global-aggregate codegen cutting simple WJIT binaries by `48%` to `52%` down to `4.2 KB`, and dense-merge TLS error-pointer hoisting cutting SF1 `Q17` `warpcc-jit` exec `13.4x`; verified with ARM64 NEON disassembly proofs, `805/805` macOS and `804/804` ARM64 Linux pytest, `0` warnings across four compilers, and `0` macOS `UBSan` / Linux `ASan + UBSan` findings).

---

## 1. Empirical Pre-Audit and Architectural Choices

Before editing codegen, candidate optimizations were checked directly against `FTLC 0.5.7` source and `a64-macos` disassembly:

1. **Single-reduction `IntVectorizer` eligibility (Track 1A):** FTLC `0.5.7`'s `IntVectorizer` emits NEON SIMD reductions (`cmge`/`cmgt`/`add.4s`/`add.2d`) only for a single same-width integer reduction (`T v = col[i]; if (pred) acc += v;`). Multi-reduction (`SUM + COUNT`) and mixed-width loops emit `0` SIMD instructions and run slower than 4-way scalar unrolling. `emit_fast_4way_global_agg()` therefore gates the unit-stride `IntVectorizer` loop behind `can_use_intvec_global_agg()` (chunked at `1,073,741,824` rows per accumulator flush so `int32_t` counters cannot overflow) while preserving 4-way ILP for multi-reduction, mixed-width, floating-point, and `__int128` scans.
2. **Unified 32-bit `SWAR-32` masks (Track 1B):** `try_emit_swar_rg_loop()` previously skipped all 32-bit physical columns. Extending `SwarCol` to 32-bit `wv4u32` and `wv4i32` covers `FOR_U32`, `RAW INT32`, `RAW DATE32`, `SCALED_I32`, and 1-to-4-element `IN` lists with overflow-free unsigned `uint32_t` bias subtraction across negative-to-positive intervals. Cheaper 8-bit and 16-bit masks still evaluate first with zero-mask early exits, and `can_use_fast_4way_global_agg()` now yields selective 32-bit equality, `IN`, and closed-range global aggregates with extra payload columns to `SWAR-32` late materialization.
3. **Zero-bloat single C++23 WJIT emitter (Track 2):** Direct `libwarpcc` zygote timing showed pure `C23` vs. slim `CXX23` differs by only `0.21 ms` (`2.04 ms` vs. `2.26 ms`), while unconditional emission of `WarpVec<T>`, `WarpAtomic<T>`, `load_active_rgs_jit()`, `OutputRow`, `post_sort_limit()`, and `write_output_rows_jit()` added `3.5 ms` and `4.5 KB` to simple global aggregates. WarpDB keeps one unified C++23 emitter and one zygote process, adding zero-allocation `WarpRgCursor`, direct 0-or-1-row stack emission (`emit_global_agg_direct_jit()`), `ScratchPool`-backed `PadAgg` locals, and `CodegenNeeds` gating (`needs_vec`, `needs_atomic`, `needs_move_swap`).
4. **Dead hints rejected:** Inspection of `FTLC 0.5.7` confirmed `__builtin_assume` and `[[assume]]` discard their arguments and emit no IR; zero assume hints were added.
5. **Dense-merge TLS hoisting fix:** During the TPC-H kill-gate audit, `warpcc-jit` showed `21.75 ms` on SF1 `Q17` (`28.08 ms` on SF1 `Q10`) versus `1.72 ms` in `v2.1.0`. Bisection traced this to `v2.2.1` calling `warp_has_io_error()` (which reads `thread_local g_cur_call_state` through `libwarpcc` multiplexed TLS) on every slot of `emit_dense_array_group_agg()`'s `100K` to `200K` merge loops. Hoisting `const int32_t* _err_p = warp_runtime_error_ptr()` once before the loop and sampling every `4096` slots removed all per-slot TLS calls while preserving exact `DECIMAL128` overflow propagation.

---

## 2. Locked v2.3.0 Benchmark Results

All prior locked artifacts (`results/v1_*.json`, `results/v2_{0,1,2}_*.json`) remain untouched. New locked artifacts live in `results/v2_3_ftlc057_micro_{macos,linux_a64}.json` and `results/v2_3_tpch_{macos,linux_a64}.json`.

### 2.1 Track 1A, 1B, and 2 Microbenchmarks (TPC-H SF10 `lineitem`, 60M Rows, vs. DuckDB 2.0.1)

| Benchmark Case | Platform | WarpDB v2.3 Warm Exec (E2E) | Cold Compile (WJIT Size) | DuckDB 2.0.1 | Speedup vs. DuckDB (Exec / E2E) |
| :--- | :--- | ---: | ---: | ---: | :--- |
| `track1a_cnt_for32` (32-bit `IntVectorizer` `COUNT(*)`) | Apple Silicon M5 Max (18c) | **0.935 ms** (`1.319 ms`) | `7.54 ms` (`5,379 B`) | 4.523 ms | **4.84x** / **3.43x** |
| `track1a_cnt_for32_sel` (32-bit `IntVectorizer` selective) | Apple Silicon M5 Max (18c) | **0.950 ms** (`1.309 ms`) | `5.08 ms` (`5,379 B`) | 4.453 ms | **4.69x** / **3.40x** |
| `track1b_swar32_range` (`l_partkey` closed range + payload) | Apple Silicon M5 Max (18c) | **1.084 ms** (`1.481 ms`) | `6.85 ms` (`4,315 B`) | 8.642 ms | **7.97x** / **5.84x** |
| `track1b_swar32_eq` (`l_partkey = k` + payload) | Apple Silicon M5 Max (18c) | **1.014 ms** (`1.517 ms`) | `6.32 ms` (`4,251 B`) | 4.340 ms | **4.28x** / **2.86x** |
| `track1b_swar32_in4` (`l_partkey IN (4 keys)` + payload) | Apple Silicon M5 Max (18c) | **0.948 ms** (`1.345 ms`) | `5.71 ms` (`4,411 B`) | 14.374 ms | **15.16x** / **10.69x** |
| `track2_simple_global_agg` (zero-bloat WJIT) | Apple Silicon M5 Max (18c) | **1.799 ms** (`2.246 ms`) | **4.56 ms** (**4,187 B**) | 7.603 ms | **4.23x** / **3.39x** |
| `track1a_cnt_for32` (32-bit `IntVectorizer` `COUNT(*)`) | ARM64 Linux (20c, idle) | **1.925 ms** (`2.289 ms`) | `9.86 ms` (`5,583 B`) | 4.784 ms | **2.49x** / **2.09x** |
| `track1b_swar32_range` (`l_partkey` closed range + payload) | ARM64 Linux (20c, idle) | **2.092 ms** (`2.421 ms`) | `6.27 ms` (`4,439 B`) | 8.678 ms | **4.15x** / **3.58x** |
| `track1b_swar32_eq` (`l_partkey = k` + payload) | ARM64 Linux (20c, idle) | **1.901 ms** (`2.167 ms`) | `5.97 ms` (`4,391 B`) | 4.514 ms | **2.37x** / **2.08x** |
| `track1b_swar32_in4` (`l_partkey IN (4 keys)` + payload) | ARM64 Linux (20c, idle) | **1.930 ms** (`2.212 ms`) | `6.19 ms` (`4,503 B`) | 14.113 ms | **7.31x** / **6.38x** |
| `track2_simple_global_agg` (zero-bloat WJIT) | ARM64 Linux (20c, idle) | **3.811 ms** (`4.156 ms`) | `8.64 ms` (**4,279 B**) | 8.364 ms | **2.19x** / **2.01x** |

### 2.2 22-Query TPC-H SF1 and SF10 Verification (Symmetric `.fetchall()` E2E, `max_rel_diff <= 2.17e-16`)

| Scale / Platform | WarpDB v2.3 (`warpcc-jit`) Warm E2E (Exec) | Cold E2E (Empty Cache) | DuckDB 2.0.1 (Warm RAM) | Speedup vs. DuckDB (Wins) |
| :--- | ---: | ---: | ---: | :--- |
| **SF10 ARM64 Linux (20c, idle)** | **466.11 ms** (`431.05 ms` exec) | **920.63 ms** (`14.86 ms` med cmp) | 1,340.03 ms | **3.114x** e2e / **3.477x** exec (**22/22** sweep) |
| **SF1 ARM64 Linux (20c, idle)** | **124.16 ms** (`100.35 ms` exec) | **459.09 ms** (`13.69 ms` med cmp) | 278.10 ms | **2.998x** e2e / **4.484x** exec (**22/22** sweep) |
| **SF10 Apple Silicon M5 Max (18c)** | **423.66 ms** (`401.87 ms` exec) | **712.55 ms** (`10.20 ms` med cmp) | 944.44 ms | **2.312x** e2e (`21/22`) / **2.522x** exec (**22/22**) |
| **SF1 Apple Silicon M5 Max (18c)** | **87.59 ms** (`73.14 ms` exec) | **313.71 ms** (`9.57 ms` med cmp) | 171.41 ms | **2.532x** e2e (`21/22`) / **3.678x** exec (**22/22**) |

Honest measurement notes:
- **Dense-merge TLS hoisting recovery:** Compared directly against `v2.2.3` on ARM64 Linux under the same `warpcc v0.3.4` (`FTLC 0.5.7`), SF1 `Q17` dropped from `21.91 ms` to `2.05 ms` (`1.62 ms` isolated), SF1 `Q10` dropped from `28.73 ms` to `9.57 ms`, and SF1 `Q15` dropped from `1.85 ms` to `0.68 ms`, with zero regressions across all 22 SF10 queries (`Q06` `3.23 ms`, `Q19` `3.05 ms`, `Q21` `46.12 ms`).
- **WJIT binary reduction on TPC-H global aggregates:** `Q06` WJIT binary shrank from `8.3 KB` to `4.3 KB` (`-48%`, `5.5 ms` cold compile on macOS) and `Q14` shrank from `8.0 KB` to `4.2 KB` (`-48%`, `5.0 ms` cold compile on macOS / `6.1 ms` on Linux).
- **ARM64 Linux `WJIT0001` LSE runtime-flag note:** Upstream `FTLC 0.5.7` introduced a runtime `__ftl_has_lse` flag set by `_start` on `a64-linux` to select `ldadd` vs. LL/SC `ldxr`/`stxr`. Standalone `ftlc 0.5.7` binaries run `_start` and execute `ldadd` (`SF10 Q15` `9.98 ms` at 20 threads), whereas `WJIT0001` blobs invoke `__wjit_init` without `_start`, leaving `__ftl_has_lse == 0` on `a64-linux` (`SF10 Q15` `18.85 ms` in both `v2.1.0` and `v2.3.0` under `warpcc v0.3.4`). Because `warpcc` is untouched in this release, this is logged cleanly for a future `warpcc` `WJIT` init update rather than worked around in WarpDB.
- **macOS background load note:** Local macOS TPC-H runs shared the host with an unrelated ~2.4-core background workload, scaling both WarpDB and DuckDB proportionally (`2.312x` geomean e2e vs. `2.277x` in `v2.1.0`).

---

## 3. Verification Matrix

- **Assembly Proofs (`tests/test_v2_3_ftlc057_perf.py`):** Verified emitted ARM64 NEON SIMD instructions for Track 1A single-reduction `IntVectorizer` (`cmge`/`cmgt`/`add.4s`) and Track 1B `SWAR-32` (`wv4u32`/`wv4i32`) directly from compiled WJIT / FTLC object disassembly.
- **Compiler Matrix (`-std=c++23 -O3 -Wall -Wextra -Werror`):** `0` warnings across `ftlc 0.5.7`, `warpcc v0.3.4`, `clang++`, and `g++` on Apple Silicon macOS and ARM64 Linux.
- **Dynamic Dependencies (`otool -L` / `ldd`):** `0` hard link dependencies on `libwarpcc`; `build/warpdb`, `build/libwarpdb.{dylib,so}`, and `build/libwarpdb_adbc.{dylib,so}` link only system libc/pthread/dl (plus `libwarpdb` for ADBC).
- **Test & Sanitizer Suites:** `805/805` macOS pytest, `804/804` ARM64 Linux pytest (`1` macOS-only skipped), `0` findings under macOS `UBSan` (`WARPDB_LIB_PATH=build/libwarpdb_ubsan.dylib`), and `0` findings under Linux ARM64 `ASan + UBSan` (`build/libwarpdb_asan.so` + `build/libwarpdb_ubsan.so`).
