# WarpDB v1.5.0 Full-LOC Audit & Benchmark Metrology Verdict

**Version:** `1.5.0` | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)
**Verdict:** **PASS** (all Run 1 code/architecture findings and all Run 2 test-rigor, CI-coverage, benchmark-metrology, and visual-generator findings resolved and verified across Apple Silicon macOS, ARM64 Linux, and 6-job cross-architecture GitHub Actions CI).

---

## 1. Executive Summary

Following the v1.4.1 pre-release security pass, a line-by-line engineering audit covered the entire codebase (`cpp/`, `src/warpdb/`, `bindings/{rust,node}/`, `tests/`, `bench/`, `scripts/`, `Formula/`, and `.github/workflows/`). Remediation executed in two isolated passes:

- **Run 1 (Engine Correctness, Security, & Architecture De-Bolting, commit `5e81152`):** Fixed every verified P0/P1 parser, planner, codegen, storage, Parquet, HTTP, lakehouse, `pgwire`, C ABI, ADBC, CLI, Rust, Node.js, and Python defect; retired duplicated legacy subsystems (`cpp/src/runtime_fastpath.cpp` `-1,219` LOC, duplicated Snappy decoder `-213` LOC, dead M1 `src/warpdb/compiler.py` `-146` LOC); split `runtime_exec.cpp` cleanly into `runtime_ddl.cpp` and `runtime_dml.cpp`; introduced single-source `cpp/include/warpdb/version.hpp`; and kept all high-ROI codegen specializations intact with zero TPC-H parity or performance regression.
- **Run 2 (Test Rigor, All-25-Module CI, Symmetric Benchmark Metrology, & JSON-Driven Visuals):** Closed every `eval`-bypassed compiled-engine test and weakened assertion, enabled all `25 / 25` pytest modules in cross-architecture CI, re-engineered every benchmark script to measure symmetric end-to-end `.fetchall()` latency against fair single-pass DuckDB and verified Polars baselines, installed C/ADBC headers in `Formula/warpdb.rb`, and made both `scripts/generate_benchmark_html.py` and `scripts/generate_benchmark_card.py` 100% JSON-driven.

Crucially, tightening tests and fixing unfair baselines in Run 2 caught **two genuine engine bugs** that had previously gone undetected:

1. **Concurrent MVCC Dirty Read (`cpp/include/warpdb/runtime.hpp`, `cpp/src/{runtime_catalog,runtime_exec}.cpp`):** Tightening `test_concurrent_mvcc_writer_and_readers_stress` revealed concurrent readers observing uncommitted rows (`bucket = 99`) before `ROLLBACK`. Fixed via per-table `<table_dir>/.tx.lock` `flock` isolation (`LOCK_EX` held across `BEGIN..COMMIT/ROLLBACK` for mutated tables; sorted `LOCK_SH` acquired via `O_RDONLY` without `O_CREAT` during query execution), eliminating dirty reads while preserving deadlock-free concurrent disjoint-table connections and `0 B` on-disk footprint for SHM tables.
2. **Compressed `STRUCT` Leaf Mis-Decoding (`cpp/include/warpdb/codegen_internal.hpp`, `cpp/src/{codegen_core,codegen_stage}.cpp`):** Fixing `bench/run_m6_usability_bench.py`'s NDJSON DuckDB baseline from `json_extract(to_json(meta), ...)` to native `meta.score` immediately exposed a 10x scaling error when `emit_nested_col_loader` read a `SCALED_I16` float leaf inside `STRUCT`. Auditing `emit_nested_col_mmap` and `emit_nested_col_loader` also uncovered missing `CONSTANT` (float/bool/dict) and `STR_LZ4` handling on `STRUCT` children plus missing recursive `STR_LZ4` detection in `plan_uses_str_lz4`. All encodings are now decoded identically across whole-`STRUCT`, `json_extract_*`, and pushed-down leaf queries, locked with a 70,000-row regression test in `tests/test_v1_5_audit_hardening.py`.

---

## 2. Benchmark Metrology Audit: Before vs. After

All prior locked artifacts (`results/m*.json`, `results/v1_*.json`, `results/v1_1_*.json`, `results/v1_2_*.json`, `results/v1_3_*.json`, `results/v1_4_*.json`) remain completely untouched for audit provenance. Ten fresh symmetric artifacts were locked under `results/v1_5_*.json` alongside `results/v1_5_audit_meta.json`.

