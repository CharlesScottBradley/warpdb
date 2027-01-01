# WarpDB v2.6.0 Verdict: Optional FTLC 0.6.1 CUDA GPU Tier (`warpcc-cuda`)

**Version:** `2.6.0`
**Dependencies:** `FTLC 0.6.1`, `warpcc v0.5.0` (MIT fork of FTLC 0.6.1; optional `warpcc-cuda-v0.5.0` Linux archive)
**License:** `MITNC-1.0` (source-available, SPDX `LicenseRef-MITNC-1.0`, Copyright 2026 Charles Scott Bradley)
**Locked Benchmark Artifact:** [`results/v2_6_cuda_linux_a64.json`](../../results/v2_6_cuda_linux_a64.json)

---

## Summary

WarpDB v2.6.0 introduces an optional, cost-gated CUDA GPU execution tier (`BackendTier::CudaJit`, backend tag `"warpcc-cuda"`) powered by FTLC 0.6.1's CUDA PTX backend via `warpcc v0.5.0`'s separate `warpcc-ptx` zygote and `libwarpcc_cuda.so`.

Key architectural properties verified in this release:
- **Zero hard CUDA link dependencies:** `build/warpdb`, `build/libwarpdb.{dylib,so}`, and `build/libwarpdb_adbc.{dylib,so}` link only standard system libraries (`libc`, `pthread`, `dl`). Both `libcuda.so.1` and `libwarpcc_cuda.so` are loaded exclusively via optional runtime `dlopen` on Linux.
- **Zero CUDA Toolkit at runtime:** `warpcc-ptx` emits PTX in memory and the NVIDIA driver links PTX to native `cubin` via `cuLinkCreate` / `cuLinkAddData(CU_JIT_INPUT_PTX)` / `cuLinkComplete` with L1 RAM (`CUfunction` LRU) and L2 disk (`<cache_dir>/cuda/<hash>.cubin`) caching.
- **Default `gpu = 'auto'` with zero OLTP overhead:** `CudaPlanner::try_plan()` runs a cheap operator and row-count pre-filter before calling `dlopen("libcuda.so.1")` or `cuInit(0)`. Small tables, OLTP queries, dense direct-array joins, and unsupported string/UDF/window/CTE plans stay on CPU WJIT with `0.00 ms` GPU probe or context-creation cost, and macOS / CPU-only Linux hosts fall back silently to CPU.
- **Strict post-fork safety:** `CudaJitBackend::probe_device()` never creates a CUDA context, and `CudaJitBackend` validates `owner_pid == getpid()` lazily only after a query clears cost gates, preserving clean `fork()` isolation for embedded servers such as PostgreSQL.
- **Four Phase 1 GPU operators:** Zero-header CUDA C++ codegen (`cpp/src/codegen_cuda.cpp`) covering `VEC_TOPK` (`VEC_DOT`, `VEC_L2`, `VEC_COSINE` over flat `LIST<FLOAT32>` with optional `WHERE`, NULL skipping, and block-level Top-K), high-cardinality `GroupByHashAgg` (1 or 2 integer/date/dict keys, sentinel and NULL key slots, native `atom.global.add.f64`, exact 128-bit `DECIMAL128` addition, `4x` overflow resize, and zero-matrix on-demand `std::partial_sort`), 2-kernel `SparseHashJoinAgg` (build + probe with exact duplicate-key multiplicity and fused global/grouped agg), and `ScanFilterGlobalAgg` (block-reduced `COUNT`, `SUM`, `AVG`, `MIN`, `MAX`, `DECIMAL128`, `FOR`, `DICT`, `SCALED`, `CONSTANT`, and `WALP0001` `ALP_F64`/`ALP_F32`).
- **Dual memory model:** Zero-copy direct `mmap` pointers with `cuMemAdvise(SET_READ_MOSTLY)` on unified ATS systems (such as NVIDIA Grace-Blackwell GB10) and an LRU device slab cache bounded by `gpu_memory_limit` on discrete PCIe GPUs, plus cooperative GPU cancellation via pinned zero-copy `cuMemHostAlloc(DEVICEMAP)` flags.
- **Arrow FixedSizeList (`+w:<dim>`) and zero-IPC CTAS:** Added native Arrow FixedSizeList import in `capi.cpp`, recursive `WarpType::LIST` slicing in `slice_shm_column()`, and a zero-IPC direct table-clone fast path for pure `CREATE TABLE dst AS SELECT * FROM src`.
- **Additive C ABI v2 preservation:** `WARPDB_C_ABI_VERSION` remains `2u`. Added `WARPDB_CAP_CUDA_JIT (1ULL << 7)` to `warpdb_capabilities()` (`0xFF`) along with additive exports `warpdb_set_gpu_mode()`, `warpdb_set_gpu_memory_limit()`, and `warpdb_set_warpcc_cuda_paths()`, plus SQL `SET`/`PRAGMA gpu` and `gpu_memory_limit`.

