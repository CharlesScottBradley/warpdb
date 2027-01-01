# WarpDB v2.8.0 Milestone Verdict

## Scope
WarpDB v2.8.0 delivers Wave 2 across three areas while preserving `WARPDB_C_ABI_VERSION == 2u`, `.warpdb` v1 through v5 backward compatibility, and zero external link dependencies:
1. CUDA GPU Tier Phase 2 (multi-table star joins up to 6 dimensions, filtered `VEC_TOPK` with up to 4 dimension joins and `1.0 - VEC_COSINE` / `-VEC_DOT` distance wrappers, GPU `GERMAN_STRING` and compressed-domain `STR_FSST` `GROUP BY`, and `OrderByTopK`).
2. Zero-dependency `.warpdb` mmap-able **IVF-PQ ANN Index** (`WIVF0001`, `CREATE INDEX ... USING ivfpq`, `DROP INDEX`, `SET`/`PRAGMA ann_nprobe`, CPU and CUDA GPU Stage 2 ADC LUT scan with exact FP32 rerank, tombstone filtering, and unindexed delta scan).
3. Shared CPU-only `warpcc-ptx` Unix socket IPC (`AF_UNIX` v2 protocol) so companion processes such as `pg_warp`'s background zygote can compile and cache CUDA PTX blobs centrally without mapping `libcuda` into a parent postmaster.

## Implemented Capabilities
1. **Additive C ABI v2 & Capability Discovery (`cpp/include/warpdb/warpdb_c.h`, `cpp/src/capi.cpp`):**
   - Preserved `WARPDB_C_ABI_VERSION == 2u` untouched and added bits 14 through 16 (`WARPDB_CAP_CUDA_PHASE2`, `WARPDB_CAP_IVFPQ_ANN`, `WARPDB_CAP_PTX_SOCKET`; `warpdb_capabilities() == 0x1FFFF`).
   - Added `warpdb_set_warpcc_ptx_socket(sess, sock_path)` and `warpdb_set_ann_nprobe(sess, nprobe)` with Python ctypes bindings in `src/warpdb/native.py`.
2. **Zero-Dependency IVF-PQ ANN Index (`cpp/include/warpdb/ivfpq_index.hpp`, `cpp/src/ivfpq_index.cpp`, `cpp/src/{parser,storage,v4_storage,runtime_ddl,runtime_exec}.cpp`):**
   - Implemented the 64-byte-aligned `WIVF0001` mmap format with deterministic k-means++ coarse centroid training, parallel residual PQ codebook training (`m` subquantizers, `k=256` byte codes), parallel CSR posting-list encoding, and strict bounds validation in `IvfPqMmapView::open()`.
   - Persisted `TableIndexMeta` inside both `table.meta.json` (v3/v5) and `manifest.json` (v4).
   - Added SQL `CREATE INDEX [IF NOT EXISTS] <name> ON <table> USING ivfpq (<col>) [WITH (lists=N, m=M, metric='cosine'|'l2'|'ip')]`, `DROP INDEX [IF EXISTS] <name> [ON <table>]`, and `SET`/`PRAGMA ann_nprobe`.
   - Routed unjoined vector top-K queries (`VEC_COSINE`, `1.0 - VEC_COSINE`, `VEC_L2`, `VEC_DOT`, `-VEC_DOT`) through `Session::try_execute_ivfpq_ann()` with exact FP32 candidate reranking, tombstone skipping, and exact scanning of any rows appended after `indexed_base_rows`.
3. **CUDA GPU Tier Phase 2 (`cpp/include/warpdb/cuda_backend.hpp`, `cpp/src/{codegen_cuda,cuda_backend}.cpp`):**
   - Extended `SparseHashJoinAgg` to multi-table star joins (up to 6 INNER dimension tables via `warp_gpu_join_build_0..J-1` and recursive probe chaining).
   - Extended `VecTopK` to support up to 4 INNER dimension joins with post-join filtering, duplicate-key detection (`jht_has_dup`), and `1.0 - VEC_COSINE` (`<=>`) and `-VEC_DOT` (`<#>`) score forms.
   - Added GPU string `GROUP BY` supporting both raw 16-byte Umbra `GERMAN_STRING` and compressed-domain `WFST0001` `STR_FSST` (hashing and comparing compressed FSST slices directly on GPU with unaligned-safe loads and single-row host decode for winning groups), plus fixed lexicographical `DICT_STRING` host ordering.
   - Added `CudaOpKind::OrderByTopK` (`K <= 256`, exact `NULLS FIRST`/`LAST` and `NaN` semantics) and `CudaJitBackend::search_ivfpq_gpu()` (`warp_gpu_ivfpq_scan`, 1 block per probed list with shared-memory ADC LUT).
   - Added `compile_ptx_via_socket()` AF_UNIX v2 client (`magic=0x574A4954`, `version=2`, `opt_level=(1<<16)|(sm_arch<<8)|3`) with transparent fallback to local `libwarpcc_cuda.so` / `warpcc-ptx`.

