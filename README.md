# WarpDB

**FTLC-powered native C++23 compiled analytical SQL engine with stateful crash-safe `.warpdb` v4 storage (full DML, CRC32 WAL, MVCC, `VACUUM`), out-of-core spilling under `SET memory_limit`, cooperative SHM query cancellation, single-binary multi-stage in-RAM fusion, direct-on-compressed `.warpdb` v3 columnar codecs, zero-disk SHM Arrow replacement scans, zero-compile fast-path evaluation, pure-C++23 ZSTD/GZIP/Snappy Parquet + parallel NDJSON + CSV I/O, full 22-query TPC-H coverage, Umbra 16-byte German strings, interactive zero-Python CLI REPL, and zero-FFI inline C++23 UDFs.**

**Version:** `0.6.0` | **License:** MIT + NO CLAUDE License (`MITNC-1.0`, SPDX `LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)

---

## Architecture

Analytical databases typically choose between vectorized interpretation (`DuckDB`, `Polars`), which avoids compile lag at the cost of intermediate vectors and slow Python UDF boundaries, or LLVM JIT compilation (`HyPer`, `SingleStore`), which pays `100` to `2,000 ms` per query to compile.

`WarpDB` implements its entire compressed columnar storage engine, Parquet v1/v2 and CSV I/O, SQL parser, algebraic and cost-based join-graph optimizer, subquery decorrelator, single-binary multi-stage Neumann C++23 code generator, persistent catalog, interactive REPL, and compiler/session driver in zero-dependency C++23 (`cpp/`). Every SQL query (including multi-stage CTEs, derived tables, and correlated subqueries) and inline C++23 UDF compiles directly into a single flat, morsel-driven multi-threaded C++23 standalone `mmap()` executable using Rysana's **FTLC** (`-std=c++23 -O3 --cache=off`) as default backend (`19.4-26.6 ms` median TPC-H compile, `0` register spill slots across all 22 queries), with portable `clang++` and `g++` fallbacks:

1. **Stateful `.warpdb` v4 Storage, Direct-on-Compressed v3 Codecs, Rich Analytical Types, Umbra German Strings, & Zero-Dependency Parquet/JSON/CSV Engine (`cpp/src/{storage,v4_storage,parquet_io,json_io,csv_io}.cpp`, `cpp/include/warpdb/{lz4_mini,deflate_mini,zstd_mini}.hpp`):**
   - Append-only multi-segment `.warpdb` v4 mutable tables with CRC32-checksummed binary `wal.bin` for micro-batch `INSERT VALUES`, per-segment 1-bit deletion tombstones (`tombstone.bin`, checked inline only when present), atomic `fsync -> rename -> fsync(dir)` epoch `manifest.json`, POSIX `flock` MVCC snapshots, `CHECKPOINT`, and `VACUUM [ORDER BY]` compaction restoring `is_sorted = true`.
   - Contiguous 64-byte-aligned `.warpdb` v3 `mmap` segments with lossless per-column codecs (`CONSTANT`, `DICT_U8`/`U16`, `FOR_U8`/`U16`/`U32`, exact integer-scaled `SCALED_U8`/`I16`/`I32`, and parallel pure-C++23 `STR_LZ4` row groups with partial-prefix decompression), `3.04x` compression over uncompressed v2 (`3.67 GiB` vs. `11.16 GiB` at TPC-H SF10), `100%` v1/v2 `RAW` backward compatibility, full support for `TIMESTAMP`, `TIMESTAMPTZ`, `TIME`, `DECIMAL64`, `DECIMAL128`, native open-domain UTF-8 **Umbra 16-byte German strings**, byte validity maps, `65,536`-row-group `[min, max, null_count]` zone maps, and certified `is_sorted`/`is_unique` column metadata.
   - Pure C++23 **Parquet v1/v2 Reader & Writer** (`UNCOMPRESSED`, pure-C++23 `SNAPPY`, pure-C++23 RFC-1951 `GZIP`, pure-C++23 RFC-8878 `ZSTD` with zero `dlopen` in standalone FTLC CLI; `PLAIN`, `RLE_DICTIONARY`, `PLAIN_DICTIONARY`, `RLE`, `DELTA_BINARY_PACKED`, `DELTA_LENGTH_BYTE_ARRAY`, `DELTA_BYTE_ARRAY`; `DECIMAL64`/`128`, `DATE`, `TIMESTAMP`/`TIMESTAMPTZ`, `TIME`, `NULL`, UTF-8) with streaming column projection, row-group statistics pruning, footer-only `COUNT(*)`, recursive `**` globs, and Hive partition inference/pruning.
   - Pure C++23 **Parallel JSON/NDJSON & RFC-4180 CSV Engines** with automatic schema/type inference, compiled zero-allocation `json_extract*` / `->` / `->>`, `read_parquet`/`read_json`/`read_ndjson`/`read_csv`, zero-disk kernel SHM FD replacement scans over Python Arrow/Polars/Pandas/NumPy objects (`con.register_arrow(...)`, `warpdb.sql(...)`), and native `COPY TO` (Parquet, JSON/NDJSON, CSV).
2. **Daily-Driver SQL Compiler, Zero-Compile Fast Path, & Algebraic Optimizer (`cpp/src/{parser,planner}.cpp`, `cpp/src/codegen_{core,expr,join,agg,stage}.cpp`, `cpp/src/runtime_{catalog,exec,fastpath}.cpp`):**
   - Recursive-descent and Pratt SQL parser with `line:col` diagnostics supporting `SELECT [DISTINCT]`, `* EXCLUDE`/`REPLACE`, `QUALIFY`, `AGG(...) FILTER (WHERE ...)`, `GROUP BY ALL`, `ORDER BY ALL`, `ROLLUP`/`CUBE`/`GROUPING SETS`, `PIVOT`/`UNPIVOT`, `JOIN ... USING`, `TRY_CAST`, `CASE WHEN`, `COALESCE`, `NULLIF`, `IF`, `GREATEST`, `LEAST`, `BETWEEN`, `IN`, `LIKE`/`ILIKE`, `REGEXP_MATCHES`/`REGEXP_REPLACE`, `||`, SQL 3VL `NULL` logic, `DATE`/`TIMESTAMP`/`TIMESTAMPTZ`/`TIME`/`INTERVAL`/`EXTRACT`/`DATE_TRUNC`/`DATE_DIFF`/`STRFTIME`/`STRPTIME`/`NOW()`/`CURRENT_DATE`, `DECIMAL64`/`DECIMAL128`, `STRING_AGG`/`STDDEV_*`/`VAR_*`/`MEDIAN`/`QUANTILE`/`PERCENTILE_CONT`/`ARG_MAX`/`ARG_MIN`/`FIRST`/`LAST`, `WITH` CTEs, implicit comma joins, `INNER`/`LEFT`/`RIGHT`/`FULL`/`SEMI`/`ANTI`/`CROSS`/`ASOF` joins, Window Functions, `UNION`/`INTERSECT`/`EXCEPT`, `CREATE TABLE AS`, `CREATE VIEW`, `DROP`, `SHOW TABLES`, `DESCRIBE`, parameterized queries (`$1`, `$2`), and zero-FFI inline C++23 UDFs (`CREATE FUNCTION ... LANGUAGE CPP`).
   - **Zero-Compile Fast-Path Evaluator (`runtime_fastpath.cpp`):** Answers constant-only `SELECT`, unfiltered `COUNT(*)`, and unfiltered `LIMIT k` (`k <= 1024`) in `< 0.6 ms` cold with `0` compiles across `.warpdb` v1/v2/v3, SHM, and Parquet footers.
   - **Single-Binary Multi-Stage Fusion & Algebraic Passes:** Compiles CTEs, derived tables, and decorrelated subqueries into one in-RAM multi-stage binary (`num_compiles == 1`, `temp_dirs_used == 0`), with equivalence-class transitive closure, cyclic PK splitting, bottom-up cascading Yannakakis build-side semi-join reduction, late-build bushy join inversion, Magic-Set SIP, certified `is_sorted` zero-hash-table streaming `GROUP BY`, functional-dependency group-key pruning, and probe-first fused `(min, max)` witness `SEMI`/`ANTI` execution.
   - **FTLC-Native Execution Engine:** Constant-folded direct-on-compressed predicates, 64-bit SWAR compressed predicate filtering (`FOR_U8`/`DICT_U8`/`SCALED_U8`/`FOR_U16`), exact `__int128` scaled accumulation, Pigeonhole Identity-Indexed Joins (`0 ms` unfiltered build, zero-atomic 64-bit word-aligned bitsets when filtered), 16-row 3-stage `WARP_PREFETCH` (`__builtin_ftl_vprefetch`) batch hash-join probing, wild-copy LZ4 decompression with streaming RG-local and parallel partial-prefix lazy Top-K `STR_LZ4` decoding, 64-partition parallel hash-join builds, parallel 2-pass CSR `ASOF JOIN`, dense-partition CSR + LSB radix-sort Window Functions, and compact 32-bit intermediate row payloads.
   - **Out-of-Core Spilling & Cooperative Cancellation:** 64-partition spilling Radix Aggregation, 64-partition spilling Grace Hash Join (`INNER`/`LEFT`), and External K-Way Merge Sort under `SET memory_limit` (`0` spill code emitted when unconstrained, `0` leaked `.spill` files), plus `< 3 ms` cooperative SHM cancellation (`con.cancel()`, `warpdb_cancel()`, CLI `SIGINT`) preserving persistent `--serve` workers.
3. **Standalone FTLC-Compiled CLI REPL & `libwarpdb` C ABI (`cpp/src/{cli_main,capi}.cpp`, `src/warpdb/native.py`):**
   - `build/warpdb`: Zero-Python standalone CLI and interactive REPL (`warpdb [db_dir]`, `warpdb query`, `warpdb import`, `warpdb compile`) compiled by `ftlc 0.4.24 -std=c++23 -O3 -Wall -Wextra -Werror` (`0` warnings) in **`414.9 ms`** on ARM64 Linux (`2,350.5 KB`, **`0.27 ms`** startup) and **`330.4 ms`** on macOS (`2,502.4 KB`, **`3.64 ms`** startup).
   - `build/libwarpdb.{dylib,so}`: Stable C ABI (`cpp/include/warpdb/warpdb_c.h`) with bidirectional zero-copy **Apache Arrow C Data Interface** import (`warpdb_register_arrow`) and export (`warpdb_result_export_arrow`) wrapped by a thin Python client (`warpdb.connect()`, `warpdb.sql()`, `warpdb.read_parquet()`, `warpdb.read_csv()`, `warpdb.read_json()`).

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

## Verified Milestone 7 Benchmarks (`v0.6.0`, `ftlc 0.4.24`, `$0.00` Cloud Spend)

Full Milestone 7 kill-gate results are documented in [M7_VERDICT.md](M7_VERDICT.md) with locked artifacts in [results/m7_stateful_spill_linux_a64.json](results/m7_stateful_spill_linux_a64.json), [results/m7_stateful_spill_macos.json](results/m7_stateful_spill_macos.json), [results/m7_tpch_linux_a64.json](results/m7_tpch_linux_a64.json), and [results/m7_tpch_macos.json](results/m7_tpch_macos.json) (prior Milestone 1 through 6 baselines remain locked in [M1_VERDICT.md](M1_VERDICT.md), [M2_VERDICT.md](M2_VERDICT.md), [M3_VERDICT.md](M3_VERDICT.md), [M4_M5_VERDICT.md](M4_M5_VERDICT.md), [M6_VERDICT.md](M6_VERDICT.md), and `results/m{1,2,3,4_m5,6a,6}_*.json`). All comparisons run against warm in-memory `DuckDB 2.0.1` and `Polars 2.2.0`.

- **Cross-Platform Parity & UB Verification:** **`396 / 396`** tests pass on both Apple Silicon macOS (`ftlc 0.4.24` + `clang++`) and ARM64 Linux (`ftlc 0.4.24` + `g++`), covering all 367 prior tests plus 29 M7 tests (`.warpdb` v4 DML/WAL/tombstones, `VACUUM ORDER BY`, simulated crash before manifest rename, corrupt WAL tail replay, concurrent MVCC snapshots, `SET`/`PRAGMA`, 64-partition Radix Agg / Grace Join / External Merge Sort spilling, cooperative SHM and CLI `SIGINT` cancellation, shared atomic dense SUM, and `ftlc --diff-opt` UB audits), `22/22` official TPC-H queries (`<= 2.2e-16` max relative diff), and `0` compiler warnings.
- **Stateful DML, Out-of-Core Spilling, & Cancellation (`v0.6.0`):**
  - `.warpdb` v4 `1M`-row DML (`VACUUM ORDER BY` restores `1` segment, `0` tombstones, `is_sorted = true`): WAL commit `0.793 ms` macOS / `5.301 ms` Linux; bulk `1M` `INSERT` `204.52 ms` macOS / `149.30 ms` Linux; `VACUUM ORDER BY` `155.26 ms` macOS / `270.95 ms` Linux; simulated crash recovery and corrupt WAL tail recovery PASS.
  - Out-of-core spilling under `SET memory_limit` (`4 MB` to `8 MB`): `2M` Radix Agg (`56 MB` spilled / `64` files), `1.5M x 60K` Grace `INNER` & `LEFT` Join (`23.8 MB` / `128` files), and `1.5M` External Merge Sort (`22.9 MB` / `13` files) all complete with `0` leaked `.spill` files and exact DuckDB parity on both platforms.
  - Cooperative SHM cancellation on `12M`-row scans: **`2.17 ms`** median on macOS and **`2.41 ms`** median on ARM64 Linux (`< 50 ms` kill gate), with persistent `--serve` workers remaining healthy across all trials.
- **Zero-Compile Fast Path & Zero-Disk 10M SHM (locked in `v0.5.0`):**
  - Cold `SELECT COUNT(*) FROM lineitem` (`60M` SF10 rows): **`0.060 ms`** macOS / **`0.043 ms`** ARM64 Linux (`0` compiles).
  - Cold `SELECT * FROM lineitem LIMIT 10` (`60M` SF10 compressed v3 rows): **`0.558 ms`** macOS / **`0.455 ms`** ARM64 Linux (`0` compiles).
  - Zero-disk `10M`-row PyArrow SHM `GROUP BY` (`0` disk bytes): **`2.24 ms`** exec / `3.34 ms` wall vs. DuckDB `10.02 ms` (**`4.47x`** / **`3.00x`**) on macOS and **`2.08 ms`** exec / `2.53 ms` wall vs. DuckDB `8.65 ms` (**`4.16x`** / **`3.41x`**) on ARM64 Linux.
  - Parallel NDJSON + compiled `json_extract*` (`100K` rows, `6.27 MB`): **`10.33 ms`** (`607.2 MB/s`, **`4.94x`** faster than DuckDB `51.07 ms`) on macOS and **`19.24 ms`** (`326.1 MB/s`, **`3.00x`** faster than DuckDB `57.72 ms`) on ARM64 Linux.
- **Official 22-Query TPC-H Shootout vs. Warm In-Memory `DuckDB 2.0.1` (`v0.6.0`):**
  - **ARM64 Linux (`20` cores, `ftlc 0.4.24`):**
    - **SF1 (`22/22`):** `WarpDB (FTLC)` **`3.505x` geomean speedup** (**`21/22`** wins, `130.06 ms` total warm / `161.82 ms` wall vs. DuckDB `318.05 ms`, median compile **`24.62 ms`**); `WarpDB (GCC)` **`2.904x`** (`22/22` wins, `140.69 ms`).
    - **SF10 (`60M` `lineitem` rows, `22/22`):** `WarpDB (FTLC)` **`2.537x` geomean speedup** (**`22/22` clean sweep**, **`635.93 ms`** total warm / `699.75 ms` wall vs. DuckDB `1,391.75 ms`, median compile **`28.11 ms`**); `WarpDB (GCC)` **`2.488x`** (`21/22` wins, `675.35 ms`). Highlights: `Q01` (`3.10x`), `Q06` (`4.00 ms`, `4.11x`), `Q09` (`90.30 ms`, `2.15x`), `Q10` (`25.88 ms`, `4.00x`), `Q14` (`7.21x`), `Q15` (`12.94 ms`, `1.99x`), `Q18` (`4.62x`), and `Q19` (`7.16x`).
  - **Apple Silicon macOS (`18` cores, `ftlc 0.4.24`):**
    - **SF1 (`22/22`):** `WarpDB (FTLC)` **`2.359x` geomean speedup** (**`20/22`** wins, `100.30 ms` total warm / `118.71 ms` wall vs. DuckDB `183.86 ms`, median compile **`22.66 ms`**); `WarpDB (Clang)` **`3.239x`** (`21/22` wins, `76.77 ms`).
    - **SF10 (`60M` `lineitem` rows, `22/22`):** `WarpDB (FTLC)` **`1.822x` geomean speedup** (**`20/22`** wins, `564.92 ms` total warm / `592.68 ms` wall vs. DuckDB `947.99 ms`, median compile **`22.48 ms`**); `WarpDB (Clang)` **`2.366x`** (`21/22` wins, `435.61 ms`). Highlights: `Q01` (`2.64x`), `Q06` (`3.47 ms`, `2.94x` FTLC / `4.04x` Clang), `Q10` (`25.98 ms`, `2.29x`), `Q14` (`5.89x`), `Q15` (`14.92 ms`, `1.18x`), `Q18` (`4.01x`), and `Q19` (`6.95x`).
- **Operator Benchmarks (`Q5` & `Q7`, locked in `v0.4.0`):**
  - `Q7` (`10M` partitioned window): `WarpDB (FTLC)` **`113.58 ms`** on ARM64 Linux (`1.58x` faster than DuckDB `179.64 ms`, `1.32x` faster than Polars `149.36 ms`) and **`63.62 ms`** (`55.18 ms` Clang) on macOS (`2.44x` faster than DuckDB `155.09 ms`, `1.81x` faster than Polars `115.12 ms`).
  - `Q5` (`20M` Umbra German Strings): `WarpDB (FTLC)` **`32.64 ms`** on ARM64 Linux (`1.37x` faster than Polars `44.61 ms`) and **`22.12 ms`** (`17.29 ms` Clang, faster than both DuckDB `18.45 ms` and Polars `19.28 ms`) on macOS.

---

## Repository Layout

- `cpp/include/warpdb/`: Zero-dependency C++23 headers (`types.hpp`, `german_string.hpp`, `json_mini.hpp`, `lz4_mini.hpp`, `deflate_mini.hpp`, `zstd_mini.hpp`, `storage.hpp`, `v4_storage.hpp`, `csv_io.hpp`, `parquet_io.hpp`, `json_io.hpp`, `ast.hpp`, `parser.hpp`, `ir.hpp`, `planner.hpp`, `codegen.hpp`, `codegen_internal.hpp`, `runtime.hpp`, `runtime_internal.hpp`, `warpdb_c.h`).
- `cpp/src/`: Native C++23 implementation (`storage.cpp`, `v4_storage.cpp`, `csv_io.cpp`, `parquet_io.cpp`, `json_io.cpp`, `parser.cpp`, `planner.cpp`, `codegen_{core,expr,join,agg,stage}.cpp`, `runtime_{catalog,exec,fastpath}.cpp`, `capi.cpp`, `cli_main.cpp`).
- `src/warpdb/`: Thin Python `ctypes` client over `libwarpdb` and Arrow C Data Interface (`native.py`, `types.py`, `storage.py`, `runtime.py`, `codegen.py`, `compiler.py`, `cli.py`).
- `tests/`: `396` differential parity, official 22-query TPC-H, M7 stateful v4/DML/WAL/crash-recovery/spilling/cancellation, M6a/M6b rich-types/SHM/fast-path/ZSTD-GZIP-Parquet/Hive/JSON/SQL/Perf-Hunt-1, Track A compression/fusion/algebraic/prefetch, Parquet/CSV, REPL, persistent catalog, German string, multi-way join, window, `ASOF JOIN`, UDF, standalone C/CLI, and `ftlc --diff-opt` UB tests.
- `bench/` & `results/`: Reproducible benchmark suites (`run_m1_shootout.py`, `run_m2_shootout.py`, `run_m3_q5_q7.py`, `run_m6_usability_bench.py`, `run_m7_stateful_spill_bench.py`, `run_tpch_shootout.py`) and locked cross-platform JSONs.
- `Makefile`, `scripts/build_native.py`, `M1_VERDICT.md`, `M2_VERDICT.md`, `M3_VERDICT.md`, `M4_M5_VERDICT.md`, `M6_VERDICT.md`, `M7_VERDICT.md`, `CHANGELOG.md`, `LICENSE` (`MITNC-1.0`).
