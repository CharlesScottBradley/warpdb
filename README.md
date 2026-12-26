# WarpDB

**FTLC-powered native C++23 compiled analytical SQL engine with single-binary multi-stage in-RAM fusion, direct-on-compressed `.warpdb` v3 columnar storage, full 22-query TPC-H coverage, zero-dependency Parquet/CSV I/O, Umbra 16-byte German strings, Arrow C Data Interface export, interactive zero-Python CLI REPL, and zero-FFI inline C++23 UDFs.**

**Version:** `0.5.0-a` | **License:** MIT + NO CLAUDE License (`MITNC-1.0`, SPDX `LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)

---

## Architecture

Analytical databases typically choose between vectorized interpretation (`DuckDB`, `Polars`), which avoids compile lag at the cost of intermediate vectors and slow Python UDF boundaries, or LLVM JIT compilation (`HyPer`, `SingleStore`), which pays `100` to `2,000 ms` per query to compile.

`WarpDB` implements its entire compressed columnar storage engine, Parquet v1/v2 and CSV I/O, SQL parser, algebraic and cost-based join-graph optimizer, subquery decorrelator, single-binary multi-stage Neumann C++23 code generator, persistent catalog, interactive REPL, and compiler/session driver in zero-dependency C++23 (`cpp/`). Every SQL query (including multi-stage CTEs, derived tables, and correlated subqueries) and inline C++23 UDF compiles directly into a single flat, morsel-driven multi-threaded C++23 standalone `mmap()` executable using Rysana's **FTLC** (`-std=c++23 -O3 --cache=off`) as default backend (`19.4-26.6 ms` median TPC-H compile, `0` register spill slots across all 22 queries), with portable `clang++` and `g++` fallbacks:

1. **`.warpdb` v3 Direct-on-Compressed Storage, Rich Analytical Types, Umbra German Strings, & Direct Parquet/CSV Engine (`cpp/src/{storage,parquet_io,csv_io}.cpp`, `cpp/include/warpdb/lz4_mini.hpp`):**
   - Contiguous 64-byte-aligned `.warpdb` v3 `mmap` format with lossless per-column codecs (`CONSTANT`, `DICT_U8`/`U16`, `FOR_U8`/`U16`/`U32`, exact integer-scaled `SCALED_U8`/`I16`/`I32`, and parallel pure-C++23 `STR_LZ4` row groups), `3.04x` compression over uncompressed v2 (`3.67 GiB` vs. `11.16 GiB` at TPC-H SF10), `100%` v1/v2 `RAW` backward compatibility, full support for `TIMESTAMP`, `TIMESTAMPTZ`, `TIME`, `DECIMAL64`, `DECIMAL128`, native open-domain UTF-8 **Umbra 16-byte German strings**, byte validity maps, `65,536`-row-group `[min, max, null_count]` zone maps, and certified `is_sorted`/`is_unique` column metadata.
   - Pure C++23 **Parquet v1/v2 Reader & Writer** (`UNCOMPRESSED`, pure-C++23 `SNAPPY`, runtime `dlopen` `ZSTD`; `PLAIN`, `RLE_DICTIONARY`, `PLAIN_DICTIONARY`, `RLE`, `DELTA_BINARY_PACKED`, `DELTA_LENGTH_BYTE_ARRAY`, `DELTA_BYTE_ARRAY`; `DECIMAL64`/`128`, `DATE`, `TIMESTAMP`/`TIMESTAMPTZ`, `TIME`, `NULL`, UTF-8) verified against DuckDB, PyArrow, and Polars files.
   - Pure C++23 **RFC-4180 CSV Reader & Writer** with automatic type inference, quoted fields, and `NULL` handling.
   - Query files directly in SQL (`SELECT ... FROM 'data.parquet'`, `read_parquet(...)`, `read_csv(...)`), query in-memory Python DataFrames/Arrow tables with zero disk writes via immediately-unlinked kernel SHM FDs (`con.register_arrow(...)`, `warpdb.sql("SELECT ... FROM my_df")`), and export results natively (`COPY (SELECT ...) TO 'out.parquet' (FORMAT PARQUET)` / `FORMAT CSV`).
2. **Full 22-Query TPC-H Single-Binary SQL Compiler & Algebraic Optimizer (`cpp/src/{parser,planner}.cpp`, `cpp/src/codegen_{core,expr,join,agg,stage}.cpp`, `cpp/src/runtime_{catalog,exec,fastpath}.cpp`):**
   - Recursive-descent and Pratt SQL parser with `line:col` diagnostics supporting `SELECT [DISTINCT]`, arithmetic/math, `CASE WHEN`, `COALESCE`, `CAST`, `BETWEEN`, `IN`, `LIKE`/`ILIKE` (with prefix and SWAR 2-byte `warp_memmem` specialization), SQL 3VL `NULL` logic, `DATE`/`TIMESTAMP`/`TIMESTAMPTZ`/`TIME`/`INTERVAL`/`EXTRACT`/`DATE_TRUNC`/`DATE_DIFF`, `DECIMAL64`/`DECIMAL128`, `SUBSTRING(s FROM a FOR b)`, `GROUP BY`, `HAVING`, `COUNT(DISTINCT)`, Top-N heap `ORDER BY LIMIT`, `WITH` CTEs, implicit comma joins with OR-disjunction single-table pushdown, `INNER`/`LEFT`/`RIGHT`/`FULL`/`SEMI`/`ANTI`/`CROSS`/`ASOF` joins, Window Functions (`ROW_NUMBER`, `RANK`, `DENSE_RANK`, `LAG`, `LEAD`, running/framed aggregates), `UNION`/`INTERSECT`/`EXCEPT`, `CREATE TABLE AS`, `CREATE VIEW`, `DROP`, `SHOW TABLES`, `DESCRIBE`, parameterized queries (`$1`, `$2`), and zero-FFI inline C++23 UDFs (`CREATE FUNCTION ... LANGUAGE CPP`).
   - **Single-Binary Multi-Stage Fusion & Algebraic Passes:** Compiles CTEs, derived tables, and decorrelated subqueries into one in-RAM multi-stage binary (`num_compiles == 1`, `temp_dirs_used == 0`), with equivalence-class transitive closure, cyclic PK splitting, bottom-up cascading Yannakakis build-side semi-join reduction, late-build bushy join inversion, Magic-Set SIP, certified `is_sorted` zero-hash-table streaming `GROUP BY`, functional-dependency group-key pruning, and probe-first fused `(min, max)` witness `SEMI`/`ANTI` execution.
   - **FTLC-Native Execution Engine:** Constant-folded direct-on-compressed predicates, 64-bit SWAR compressed predicate filtering (`FOR_U8`/`DICT_U8`/`SCALED_U8`/`FOR_U16`), exact `__int128` scaled accumulation, Pigeonhole Identity-Indexed Joins (`0 ms` unfiltered build, zero-atomic 64-bit word-aligned bitsets when filtered), 16-row 3-stage `WARP_PREFETCH` (`__builtin_ftl_vprefetch`) batch hash-join probing, wild-copy LZ4 decompression with streaming RG-local and parallel partial-prefix lazy Top-K `STR_LZ4` decoding, 64-partition parallel hash-join builds, parallel 2-pass CSR `ASOF JOIN`, dense-partition CSR + LSB radix-sort Window Functions, and compact 32-bit intermediate row payloads.
3. **Standalone FTLC-Compiled CLI REPL & `libwarpdb` C ABI (`cpp/src/{cli_main,capi}.cpp`, `src/warpdb/native.py`):**
   - `build/warpdb`: Zero-Python standalone CLI and interactive REPL (`warpdb [db_dir]`, `warpdb query`, `warpdb import`, `warpdb compile`) compiled by `ftlc -std=c++23 -O3 -Wall -Wextra -Werror` (`0` warnings) in **`310.4 ms`** on ARM64 Linux (`1,659.3 KB`, **`0.33 ms`** startup) and **`239.6 ms`** on macOS (`1,760.3 KB`, **`3.01 ms`** startup).
   - `build/libwarpdb.{dylib,so}`: Stable C ABI (`cpp/include/warpdb/warpdb_c.h`) with bidirectional zero-copy **Apache Arrow C Data Interface** import (`warpdb_register_arrow`) and export (`warpdb_result_export_arrow`) wrapped by a thin Python client maintaining 100% Milestone 1 through 5 API compatibility.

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

## Verified Milestone 6a Benchmarks (`v0.5.0-a`, `$0.00` Cloud Spend)

Locked Milestone 6a TPC-H shootouts are saved in [results/m6a_tpch_linux_a64.json](results/m6a_tpch_linux_a64.json) and [results/m6a_tpch_macos.json](results/m6a_tpch_macos.json) (prior Milestone 1 through 5 baselines remain locked in [M1_VERDICT.md](M1_VERDICT.md), [M2_VERDICT.md](M2_VERDICT.md), [M3_VERDICT.md](M3_VERDICT.md), [M4_M5_VERDICT.md](M4_M5_VERDICT.md), and `results/m{1,2,3,4_m5}_*.json`). All comparisons run against warm in-memory `DuckDB 2.0.1` and `Polars 2.2.0`.

- **Cross-Platform Parity & UB Verification:** **`301 / 301`** tests pass on both Apple Silicon macOS (`ftlc` + `clang++`) and ARM64 Linux (`ftlc` + `g++`), covering all 291 prior tests plus 10 M6a suites (`TIMESTAMP`/`TIMESTAMPTZ`/`TIME`, `DECIMAL64`/`128`, zero-disk SHM replacement scans, SWAR boundaries, late-build bushy join inversion, adversarial `STR_LZ4`, and `ftlc --diff-opt` UB audits), `22/22` official TPC-H queries (`<= 2.2e-16` max relative diff at SF1 and SF10), and `0` compiler warnings.
- **`.warpdb` v3 Storage Compression:** Compresses TPC-H SF10 from `11,426.98 MB` (v2) to **`3,758.67 MB`** (`3.67 GiB`, **`3.04x`** reduction, `1.394x` DuckDB) and SF1 from `1,104.54 MB` to **`362.29 MB`** (**`3.049x`**) with `0` precision loss and `100%` v2 backward compatibility.
- **Single-Binary Multi-Stage Fusion:** All **`22/22`** TPC-H queries compile into `1` fused binary (`num_compiles == 1`, `temp_dirs_used == 0`), with parallel partial-prefix `STR_LZ4` output decoding reducing `Q10` SF10 wall time from `78.72 ms` to **`32.54 ms`** on ARM64 Linux and from `63.11 ms` to **`30.22 ms`** on macOS.
- **Official 22-Query TPC-H Shootout vs. Warm In-Memory `DuckDB 2.0.1` (`v0.5.0-a`):**
  - **ARM64 Linux (`20` cores):**
    - **SF1 (`22/22`):** `WarpDB (FTLC)` **`3.282x` geomean speedup** (**`20/22`** wins, `139.85 ms` total warm / `173.93 ms` wall vs. DuckDB `326.80 ms`, median compile **`25.45 ms`**); `WarpDB (GCC)` **`2.344x`** (`19/22` wins, `222.09 ms`).
    - **SF10 (`60M` `lineitem` rows, `22/22`):** `WarpDB (FTLC)` **`2.400x` geomean speedup** (**`21/22`** wins, **`637.06 ms`** total warm / `701.36 ms` wall vs. DuckDB `1,374.62 ms`, median compile **`22.86 ms`**); `WarpDB (GCC)` **`2.333x`** (`20/22` wins, `710.87 ms`). Highlights: `Q01` (`3.00x`), `Q06` (`3.94 ms`, `3.92x`), `Q09` (`86.64 ms`, `2.21x`, down from `137.04 ms`), `Q10` (`26.23 ms` exec / `32.54 ms` wall, `3.82x`), `Q13` (`65.67 ms`, `1.87x`, down from `90.82 ms`), `Q14` (`8.11x`), `Q18` (`4.51x`), and `Q19` (`7.44x`).
  - **Apple Silicon macOS (`18` cores):**
    - **SF1 (`22/22`):** `WarpDB (FTLC)` **`2.145x` geomean speedup** (`18/22` wins, `106.31 ms` total warm / `120.21 ms` wall vs. DuckDB `172.57 ms`, median compile **`20.38 ms`**); `WarpDB (Clang)` **`3.097x`** (`21/22` wins, `77.08 ms`).
    - **SF10 (`60M` `lineitem` rows, `22/22`):** `WarpDB (FTLC)` **`1.700x` geomean speedup** (**`19/22`** wins, `575.36 ms` total warm / `599.59 ms` wall vs. DuckDB `899.49 ms`, median compile **`20.18 ms`**); `WarpDB (Clang)` **`2.201x`** (`21/22` wins, `459.36 ms`). Highlights: `Q06` (`3.06 ms`, `3.98x` FTLC / `5.21x` Clang), `Q09` (`66.83 ms`, `1.58x`, down from `99.96 ms`), `Q10` (`30.22 ms` wall, `2.47x`), `Q13` (`67.95 ms`, `1.59x`, down from `85.92 ms`), `Q14` (`5.91x`), and `Q19` (`5.91x`).
- **Operator Benchmarks (`Q5` & `Q7`, locked in `v0.4.0`):**
  - `Q7` (`10M` partitioned window): `WarpDB (FTLC)` **`113.58 ms`** on ARM64 Linux (`1.58x` faster than DuckDB `179.64 ms`, `1.32x` faster than Polars `149.36 ms`) and **`63.62 ms`** (`55.18 ms` Clang) on macOS (`2.44x` faster than DuckDB `155.09 ms`, `1.81x` faster than Polars `115.12 ms`).
  - `Q5` (`20M` Umbra German Strings): `WarpDB (FTLC)` **`32.64 ms`** on ARM64 Linux (`1.37x` faster than Polars `44.61 ms`) and **`22.12 ms`** (`17.29 ms` Clang, faster than both DuckDB `18.45 ms` and Polars `19.28 ms`) on macOS.

---

## Repository Layout

- `cpp/include/warpdb/`: Zero-dependency C++23 headers (`types.hpp`, `german_string.hpp`, `json_mini.hpp`, `lz4_mini.hpp`, `storage.hpp`, `csv_io.hpp`, `parquet_io.hpp`, `ast.hpp`, `parser.hpp`, `ir.hpp`, `planner.hpp`, `codegen.hpp`, `codegen_internal.hpp`, `runtime.hpp`, `runtime_internal.hpp`, `warpdb_c.h`).
- `cpp/src/`: Native C++23 implementation (`storage.cpp`, `csv_io.cpp`, `parquet_io.cpp`, `parser.cpp`, `planner.cpp`, `codegen_{core,expr,join,agg,stage}.cpp`, `runtime_{catalog,exec,fastpath}.cpp`, `capi.cpp`, `cli_main.cpp`).
- `src/warpdb/`: Thin Python `ctypes` client over `libwarpdb` and Arrow C Data Interface (`native.py`, `types.py`, `storage.py`, `runtime.py`, `codegen.py`, `compiler.py`, `cli.py`).
- `tests/`: `301` differential parity, official 22-query TPC-H, M6a rich-types/SHM/Perf-Hunt-1, Track A compression/fusion/algebraic/prefetch, Parquet/CSV, REPL, persistent catalog, German string, multi-way join, window, `ASOF JOIN`, UDF, standalone C/CLI, and `ftlc --diff-opt` UB tests.
- `bench/` & `results/`: Reproducible benchmark suites (`run_m1_shootout.py`, `run_m2_shootout.py`, `run_m3_q5_q7.py`, `run_tpch_shootout.py`) and locked cross-platform JSONs.
- `Makefile`, `scripts/build_native.py`, `M1_VERDICT.md`, `M2_VERDICT.md`, `M3_VERDICT.md`, `M4_M5_VERDICT.md`, `CHANGELOG.md`, `LICENSE` (`MITNC-1.0`).
