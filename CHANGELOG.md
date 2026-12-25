# Changelog

All notable releases of `warpdb` (`MITNC-1.0`, Copyright 2026 Charles Scott Bradley) are documented here.

## [0.2.0] - 2026-12-25

### Added
- **Pure C++23 Storage Engine & Umbra 16-Byte German Strings (`cpp/include/warpdb/{types,german_string,json_mini,storage}.hpp`, `cpp/src/storage.cpp`):** Zero-dependency C++23 `.warpdb` v2 reader/writer with native open-domain UTF-8 16-byte Umbra German strings (`len`, 4-byte inline big-endian prefix, 8-byte inline tail or heap offset into `col_X.blob.bin`), 4-byte prefix `[min_prefix, max_prefix]` zone maps, and automatic German-string ingestion in `src/warpdb/storage.py`.
- **Zero-Dependency C++23 SQL Parser, Binder, & Multi-Way Optimizer (`cpp/include/warpdb/{ast,ir,parser,planner}.hpp`, `cpp/src/{parser,planner}.cpp`):** Recursive-descent + Pratt parser and typed relational planner executing in `0.067-0.086 ms` per query (removing `sqlglot` from runtime dependencies). Added multi-way joins (2 to 8+ tables), `RIGHT`/`FULL`/`CROSS` joins, `ASOF JOIN` / `LEFT ASOF JOIN`, Window Functions (`ROW_NUMBER`, `RANK`, `DENSE_RANK`, `LAG`, `LEAD`, `SUM`, `COUNT`, `AVG`, `MIN`, `MAX` with `OVER (PARTITION BY ... ORDER BY ... ROWS BETWEEN ...)`), `UNION`/`UNION ALL`, derived tables, scalar/`IN`/`EXISTS` subqueries, `DATE`/`INTERVAL`/`EXTRACT`, and UTF-8 string functions (`LENGTH`, `SUBSTRING`, `LOWER`, `UPPER`, `CONCAT`, `TRIM`, `LIKE`/`ILIKE`).
- **Native C++23 Neumann Codegen & Runtime (`cpp/include/warpdb/{codegen,runtime}.hpp`, `cpp/src/{codegen,runtime}.cpp`):** Ported all Milestone 1 fast paths natively into C++23 alongside pipelined multi-way hash joins, parallel 2-pass CSR `ASOF JOIN`, parallel partitioned window execution with consecutive sort deduplication and partition Top-K heap pushdown, zero-`fork()` `posix_spawn()` compiler driver, and persistent `--serve` worker pool.
- **Standalone FTLC-Compiled CLI & `libwarpdb` C ABI with Arrow C Data Interface (`cpp/include/warpdb/warpdb_c.h`, `cpp/src/{capi,cli_main}.cpp`, `Makefile`, `scripts/build_native.py`):**
  - `build/warpdb` compiles with `ftlc -std=c++23 -O3 -Wall -Wextra -Werror` (`0` warnings) in `128.0 ms` (macOS, `856.8 KB`, `3.95 ms` startup) and `159.4 ms` (ARM64 Linux, `793.1 KB`, `0.33 ms` startup) with zero Python dependency.
  - `build/libwarpdb.{dylib,so}` exports query results zero-copy via the Apache Arrow C Data Interface (`warpdb_result_export_arrow`), wrapped by a thin `ctypes` client (`src/warpdb/native.py`) maintaining 100% Milestone 1 Python API compatibility.
- **Milestone 2 Parity & 9-Query Shootout (`tests/test_m2_*.py`, `bench/run_m2_shootout.py`, `results/m2_shootout_*.json`, `M2_VERDICT.md`):** Expanded suite to `183/183` passing tests on both Apple Silicon macOS and ARM64 Linux (`0` DuckDB mismatches, `0` `ftlc --diff-opt` UB diffs). Preserved `5/5` M1 warm sweep on both platforms and beat warm incumbents on new M2 operators (`Q6` 3-way star join `10.25 ms` Linux #1; `Q7` 10M window `143.51 ms` macOS #1 / `171.97 ms` Linux faster than DuckDB; `Q8` `10M x 10M` `ASOF JOIN` `58.10 ms` Linux / `63.06 ms` macOS, `3.36x-3.97x` faster than DuckDB and `4.82x-6.17x` faster than Polars).

### Removed
- Removed legacy Python `src/warpdb/planner.py`, `src/warpdb/udf.py`, and the `sqlglot` runtime dependency from `pyproject.toml`.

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
