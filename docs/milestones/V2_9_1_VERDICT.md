# WarpDB v2.9.1 Verification Verdict

**Release:** `WarpDB v2.9.1` (`MITNC-1.0`, source-available, SPDX `LicenseRef-MITNC-1.0`, Copyright 2026 Charles Scott Bradley)  
**Scope:** Pre-1.0 adversarial red-team remediation across out-of-core disk spill, IVF-PQ ANN indexing, CUDA Phase 2 and PTX socket IPC, SQL/type semantics, and cloud lakehouse HTTP/Iceberg/Avro I/O.  
**ABI Compatibility:** `WARPDB_C_ABI_VERSION == 2u`, `warpdb_capabilities() == 0xFFFFF` (zero breaking ABI or `.warpdb` v1-v5 on-disk format changes).

## Remediated Findings Summary

1. **Out-of-Core Spill & Multi-Stage Codegen:** Fixed big-endian `GSView::prefix` packing in `warp_spill_read_gs()`, replaced undeclared `g_spill_io_error` in `codegen_stage.cpp` with atomic `g_warp_runtime_error`, added RAII FD closing and cancellation checks in `warp_merge_ext_runs()`, gated `can_spill_radix()` against `FULL`/`RIGHT` outer joins, and accounted for actual `GSView::len` bytes in varlen radix spill flushes.
2. **IVF-PQ ANN Index & Metadata:** Hardened `IvfPqMmapView::open()` against header integer overflow and invalid `pq_ksub` codes, wired `try_execute_ivfpq_ann()` into `execute_multistage_plan()`, prevented `try_execute_tiny_eval()` from bypassing ANN indexes, gated ANN dispatch on exact table epoch and zero WAL mutations, added `NULLS FIRST` / partial-NULL tail fallback and `NaN > +Inf` ordering, extracted shared depth-aware `persist_table_indexes()`, added `v4_persist_indexes()`, and invalidated stale indexes on `VACUUM` and `ALTER TABLE DROP COLUMN`.
3. **CUDA Backend & Shared PTX Socket IPC:** Fixed the `warp_gpu_join_build` concurrent `jht_keys` visibility race with a SIMT-safe `atomicCAS`/`atomicExch` publish protocol, excluded `DICT_STRING` from GPU `OrderByTopK`, added `VecTopK` `NULLS FIRST` / partial-NULL CPU fallback, and hardened `compile_ptx_via_socket()` with `SOCK_CLOEXEC`, Linux `SO_PEERCRED` UID checks, 25-second monotonic `poll()` deadlines, and fail-closed CPU fallback without post-CUDA-context compiler forks.
4. **SQL Semantics & Types:** Fixed aggregate-less `ROLLUP`/`GROUPING SETS` `()` grand-total duplication, preserved `FETCH ... WITH TIES` across `GROUPING SETS` wrappers, replaced adjacent-only dedup in ordered `DISTINCT` aggregates with an open-addressed hash set, propagated invalid regex errors cleanly, added `BYTEA`/`INET` cases to `emit_unwrap_from_wn()`, formatted IPv4-mapped IPv6 `::ffff:a.b.c.d` hosts cleanly, and clamped `RANGE` `DATE` offsets.
5. **Cloud Lakehouse I/O, HTTP & Avro:** Propagated `allow_local_io` into `HttpSessionContext` to block Iceberg REST local path redirects when disabled, stripped `Authorization`/`Proxy-Authorization`/`Cookie` on cross-origin redirects, enforced delimiter-bounded secret scopes, percent-encoded S3 multipart `upload_id`, signed caller `x-amz-*` headers in SigV4, redacted presigned URLs in error messages, propagated transient HTTP/parse errors during Iceberg appends instead of resetting snapshots, rejected partitioned/mismatched-schema Iceberg appends and local symlinked `data/`/`metadata/` directories, and added 32-bit `Int` range and required record-field checks in `avro_mini.hpp`.

## Verification Gates

- **macOS ARM64 (`clang++` + `ftlc 0.6.1`):** `0` warnings under `-std=c++23 -O3 -Wall -Wextra -Werror`, `0` external link dependencies (`otool -L`), full pytest suite including `tests/test_v2_9_1_pre1_0_redteam.py`, Rust `cargo test`, Node `npm test`, and macOS `UBSan` (`0` findings).
- **ARM64 Linux (`g++` + `ftlc 0.6.1` + NVIDIA Blackwell GB10 `sm_121`):** `0` warnings, `0` external link dependencies (`ldd`), live GB10 CUDA + IVF-PQ + red-team regression tests, and Linux `ASan + UBSan` (`0` findings).
- **CI & Release:** `6/6` GitHub Actions CI jobs and `4/4` release builds green.