| Benchmark | Prior Methodology Caveat | v1.5.0 Symmetric Methodology | Apple Silicon macOS (18c, Idle) | ARM64 Linux (20c) |
| :--- | :--- | :--- | :--- | :--- |
| **TPC-H SF10 (22 queries)** | Headline compared WarpDB internal `exec_ms` against DuckDB `.fetchall()` | Primary metric times full `.fetchall()` for both WarpDB and DuckDB (`to_arrow_table()` + `exec_ms` recorded alongside) | `warpcc` **421.49 ms** e2e (`402.70 ms` exec) vs. DuckDB **829.12 ms** (**2.053x**, **22/22** sweep) and Polars **1,221.59 ms** (**2.860x**, **22/22** sweep); `clang` **368.17 ms** (**2.397x**); `28.5x` faster compile | `warpcc` **1,027.64 ms** e2e (`971.45 ms` exec) / `ftlc` **947.32 ms** vs. DuckDB **2,883.65 ms** (**3.399x** / **3.436x**, **22/22** sweep) under shared unified-memory host load; beats GCC (`1,044.98 ms`) at `32.3x` faster compile |
| **20M Inline C++23 UDAF `risk_wavg`** | DuckDB SQL evaluated `EXP(-2 * decay)` twice per row; Python scalar UDF ran 200K rows and multiplied by 100x | Fair single-pass CTE (`EXP` once per row) across SQL, PyArrow, and **real full 20M-row** warmed Python scalar UDF; symmetric `.fetchall()` | **5.05 ms** e2e (`4.79 ms` exec, `3.96B rows/s`, `18.35 ms` compile) vs. **9.26 ms** SQL (**1.83x**), **1,093.79 ms** PyArrow (**216.4x**), **1,316.42 ms** Python (**260.5x**) | **6.70 ms** e2e (`6.35 ms` exec, `2.99B rows/s`, `15.35 ms` compile) vs. **11.76 ms** SQL (**1.76x**), **1,590.83 ms** PyArrow (**237.6x**), **2,808.46 ms** Python (**419.5x**) |
| **10M Compile-Time DFA Regex** | Timed `exec_ms` vs. DuckDB `.fetchall()`; Polars parity unchecked | Symmetric `.fetchall()` for WarpDB & DuckDB; exact Polars output parity asserted | `warpcc` **8.50 ms** e2e (`8.29 ms` exec) vs. DuckDB **30.27 ms** (**3.56x**), Polars **24.37 ms** (**2.87x**), `std::regex` **145.56 ms** (**17.12x**) | `warpcc` **13.65 ms** e2e (`13.10 ms` exec) vs. DuckDB **49.41 ms** (**3.62x**), Polars **36.14 ms** (**2.65x**), `std::regex` **211.16 ms** (**15.47x**) |
| **10 Small-Table Cold Queries (`eval`)** | Checked row counts only; TPC-H SF1 sanity used custom SQL | Symmetric `.fetchall()`, cell-by-cell numeric/string parity, and official DuckDB `tpch_queries()` SF1 sanity | **4.242 ms** cold (`0` compiles) vs. **7.816 ms** DuckDB (**1.84x**, 9/10) and **1,362.585 ms** compiled (**321.2x**) | **4.413 ms** cold (`0` compiles) vs. **15.433 ms** DuckDB (**3.50x**, **10/10** sweep) and **199.401 ms** compiled (**45.2x**) |
| **10M Zero-Disk SHM Arrow Scan** | Measured empty `shm_check` dir instead of `db_dir` | Measures actual `db_dir` bytes (`0 B`) + symmetric `.fetchall()` | **1.51 ms** e2e (`1.12 ms` exec, `0 B` disk) vs. **8.61 ms** DuckDB (**5.70x** e2e / **7.66x** exec) | **2.88 ms** e2e (`2.59 ms` exec, `0 B` disk) vs. **16.61 ms** DuckDB (**5.77x** e2e / **6.41x** exec) |
| **100K Parallel NDJSON** | DuckDB baseline serialized `STRUCT` back through `to_json(meta)` | DuckDB baseline uses native typed `meta.region` and `CAST(meta.score AS DOUBLE)` | **25.48 ms** (`246 MB/s`) vs. **31.38 ms** DuckDB (**1.23x**, parity pass) | **36.96 ms** (`170 MB/s`) vs. **53.35 ms** DuckDB (**1.44x**, parity pass) |
| **M7 WAL 100-Batch Latency** | Timed DuckDB's 100 `INSERT`s inside WarpDB's `wal_100_batches_ms` timer | Separated DuckDB's reference inserts outside WarpDB's WAL timer | **48.25 ms** (`0.483 ms/commit`, verified on macOS smoke) | Verified identical script separation |

