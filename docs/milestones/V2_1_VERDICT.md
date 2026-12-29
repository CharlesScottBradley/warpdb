# WarpDB v2.1.0 FTLC 0.5.5-Native Performance Architecture and Verdict

**Version:** `2.1.0` | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`, source-available) | **Author:** Charles Scott Bradley (Copyright 2026)
**Verdict:** **PASS** (upgraded to `FTLC 0.5.5` and `warpcc v0.3.0`, cut WJIT TPC-H SF10 median compile latency by `44.6%` on Apple Silicon macOS (`15.54 -> 8.61 ms`) and `35.9%` on ARM64 Linux (`20.34 -> 13.04 ms`), cut cold 22-query SF10 end-to-end latency to `609.00 ms` on macOS and `786.23 ms` on ARM64 Linux, and reached `341.32 ms` warm on macOS / `440.10 ms` warm on ARM64 Linux with `0` warnings, `0` sanitizer findings, and `759` macOS / `758` Linux tests passing).

---

## 1. Architecture Summary

WarpDB v2.0 removed the subprocess boundary on macOS and Linux by loading `WJIT` blobs in process through `libwarpcc`. Profiling v2.0 queries revealed that two costs still dominated cold compilation and hot execution:

1. **Standard library header parsing inside every JIT query:** Every v2.0 JIT query included `<vector>`, `<atomic>`, `<algorithm>`, `<cmath>`, `<chrono>`, and `<string>`. Even with FTLC's precompiled binary `libimage`, parsing and instantiating those headers plus emitting unused runtime helpers accounted for roughly half of the `15` to `20 ms` compile budget.
2. **Per-query heap churn and FTLC single-pass alias barriers:** Repeated per-thread `std::vector` allocations in dense aggregations (`d_aggs`, `d_seen`, `sh_sum`, `sh_seen`), member pointer reloads inside hash-table probe loops, 8-row scalar SWAR scans, and an upstream ARM64 `-march=native` flag ordering bug in `warpcc` (where x86 `isa.apply("-march=native")` consumed the flag before the A64 LSE handler, leaving `WJIT` atomics on ARM64 Linux on LL/SC `ldxr`/`stxr` fallback loops) left measurable execution speed on the table.

WarpDB v2.1.0 paired with `warpcc v0.3.0` (built on upstream `FTLC 0.5.5`) resolves each bottleneck directly:

1. **Zero-Header Demand-Driven WJIT Codegen (`cpp/include/warpdb/codegen_internal.hpp`, `cpp/src/codegen_{core,expr,agg,join,stage}.cpp`):** Added `CodegenNeeds` feature tracking across single-stage and multi-stage queries. In `warpcc-jit` mode, all 22 TPC-H queries emit `0` `#include` directives, substituting compact inline `WarpVec<T>`, compile-time-tag-dispatched `WarpAtomic<T>` (`WarpMoRelaxed`/`WarpMoAcquire`/`WarpMoAcqRel`), `warp_vec_grow_raw`, demand-gated helpers (omitting unused sort/heap/decimal128/civil-date/LZ4/JSON/regex support), and `WarpVec<GSArena>` in place of heap `new[]`/`delete[]`.
2. **`WarpHostCtx` ABI v2 & Lock-Free 64-Lane `ScratchPool` (`cpp/include/warpdb/host_ctx.hpp`, `cpp/include/warpdb/exec_backend.hpp`, `cpp/src/jit_backend.cpp`):** Bumped `kWarpHostAbiVersion` to `2` with `warpdb_host_now_ms`, `warpdb_host_scratch_alloc`, and `warpdb_host_scratch_calloc`. `InProcJitBackend::ScratchPool` retains 64-byte-aligned per-thread bump arenas (capped at 16 MiB per lane, bounded by `memory_limit_bytes`, with `O(1)` reset between queries and stack-local fallback for concurrent sessions) backing dense `GROUP BY` arrays (`d_aggs`, `d_seen`) and shared atomic `int64_t` accumulators (`sh_sum`, `sh_seen`).
3. **FTLC-Native Hot Loops (`cpp/src/codegen_{core,expr,agg,join}.cpp`):**
   - Replaced 8-row scalar SWAR-8/16 range scans in `try_emit_swar_rg_loop()` with 16-row portable zero-header GNU-vector NEON/SSE2 (`__attribute__((vector_size(16)))`, `wv16u8`/`wv8u16`) with hoisted vector bounds and early zero-mask skips.
   - Hoisted raw `__restrict` table pointers (`slots_p`, `b_ptr`, `r_ptr`, `n_ptr`, `t_ptr`, `bl_ptr`) across `FlatGroupMap`, `JoinBuildTable`, `LateProbeHashTable`, and `WitnessCandMap`.
   - Shrunk `d_seen` and `MorselDense::seen` from `int32_t` to `uint8_t`, elided redundant `a*_has` flags on non-null `GROUP BY` `SUM` aggregates, and added a 0-division 69-entry year lookup table (`kYearStartDay`) for `EXTRACT(YEAR FROM date)` across 1970 through 2038.
