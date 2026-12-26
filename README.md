# WarpDB

**FTLC-powered native C++23 compiled analytical SQL engine with single-binary multi-stage in-RAM fusion, direct-on-compressed `.warpdb` v3 columnar storage, full 22-query TPC-H coverage, zero-dependency Parquet/CSV I/O, Umbra 16-byte German strings, Arrow C Data Interface export, interactive zero-Python CLI REPL, and zero-FFI inline C++23 UDFs.**

**Version:** `0.4.0` | **License:** MIT + NO CLAUDE License (`MITNC-1.0`, SPDX `LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)

---

## Architecture

Analytical databases typically choose between vectorized interpretation (`DuckDB`, `Polars`), which avoids compile lag at the cost of intermediate vectors and slow Python UDF boundaries, or LLVM JIT compilation (`HyPer`, `SingleStore`), which pays `100` to `2,000 ms` per query to compile.

`WarpDB` implements its entire compressed columnar storage engine, Parquet v1/v2 and CSV I/O, SQL parser, algebraic and cost-based join-graph optimizer, subquery decorrelator, single-binary multi-stage Neumann C++23 code generator, persistent catalog, interactive REPL, and compiler/session driver in zero-dependency C++23 (`cpp/`). Every SQL query (including multi-stage CTEs, derived tables, and correlated subqueries) and inline C++23 UDF compiles directly into a single flat, morsel-driven multi-threaded C++23 standalone `mmap()` executable using Rysana's **FTLC** (`-std=c++23 -O3 --cache=off`) as default backend (`19.4-26.6 ms` median TPC-H compile, `0` register spill slots across all 22 queries), with portable `clang++` and `g++` fallbacks:

1. **`.warpdb` v3 Direct-on-Compressed Storage, Umbra German Strings, & Direct Parquet/CSV Engine (`cpp/src/{storage,parquet_io,csv_io}.cpp`, `cpp/include/warpdb/lz4_mini.hpp`):**
   - Contiguous 64-byte-aligned `.warpdb` v3 `mmap` format with lossless per-column codecs (`CONSTANT`, `DICT_U8`/`U16`, `FOR_U8`/`U16`/`U32`, exact integer-scaled `SCALED_U8`/`I16`/`I32`, and parallel pure-C++23 `STR_LZ4` row groups), `3.04x` compression over uncompressed v2 (`3.67 GiB` vs. `11.16 GiB` at TPC-H SF10), `100%` v1/v2 `RAW` backward compatibility, native open-domain UTF-8 **Umbra 16-byte German strings**, byte validity maps, `65,536`-row-group `[min, max, null_count]` zone maps, and certified `is_sorted`/`is_unique` column metadata.
   - Pure C++23 **Parquet v1/v2 Reader & Writer** (`UNCOMPRESSED`, pure-C++23 `SNAPPY`, runtime `dlopen` `ZSTD`; `PLAIN`, `RLE_DICTIONARY`, `PLAIN_DICTIONARY`, `RLE`, `DELTA_BINARY_PACKED`, `DELTA_LENGTH_BYTE_ARRAY`, `DELTA_BYTE_ARRAY`; `DECIMAL`, `DATE`, `NULL`, UTF-8) verified against DuckDB, PyArrow, and Polars files.
   - Pure C++23 **RFC-4180 CSV Reader & Writer** with automatic type inference, quoted fields, and `NULL` handling.
   - Query files directly in SQL (`SELECT ... FROM 'data.parquet'`, `read_parquet(...)`, `read_csv(...)`) and export results natively (`COPY (SELECT ...) TO 'out.parquet' (FORMAT PARQUET)` / `FORMAT CSV`).
2. **Full 22-Query TPC-H Single-Binary SQL Compiler & Algebraic Optimizer (`cpp/src/{parser,planner,codegen,runtime}.cpp`):**
   - Recursive-descent and Pratt SQL parser with `line:col` diagnostics supporting `SELECT [DISTINCT]`, arithmetic/math, `CASE WHEN`, `COALESCE`, `CAST`, `BETWEEN`, `IN`, `LIKE`/`ILIKE` (with prefix and `memchr`/`memcmp` multi-segment specialization), SQL 3VL `NULL` logic, `DATE`/`INTERVAL`/`EXTRACT`/`DATE_TRUNC`, `SUBSTRING(s FROM a FOR b)`, `GROUP BY`, `HAVING`, `COUNT(DISTINCT)`, Top-N heap `ORDER BY LIMIT`, `WITH` CTEs, implicit comma joins with OR-disjunction single-table pushdown, `INNER`/`LEFT`/`RIGHT`/`FULL`/`SEMI`/`ANTI`/`CROSS`/`ASOF` joins, Window Functions (`ROW_NUMBER`, `RANK`, `DENSE_RANK`, `LAG`, `LEAD`, running/framed aggregates), `UNION`/`INTERSECT`/`EXCEPT`, `CREATE TABLE AS`, `CREATE VIEW`, `DROP`, `SHOW TABLES`, `DESCRIBE`, parameterized queries (`$1`, `$2`), and zero-FFI inline C++23 UDFs (`CREATE FUNCTION ... LANGUAGE CPP`).
   - **Single-Binary Multi-Stage Fusion & Algebraic Passes:** Compiles CTEs, derived tables, and decorrelated subqueries into one in-RAM multi-stage binary (`num_compiles == 1`, `temp_dirs_used == 0`), with equivalence-class transitive closure, cyclic PK splitting, bottom-up cascading Yannakakis build-side semi-join reduction, Magic-Set SIP, certified `is_sorted` zero-hash-table streaming `GROUP BY`, functional-dependency group-key pruning, and probe-first fused `(min, max)` witness `SEMI`/`ANTI` execution.
   - **FTLC-Native Execution Engine:** Constant-folded direct-on-compressed predicates, Pigeonhole Identity-Indexed Joins (`0 ms` unfiltered build, zero-atomic 64-bit word-aligned bitsets when filtered), 16-row 3-stage `WARP_PREFETCH` (`__builtin_ftl_vprefetch`) batch hash-join probing, streaming RG-local and lazy Top-K `STR_LZ4` decoding, 64-partition parallel hash-join builds, parallel 2-pass CSR `ASOF JOIN`, dense-partition CSR + LSB radix-sort Window Functions, and compact 32-bit intermediate row payloads.
3. **Standalone FTLC-Compiled CLI REPL & `libwarpdb` C ABI (`cpp/src/{cli_main,capi}.cpp`, `src/warpdb/native.py`):**
   - `build/warpdb`: Zero-Python standalone CLI and interactive REPL (`warpdb [db_dir]`, `warpdb query`, `warpdb import`, `warpdb compile`) compiled by `ftlc -std=c++23 -O3 -Wall -Wextra -Werror` (`0` warnings) in **`244.7 ms`** on ARM64 Linux (`1,489.3 KB`, **`0.13 ms`** startup) and **`201.2 ms`** on macOS (`1,582.9 KB`, **`4.01 ms`** startup).
   - `build/libwarpdb.{dylib,so}`: Stable C ABI (`cpp/include/warpdb/warpdb_c.h`) with zero-copy **Apache Arrow C Data Interface** export (`warpdb_result_export_arrow`) wrapped by a thin Python client maintaining 100% Milestone 1 through 3 API compatibility.

---

## Quick Start

### Building the Native C++23 Engine

```bash
make all
# Produces:
#   build/warpdb               (FTLC-compiled zero-Python standalone CLI & REPL)
#   build/libwarpdb.{dylib,so} (C ABI shared library with Arrow C Data Interface)
```

### Zero-Python Standalone CLI & Interactive REPL

```bash
# Direct SQL over Parquet or CSV (zero Python required)
./build/warpdb query "SELECT region, SUM(revenue) FROM 'sales.parquet' GROUP BY region ORDER BY 2 DESC"

# Import into a persistent catalog and launch the interactive REPL
./build/warpdb import my_warehouse.db sales sales.parquet
./build/warpdb my_warehouse.db
# Inside REPL:
#   warpdb> .tables
#   warpdb> CREATE VIEW top_regions AS SELECT region, SUM(revenue) AS rev FROM sales GROUP BY region;
#   warpdb> COPY (SELECT * FROM top_regions ORDER BY rev DESC LIMIT 10) TO 'top10.parquet' (FORMAT PARQUET);
#   warpdb> .quit

# Compile any SQL + C++23 UDF pipeline into a standalone static executable
./build/warpdb compile --table sales=my_warehouse.db/sales -o report_bin "SELECT COUNT(*) FROM sales WHERE qty < 24"
./report_bin
```

### Python Client (Zero-Copy Arrow C Data Interface via `libwarpdb`)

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

---

## Verified Milestone 4 + Milestone 5 Benchmarks (`v0.4.0`, `$0.00` Cloud Spend)

Full results and Kill-Gate verdicts are locked in [M4_M5_VERDICT.md](M4_M5_VERDICT.md), [results/m4_m5_tpch_linux_a64.json](results/m4_m5_tpch_linux_a64.json), [results/m4_m5_tpch_macos.json](results/m4_m5_tpch_macos.json), [results/m4_m5_q5_q7_linux_a64.json](results/m4_m5_q5_q7_linux_a64.json), and [results/m4_m5_q5_q7_macos.json](results/m4_m5_q5_q7_macos.json) (Milestone 1 through 3 baselines remain locked in [M1_VERDICT.md](M1_VERDICT.md), [M2_VERDICT.md](M2_VERDICT.md), [M3_VERDICT.md](M3_VERDICT.md), and `results/m{1,2,3}_*.json`). All comparisons run against warm in-memory `DuckDB 2.0.1` and `Polars 2.2.0`.

- **Cross-Platform Parity & UB Verification:** **`291 / 291`** tests pass on both Apple Silicon macOS (`ftlc` + `clang++`) and ARM64 Linux (`ftlc` + `g++`), covering all 245 M1-M3 tests plus 46 Track A tests, `22/22` official TPC-H queries (`<= 1.07e-13` max relative diff at SF1 and SF10), `0` `ftlc --diff-opt` UB diffs, and `0` FTLC `--facts` register spill slots across all 22 TPC-H queries.
- **`.warpdb` v3 Storage Compression:** Compresses TPC-H SF10 from `11,426.98 MB` (v2) to **`3,758.67 MB`** (`3.67 GiB`, **`3.04x`** reduction, `1.394x` DuckDB) and SF1 from `1,104.54 MB` to **`362.29 MB`** (**`3.049x`**) with `0` precision loss and `100%` v2 backward compatibility.
- **Single-Binary Multi-Stage Fusion:** All **`22/22`** TPC-H queries compile into `1` fused binary (`num_compiles == 1`, `temp_dirs_used == 0`), cutting `Q11` SF1 macOS wall time from `124.61 ms` to **`1.17 ms`** (`106.5x`) and `Q15` SF10 Linux wall time from `119.31 ms` to **`21.65 ms`** (`1.065x` wall/exec).
- **Official 22-Query TPC-H Shootout vs. Warm In-Memory `DuckDB 2.0.1`:**
  - **ARM64 Linux (`20` cores):**
    - **SF1 (`22/22`):** `WarpDB (FTLC)` **`2.907x` geomean speedup** (**`20/22`** wins, `169.43 ms` total warm vs. DuckDB `310.87 ms`, median compile **`21.29 ms`**); `WarpDB (GCC)` **`2.375x`** (`18/22` wins, `208.21 ms`).
    - **SF10 (`60M` `lineitem` rows, `22/22`):** `WarpDB (FTLC)` **`2.407x` geomean speedup** (**`22/22` clean sweep**, `699.66 ms` total warm vs. DuckDB `1,386.94 ms`, median compile **`26.63 ms`**); `WarpDB (GCC)` **`2.450x`** (`21/22` wins, `744.41 ms`). Highlights: `Q01` (`2.96x`), `Q02` (`3.02x`), `Q05` (`2.36x`), `Q06` (`3.43x`), `Q07` (`2.52x`), `Q08` (`2.80x`), `Q10` (`3.54x`), `Q14` (`7.66x`), `Q18` (`4.95x`), `Q19` (`7.62x`), and `Q21` (`1.18x`, `81.69 ms`).
  - **Apple Silicon macOS (`18` cores):**
    - **SF1 (`22/22`):** `WarpDB (FTLC)` **`1.938x` geomean speedup** (**`21/22`** wins, `126.18 ms` total warm vs. DuckDB `170.18 ms`, median compile **`19.95 ms`**); `WarpDB (Clang)` **`2.377x`** (`21/22` wins, `118.36 ms`).
    - **SF10 (`60M` `lineitem` rows, `22/22`):** `WarpDB (FTLC)` **`1.582x` geomean speedup** (**`17/22`** wins, `570.54 ms` total warm vs. DuckDB `772.93 ms`, median compile **`19.44 ms`**); `WarpDB (Clang)` **`1.939x`** (`20/22` wins, `480.22 ms`).
- **Operator Benchmarks (`Q5` & `Q7`):**
  - `Q7` (`10M` partitioned window): `WarpDB (FTLC)` **`113.58 ms`** on ARM64 Linux (`1.58x` faster than DuckDB `179.64 ms`, `1.32x` faster than Polars `149.36 ms`) and **`63.62 ms`** (`55.18 ms` Clang) on macOS (`2.44x` faster than DuckDB `155.09 ms`, `1.81x` faster than Polars `115.12 ms`).
  - `Q5` (`20M` Umbra German Strings): `WarpDB (FTLC)` **`32.64 ms`** on ARM64 Linux (`1.37x` faster than Polars `44.61 ms`) and **`22.12 ms`** (`17.29 ms` Clang, faster than both DuckDB `18.45 ms` and Polars `19.28 ms`) on macOS.

---

## Repository Layout

- `cpp/include/warpdb/`: Zero-dependency C++23 headers (`types.hpp`, `german_string.hpp`, `json_mini.hpp`, `lz4_mini.hpp`, `storage.hpp`, `csv_io.hpp`, `parquet_io.hpp`, `ast.hpp`, `parser.hpp`, `ir.hpp`, `planner.hpp`, `codegen.hpp`, `runtime.hpp`, `warpdb_c.h`).
- `cpp/src/`: Native C++23 implementation (`storage.cpp`, `csv_io.cpp`, `parquet_io.cpp`, `parser.cpp`, `planner.cpp`, `codegen.cpp`, `runtime.cpp`, `capi.cpp`, `cli_main.cpp`).
- `src/warpdb/`: Thin Python `ctypes` client over `libwarpdb` and Arrow C Data Interface (`native.py`, `types.py`, `storage.py`, `runtime.py`, `codegen.py`, `compiler.py`, `cli.py`).
- `tests/`: `291` differential parity, official 22-query TPC-H, Track A compression/fusion/algebraic/prefetch, Parquet/CSV, REPL, persistent catalog, German string, multi-way join, window, `ASOF JOIN`, UDF, standalone C/CLI, and `ftlc --diff-opt` UB tests.
- `bench/` & `results/`: Reproducible benchmark suites (`run_m1_shootout.py`, `run_m2_shootout.py`, `run_m3_q5_q7.py`, `run_tpch_shootout.py`) and locked cross-platform JSONs.
- `Makefile`, `scripts/build_native.py`, `M1_VERDICT.md`, `M2_VERDICT.md`, `M3_VERDICT.md`, `M4_M5_VERDICT.md`, `CHANGELOG.md`, `LICENSE` (`MITNC-1.0`).
