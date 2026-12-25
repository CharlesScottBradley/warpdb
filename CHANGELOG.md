# Changelog

All notable releases of `warpdb` (`MITNC-1.0`, Copyright 2026 Charles Scott Bradley) are documented here.

## [0.1.0] - 2026-12-25

### Added
- **Zero-Copy `.warpdb` Columnar Store (`src/warpdb/types.py`, `src/warpdb/storage.py`):** Contiguous 64-byte-aligned `mmap` column format supporting `int32`, `int64`, `float32`, `float64`, `bool`, `date32`, and dictionary-encoded `dict_string`, optional byte validity maps, automatic `65,536`-row-group `[min, max, null_count]` zone maps, and ingestion from Parquet, CSV, PyArrow, Polars, Pandas, and NumPy.
- **SQL Planner, Optimizer & Neumann C++23 Codegen (`src/warpdb/planner.py`, `src/warpdb/codegen.py`, `src/warpdb/udf.py`):** `sqlglot`-backed planner and zero-STL-bloat C++23 standalone `mmap()` code generator supporting `SELECT`, arithmetic/math, `CASE WHEN`, `COALESCE`, `CAST`, SQL 3VL `NULL` semantics, `WHERE` pushdown and zone-map pruning, morsel-driven multi-threaded execution, 4-way unrolled global aggregates, direct-indexed dense-array / thread-local open-addressed / 2-pass radix-partitioned parallel `GROUP BY`, `HAVING`, `COUNT(DISTINCT)`, Top-N heap `ORDER BY LIMIT`, `DISTINCT`, CTEs (`WITH`), `INNER`/`LEFT`/`SEMI`/`ANTI` hash joins with split-block Bloom-filter pushdown, parameterized bindings (`$1`, `$2`), and zero-FFI inline C++23 UDFs (`CREATE FUNCTION ... LANGUAGE CPP`).
- **Compiler Backends, Cache, `EXPLAIN ANALYZE`, & CLI (`src/warpdb/compiler.py`, `src/warpdb/runtime.py`, `src/warpdb/cli.py`):** Pluggable `ftlc`, `clang`, and `gcc` backends, content-addressed query cache (`0.0 ms` warm compile), FTLC JSON diagnostics, FTLC `--facts` telemetry in `EXPLAIN ANALYZE`, and `warpdb compile` standalone static executable export (`81.1 KB` on ARM64 Linux).
- **Differential Parity & `10M-50M` Row Shootout (`tests/`, `bench/run_m1_shootout.py`, `results/`, `M1_VERDICT.md`):** `88/88` passing tests on both Apple Silicon macOS and ARM64 Linux (`0` `DuckDB` parity mismatches, `0` `ftlc --diff-opt` UB discrepancies) plus locked head-to-head benchmarks against `DuckDB` and `Polars`.
