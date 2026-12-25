# WarpDB

**FTLC-powered compiled analytical SQL engine with Neumann operator fusion, zero-copy `mmap` columnar storage, and zero-FFI inline C++23 UDFs.**

**Version:** `0.1.1` | **License:** MIT + NO CLAUDE License (`MITNC-1.0`, SPDX `LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)

---

## Architecture

Analytical databases typically choose between vectorized interpretation (`DuckDB`, `Polars`), which avoids compile lag at the cost of intermediate vectors and slow Python UDF boundaries, or LLVM JIT compilation (`HyPer`, `SingleStore`), which pays `100` to `2,000 ms` per query to compile.

`WarpDB` compiles every SQL query and inline C++23 UDF directly into a flat, zero-dependency, morsel-driven multi-threaded C++23 standalone `mmap()` executable using Rysana's **FTLC** (`-std=c++23 -O3`) as default backend (`19.1 ms` median compile on Apple Silicon macOS, `24.7 ms` on ARM64 Linux), with portable `clang++` and `g++` fallbacks:

1. **Zero-Copy `.warpdb` Columnar Store (`src/warpdb/storage.py`):** Contiguous 64-byte-aligned column buffers (`int32`, `int64`, `float32`, `float64`, `bool`, `date32`, `dict_string`, optional byte validity maps) with automatic `65,536`-row-group `[min, max, null_count]` zone maps and direct ingestion from Parquet, CSV, PyArrow, Polars, Pandas, and NumPy.
2. **Logical/Physical Optimizer & Neumann Codegen (`src/warpdb/planner.py`, `src/warpdb/codegen.py`):** `sqlglot`-backed planner supporting `SELECT`, math expressions, `CASE WHEN`, `COALESCE`, `CAST`, SQL 3-valued `NULL` logic, `WHERE` predicate pushdown and zone-map pruning, branchless bitwise predicates, intra-row UDF CSE, `GROUP BY` (branchless sink-slot dense array, thread-local open-addressed hash table, and 2-pass radix-partitioned aggregation), `HAVING`, `COUNT(DISTINCT)`, `ORDER BY` + `LIMIT` (Top-N binary heap), `DISTINCT`, CTEs (`WITH`), `INNER`/`LEFT`/`SEMI`/`ANTI` joins (zone-map-guided Perfect Hash Join and split-block Bloom-filter hash join), parameterized bindings (`$1`, `$2`), and zero-FFI inline C++23 UDFs (`CREATE FUNCTION ... LANGUAGE CPP`).
3. **Zero-`fork()` Compiler & Persistent Session Runtime (`src/warpdb/compiler.py`, `src/warpdb/runtime.py`, `src/warpdb/cli.py`):** Pluggable `ftlc`, `clang`, and `gcc` backends invoked via zero-`fork()` `os.posix_spawn()`, content-addressed query cache (`0.0 ms` compile on warm parameterized re-execution), persistent `--serve` session workers keeping column `mmap` PTEs hot across warm queries, FTLC JSON diagnostics (`--diagnostics-format=json`), FTLC `--facts` telemetry inside `EXPLAIN ANALYZE`, and `warpdb compile` exporting any SQL + C++23 UDF query to a single `~87 KB` zero-dependency static executable.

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

Full results and methodology are locked in [M1_VERDICT.md](M1_VERDICT.md), [results/m1_shootout_linux_a64.json](results/m1_shootout_linux_a64.json), and [results/m1_shootout_macos.json](results/m1_shootout_macos.json). All comparisons are against warm in-memory `DuckDB 2.0.1` and `Polars 2.2.0`.

- **Parity & UB Verification:** `89/89` tests pass on both Apple Silicon macOS (`ftlc` + `clang++`) and ARM64 Linux (`ftlc` + `g++`), including `40` differential SQL queries against `DuckDB`, persistent `--serve` worker parameter/zone-map tests, and `0` `ftlc --diff-opt` (`-O0` vs. `-O3`) UB discrepancies.
- **ARM64 Linux (`20` cores), Clean 5-for-5 Sweep:**
  - Median cold compile: **`24.72 ms`** (`ftlc`) vs. `772.51 ms` (`g++ -O3`, **`31.3x`** faster); standalone static binary **`87.0 KB`**.
  - **Q1 (`50M` rows, TPC-H Q6 scan+agg):** `WarpDB (FTLC)` **`7.65 ms`** warm (`7.81 ms` wall, `32.24 ms` cold total) vs. `DuckDB` `11.27 ms` (`1.47x`) and `Polars` `12.90 ms` (`1.69x`).
  - **Q2a (`50M` rows, `GROUP BY 256`):** `WarpDB (FTLC)` **`10.27 ms`** warm (`10.45 ms` wall, `40.62 ms` cold total) vs. `DuckDB` `19.76 ms` (`1.92x`) and `Polars` `21.83 ms` (`2.13x`).
  - **Q2b (`50M` rows, `GROUP BY 100K`):** `WarpDB (FTLC)` **`32.45 ms`** warm and **`58.10 ms` cold total** vs. warm `DuckDB` `113.53 ms` (`3.50x` warm / `1.95x` cold) and warm `Polars` `111.12 ms` (`3.42x` warm / `1.91x` cold).
  - **Q3 (`50M x 1M` Hash Join + `GROUP BY`):** `WarpDB (FTLC)` **`10.94 ms`** warm (`11.08 ms` wall, `37.97 ms` cold total) vs. `DuckDB` `19.14 ms` (`1.75x`) and `Polars` `21.79 ms` (`1.99x`).
  - **Q4 (`10M` rows, Black-Scholes C++23 UDF):** `WarpDB (FTLC)` **`60.08 ms` cold total** (`30.11 ms` warm) vs. `DuckDB` pure SQL `60.15 ms` (**`2.00x` warm**), `DuckDB` Python UDF `7,019.58 ms` (**`116.8x` cold**), and `Polars` Python UDF `5,084.81 ms` (**`84.6x` cold**).
- **Apple Silicon macOS (`18` cores), Clean 5-for-5 Warm Session Sweep:**
  - Median cold compile: **`19.12 ms`** (`ftlc`) vs. `492.51 ms` (`clang++`, **`25.8x`** faster); standalone Mach-O binary `131.1 KB`.
  - **Q1 (`50M`):** **`4.41 ms`** (`4.71 ms` wall) vs. `Polars` `5.48 ms` and `DuckDB` `7.79 ms`.
  - **Q2a (`50M`):** **`7.03 ms`** (`7.51 ms` wall) vs. `DuckDB` `13.38 ms` and `Polars` `15.33 ms`.
  - **Q2b (`50M`):** **`15.61 ms`** (`16.44 ms` wall) vs. `Polars` `50.70 ms` and `DuckDB` `65.31 ms`.
  - **Q3 (`50M x 1M`):** **`10.08 ms`** (`10.46 ms` wall) vs. `Polars` `10.51 ms` and `DuckDB` `10.88 ms`.
  - **Q4 (`10M` Black-Scholes UDF):** **`22.21 ms`** (`22.50 ms` wall) vs. `DuckDB` pure SQL `38.63 ms` (**`1.74x`**); cold total `195.09 ms` (including `~145 ms` OS-enforced macOS `amfid` first-launch Mach-O scan; `48.25 ms` excluding `amfid`), beating `DuckDB` Python UDF by `22.4x` cold wall. Note for macOS developers: enabling Terminal under `System Settings -> Privacy & Security -> Developer Tools` avoids repeated OS first-launch scans on locally compiled binaries.

---

## Repository Layout

- `src/warpdb/`: Core engine (`types.py`, `storage.py`, `udf.py`, `planner.py`, `codegen.py`, `compiler.py`, `runtime.py`, `cli.py`).
- `tests/`: `89` differential parity, C++23 UDF, JSON diagnostics, zone-map pruning, cache, persistent worker, standalone export, and `ftlc --diff-opt` UB tests.
- `bench/` & `results/`: Reproducible `10M-50M` row benchmark suite (`run_m1_shootout.py`) and locked cross-platform JSONs.
- `M1_VERDICT.md`, `CHANGELOG.md`, `LICENSE` (`MITNC-1.0`).
