# WarpDB v2.9.0 Milestone Verdict

## Scope
WarpDB v2.9.0 completes Wave 4A across two infrastructure pillars while preserving `WARPDB_C_ABI_VERSION == 2u`, `.warpdb` v1 through v5 backward compatibility, and zero external link dependencies beyond `libc`, `libm`, `pthread`, and `dl`:
1. Complete out-of-core disk spill across Grace hash joins, radix-partitioned aggregations, varlen external merge sort, and streaming `DISTINCT ON`.
2. Zero-dependency cloud lakehouse I/O (`gs://`, S3/R2/GCS `COPY TO` writes, Avro OCF encoding, writable Iceberg v2 append commits with column bounds, and Iceberg REST catalog reads and commits) plus dedicated session-scoped remote I/O and secret controls in C ABI v2.

## Implemented Capabilities
1. **Additive C ABI v2 & Capability Discovery (`cpp/include/warpdb/warpdb_c.h`, `cpp/src/capi.cpp`, `src/warpdb/native.py`):**
   - Preserved `WARPDB_C_ABI_VERSION == 2u` untouched and added bits 17 through 19 (`WARPDB_CAP_SPILL_V2`, `WARPDB_CAP_CLOUD_WRITE`, `WARPDB_CAP_ICEBERG_REST`; `warpdb_capabilities() == 0xFFFFF`).
   - Added `warpdb_set_allow_remote_io()`, `warpdb_get_allow_remote_io()`, `warpdb_set_secret()`, `warpdb_drop_secret()`, and `warpdb_export_iceberg()`.
2. **Complete Out-of-Core Disk Spill (`cpp/include/warpdb/{spill_codec,codegen_internal}.hpp`, `cpp/src/{codegen_core,codegen_join,codegen_agg,codegen_stage,runtime_exec}.cpp`):**
   - Added a shared length-prefixed binary spill codec (`SpillBufWriter`, `SpillBufReader`, `SpillFileGuard`, `WarpSpillWriter`, `WarpSpillReader`) handling scalars, `GERMAN_STRING` / `BYTEA` / `JSON`, and depth-bounded `WarpNested` (`LIST`/`STRUCT`), with bounded `GSArena` chunk sizing under `memory_limit` and zero-allocation `emit_col_valid_only()` for `COUNT(col)`.
   - Generalized Grace hash join spill to cover `INNER`, `LEFT`, `SEMI`, `ANTI`, `FULL`, and `RIGHT` joins, multi-key joins across all non-nested key types (`INT*`, `DATE32`, `TIMESTAMP*`, `FLOAT*`, `DECIMAL128`, `UUID`, `INTERVAL`, `INET`, `GERMAN_STRING`, `BYTEA`, `JSON`, `DICT_STRING`), multi-join pipelines, partition-local `GSArena` reclamation, and recursive 16-way salted sub-partitioning (`depth < 3`) for skewed heavy-hitter partitions.
   - Generalized radix-partitioned spilling `GROUP BY` to spill all group key types (`GERMAN_STRING`, `BYTEA`, `JSON`, `LIST`, `STRUCT`) and all aggregate kinds (`COUNT*`, `SUM`, `AVG`, `MIN`, `MAX`, `FIRST`, `LAST`, `COUNT_DISTINCT`, `STRING_AGG`, `ARRAY_AGG`, `JSONB_AGG`, `STDDEV_*`, `VAR_*`, `QUANTILE`, `ARG_MIN`, `ARG_MAX`, `CPP_UDAF`, `DISTINCT`, `FILTER`, in-aggregate `ORDER BY`) with streaming scan-buffer flushes and finalizer execution.
   - Extended external merge sort to spill varlen `OutputRow` rows (`GSView` and `WarpNested`) and perform streaming O(1)-memory `DISTINCT ON` deduplication during the K-way merge when `DISTINCT ON` keys match the `ORDER BY` prefix.
3. **Zero-Dependency Cloud Lakehouse I/O & Writable Iceberg v2 (`cpp/include/warpdb/{http_io,avro_mini,lakehouse_io,runtime}.hpp`, `cpp/src/{http_io,lakehouse_io,runtime_catalog,runtime_dml,runtime_exec}.cpp`):**
   - Added unified `http_request()` (`GET`/`HEAD`/`PUT`/`POST`/`DELETE`) and `http_put_file()` (with automatic S3 multipart upload above 64 MiB), `gs://` URL support (GCS XML HMAC SigV4 and OAuth2 Bearer `GOOGLE_ACCESS_TOKEN`), and automatic HTTP range-cache invalidation on writes.
   - Separated `Session::allow_remote_io_` from `allow_local_io_` and added session-scoped `set_secret()` / `drop_secret()` without persisting credentials to disk.
   - Added zero-dependency Avro OCF encoding (`write_avro_ocf()`), writable Iceberg v2 append commits (`export_iceberg_append()`, `COPY TO ... (FORMAT ICEBERG)`, `warpdb_export_iceberg()`) with Parquet data files, per-column lower/upper binary bounds, Avro manifests and manifest lists, atomic commits (`O_CREAT | O_EXCL` locally, `If-None-Match: *` on remote object stores, `assert-ref-snapshot-id` on Iceberg REST catalogs), and `rest+http://` / `rest+https://` Iceberg REST catalog read/write support.

## Verification Gates
- **Compiler Warnings:** `0` warnings under `-std=c++23 -O3 -Wall -Wextra -Werror` across `ftlc 0.6.1`, `clang++` (macOS ARM64), and `g++` (Linux ARM64).
- **Dynamic Dependencies:** `otool -L` (macOS) and `ldd` (Linux) confirm zero external link dependencies beyond libc, libstdc++/libc++, libm, pthread, and dl.
- **Test Suites:**
  - `tests/test_v2_9_spill_and_cloud_lakehouse.py`: `24/24` passed (`17/17` spill tests including 183-file skewed recursive Grace join, varlen/nested/finalizer spilling aggregation, varlen external merge sort, and streaming `DISTINCT ON` with zero temp leaks; `7/7` cloud lakehouse tests covering `gs://` SigV4 and OAuth2, `s3://` writes, local and remote writable Iceberg v2 time-travel + bounds, Iceberg REST catalog atomic commits, and C ABI v2 controls).
  - macOS ARM64: full pytest suite, Rust `cargo test`, Node `npm test`, and macOS `UBSan` (`0` findings).
  - Linux ARM64 + NVIDIA Blackwell GB10: `test_v2_9_spill_and_cloud_lakehouse.py`, `test_v2_8_cuda_phase2_and_ivfpq.py`, and Linux `ASan + UBSan` (`0` findings).
