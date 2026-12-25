# WarpDB

**FTLC-powered native C++23 compiled analytical SQL engine with Neumann operator fusion, full 22-query TPC-H coverage, zero-dependency Parquet/CSV I/O, Umbra 16-byte German strings, Arrow C Data Interface export, interactive zero-Python CLI REPL, and zero-FFI inline C++23 UDFs.**

**Version:** `0.3.1` | **License:** MIT + NO CLAUDE License (`MITNC-1.0`, SPDX `LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)

---

## Architecture

Analytical databases typically choose between vectorized interpretation (`DuckDB`, `Polars`), which avoids compile lag at the cost of intermediate vectors and slow Python UDF boundaries, or LLVM JIT compilation (`HyPer`, `SingleStore`), which pays `100` to `2,000 ms` per query to compile.

`WarpDB` implements its entire columnar storage engine, Parquet v1/v2 and CSV I/O, SQL parser, cost-based join-graph optimizer, subquery decorrelator, Neumann C++23 code generator, persistent catalog, interactive REPL, and compiler/session driver in zero-dependency C++23 (`cpp/`). Every SQL query and inline C++23 UDF compiles directly into a flat, morsel-driven multi-threaded C++23 standalone `mmap()` executable using Rysana's **FTLC** (`-std=c++23 -O3 --cache=off`) as default backend (`20.5-22.1 ms` median TPC-H compile), with portable `clang++` and `g++` fallbacks:

1. **Native C++23 Storage, Umbra German Strings, & Direct Parquet/CSV Engine (`cpp/src/{storage,parquet_io,csv_io}.cpp`):**
   - Contiguous 64-byte-aligned `.warpdb` `mmap` format supporting `int32`, `int64`, `float32`, `float64`, `bool`, `date32`, `dict_string`, and native open-domain UTF-8 **Umbra 16-byte German strings** (`len`, 4-byte inline big-endian prefix, 8-byte inline tail or heap offset), byte validity maps, and `65,536`-row-group `[min, max, null_count]` zone maps (including 4-byte prefix bounds).
   - Pure C++23 **Parquet v1/v2 Reader & Writer** (`UNCOMPRESSED`, pure-C++23 `SNAPPY`, runtime `dlopen` `ZSTD`; `PLAIN`, `RLE_DICTIONARY`, `PLAIN_DICTIONARY`, `RLE`, `DELTA_BINARY_PACKED`, `DELTA_LENGTH_BYTE_ARRAY`, `DELTA_BYTE_ARRAY`; `DECIMAL`, `DATE`, `NULL`, UTF-8) verified against DuckDB, PyArrow, and Polars files.
   - Pure C++23 **RFC-4180 CSV Reader & Writer** with automatic type inference, quoted fields, and `NULL` handling.
   - Query files directly in SQL (`SELECT ... FROM 'data.parquet'`, `read_parquet(...)`, `read_csv(...)`) and export results natively (`COPY (SELECT ...) TO 'out.parquet' (FORMAT PARQUET)` / `FORMAT CSV`).
2. **Full 22-Query TPC-H SQL Compiler & Optimizer (`cpp/src/{parser,planner,codegen,runtime}.cpp`):**
   - Recursive-descent and Pratt SQL parser with `line:col` diagnostics supporting `SELECT [DISTINCT]`, arithmetic/math, `CASE WHEN`, `COALESCE`, `CAST`, `BETWEEN`, `IN`, `LIKE`/`ILIKE` (with prefix and `memchr`/`memcmp` multi-segment specialization), SQL 3VL `NULL` logic, `DATE`/`INTERVAL`/`EXTRACT`/`DATE_TRUNC`, `SUBSTRING(s FROM a FOR b)`, `GROUP BY`, `HAVING`, `COUNT(DISTINCT)`, Top-N heap `ORDER BY LIMIT`, `WITH` CTEs, implicit comma joins with OR-branch common-conjunct factoring, `INNER`/`LEFT`/`RIGHT`/`FULL`/`SEMI`/`ANTI`/`CROSS`/`ASOF` joins, Window Functions (`ROW_NUMBER`, `RANK`, `DENSE_RANK`, `LAG`, `LEAD`, running/framed aggregates), `UNION`/`INTERSECT`/`EXCEPT`, `CREATE TABLE AS`, `CREATE VIEW`, `DROP`, `SHOW TABLES`, `DESCRIBE`, parameterized queries (`$1`, `$2`), and zero-FFI inline C++23 UDFs (`CREATE FUNCTION ... LANGUAGE CPP`).
   - **Neumann/Kemper Subquery Decorrelation & Magic-Set SIP:** Automatically unnests correlated `EXISTS` (`SEMI JOIN`), `NOT EXISTS` (`ANTI JOIN`), large `IN`/`NOT IN` (`SEMI`/`ANTI`), and correlated scalar aggregate subqueries (pushing selective outer filters and `SEMI` joins into the inner grouped query), plus 1-level derived-table view merging.
   - **Parallel Execution Engine:** 64-partition parallel hash-join builds, parallel CSR `PerfectJoinTable`, Yannakakis reverse-order build-side semi-join reduction, inverted mark-table `SEMI` joins, parallel 2-pass CSR `ASOF JOIN`, dense-partition CSR + LSB radix-sort Window Functions, and 1-entry streaming RLE pre-aggregation on integer-keyed radix `GROUP BY`.
3. **Standalone FTLC-Compiled CLI REPL & `libwarpdb` C ABI (`cpp/src/{cli_main,capi}.cpp`, `src/warpdb/native.py`):**
   - `build/warpdb`: Zero-Python standalone CLI and interactive REPL (`warpdb [db_dir]`, `warpdb query`, `warpdb import`, `warpdb compile`) compiled by `ftlc -std=c++23 -O3 -Wall -Wextra -Werror` (`0` warnings) in **`189.8 ms`** on ARM64 Linux (`1,107.3 KB`, **`0.14 ms`** startup) and **`158.2 ms`** on macOS (`1,179.2 KB`, **`2.61 ms`** startup).
   - `build/libwarpdb.{dylib,so}`: Stable C ABI (`cpp/include/warpdb/warpdb_c.h`) with zero-copy **Apache Arrow C Data Interface** export (`warpdb_result_export_arrow`) wrapped by a thin Python client maintaining 100% Milestone 1 and 2 API compatibility.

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

## Verified Milestone 3 Benchmarks (`$0.00` Cloud Spend)

Full results and gate verdicts are locked in [M3_VERDICT.md](M3_VERDICT.md), [results/m3_tpch_linux_a64.json](results/m3_tpch_linux_a64.json), [results/m3_tpch_macos.json](results/m3_tpch_macos.json), [results/m3_q5_q7_linux_a64.json](results/m3_q5_q7_linux_a64.json), and [results/m3_q5_q7_macos.json](results/m3_q5_q7_macos.json) (Milestone 1 and 2 baselines remain locked in [M1_VERDICT.md](M1_VERDICT.md), [M2_VERDICT.md](M2_VERDICT.md), and `results/m{1,2}_shootout_*.json`). All comparisons run against warm in-memory `DuckDB 2.0.1` and `Polars 2.2.0`.

- **Cross-Platform Parity & UB Verification:** **`245 / 245`** tests pass on both Apple Silicon macOS (`ftlc` + `clang++`) and ARM64 Linux (`ftlc` + `g++`), covering all 183 M1+M2 tests, `22/22` official TPC-H queries (`<= 1.16e-13` max relative diff at SF1 and SF10), `ftlc --diff-opt` UB verification (`0` diffs), DuckDB/PyArrow/Polars Parquet (`UNCOMPRESSED`/`SNAPPY`/`ZSTD`) and CSV direct queries, `COPY TO`, persistent catalog CTAS/VIEWs, and zero-Python CLI REPL.
- **Official 22-Query TPC-H Shootout vs. Warm In-Memory `DuckDB 2.0.1`:**
  - **ARM64 Linux (`20` cores):**
    - **SF1 (`22/22`):** `WarpDB (FTLC)` **`1.608x` geomean speedup** (`17/22` wins, `267.36 ms` total vs. DuckDB `317.46 ms`, median compile **`22.13 ms`**); `WarpDB (GCC)` **`1.217x`** (`13/22` wins).
    - **SF10 (`60M` `lineitem` rows, `22/22`):** `WarpDB (FTLC)` **`1.047x` geomean speedup** (`15/22` wins, median compile **`28.66 ms`**), including `Q01` (`3.07x`), `Q02` (`1.24x`), `Q03` (`1.24x`), `Q04` (`1.67x`), `Q06` (`1.47x`), `Q12` (`1.76x`), `Q13` (`1.71x`), `Q14` (`2.79x`), `Q15` (`1.30x`), `Q17` (`1.22x`), `Q19` (`2.12x`), `Q20` (`1.37x`), and `Q22` (`1.48x`).
  - **Apple Silicon macOS (`18` cores):**
    - **SF1 (`22/22`):** `WarpDB (FTLC)` **`1.163x` geomean speedup** (`12/22` wins, median compile **`21.45 ms`**); `WarpDB (Clang)` **`1.414x` geomean speedup** (`15/22` wins, `148.66 ms` total vs. DuckDB `163.24 ms`).
    - **SF10 (`60M` `lineitem` rows, `22/22`):** `WarpDB (FTLC)` `0.694x` geomean (`6/22` wins: `Q01 2.66x`, `Q06 1.30x`, `Q12 1.38x`, `Q13 1.39x`, `Q14 2.02x`, `Q16 1.02x`, median compile **`20.51 ms`**).
- **M2 Operator Gap Closure (`Q5` & `Q7`):**
  - `Q7` (`10M` partitioned window): `WarpDB (FTLC)` **`107.13 ms`** on ARM64 Linux (`1.68x` faster than DuckDB `180.45 ms`, `1.38x` faster than Polars `148.30 ms`) and **`62.40 ms`** (`56.51 ms` Clang) on macOS (`2.59x` faster than DuckDB `161.79 ms`, `1.86x` faster than Polars `116.02 ms`).
  - `Q5` (`20M` Umbra German Strings): `WarpDB (FTLC)` **`32.17 ms`** on ARM64 Linux (`1.41x` faster than Polars `45.50 ms`) and **`21.38 ms`** (`18.73 ms` Clang, beating both DuckDB `19.79 ms` and Polars `19.52 ms`) on macOS.

---

## Repository Layout

- `cpp/include/warpdb/`: Zero-dependency C++23 headers (`types.hpp`, `german_string.hpp`, `json_mini.hpp`, `storage.hpp`, `csv_io.hpp`, `parquet_io.hpp`, `ast.hpp`, `parser.hpp`, `ir.hpp`, `planner.hpp`, `codegen.hpp`, `runtime.hpp`, `warpdb_c.h`).
- `cpp/src/`: Native C++23 implementation (`storage.cpp`, `csv_io.cpp`, `parquet_io.cpp`, `parser.cpp`, `planner.cpp`, `codegen.cpp`, `runtime.cpp`, `capi.cpp`, `cli_main.cpp`).
- `src/warpdb/`: Thin Python `ctypes` client over `libwarpdb` and Arrow C Data Interface (`native.py`, `types.py`, `storage.py`, `runtime.py`, `codegen.py`, `compiler.py`, `cli.py`).
- `tests/`: `245` differential parity, official 22-query TPC-H, Parquet/CSV, REPL, persistent catalog, German string, multi-way join, window, `ASOF JOIN`, UDF, standalone C/CLI, and `ftlc --diff-opt` UB tests.
- `bench/` & `results/`: Reproducible benchmark suites (`run_m1_shootout.py`, `run_m2_shootout.py`, `run_m3_q5_q7.py`, `run_tpch_shootout.py`) and locked cross-platform JSONs.
- `Makefile`, `scripts/build_native.py`, `M1_VERDICT.md`, `M2_VERDICT.md`, `M3_VERDICT.md`, `CHANGELOG.md`, `LICENSE` (`MITNC-1.0`).
