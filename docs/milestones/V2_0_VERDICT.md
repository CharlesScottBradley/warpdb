# WarpDB v2.0.0 Architecture, Hardening Audit, and Cross-Platform Verdict

**Version:** `2.0.0` | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`, source-available) | **Author:** Charles Scott Bradley (Copyright 2026)
**Verdict:** **PASS** (unified `WarpHostCtx` in-process JIT execution via optional runtime-`dlopen` `libwarpcc` v0.2.0, L1 RAM + L2 disk `WJIT0001` cache, session-owned `MmapCache`, content-hashed `.rodata` tiny-dimension baking, zero-null row-group stats propagation, fused SIMD `VEC_TOPK`, and full Waves 1A through 4 security and correctness hardening verified with `0` warnings, `0` sanitizer findings, and idle dual-platform benchmarks).

---

## 1. Architecture Summary

WarpDB v1.x compiled every query into a standalone executable on disk, spawned a subprocess, and passed results over pipes or shared memory. On Apple Silicon macOS, spawning any freshly linked Mach-O binary incurred roughly `120` to `180 ms` of OS-enforced `amfid` signature validation on first execution, which made cold ad-hoc queries slower than warm vectorized engines even though FTLC itself compiled the query in `~20 ms`.

WarpDB v2.0 removes that subprocess boundary while keeping standalone executables (`warpdb compile`), stock `ftlc 0.5.0`, and `clang++`/`g++` fallback intact:

1. **Unified `WarpHostCtx` Kernel ABI (`cpp/include/warpdb/host_ctx.hpp`, `cpp/src/codegen_*.cpp`):** Query codegen emits a single `extern "C" int32_t warp_exec(WarpHostCtx* ctx)` entrypoint that receives mapped table pointers, bind parameters, active row-group lists, cancellation pointers, and output callbacks directly from the host `Session`.
2. **Clean 3-Tier `ExecutionBackend` (`cpp/include/warpdb/exec_backend.hpp`, `cpp/src/jit_backend.cpp`):**
   - **Tier 0 (`eval`):** In-process flat evaluator for small tables (`<= 8,192` rows, `0` compiles).
   - **Tier 1 (`warpcc-jit`, default when `libwarpcc` is present):** Optional runtime `dlopen` (`RTLD_NODELETE`) of `libwarpcc.{dylib,so}` (vendored MIT C header `cpp/include/warpdb/warpcc_jit.h`, zero link-time dependency). Compiles C++23 through a pre-warmed compiler zygote into an in-memory `WJIT0001` relocatable blob, loads it via sanctioned `MAP_JIT` (`pthread_jit_write_protect_np` + `sys_icache_invalidate`) on macOS ARM64 or strict W^X `mmap`/`mprotect` on Linux, caches live modules in L1 RAM and blobs in L2 disk (`0` `.cpp` files written), and runs parallel stages on a persistent cache-line-padded `WarpJitThreadPool`.
   - **Tier 2 (`ftlc` / `warpcc` / `clang` / `gcc` subprocess):** Persistent `--serve` worker backend used when `libwarpcc` is absent or explicitly requested.
3. **Host `MmapCache` (`cpp/include/warpdb/mmap_cache.{hpp,cpp}`):** Session-owned LRU cache of read-only column mappings (`stat` inode/size/mtime validated and invalidated on DML/rollback) using an advisory high-VA hint (`0x2000000000ULL`) on macOS ARM64 so table mappings never crowd the `+/- 2 GiB` `MAP_JIT` slab reach.
4. **Content-Hashed `.rodata` Tiny-Dimension Baking & Zero-Null Row-Group Propagation (`cpp/src/codegen_core.cpp`, `cpp/src/planner.cpp`):** Session queries embed static tiny dimensions (`<= 256` rows, such as `region` and `nation`) directly into `.rodata` keyed by data content hash (invalidated automatically on DML/rollback; omitted from portable `warpdb compile` binaries). Row-group null statistics propagate into codegen to elide per-row validity checks when a column has zero nulls.
5. **Fused SIMD `VEC_TOPK` (`cpp/src/{parser,planner,codegen_core,codegen_expr,codegen_agg,runtime_eval}.cpp`):** Recognizes `ORDER BY vec_dot / vec_l2 / vec_cosine / array_dot_product / array_distance / array_cosine_similarity ... LIMIT K` (with optional `WHERE` filters) and fuses predicate filtering, NEON/AVX2 vector distance, and a per-thread K-element heap into one scan pass.

---

## 2. Adversarial Audit Hardening (Waves 1A through 4 + Pre-Release Fixes)

Between initial v2.0 integration and release, four adversarial audit waves plus cross-platform sanitizer and stress testing caught and fixed real defects across both `warpcc v0.2.0` and `WarpDB v2.0.0`:

- **Compiler & JIT Runtime (`warpcc v0.2.0`, commit `8299ef3`):** Routed WJIT heap allocations to host allocator, fixed `WJIT` Linux threads to launch via host glibc `pthread_create` (`__ftl_wjit_thread_tramp`) so glibc TLS/free never crashes on a raw `clone()` thread, expanded `[[warpdb::udf]]` compile-time policy to `45/45` blocked vectors (including `[[warpdb::arena]]` spoofing, digraph breakouts, brace/paren-init globals, inline `asm`), and added per-call TLS cleanup.
- **Storage, Concurrency, & Memory Safety (`WarpDB`):** Fixed v4 WAL torn-tail truncation recovery and cross-process `.tx.lock` locking, hardened `MmapCache` and ephemeral SHM FD reuse against stale aliasing, overrode `__ftl_free_later` inside `WarpCallGuard` to eliminate a `262 KiB` LSan report, fixed `Codegen::emit_expr` stack frame size under ASan (splitting the 1,460-line switch into `__attribute__((noinline))` per-kind helpers reduced per-frame stack usage from `170 KiB` to `< 8 KiB`), and replaced the shared generation counter in `WarpJitThreadPool` with cache-line-padded per-worker generation slots to eliminate a mixed-thread-count quiescence race before module unload.
- **Protocol, Packaging, & Dynamic IPC:** Replaced fixed `64`-parameter / `8 KiB` `--serve` IPC buffers with dynamic parameter framing, hardened `pgwire --no-local-io` and HTTP/S3 SSRF checks, linked `libwarpdb_adbc` dynamically against `libwarpdb` (`@loader_path` / `$ORIGIN`) to cut duplicate wheel weight, and aligned Python and C++ compiler resolution to prefer `~/.ftlc/bin/`.

---

## 3. Idle Dual-Platform v2.0 Benchmark Results

All TPC-H and `VEC_TOPK` timings measure symmetric end-to-end `.fetchall()` latency on idle hosts (`max_rel_diff <= 2.17e-16` across all 44 SF1 and SF10 queries vs. `DuckDB 2.0.1`; `max_score_diff <= 1.53e-5` float32 vs. `NumPy 2.5.5`). All prior locked `results/*.json` artifacts remain untouched.

### 3.1 TPC-H SF10 (60M Rows, 22 Queries, Cold + Warm)

| Platform | Engine / Mode | Warm E2E (Kernel Exec) | Cold E2E (Empty Cache) | Median Compile | Speedup vs. DuckDB (Wins) | Speedup vs. Polars (Wins) |
| :--- | :--- | ---: | ---: | ---: | :--- | :--- |
| **Apple Silicon M5 Max (18c, idle)** | **WarpDB v2.0 (`warpcc-jit`)** | **350.35 ms** (`328.91 ms`) | **747.79 ms** (`32.70 ms` med) | **15.54 ms** (`43.7x` Clang) | **2.605x** e2e (`21/22`) / **2.870x** exec (**22/22**) | **3.135x** (`20/22`) |
| Apple Silicon M5 Max (18c, idle) | WarpDB (`FTLC 0.5.0` subproc) | 408.70 ms (`383.90 ms`) | 4,902.57 ms (`227.18 ms` med) | 22.77 ms | 2.200x (`21/22`) | 2.608x (`19/22`) |
| Apple Silicon M5 Max (18c, idle) | WarpDB (`Clang -O3`) | 337.59 ms | 19,801.70 ms | 678.57 ms | 2.628x (`21/22`) | N/A |
| Apple Silicon M5 Max (18c, idle) | DuckDB 2.0.1 / Polars 2.2.0 | 875.57 ms / 1,146.41 ms | N/A (warm RAM) | N/A | 1.00x | 1.00x |
| **ARM64 Linux (20c, idle)** | **WarpDB v2.0 (`warpcc-jit`)** | **438.72 ms** (`411.86 ms`) | **983.64 ms** (`35.67 ms` med) | **20.34 ms** (`55.7x` GCC) | **3.271x** e2e (**22/22**) / **3.600x** exec (**22/22**) | **4.656x** (**22/22**) |
| ARM64 Linux (20c, idle) | WarpDB (`FTLC 0.5.0` subproc) | 521.20 ms (`492.83 ms`) | 1,575.66 ms (`61.42 ms` med) | 25.98 ms | 2.843x (**22/22**) | 3.974x (**22/22**) |
| ARM64 Linux (20c, idle) | WarpDB (`GCC -O3`) | 558.71 ms | 26,272.42 ms | 1,132.11 ms | 2.772x (`21/22`) | N/A |
| ARM64 Linux (20c, idle) | DuckDB 2.0.1 / Polars 2.2.0 | 1,325.26 ms / 2,038.34 ms | N/A (warm RAM) | N/A | 1.00x | 1.00x |

Key observations from SF10:
- On both Apple Silicon macOS (`747.79 ms` vs. `875.57 ms`) and ARM64 Linux (`983.64 ms` vs. `1,325.26 ms`), a 100% cold empty-cache run of WarpDB v2.0 across all 22 SF10 queries finishes faster than warm in-memory DuckDB and warm in-memory Polars.
- Compared with `v1.5.1` (`384.87 ms` macOS / `517.04 ms` Linux), warm SF10 e2e latency dropped by `9.0%` on macOS and `15.1%` on ARM64 Linux.
- On Apple Silicon macOS, `Q02` is the sole e2e non-win against DuckDB (`8.15 ms` e2e / `7.02 ms` exec vs. DuckDB `7.36 ms`); kernel execution sweeps `22/22`. On ARM64 Linux, `warpcc-jit` sweeps `22/22` against both DuckDB and Polars and runs `21.5%` faster than `GCC -O3` (`438.72 ms` vs. `558.71 ms`).
- On macOS SF1 (6M rows, 22 queries), `warpcc-jit` finishes in `79.57 ms` warm e2e (`64.84 ms` exec, `2.718x` vs. DuckDB `166.23 ms`, `21/22`) and `437.25 ms` cold e2e (`17.16 ms` median cold, `14.16 ms` median compile, `9.91x` geomean faster cold and `11.38x` less cold overhead than FTLC subprocess `4,165.36 ms`). On ARM64 Linux SF1, `warpcc-jit` finishes in `116.93 ms` warm e2e (`3.127x` vs. DuckDB `269.32 ms`, `21/22`, `4.324x` vs. Polars `376.60 ms`) and `590.33 ms` cold e2e (`25.01 ms` median cold, `19.91 ms` median compile).

### 3.2 Fused SIMD `VEC_TOPK` (100K Rows x 128-Dim `float32`, Top-10)

| Workload | Platform | WarpDB v2.0 JIT Warm E2E (Exec) | JIT Cold E2E | DuckDB `FLOAT[128]` | DuckDB `LIST` | NumPy 2.5.5 | Speedup vs. DuckDB / NumPy |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | :--- |
| **Filtered Cosine Top-10 (20%)** | Mac M5 Max (18c) | **0.563 ms** (`0.195 ms`) | 22.86 ms | 4.198 ms | 3.586 ms | 1.711 ms | **7.45x** DuckDB / **3.04x** NumPy |
| **Filtered L2 Top-10 (15%)** | Mac M5 Max (18c) | **0.509 ms** (`0.146 ms`) | 18.94 ms | 3.505 ms | 2.935 ms | 1.442 ms | **6.89x** DuckDB / **2.84x** NumPy |
| **Unfiltered Dot Top-10 (100%)** | Mac M5 Max (18c) | **0.799 ms** (`0.420 ms`) | 18.45 ms | 6.371 ms | 4.917 ms | 0.692 ms | **7.98x** DuckDB / 0.87x NumPy |
| **Filtered Cosine Top-10 (20%)** | ARM64 Linux (20c) | **0.835 ms** (`0.399 ms`) | 58.06 ms | 6.555 ms | 5.826 ms | 2.047 ms | **7.85x** DuckDB / **2.45x** NumPy |
| **Filtered L2 Top-10 (15%)** | ARM64 Linux (20c) | **0.724 ms** (`0.263 ms`) | 28.78 ms | 6.071 ms | 5.316 ms | 1.841 ms | **8.38x** DuckDB / **2.54x** NumPy |
| **Unfiltered Dot Top-10 (100%)** | ARM64 Linux (20c) | **0.996 ms** (`0.570 ms`) | 50.58 ms | 12.810 ms | 8.706 ms | 0.688 ms | **12.86x** DuckDB / 0.69x NumPy |

Honest note on unfiltered dot product and Linux cold compile: on 100% unfiltered dot products with no predicate selectivity, NumPy delegates directly to dense BLAS GEMV (`0.69 ms`), beating WarpDB's per-row scan (`0.80 ms` Mac / `1.00 ms` Linux) while WarpDB leads on filtered queries (`2.45x` to `3.04x` faster than NumPy) because non-matching rows are skipped before any dot product runs. On Linux `VEC_TOPK` cold compile (`28.8` to `58.1 ms`), the first call includes one-time `libwarpcc` zygote startup (`~15 ms`) plus vector loop compilation, whereas `ftlc` subprocess does not incur macOS `amfid` delay (`22 ms` cold on Linux vs. `150 ms` on macOS).

---

## 4. Goal 1 Kill-Gate Scorecard

| Gate | Requirement | Measured Result | Verdict |
| :--- | :--- | :--- | :--- |
| **G1.1 Cold Ad-Hoc Latency (macOS)** | Eliminate `amfid` subprocess tax (`>= 5x` cold speedup vs. FTLC subprocess) | `9.91x` geomean SF1 (`11.38x` less overhead, `17.16 ms` med cold); `7.24x` geomean SF10 (`11.31x` less overhead, `747.8 ms` cold < warm DuckDB `875.6 ms`) | **PASS** |
| **G1.2 Warm Execution Non-Regression** | Match or beat v1.5.1 SF10 warm e2e on both hosts | Mac `350.35 ms` (`-9.0%` vs. `384.87 ms`, `2.605x` DuckDB); Linux `438.72 ms` (`-15.1%` vs. `517.04 ms`, `3.271x` DuckDB `22/22`) | **PASS** |
| **G1.3 Zero-Disk L1/L2 Cache & MmapCache** | `0` `.cpp` files written on JIT path; DML/rollback invalidation exact | Verified in `test_v2_0_inproc_jit_and_vec.py` (`0` `.cpp` files, L2 disk reload `0.0 ms` compile, `0` FD leaks, rollback exact) | **PASS** |
| **G1.4 Fused SIMD `VEC_TOPK`** | `>= 3x` faster than DuckDB `FLOAT[128]` with exact top-K parity | `6.89x` to `7.98x` Mac (`2.84x` to `3.04x` NumPy filtered); `7.85x` to `12.86x` Linux (`2.45x` to `2.54x` NumPy filtered) | **PASS** |
| **G1.5 Optional Runtime `dlopen` & Fallback** | Zero link-time dependency on `libwarpcc`; full CI passes without `ftlc`/`warpcc` | `make all` links only libc/pthread/dl; `libwarpdb_adbc` dynamically links `libwarpdb`; 6/6 cross-arch CI passes on `g++`/`clang++` | **PASS** |
| **G1.6 Sanitizer, Security, & Leak Gate** | `0` warnings, `0` ASan/UBSan/LSan findings, `45/45` UDF vectors blocked, `0` path leaks | `0` `-Werror` warnings across 4 compilers; `11/11` audit + `124/124` sanitizer pytest (`0` findings); `0` LSan leaks; `0` leaks in repo/JSON/HTML | **PASS** |

---

## 5. Verification Matrix

- **Compiler Matrix (`-std=c++23 -O3 -Wall -Wextra -Werror`):** `0` warnings across `ftlc 0.5.0`, `warpcc v0.2.0 (0.5.0 base)`, `clang++`, and `g++` on Apple Silicon macOS and ARM64 Linux.
- **Automated Tests:** `753` macOS pytest across all `29` test modules + Rust `cargo test` + Node.js `node --test` (`755` total tests, `0` failures); `752` applicable ARM64 Linux pytest (`1` skipped for absent `psql`, `0` failures).
- **Sanitizers:** `11/11` `run_sanitizer_audit.py` checks (`0` findings) on macOS UBSan and ARM64 Linux ASan+UBSan, `0` bytes leaked under standalone `warpdb_asan` (`detect_leaks=1`), plus `124/124` targeted v2.0/Waves 2-4/nested/TPC-H tests passing under both macOS UBSan and ARM64 Linux ASan+UBSan.
- **Packaging:** Isolated self-contained wheels built and verified on macOS (`warpdb-2.0.0-py3-none-macosx_26_0_arm64.whl`) and ARM64 Linux (`warpdb-2.0.0-py3-none-linux_aarch64.whl`), alongside Rust `warpdb-rs` (`2.0.0`), Node.js `@warpdb/node` (`2.0.0`), and Homebrew `Formula/warpdb.rb` (`2.0.0`).
- **Cloud Spend:** `$0.00`.