## Live NVIDIA GB10 (`sm_121`) Benchmarks (`results/v2_8_cuda_ann_linux_a64.json`)
Measured back-to-back on identical tables on a 20-core ARM64 Linux host with NVIDIA Blackwell GB10 (48 SMs, unified ATS memory, driver-only `libcuda.so.1`, zero CUDA Toolkit):

| Workload | CPU (`warpcc-jit` / `ivfpq-cpu`) Warm Wall | GPU (`warpcc-cuda` / `ivfpq-cuda`) Warm Wall | Speedup / Notes | Parity |
| :--- | ---: | ---: | :--- | :--- |
| **2M-Row High-Card `STR_FSST` `GROUP BY` (200K keys)** | 44.334 ms | **11.001 ms** (`10.815 ms` exec) | **4.03x** GPU win (compressed-domain FSST hashing) | exact |
| **250K x 128D IVF-PQ Cosine Top-10 (`lists=256, m=16, nprobe=16`)** | **0.557 ms** (`ivfpq-cpu`, `0.269 ms` exec) vs `1.971 ms` exact CPU | 4.435 ms (`ivfpq-cuda`) vs `1.731 ms` exact GPU | **3.54x** `ivfpq-cpu` vs exact CPU (`0.90` recall@10, `2.71 s` build) | recall 0.90 |
| **250K x 128D Filtered `VEC_TOPK` + Dim Join (`1.0 - VEC_COSINE`)** | 1.846 ms | **1.495 ms** (`1.100 ms` exec) | **1.23x** GPU win | exact |
| **5M-Row 4-Table Star Join + `GROUP BY`** | 1.752 ms | 3.370 ms (`3.046 ms` exec) | Exact 4-table GPU star join (`22.0 ms` compile) | exact |
| **5M-Row `ORDER BY score DESC LIMIT 100`** | **0.705 ms** | 39.155 ms (`gpu_mode='on'`) | Kept on CPU in `gpu_mode='auto'`; explicit `gpu_mode='on'` supported | exact |

Based on these measurements, `gpu_mode = 'auto'` routes `OrderByTopK` to CPU WJIT and only engages `ivfpq-cuda` automatically at `>= 5,000,000` indexed vectors so `auto` never regresses against `ivfpq-cpu` or CPU top-K heaps.

## Verification Gates
- **Compiler Warnings:** `0` warnings under `-std=c++23 -O3 -Wall -Wextra -Werror` across `ftlc 0.6.1`, `clang++` (macOS ARM64), and `g++` (Linux ARM64).
- **Dynamic Dependencies:** `otool -L` (macOS) and `ldd` (Linux) confirm zero CUDA or external link dependencies beyond libc, libstdc++/libc++, libm, pthread, and dl.
- **Test Suites:**
  - macOS ARM64: `test_v2_8_cuda_phase2_and_ivfpq.py`, `test_v2_7_sql_types.py`, `test_v2_6_cuda.py`, `test_m9_security_tx_dbapi_audit.py`, Rust `cargo test`, Node `node --test`, and macOS `UBSan` (`0` findings).
  - Linux ARM64 + NVIDIA Blackwell GB10: `37/37` passed (`test_v2_8_cuda_phase2_and_ivfpq.py`, `test_v2_6_cuda.py`, `test_v2_7_sql_types.py`) including live 4-table star join, `DICT_STRING` + `GERMAN_STRING`/`STR_FSST` `GROUP BY`, `OrderByTopK`, filtered `VEC_TOPK` + dim join, GPU `ivfpq-cuda`, and `AF_UNIX` v2 PTX socket IPC; Linux `ASan + UBSan` passed (`0` findings).