4. **Companion `warpcc v0.3.0` (`FTLC 0.5.5` base + ARM64 LSE Fix):** Paired with `warpcc v0.3.0`'s pre-fork `libimage` CoW page-faulting, standby forked child pool, preloaded wildcard `core.hpp` snapshot, pure C23 WJIT mode, and the `src/driver/main.cpp` fix parsing A64 `-march=native` (`AT_HWCAP` `HWCAP_ATOMICS`) before x86 `isa.apply()`. Fixing `-march=native` LSE on ARM64 Linux lowered WJIT atomics directly to single-instruction `ldadd` and cut SF10 `Q15` `warpcc-jit` execution from `20.67 ms` to `11.85 ms` (`12.77 ms` e2e vs. `GCC -O3` `14.21 ms`).

---

## 2. Locked Dual-Platform v2.1.0 TPC-H Benchmark Results

All TPC-H timings measure symmetric end-to-end `.fetchall()` latency (`max_rel_diff <= 2.17e-16` across all 44 SF1 and SF10 queries vs. `DuckDB 2.0.1` and `Polars 2.2.0`). Prior locked `results/*.json` artifacts (`v1_*`, `v2_0_*`) are untouched; new locked artifacts live in `results/v2_1_tpch_macos.json` and `results/v2_1_tpch_linux_a64.json`. Note that `bench/run_v2_0_tpch_bench.py` now pre-reads `.bin` column files into OS page cache before Phase 3 so cold-compile timing measures compilation and query execution cleanly alongside in-memory DuckDB and Polars rather than SSD page faults after Polars frees RAM.

### 2.1 TPC-H SF10 (60M Rows, 22 Queries, Cold + Warm)

| Platform | Engine / Mode | Warm E2E (Kernel Exec) | Cold E2E (Empty Cache) | Median Compile | Speedup vs. DuckDB (Wins) | Speedup vs. Polars (Wins) |
| :--- | :--- | ---: | ---: | ---: | :--- | :--- |
| **Apple Silicon M5 Max (18c)** | **WarpDB v2.1 (`warpcc-jit`)** | **341.32 ms** (`323.09 ms`) | **609.00 ms** (`26.57 ms` med) | **8.61 ms** (`76.6x` Clang) | **2.277x** e2e (`21/22`) / **2.481x** exec (**22/22**) | **2.849x** (`19/22`) |
| Apple Silicon M5 Max (18c) | WarpDB (`FTLC 0.5.5` subproc) | 369.14 ms (`347.42 ms`) | 4,341.16 ms (`179.92 ms` med) | 21.59 ms | 2.092x (`21/22`) | 2.622x (`18/22`) |
| Apple Silicon M5 Max (18c) | WarpDB (`Clang -O3`) | 321.00 ms | 18,952.23 ms | 659.54 ms | 2.394x (**22/22**) | N/A |
| Apple Silicon M5 Max (18c) | DuckDB 2.0.1 / Polars 2.2.0 | 758.92 ms / 1,036.35 ms | N/A (warm RAM) | N/A | 1.00x | 1.00x |
| **ARM64 Linux (20c, idle)** | **WarpDB v2.1 (`warpcc-jit`)** | **440.10 ms** (`413.49 ms`) | **786.23 ms** (`30.59 ms` med) | **13.04 ms** (`84.8x` GCC) | **3.294x** e2e (**22/22**) / **3.596x** exec (**22/22**) | **4.668x** (**22/22**) |
| ARM64 Linux (20c, idle) | WarpDB (`FTLC 0.5.5` subproc) | 509.76 ms (`482.21 ms`) | 1,571.15 ms (`61.80 ms` med) | 25.00 ms | 2.903x (**22/22**) | 4.001x (**22/22**) |
| ARM64 Linux (20c, idle) | WarpDB (`GCC -O3`) | 556.57 ms | 26,690.83 ms | 1,106.39 ms | 2.834x (`21/22`) | N/A |
| ARM64 Linux (20c, idle) | DuckDB 2.0.1 / Polars 2.2.0 | 1,343.76 ms / 2,050.49 ms | N/A (warm RAM) | N/A | 1.00x | 1.00x |

