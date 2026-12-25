# WarpDB

**FTLC-powered compiled analytical SQL engine with Neumann operator fusion, zero-copy `mmap` columnar storage, and zero-FFI inline C++23 UDFs.**

**Version:** `0.1.0` | **License:** MIT + NO CLAUDE License (`MITNC-1.0`, SPDX `LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)

---

## Architecture

Analytical databases typically choose between vectorized interpretation (`DuckDB`, `Polars`), which avoids compile lag at the cost of intermediate vectors and slow Python UDF boundaries, or LLVM JIT compilation (`HyPer`, `SingleStore`), which pays `100` to `2,000 ms` per query to compile.

`WarpDB` compiles every SQL query and inline C++23 UDF directly into a flat, zero-dependency, morsel-driven multi-threaded C++23 standalone `mmap()` executable using Rysana's **FTLC** (`-std=c++23 -O3`) as default backend (`~24 ms` median compile on ARM64 Linux, `~44 ms` on Apple Silicon macOS), with portable `clang++` and `g++` fallbacks:

1. **Zero-Copy `.warpdb` Columnar Store (`src/warpdb/storage.py`):** Contiguous 64-byte-aligned column buffers (`int32`, `int64`, `float32`, `float64`, `bool`, `date32`, `dict_string`, optional byte validity maps) with automatic `65,536`-row-group `[min, max, null_count]` zone maps and direct ingestion from Parquet, CSV, PyArrow, Polars, Pandas, and NumPy.
2. **Logical/Physical Optimizer & Neumann Codegen (`src/warpdb/planner.py`, `src/warpdb/codegen.py`):** `sqlglot`-backed planner supporting `SELECT`, math expressions, `CASE WHEN`, `COALESCE`, `CAST`, SQL 3-valued `NULL` logic, `WHERE` predicate pushdown and zone-map pruning, `GROUP BY` (zone-map-guided direct-indexed dense array, thread-local open-addressed hash table, and 2-pass radix-partitioned aggregation), `HAVING`, `COUNT(DISTINCT)`, `ORDER BY` + `LIMIT` (Top-N binary heap), `DISTINCT`, CTEs (`WITH`), `INNER`/`LEFT`/`SEMI`/`ANTI` hash joins with split-block Bloom-filter pushdown, parameterized bindings (`$1`, `$2`), and zero-FFI inline C++23 UDFs (`CREATE FUNCTION ... LANGUAGE CPP`).
3. **Pluggable Compiler, Cache, `EXPLAIN ANALYZE`, & Standalone Binary Export (`src/warpdb/compiler.py`, `src/warpdb/runtime.py`, `src/warpdb/cli.py`):** Content-addressed compiled-query cache (`0.0 ms` compile on warm parameterized re-execution), FTLC JSON diagnostics (`--diagnostics-format=json`), FTLC `--facts` telemetry inside `EXPLAIN ANALYZE`, and `warpdb compile` exporting any SQL + C++23 UDF query to a single `~81 KB` zero-dependency static executable.

---

## Quick Start

```python
import warpdb

with warpdb.connect() as con:
    con.register("sales", "sales.parquet")
    con.sql("""
        CREATE FUNCTION risk_score(price DOUBLE, disc DOUBLE)
        RETURNS DOUBLE LANGUAGE CPP AS $$
            return price * std::exp(-2.0 * disc);
        $$;
    """)
    res = con.sql("""
        SELECT region, COUNT(*) AS n, SUM(risk_score(price, disc)) AS score
        FROM sales
        WHERE qty < $1
        GROUP BY region
        ORDER BY score DESC
        LIMIT 10
    """, params=[24])
    print(res.arrow())
```

Compile any SQL + C++23 query into a standalone executable with zero Python or database dependency:

```bash
warpdb compile query.sql --table sales=data/sales_dir -o report_bin
./report_bin
```

---

## Verified Milestone 1 Benchmarks (`10M-50M` Rows, `$0.00` Cloud Spend)

Full results and methodology are locked in [M1_VERDICT.md](M1_VERDICT.md), [results/m1_shootout_linux_a64.json](results/m1_shootout_linux_a64.json), and [results/m1_shootout_macos.json](results/m1_shootout_macos.json).

- **Parity & UB Verification:** `88/88` tests pass on both Apple Silicon macOS (`ftlc` + `clang++`) and ARM64 Linux (`ftlc` + `g++`), including `40` differential SQL queries against `DuckDB` and `0` `ftlc --diff-opt` (`-O0` vs. `-O3`) UB discrepancies.
- **ARM64 Linux (`20` cores, `DuckDB 2.0.1`, `Polars 2.2.0`):**
  - Median cold compile: **`24.53 ms`** (`ftlc`) vs. `795.52 ms` (`g++ -O3`, **`32.4x`** faster); standalone static binary **`81.1 KB`**.
  - **Q1 (`50M` rows, TPC-H Q6 scan+agg):** `WarpDB (FTLC)` **`11.06 ms`** warm (`35.49 ms` cold total) vs. `DuckDB` `11.17 ms` and `Polars` `12.95 ms`.
  - **Q2a (`50M` rows, `GROUP BY 256`):** `WarpDB (FTLC)` **`12.47 ms`** warm (`36.20 ms` cold total) vs. `DuckDB` `19.24 ms` (`1.54x`) and `Polars` `21.75 ms` (`1.74x`).
  - **Q2b (`50M` rows, `GROUP BY 100K`):** `WarpDB (FTLC)` **`31.75 ms`** warm and **`63.02 ms` cold total** vs. warm `DuckDB` `112.86 ms` (`3.55x` warm / `1.79x` cold) and warm `Polars` `110.77 ms` (`3.49x` warm / `1.76x` cold).
  - **Q3 (`50M x 1M` Hash Join + Bloom pushdown + `GROUP BY`):** `WarpDB (FTLC)` `26.15 ms` warm (`57.45 ms` cold total) vs. `g++` `36.99 ms`, `DuckDB` `22.03 ms`, and `Polars` `23.39 ms`.
  - **Q4 (`10M` rows, Black-Scholes C++23 UDF):** `WarpDB (FTLC)` **`73.28 ms` cold total** (`42.70 ms` warm) vs. `DuckDB` pure SQL `61.99 ms` (`1.45x` warm), `DuckDB` Python UDF `6,605.25 ms` (**`90.1x` cold**), and `Polars` Python UDF `5,069.97 ms` (**`69.2x` cold**).
- **Apple Silicon macOS (`18` cores, `DuckDB 1.4.5`, `Polars 1.36.1`):**
  - Median cold compile: **`44.01 ms`** (`ftlc`) vs. `534.44 ms` (`clang++`, **`12.1x`** faster); standalone Mach-O binary `131.0 KB`.
  - Beats `DuckDB` and `Polars` on Q2b (`18.91 ms` warm exec / `47.79 ms` warm wall vs. `68.41 ms` / `52.31 ms`) and beats `DuckDB` pure SQL on Q4 (`32.21 ms` vs. `38.30 ms`), while documenting the `~140-160 ms` macOS `amfid` cold-launch signature check and `~15 ms` per-subprocess `mmap` fault overhead.

---

## Repository Layout

- `src/warpdb/`: Core engine (`types.py`, `storage.py`, `udf.py`, `planner.py`, `codegen.py`, `compiler.py`, `runtime.py`, `cli.py`).
- `tests/`: `88` differential parity, C++23 UDF, JSON diagnostics, zone-map pruning, cache, standalone export, and `ftlc --diff-opt` UB tests.
- `bench/` & `results/`: Reproducible `10M-50M` row benchmark suite (`run_m1_shootout.py`) and locked cross-platform JSONs.
- `M1_VERDICT.md`, `CHANGELOG.md`, `LICENSE` (`MITNC-1.0`).