---

## Hardware Verification and End-to-End Benchmarks

Measured back-to-back on an ARM64 Linux host (20-core CPU + NVIDIA Blackwell GB10 `sm_121`, 48 SMs, unified ATS memory, driver-only `libcuda.so.1`, `warpcc v0.5.0` / `FTLC 0.6.1`). All 5 workloads ran under default `SET gpu = 'auto'`, routed automatically to `warpcc-cuda`, and matched CPU WJIT (`SET gpu = 'off'`) with exact parity. A 100K-row control query under `SET gpu = 'auto'` stayed on `warpcc-jit` CPU.

| Workload | Scale | CPU WJIT Warm Wall (ms) | GPU CUDA Warm Wall (ms) | GPU Cold Compile (ms) | Speedup (Warm Wall) | Parity |
| :--- | :--- | ---: | ---: | ---: | ---: | :--- |
| `VEC_TOPK` (`VEC_DOT`) | 1M x 128d | 8.65 | 7.93 | 21.17 | 1.09x | exact |
| `VEC_TOPK` (`VEC_COSINE`) | 250K x 768d | 17.83 | 16.00 | 30.63 | 1.11x | exact |
| `GroupByHashAgg` (1M groups) | 10M rows / 1M groups | 75.31 | 91.00 | 33.17 | 0.83x | exact |
| `SparseHashJoinAgg` (64-bit) | 10M probe x 1M build | 45.90 | 28.17 | 26.69 | 1.63x | exact |
| `ScanFilterGlobalAgg` (Q6) | 30M rows | 8.95 | 7.24 | 39.30 | 1.24x | exact |

Note: The live GB10 node carried concurrent background GPU memory load during this run; earlier uncontended single-operator runs on the same `sparse_join_10m_x_1m` workload measured `11.86 ms` GPU vs `46.30 ms` CPU (`3.90x`). Repeat parameterized queries hit the L1 `CUfunction` cache with `0.00 ms` compile time.

---

## Verification Matrix

- **Compiler warnings:** `0` warnings under `-std=c++23 -O3 -Wall -Wextra -Werror` across `warpcc v0.5.0`, `clang++`, and `g++`.
- **Link hygiene:** Verified via `otool -L` (macOS) and `ldd` (Linux) that `build/warpdb`, `build/libwarpdb.{dylib,so}`, and `build/libwarpdb_adbc.{dylib,so}` have zero hard link dependencies on `libwarpcc`, `libwarpcc_cuda`, `libcuda`, `libcudart`, or `libnvrtc`.
- **macOS ARM64:** Full pytest suite passed (including CPU fallback, C ABI v2 controls, Arrow FixedSizeList `+w:<dim>`, and zero-IPC CTAS), macOS `UBSan` (`0` findings), Rust `cargo test` passed, Node.js N-API `node --test` passed.
- **ARM64 Linux (GB10):** `tests/test_v2_6_cuda.py` (`9/9` passed, covering all 4 operators, `DECIMAL128`, `ALP_F64`/`ALP_F32`, NULL/sentinel keys, duplicate join keys, `auto_param` L1 cubin cache hit, post-fork multi-child isolation, and cooperative GPU cancel) and ARM64 Linux `ASan + UBSan` (`11/11` checks, `0` findings).