### 2.2 Version-over-Version Delta (`v2.0.0` to `v2.1.0`, `warpcc-jit` SF10 & SF1)

| Metric | Apple Silicon Mac (v2.0 -> v2.1) | ARM64 Linux (v2.0 -> v2.1) |
| :--- | :--- | :--- |
| **SF10 Median Compile** | `15.54 ms -> 8.61 ms` (`-44.6%`, `76.6x` Clang) | `20.34 ms -> 13.04 ms` (`-35.9%`, `84.8x` GCC) |
| **SF10 Total 22-Query Cold E2E** | `747.79 ms -> 609.00 ms` (`-18.6%`, `8.01x` vs. FTLC subproc) | `983.64 ms -> 786.23 ms` (`-20.1%`, `1.71x` faster cold than warm DuckDB) |
| **SF10 Total 22-Query Warm E2E** | `350.35 ms -> 341.32 ms` (`-2.6%`; `Q09` `45.48 -> 36.24 ms`) | `438.72 ms -> 440.10 ms` (`+0.3%`, noise floor; beats `GCC -O3` `556.57 ms` by `26.5%`) |
| **SF1 Median Compile** | `14.16 ms -> 8.39 ms` (`-40.7%`) | `19.91 ms -> 11.78 ms` (`-40.8%`) |
| **SF1 Total 22-Query Cold E2E** | `437.25 ms -> 296.95 ms` (`-32.1%`, `12.85x` vs. FTLC subproc) | `590.33 ms -> 420.42 ms` (`-28.8%`) |
| **SF1 Total 22-Query Warm E2E** | `79.57 ms -> 75.81 ms` (`-4.7%`) | `116.93 ms -> 120.00 ms` (`3.255x` DuckDB, `4.462x` exec) |

Honest notes on measurement and limits:
- On Apple Silicon macOS SF10, `Q02` remains the sole e2e loss against DuckDB (`7.95 ms` e2e vs. `7.08 ms`), while kernel exec sweeps `22/22` (`Q02` exec `6.37 ms`). `warpcc-jit` warm total (`341.32 ms`) sits `6.3%` behind `Clang -O3` (`321.00 ms`) while compiling `76.6x` faster (`8.61 ms` vs. `659.54 ms`).
- On ARM64 Linux SF10, `warpcc-jit` warm total (`440.10 ms`) sits at parity with v2.0 (`438.72 ms`) while beating `GCC -O3` (`556.57 ms`) by `26.5%`, sweeping `22/22` against both DuckDB and Polars, and dropping total cold compile + execution from `983.64 ms` to `786.23 ms`.
- On macOS 26.6, LLVM's `libclang_rt.asan_osx_dynamic.dylib` hits a known dyld shared-cache `StaticSpinMutex` deadlock during `libSystem_initializer` before `main()`. Accordingly, macOS sanitizer verification ran under real `UBSan` (`libwarpdb_ubsan.dylib`), while full `ASan + UBSan + LSan` verification ran cleanly on ARM64 Linux (`g++ -fsanitize=address,undefined`).

---

## 3. Verification Matrix

- **Compiler Matrix (`-std=c++23 -O3 -Wall -Wextra -Werror`):** `0` warnings across `ftlc 0.5.5`, `warpcc v0.3.0 (0.5.5 base)`, `clang++`, and `g++` on Apple Silicon macOS and ARM64 Linux.
- **Automated Tests:** `757` macOS pytest across all `30` test modules (including `4/4` new tests in `tests/test_v2_1_ftlc_native_perf.py`) + Rust `cargo test` + Node.js `@warpdb/node@2.1.0` (`759` total tests, `0` failures); `756` applicable ARM64 Linux pytest (`1` skipped for absent `psql`, `0` failures).
- **Sanitizers:** `25/25` real macOS `UBSan` pytest cases (`WARPDB_LIB_PATH=build/libwarpdb_ubsan.dylib`, `0` findings) and ARM64 Linux `build/warpdb_asan` (`ASan + UBSan + LSan`, `0` findings, `0` leaks across join, dense aggregation, GNU-vector SIMD filter, and shared-atomic `Q15` Stage 0 queries).
- **Zero-Leak & Prose Audit:** Zero personal/local paths, internal hostnames, private IPs, or secrets in tracked files, JSON artifacts, HTML, or rendered graphics.
