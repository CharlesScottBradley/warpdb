# Changelog

All notable releases of `warpdb` (`MITNC-1.0`, Copyright 2026 Charles Scott Bradley) are documented here.

## [0.1.1] - 2026-12-25

### Changed & Optimized
- **Zero-`fork()` Process Launching (`src/warpdb/compiler.py`, `src/warpdb/runtime.py`):** Replaced `subprocess.run()` with `os.posix_spawn()` (`spawn_capture`) to eliminate macOS multi-GB parent page-table copy overhead during compilation and query launch, cutting median macOS FTLC compile latency from `44.01 ms` to `19.12 ms` (`25.8x` faster than `clang++`).
- **Persistent `--serve` Session Workers (`src/warpdb/codegen.py`, `src/warpdb/runtime.py`):** Added opt-out persistent `--serve` worker mode (`persistent_workers=True` default on `Connection`, LRU-bounded, cleanly closed on `con.close()`) keeping column `mmap` PTEs hot across warm and parameterized queries, plus fast `_exit(0)` in one-shot mode.
- **Branchless Codegen, Intra-Row UDF CSE, & Perfect Hash Join (`src/warpdb/planner.py`, `src/warpdb/codegen.py`):**
  - Switched `MmapBuf` to `MAP_SHARED` and Linux-guarded `MADV_SEQUENTIAL`.
  - Added pure non-null branchless bitwise `&`/`|` predicates, independent 4-lane SUM presence accumulators, and discarded sink-slot branchless dense-array `GROUP BY`.
  - Added intra-row UDF Common Subexpression Elimination (`cse_cache`) so repeated UDF calls in `WHERE` and `SELECT` execute once per row.
  - Added exact-sized filtered hash-join build tables and zone-map-driven `PerfectJoinTable` (direct array + 1-bit presence bitmap for bounded single integer join keys `<= 2M` span).
- **Cross-Platform Shootout & Tests (`tests/test_zone_maps_and_cache.py`, `bench/run_m1_shootout.py`, `results/`, `M1_VERDICT.md`):** Expanded suite to `89/89` passing tests on both platforms and achieved a clean 5-for-5 warm sweep over `DuckDB 2.0.1` and `Polars 2.2.0` on both ARM64 Linux (`Q1 7.65 ms`, `Q2a 10.27 ms`, `Q2b 32.45 ms`, `Q3 10.94 ms`, `Q4 30.11 ms` / `116.8x` cold vs. DuckDB Py UDF) and Apple Silicon macOS (`Q1 4.41 ms`, `Q2a 7.03 ms`, `Q2b 15.61 ms`, `Q3 10.08 ms`, `Q4 22.21 ms`).

## [0.1.0] - 2026-12-25

### Added
- **Zero-Copy `.warpdb` Columnar Store (`src/warpdb/types.py`, `src/warpdb/storage.py`):** Contiguous 64-byte-aligned `mmap` column format supporting `int32`, `int64`, `float32`, `float64`, `bool`, `date32`, and dictionary-encoded `dict_string`, optional byte validity maps, automatic `65,536`-row-group `[min, max, null_count]` zone maps, and ingestion from Parquet, CSV, PyArrow, Polars, Pandas, and NumPy.
- **SQL Planner, Optimizer & Neumann C++23 Codegen (`src/warpdb/planner.py`, `src/warpdb/codegen.py`, `src/warpdb/udf.py`):** `sqlglot`-backed planner and zero-STL-bloat C++23 standalone `mmap()` code generator supporting `SELECT`, arithmetic/math, `CASE WHEN`, `COALESCE`, `CAST`, SQL 3VL `NULL` semantics, `WHERE` pushdown and zone-map pruning, morsel-driven multi-threaded execution, 4-way unrolled global aggregates, direct-indexed dense-array / thread-local open-addressed / 2-pass radix-partitioned parallel `GROUP BY`, `HAVING`, `COUNT(DISTINCT)`, Top-N heap `ORDER BY LIMIT`, `DISTINCT`, CTEs (`WITH`), `INNER`/`LEFT`/`SEMI`/`ANTI` hash joins with split-block Bloom-filter pushdown, parameterized bindings (`$1`, `$2`), and zero-FFI inline C++23 UDFs (`CREATE FUNCTION ... LANGUAGE CPP`).
- **Compiler Backends, Cache, `EXPLAIN ANALYZE`, & CLI (`src/warpdb/compiler.py`, `src/warpdb/runtime.py`, `src/warpdb/cli.py`):** Pluggable `ftlc`, `clang`, and `gcc` backends, content-addressed query cache (`0.0 ms` warm compile), FTLC JSON diagnostics, FTLC `--facts` telemetry in `EXPLAIN ANALYZE`, and `warpdb compile` standalone static executable export (`81.1 KB` on ARM64 Linux).
- **Differential Parity & `10M-50M` Row Shootout (`tests/`, `bench/run_m1_shootout.py`, `results/`, `M1_VERDICT.md`):** `88/88` passing tests on both Apple Silicon macOS and ARM64 Linux (`0` `DuckDB` parity mismatches, `0` `ftlc --diff-opt` UB discrepancies) plus locked head-to-head benchmarks against `DuckDB` and `Polars`.