Key observation on Python `.fetchall()` IPC overhead: across all 22 TPC-H SF10 queries on idle Apple Silicon macOS, WarpDB's total end-to-end `.fetchall()` time (`421.49 ms`) exceeds its internal worker `exec_ms` (`402.70 ms`) by only **`18.79 ms` total** (`0.85 ms/query` average across SHM slab transfer and Python tuple creation).

Honest host-state note on ARM64 Linux: during the `v1.5.0` ARM64 Linux SF10 capture (`results/v1_5_tpch_linux_a64.json`), the 20-core unified-memory host was concurrently executing an unrelated GPU workload sharing LPDDR5X bandwidth. Both WarpDB and DuckDB/Polars ran side-by-side under identical contention (`host_state: "shared_unified_memory_load"` is recorded explicitly in the JSON and displayed in `docs/benchmarks.html`). Locked idle ARM64 Linux kernel execution remains archived unmodified in `results/v1_3_tpch_linux_a64.json` (`500.58 ms` `warpcc` vs. `1,386.17 ms` DuckDB = `3.178x`, `22/22` sweep).

---

## 3. Test Rigor, Sanitizer, & Cross-Platform Verification Matrix

| Gate | Apple Silicon macOS (18c) | ARM64 Linux (20c) | Cross-Arch GitHub CI (`ubuntu-latest`, `ubuntu-24.04-arm`, `macos-15`) |
| :--- | :--- | :--- | :--- |
| **Compiler Warnings (`-Wall -Wextra -Werror`)** | `0` (`ftlc`, `warpcc`, `clang++`) | `0` (`ftlc`, `warpcc`, `g++`) | `0` (`clang++`, `g++`) |
| **Pytest Suite (ALL `25/25` Modules)** | **722 / 722 PASS** | **721 / 721 PASS** (`1` skipped: absent `psql`) | **All 25/25 modules enabled** (`WARPDB_FUZZ_SCALE=0.06`) |
| **Rust (`warpdb-rs`) & Node.js (`@warpdb/node`)** | `cargo test` PASS + `node --test` PASS | Verified in CI (no local cargo/node) | Verified in CI |
| **Sanitizer Audit (`scripts/run_sanitizer_audit.py`)** | **11 / 11 UBSan PASS (`0` findings)** | **11 / 11 ASan+UBSan+LSan PASS (`0` findings)** | **3/3 sanitizer jobs (`11/11` checks, `0` findings)** |
| **Isolated Platform Wheel (`build_wheel.py --verify`)** | `warpdb-1.5.0-py3-none-macosx_26_0_arm64.whl` PASS | `warpdb-1.5.0-py3-none-linux_aarch64.whl` PASS | Verified via `pip install -e .` + test matrix |
| **Dashboard & Card Generators** | 100% JSON-driven; exhaustive Node DOM smoke: `0 NaN`, `0 undefined`, `0` exceptions | Identical JSON schema across all 5 `v1_5_*` suites | N/A |
| **Leak / Prose / Immutability Audit** | `0` personal paths/hostnames/secrets; `0` em/en dashes or exclamation points; `0` prior locked `results/*.json` modified | Identical | Identical |

---

## 4. Packaging & Maintainability Notes

- `Formula/warpdb.rb` now installs `cpp/include/warpdb/warpdb_c.h`, `cpp/include/warpdb/adbc.h`, and `cpp/include/warpdb/version.hpp` into `#{include}/warpdb/` and verifies header presence in `test do`.
- `scripts/generate_benchmark_html.py` and `scripts/generate_benchmark_card.py` read version metadata directly from `cpp/include/warpdb/version.hpp` and audit counts from `results/v1_5_audit_meta.json`, eliminating hardcoded version/test/sanitizer literals and preventing silent `NaN` regressions.
- Cloud spend across the entire v1.5.0 Run 1 + Run 2 audit and benchmark lock: **`$0.00`**.
