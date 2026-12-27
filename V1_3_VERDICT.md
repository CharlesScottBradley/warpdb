# WarpDB v1.3.0 Verdict: Cross-Arch CI, Native x86_64 AVX2 Validation, Nested Columnar Types, Delta Lake & Apache Iceberg Readers, ADBC 1.1.0 + Flight, & Rust / Node.js Bindings

**Version:** `WarpDB 1.3.0` | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`, Copyright 2026 Charles Scott Bradley; upstream `cpp/include/warpdb/adbc.h` Apache-2.0 preserved) | **Cloud Spend:** `$0.00`

## Executive Verdict: PASS (All Track 3 & Track 4 Kill Gates PASS Across 3 Architectures)

WarpDB `v1.3.0` completes both Track 3 (cross-architecture CI stabilization, Rosetta `linux/amd64` `warpcc` self-host verification, and live native `x86_64` AVX2 TPC-H validation) and Track 4 (nested columnar types `LIST`/`STRUCT`/`MAP`, open lakehouse Delta Lake and Apache Iceberg readers, standard C Arrow ADBC 1.1.0 driver and Arrow Flight RPC server, and zero-registry-dependency Rust and Node.js bindings) with zero flat-query performance regression, zero compiler warnings under `-Wall -Wextra -Werror`, and zero sanitizer findings across 8 audit suites.

### Kill-Gate Scorecard

| Gate | Criterion | Measured Result | Verdict |
| :--- | :--- | :--- | :--- |
| **G3-1 (Cross-Arch CI)** | `6/6` GREEN on `.github/workflows/ci.yml` (`ubuntu-latest x86_64`, `ubuntu-24.04-arm`, `macos-15` build+test and ASan/UBSan). | Track 3 `WarpDB CI` run `52072704094` achieved `6/6` GREEN; Track 4 `v1.3.0` expands CI to cover nested types, Delta/Iceberg, ADBC/Flight, `warpdb-rs` (`cargo test`), `@warpdb/node` (`node --test`), and 8-check ASan/UBSan/LSan. | **PASS** |
| **G3-2 (Local `x86_64` & Native AVX2 Bench)** | `warpcc` `x64-linux` bit-exact self-host + plugin/parity verification in `linux/amd64`; native `x86_64` AVX2 SF1 TPC-H locked with `22/22` parity and `0` path leaks. | Local `linux/amd64` Docker verification (`scripts/verify_x64_docker.sh`): bit-exact `stage2 == stage3` (`27,137,552 B`), all 7 plugins pass (`25/25` UDF attacks blocked), `50/50` WarpDB parity tests pass. Native GitHub `x86_64` AVX2 2c run `52073704445` (`results/v1_3_tpch_linux_x64.json`): `22/22` parity (`max_diff <= 6.9e-18`), `WarpDB (FTLC)` = **`504.97 ms`** (**`2.778x`** vs. DuckDB `1,214.56 ms` `21/22`, **`3.352x`** vs. Polars `1,603.17 ms` `22/22`), `WarpDB (GCC -O3)` = `492.76 ms` (`2.988x`), `18.3x` faster compile (`81.86` vs. `1,499.42 ms`). | **PASS** |
| **G4-1 (Nested Types `.warpdb` v5)** | `LIST`/`STRUCT`/`MAP` across `.warpdb` v5, Dremel Parquet R/W, nested JSON, Arrow C Data Interface, `UNNEST`, `ARRAY_AGG`, `STRUCT` leaf pushdown, and `0%` flat-query overhead. | All nested operations verified against DuckDB (`tests/test_v1_3_nested_types.py`, `0` failures). Deleting sibling struct field files on disk proves true `STRUCT` leaf projection pushdown; generated C++ inspection confirms `0` `WarpNested` lines emitted on flat queries and pushed-down scalar struct fields. | **PASS** |
| **G4-2 (Delta Lake & Apache Iceberg)** | Native `delta_scan()` and `iceberg_scan()` with multi-commit logs, checkpoints, pure-C++23 Avro OCF (`deflate`/`snappy`/`zstd`), time travel, partition/stats pruning over local + S3 SigV4, and explicit delete/DV rejection. | Verified end-to-end against official `deltalake` and `pyiceberg` writers (`tests/test_v1_3_lakehouse.py`) locally and over mock-S3 SigV4 `httpfs` (proving pruned Parquet partitions are never requested over HTTP), with explicit errors on Delta `deletionVectors` and Iceberg delete files (`content == 1`). | **PASS** |
| **G4-3 (ADBC 1.1.0 & Arrow Flight)** | Standard C `libwarpdb_adbc.{dylib,so}` (Apache-2.0 `adbc.h`) verified with `adbc-driver-manager` and `polars.read_database`, bundled in wheels, plus `warpdb flight` Arrow Flight RPC server. | `build/libwarpdb_adbc.{dylib,so}` compiles with `0` warnings, passes `adbc-driver-manager` DBAPI, `polars.read_database`, prepared statements, bulk ingest, metadata, transactions, nested Arrow streams, isolated wheel smoke test, and ASan/UBSan/LSan C++ harness (`tests/test_v1_3_adbc_flight.py`). `WarpFlightServer` verified with `pyarrow.flight.FlightClient`. | **PASS** |
| **G4-4 (Rust & Node.js Bindings)** | Zero-registry-dependency `bindings/rust` (`warpdb-rs`, `MITNC-1.0` `license-file = "LICENSE"`) and `bindings/node` (`@warpdb/node`, `MITNC-1.0` `"SEE LICENSE IN LICENSE"`), compiling cleanly with integration tests passing. | Rust `cargo test` builds in `< 1 s` and passes full SQL, DML, transaction, nested type, Arrow C export, and inline C++23 UDF integration test. Node.js N-API `node scripts/build_addon.mjs && node --test test/basic.test.mjs` compiles with `-Wall -Wextra -Werror` and passes with zero `node-gyp` or npm dependencies. | **PASS** |
| **G4-5 (Zero Regression & Release Audit)** | Dual-platform full pytest (`0` regressions), `2,100/2,100` fuzz, `44/44` `--diff-opt`, `8/8` ASan/UBSan/LSan (`0` findings), idle SF1+SF10 benchmarks with `0%` regression, zero leaks. | **macOS 18c:** `682/682` pytest PASS, `8/8` UBSan (`0` findings), `warpcc` SF10 = **`333.84 ms`** (new idle record, `2.360x` vs. DuckDB, `3.169x` vs. Polars `22/22`; Clang `299.30 ms` `22/22`). **ARM64 Linux 20c:** `681/681` applicable pytest PASS (`1` skipped for absent `psql`), `8/8` ASan+UBSan+LSan (`0` leaks, `0` findings), `warpcc` SF10 = **`500.58 ms`** (**`3.178x`** vs. DuckDB `22/22`, **`4.263x`** vs. Polars `22/22`, beats `GCC -O3` `507.06 ms` at `42.9x` faster compile). Zero path leaks across all artifacts. | **PASS** |

---

## Cross-Architecture 22-Query TPC-H Summary (`v1.3.0` Locked Artifacts)

Locked files: [results/v1_3_tpch_macos.json](results/v1_3_tpch_macos.json), [results/v1_3_tpch_linux_a64.json](results/v1_3_tpch_linux_a64.json), and [results/v1_3_tpch_linux_x64.json](results/v1_3_tpch_linux_x64.json). All prior locked artifacts (`m*`, `v1_*`, `v1_1_*`, `v1_2_*`, `warpcc_neon_*`) remain untouched. Every query verified to `<= 2.2e-16` max relative numeric diff against warm in-memory `DuckDB 2.0.1` and `Polars 2.2.0` (`all_single_binary_fused = true`, `temp_dirs_used = 0`).

| Architecture & Scale | Engine / Backend | Total Warm (ms) | Geomean vs. DuckDB | Wins vs. DuckDB | Geomean vs. Polars | Median Compile (ms) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: |
| **ARM64 Linux 20c SF10 (Idle)** | **WarpDB (`warpcc`)** | **`500.58`** | **`3.178x`** | **`22 / 22`** | **`4.263x`** (**`22/22`**) | **`22.68`** (`42.9x` vs. GCC) |
| **ARM64 Linux 20c SF10 (Idle)** | WarpDB (`ftlc 0.4.24`) | `513.54` | `3.127x` | **`22 / 22`** | `4.196x` (**`22/22`**) | **`22.29`** (`43.6x` vs. GCC) |
| **ARM64 Linux 20c SF10 (Idle)** | WarpDB (`g++ -O3`) | `507.06` | `3.293x` | **`22 / 22`** | n/a | `972.89` |
| **ARM64 Linux 20c SF10 (Idle)** | `DuckDB 2.0.1` / `Polars 2.2.0` | `1,386.19` / `2,035.52` | `1.000x` | baseline | `1.000x` | `0.0` |
| **ARM64 Linux 20c SF1 (Idle)** | **WarpDB (`warpcc`)** | **`124.53`** | **`3.826x`** | `20 / 22` | **`4.609x`** (`21/22`) | **`24.27`** (`37.5x` vs. GCC) |
| **ARM64 Linux 20c SF1 (Idle)** | WarpDB (`ftlc 0.4.24`) | `126.55` | `3.656x` | `20 / 22` | `4.404x` (`21/22`) | `24.23` |
| **ARM64 Linux 20c SF1 (Idle)** | WarpDB (`g++ -O3`) | `129.41` | `3.414x` | **`22 / 22`** | n/a | `909.75` |
| **ARM64 Linux 20c SF1 (Idle)** | `DuckDB 2.0.1` / `Polars 2.2.0` | `318.18` / `398.37` | `1.000x` | baseline | `1.000x` | `0.0` |
| **Apple Silicon macOS 18c SF10 (Idle)** | **WarpDB (`warpcc`)** | **`333.84`** | **`2.360x`** | `21 / 22` | **`3.169x`** (**`22/22`**) | **`21.70`** (`27.3x` vs. Clang) |
| **Apple Silicon macOS 18c SF10 (Idle)** | WarpDB (`ftlc 0.4.24`) | `352.06` | `2.278x` | `21 / 22` | `3.059x` (**`22/22`**) | **`20.25`** (`29.2x` vs. Clang) |
| **Apple Silicon macOS 18c SF10 (Idle)** | WarpDB (`clang++ -O3`) | **`299.30`** | **`2.627x`** | **`22 / 22`** | n/a | `591.39` |
| **Apple Silicon macOS 18c SF10 (Idle)** | `DuckDB 2.0.1` / `Polars 2.2.0` | `759.84` / `1,096.56` | `1.000x` | baseline | `1.000x` | `0.0` |
| **Apple Silicon macOS 18c SF1 (Idle)** | WarpDB (`ftlc 0.4.24`) | `82.91` | `2.403x` | `20 / 22` | `2.754x` (`20/22`) | `20.54` |
| **Apple Silicon macOS 18c SF1 (Idle)** | WarpDB (`warpcc`) | `88.77` | `2.124x` | `20 / 22` | `2.434x` (`19/22`) | `24.05` |
| **Apple Silicon macOS 18c SF1 (Idle)** | WarpDB (`clang++ -O3`) | `72.61` | `2.880x` | `21 / 22` | n/a | `572.97` |
| **Apple Silicon macOS 18c SF1 (Idle)** | `DuckDB 2.0.1` / `Polars 2.2.0` | `158.75` / `179.87` | `1.000x` | baseline | `1.000x` | `0.0` |
| **x86_64 Linux AVX2 2c SF1 (Native CI)** | **WarpDB (`ftlc 0.4.24`)** | **`504.97`** | **`2.778x`** | `21 / 22` | **`3.352x`** (**`22/22`**) | **`81.86`** (`18.3x` vs. GCC) |
| **x86_64 Linux AVX2 2c SF1 (Native CI)** | WarpDB (`g++ -O3`) | `492.76` | `2.988x` | `21 / 22` | n/a | `1,499.42` |
| **x86_64 Linux AVX2 2c SF1 (Native CI)** | `DuckDB 2.0.1` / `Polars 2.2.0` | `1,214.56` / `1,603.17` | `1.000x` | baseline | `1.000x` | `0.0` |

---

## Bugs Found & Fixed During Stage 4 Verification

1. **Virtual Stage Column Validity Regression (`cpp/src/codegen_expr.cpp`):**
   - Caught immediately by the full 682-test suite (`test_fuzz_06_ctes_subqueries_setops_100` and 4 `sqllogictest` CTE/derived-table cases).
   - When adding `parent_valid_files` for `STRUCT` field pushdown, `ColRef` checked `cm->has_nulls && !cm->valid_file.empty()`, which accidentally skipped `_v` checks for virtual in-RAM `StageOut` columns (whose `cm->has_nulls` is `true` while `cm->valid_file` is empty).
   - Fixed to match `codegen_core.cpp`'s `cm->has_nulls && (!cm->valid_file.empty() || is_virt)` check and guarded the O(1) `LIST_LEN` fast path against virtual/pushed-down columns. All 208 affected tests and all 2,100 differential fuzzer queries passed on both platforms immediately after.
2. **Non-Trivial `FlatGroupMap` `std::memset` UB on `ARRAY_AGG` & Nested Keys (`cpp/src/codegen_agg.cpp`, `cpp/src/codegen_join.cpp`):**
   - Caught by GitHub Actions `ubuntu-latest` (`x86_64`, GNU `libstdc++` `g++` + ASan) where `std::string` SSO stores a non-zero internal self-pointer (`_M_dataplus._M_p`).
   - `Codegen::agg_is_all_zero_init()` did not return `false` for `ARRAY_AGG` (which embeds `std::vector<WarpNested>` and `WarpNested` containing `std::string`) or nested `GROUP BY` / aggregate types, causing `FlatGroupMap::reset()` to `std::memset` non-trivial `Entry` slots to zero.
   - Updated `agg_is_all_zero_init()` to return `false` for `ARRAY_AGG`, nested aggregate outputs, and nested `GROUP BY` keys (using `slots.assign(cap, Entry{})`), and added the same triviality guard to parallel `JoinBuildTable` buckets.
3. **Parallel Object Compilation in `Makefile`:**
   - Refactored `CXX_SHARED` targets (`lib`, `adbc`, `asan`, `ubsan`, and no-FTLC `cli`) to share compiled object files in `build/obj_{rel,asan,ubsan}/` across `libwarpdb` and `libwarpdb_adbc` while keeping `FTLC` single-command CLI builds (`~0.4-0.6 s`) untouched, reducing `g++`/`clang++` sanitizer and fallback build times by roughly an order of magnitude across local hosts and GitHub Actions.

---

## Honest Scope & Limitations

- **Delta Lake Deletion Vectors & Iceberg Delete Files:** Active Delta `deletionVectors` and Iceberg position/equality delete files (`content == 1` or `2`) are explicitly detected and rejected with clear diagnostic messages rather than silently returning stale rows.
- **`UNNEST` Arity:** 1-level `UNNEST` is supported cleanly in both `SELECT` and `FROM`; multi-column parallel `UNNEST` zipping and deep recursive nested-stage fusion remain future extensions (nested multi-stage CTEs automatically materialize via temporary `.warpdb` v5 tables).
- **`x86_64` SF10 Benchmark:** Native `x86_64` benchmarking ran on free 2-vCPU / 7 GB RAM GitHub Actions runners at SF1 (`6M` rows); SF10 (`60M` rows) requires `>= 16 GB` RAM for in-memory DuckDB + Polars baselines.
- **Standalone Arrow Flight Server:** `warpdb flight` is implemented in Python over `pyarrow.flight` backed directly by native `libwarpdb`; zero-Python C++ gRPC Flight SQL would require linking gRPC/Protobuf and was intentionally avoided to preserve WarpDB's zero-external-link-dependency C++23 core.

---

## Artifacts & Visuals

- Interactive 3-architecture benchmark dashboard: [docs/benchmarks.html](docs/benchmarks.html)
- 2x retina dark-mode benchmark summary card: [docs/warpdb_v1_3_benchmarks.png](docs/warpdb_v1_3_benchmarks.png) ([SVG](docs/warpdb_v1_3_benchmarks.svg))
- Locked `v1.3.0` benchmark JSONs: [results/v1_3_tpch_macos.json](results/v1_3_tpch_macos.json), [results/v1_3_tpch_linux_a64.json](results/v1_3_tpch_linux_a64.json), [results/v1_3_tpch_linux_x64.json](results/v1_3_tpch_linux_x64.json)
