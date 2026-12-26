# WarpDB

**FTLC-powered native C++23 compiled analytical SQL engine with remote `httpfs`/S3 SigV4 streaming Range-request Parquet and `CREATE SECRET`, PostgreSQL wire protocol (`pgwire` v3) server mode (`warpdb serve`), zero-FFI inline C++23 UDFs and UDAFs, standalone `--stdin`/`--format` ETL binaries, zero-disk 16 MB SHM output IPC, stateful crash-safe `.warpdb` v4 storage (full DML, CRC32 WAL, MVCC, `VACUUM`), out-of-core spilling under `SET memory_limit`, cooperative SHM query cancellation, single-binary multi-stage in-RAM fusion, direct-on-compressed `.warpdb` v3 columnar codecs, pure-C++23 ZSTD/GZIP/Snappy Parquet + parallel NDJSON + CSV I/O, full 22-query TPC-H coverage, and Umbra 16-byte German strings.**

**Version:** `0.7.0` | **License:** MIT + NO CLAUDE License (`MITNC-1.0`, SPDX `LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)

---

## Architecture

Analytical databases typically choose between vectorized interpretation (`DuckDB`, `Polars`), which avoids compile lag at the cost of intermediate vectors and slow Python UDF boundaries, or LLVM JIT compilation (`HyPer`, `SingleStore`), which pays `100` to `2,000 ms` per query to compile.

`WarpDB` implements its entire compressed columnar storage engine, Parquet v1/v2 and CSV I/O, SQL parser, algebraic and cost-based join-graph optimizer, subquery decorrelator, single-binary multi-stage Neumann C++23 code generator, persistent catalog, interactive REPL, and compiler/session driver in zero-dependency C++23 (`cpp/`). Every SQL query (including multi-stage CTEs, derived tables, and correlated subqueries) and inline C++23 UDF compiles directly into a single flat, morsel-driven multi-threaded C++23 standalone `mmap()` executable using Rysana's **FTLC** (`-std=c++23 -O3 --cache=off`) as default backend (`19.4-26.6 ms` median TPC-H compile, `0` register spill slots across all 22 queries), with portable `clang++` and `g++` fallbacks:

1. **Stateful `.warpdb` v4 Storage, Direct-on-Compressed v3 Codecs, Rich Analytical Types, Umbra German Strings, & Zero-Dependency Parquet/JSON/CSV Engine (`cpp/src/{storage,v4_storage,parquet_io,json_io,csv_io}.cpp`, `cpp/include/warpdb/{lz4_mini,deflate_mini,zstd_mini}.hpp`):**
   - Append-only multi-segment `.warpdb` v4 mutable tables with CRC32-checksummed binary `wal.bin` for micro-batch `INSERT VALUES`, per-segment 1-bit deletion tombstones (`tombstone.bin`, checked inline only when present), atomic `fsync -> rename -> fsync(dir)` epoch `manifest.json`, POSIX `flock` MVCC snapshots, `CHECKPOINT`, and `VACUUM [ORDER BY]` compaction restoring `is_sorted = true`.
   - Contiguous 64-byte-aligned `.warpdb` v3 `mmap` segments with lossless per-column codecs (`CONSTANT`, `DICT_U8`/`U16`, `FOR_U8`/`U16`/`U32`, exact integer-scaled `SCALED_U8`/`I16`/`I32`, and parallel pure-C++23 `STR_LZ4` row groups with partial-prefix decompression), `3.04x` compression over uncompressed v2 (`3.67 GiB` vs. `11.16 GiB` at TPC-H SF10), `100%` v1/v2 `RAW` backward compatibility, full support for `TIMESTAMP`, `TIMESTAMPTZ`, `TIME`, `DECIMAL64`, `DECIMAL128`, native open-domain UTF-8 **Umbra 16-byte German strings**, byte validity maps, `65,536`-row-group `[min, max, null_count]` zone maps, and certified `is_sorted`/`is_unique` column metadata.
   - Pure C++23 **Parquet v1/v2 Reader & Writer** (`UNCOMPRESSED`, pure-C++23 `SNAPPY`, pure-C++23 RFC-1951 `GZIP`, pure-C++23 RFC-8878 `ZSTD` with zero `dlopen` in standalone FTLC CLI; `PLAIN`, `RLE_DICTIONARY`, `PLAIN_DICTIONARY`, `RLE`, `DELTA_BINARY_PACKED`, `DELTA_LENGTH_BYTE_ARRAY`, `DELTA_BYTE_ARRAY`; `DECIMAL64`/`128`, `DATE`, `TIMESTAMP`/`TIMESTAMPTZ`, `TIME`, `NULL`, UTF-8) with streaming column projection, row-group statistics pruning, footer-only `COUNT(*)`, recursive `**` globs, Hive partition inference/pruning, and remote `http://`, `https://`, `s3://`, `r2://`, and `hf://` Range-request reads with pure-C++23 AWS SigV4 signing, `CREATE SECRET`, and a 64 MB LRU block cache.
   - Pure C++23 **Parallel JSON/NDJSON & RFC-4180 CSV Engines** with automatic schema/type inference, compiled zero-allocation `json_extract*` / `->` / `->>`, `read_parquet`/`read_json`/`read_ndjson`/`read_csv`, zero-disk kernel SHM FD replacement scans over Python Arrow/Polars/Pandas/NumPy objects (`con.register_arrow(...)`, `warpdb.sql(...)`), and native `COPY TO` (Parquet, JSON/NDJSON, CSV).
2. **Daily-Driver SQL Compiler, Zero-Compile Fast Path, & Algebraic Optimizer (`cpp/src/{parser,planner}.cpp`, `cpp/src/codegen_{core,expr,join,agg,stage}.cpp`, `cpp/src/runtime_{catalog,exec,fastpath}.cpp`):**
   - Recursive-descent and Pratt SQL parser with `line:col` diagnostics supporting `SELECT [DISTINCT]`, `* EXCLUDE`/`REPLACE`, `QUALIFY`, `AGG(...) FILTER (WHERE ...)`, `GROUP BY ALL`, `ORDER BY ALL`, `ROLLUP`/`CUBE`/`GROUPING SETS`, `PIVOT`/`UNPIVOT`, `JOIN ... USING`, `TRY_CAST`, `CASE WHEN`, `COALESCE`, `NULLIF`, `IF`, `GREATEST`, `LEAST`, `BETWEEN`, `IN`, `LIKE`/`ILIKE`, `REGEXP_MATCHES`/`REGEXP_REPLACE`, `||`, SQL 3VL `NULL` logic, `DATE`/`TIMESTAMP`/`TIMESTAMPTZ`/`TIME`/`INTERVAL`/`EXTRACT`/`DATE_TRUNC`/`DATE_DIFF`/`STRFTIME`/`STRPTIME`/`NOW()`/`CURRENT_DATE`, `DECIMAL64`/`DECIMAL128`, `STRING_AGG`/`STDDEV_*`/`VAR_*`/`MEDIAN`/`QUANTILE`/`PERCENTILE_CONT`/`ARG_MAX`/`ARG_MIN`/`FIRST`/`LAST`, `WITH` CTEs, implicit comma joins, `INNER`/`LEFT`/`RIGHT`/`FULL`/`SEMI`/`ANTI`/`CROSS`/`ASOF` joins, Window Functions, `UNION`/`INTERSECT`/`EXCEPT`, `CREATE TABLE AS`, `CREATE VIEW`, `CREATE SECRET`, `DROP`, `SHOW TABLES`, `DESCRIBE`, parameterized queries (`$1`, `$2`), zero-FFI inline C++23 scalar UDFs (`CREATE FUNCTION ... LANGUAGE CPP`), and zero-FFI inline C++23 UDAFs (`CREATE AGGREGATE ... LANGUAGE CPP`).
   - **Zero-Compile Fast-Path Evaluator (`runtime_fastpath.cpp`):** Answers constant-only `SELECT`, unfiltered `COUNT(*)`, and unfiltered `LIMIT k` (`k <= 1024`) in `< 0.6 ms` cold with `0` compiles across `.warpdb` v1/v2/v3, SHM, and local or remote Parquet footers.
   - **Single-Binary Multi-Stage Fusion & Algebraic Passes:** Compiles CTEs, derived tables, and decorrelated subqueries into one in-RAM multi-stage binary (`num_compiles == 1`, `temp_dirs_used == 0`), with equivalence-class transitive closure, cyclic PK splitting, bottom-up cascading Yannakakis build-side semi-join reduction, late-build bushy join inversion, Magic-Set SIP, certified `is_sorted` zero-hash-table streaming `GROUP BY`, functional-dependency group-key pruning, and probe-first fused `(min, max)` witness `SEMI`/`ANTI` execution.
   - **FTLC-Native Execution Engine:** Zero-disk 16 MB kernel SHM result slab (`OK_SHM` reply with transparent file fallback), reusable in-place join buffers eliminating per-query `munmap()` TLB shootdowns, parallel Top-K binary-heap pushdown in dense and 64-partition Radix `GROUP BY` merges, constant-folded direct-on-compressed predicates, 64-bit SWAR compressed predicate filtering (`FOR_U8`/`DICT_U8`/`SCALED_U8`/`FOR_U16`), exact `__int128` scaled accumulation, Pigeonhole Identity-Indexed Joins (`0 ms` unfiltered build, zero-atomic 64-bit word-aligned bitsets when filtered), 16-row 3-stage `WARP_PREFETCH` (`__builtin_ftl_vprefetch`) batch hash-join probing, wild-copy LZ4 decompression with streaming RG-local and parallel partial-prefix lazy Top-K `STR_LZ4` decoding, 64-partition parallel hash-join builds, parallel 2-pass CSR `ASOF JOIN`, dense-partition CSR + LSB radix-sort Window Functions, and compact 32-bit intermediate row payloads.
   - **Out-of-Core Spilling & Cooperative Cancellation:** 64-partition spilling Radix Aggregation, 64-partition spilling Grace Hash Join (`INNER`/`LEFT`), and External K-Way Merge Sort under `SET memory_limit` (`0` spill code emitted when unconstrained, `0` leaked `.spill` files), plus `< 3 ms` cooperative SHM cancellation (`con.cancel()`, `warpdb_cancel()`, `pgwire` `CancelRequest`, CLI `SIGINT`) preserving persistent `--serve` workers.
3. **Standalone FTLC-Compiled CLI, `pgwire` v3 Server, & `libwarpdb` C ABI (`cpp/src/{cli_main,pgwire,capi}.cpp`, `src/warpdb/native.py`):**
   - `build/warpdb`: Zero-Python standalone CLI, interactive REPL, standalone ETL binary compiler (`--format csv|ndjson|table`, `--no-header`, `--stdin`), and multi-client PostgreSQL wire protocol (`pgwire` v3) TCP server (`warpdb serve`), compiled by `ftlc 0.4.24 -std=c++23 -O3 -Wall -Wextra -Werror` (`0` warnings, zero `-lcurl`/`-lssl`/`-lcrypto` link flags) in `428.3 ms` on macOS (`2,760.9 KB`, `4.10 ms` startup) and `824.5 ms` on ARM64 Linux (`2,598.1 KB`, `0.48 ms` startup).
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

# Compile any SQL + C++23 UDF/UDAF pipeline into a standalone static ETL executable
./build/warpdb compile --table sales=my_warehouse.db/sales -o report_bin "SELECT region, SUM(revenue) FROM sales GROUP BY region"
./report_bin --format ndjson
cat incoming.csv | ./report_bin --stdin --format ndjson

# Serve WarpDB over the PostgreSQL wire protocol (pgwire v3) for psql / psycopg / BI tools
./build/warpdb serve my_warehouse.db --host 127.0.0.1 --port 5432 --backend ftlc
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

## Verified Milestone 8 Benchmarks (`v0.7.0`, `ftlc 0.4.24`, `$0.00` Cloud Spend)

Full Milestone 8 kill-gate results are documented in [M8_VERDICT.md](M8_VERDICT.md) with locked artifacts in [results/m8_ecosystem_linux_a64.json](results/m8_ecosystem_linux_a64.json), [results/m8_ecosystem_macos.json](results/m8_ecosystem_macos.json), [results/m8_tpch_linux_a64.json](results/m8_tpch_linux_a64.json), and [results/m8_tpch_macos.json](results/m8_tpch_macos.json) (prior Milestone 1 through 7 baselines remain locked in [M1_VERDICT.md](M1_VERDICT.md), [M2_VERDICT.md](M2_VERDICT.md), [M3_VERDICT.md](M3_VERDICT.md), [M4_M5_VERDICT.md](M4_M5_VERDICT.md), [M6_VERDICT.md](M6_VERDICT.md), [M7_VERDICT.md](M7_VERDICT.md), and `results/m{1,2,3,4_m5,6a,6,7}_*.json`). All comparisons run against warm in-memory `DuckDB 2.0.1`, `Polars 2.2.0`, and `psycopg 3.3.11`.

- **Cross-Platform Parity & UB Verification:** **`436 / 436`** tests pass on Apple Silicon macOS (`ftlc 0.4.24` + `clang++`) and **`435 / 435` applicable** (`1` skipped for absent `psql`) pass on ARM64 Linux (`ftlc 0.4.24` + `g++`), covering all 396 prior tests plus 40 M8 tests (remote `http://`/`https://`/`s3://`/`r2://` Range Parquet, verified AWS SigV4 signing, `CREATE SECRET` redaction, live `pgwire` v3 server with `psycopg` and `psql`, inline C++23 UDAFs across all aggregation engines, standalone `--format`/`--no-header`/`--stdin` ETL, 16 MB SHM output slab + `> 16 MB` fallback, Top-K pushdown, and `ftlc --diff-opt` UB audits), `22/22` official TPC-H queries (`<= 2.2e-16` max relative diff), and `0` compiler warnings.
- **Remote `httpfs`/S3 SigV4, `pgwire` v3, Inline C++23 UDAFs, & SHM IPC (`v0.7.0`):**
  - Remote `23.18 MB` (`64`-RG Snappy) Parquet Range reads: footer `COUNT(*)` transfers **`0.227%`** of file bytes (`0.0 ms` compile); selective `WHERE grp = 7` transfers **`0.568%`** over both HTTP and SigV4-authenticated mock S3 (`5/5` verified, `0` network requests on LRU cache hit) with `100%` DuckDB parity across `libwarpdb` and standalone FTLC `build/warpdb`.
  - Live `warpdb serve` (`pgwire` v3, `1M`-row table, `0` protocol errors): Extended parameterized `$1` queries run at **`0.794 ms` p50** (**`1,259.2 QPS`**) on macOS and **`0.682 ms` p50** (**`1,467.3 QPS`**) on ARM64 Linux (`psql` also verified on macOS).
  - `20M`-row inline C++23 UDAF `wavg(x, w)` (`64` groups): compiles in **`20.96 ms`** macOS / **`29.62 ms`** Linux under FTLC, executes in **`4.58 ms`** macOS (`4.36B rows/s`, **`275.4x`** vs. DuckDB Python UDF `1,349.6 ms`, **`2.28x`** vs. DuckDB native SQL `11.17 ms`) and **`9.87 ms`** Linux (`2.03B rows/s`, **`224.3x`** vs. DuckDB Python UDF `2,374.5 ms`, **`2.00x`** vs. DuckDB native SQL `21.19 ms`) with `0` `ftlc --diff-opt` UB diffs.
  - Zero-disk 16 MB kernel SHM output slab + reusable join buffers: **`0.145 ms`** IPC overhead on macOS (`6.99x` vs. one-shot disk IPC, `0` fallback files) and **`0.231 ms`** on ARM64 Linux (`2.41x` vs. one-shot); 100K-group Radix Top-K runs **`1.67x`** faster than DuckDB on macOS (`3.57 ms` vs. `5.98 ms`) and **`2.03x`** faster on ARM64 Linux (`9.78 ms` vs. `19.85 ms`).
- **Official 22-Query TPC-H Shootout vs. Warm In-Memory `DuckDB 2.0.1` (`v0.7.0`):**
  - **ARM64 Linux (`20` cores, `ftlc 0.4.24`; measured alongside a shared-memory GPU workload):**
    - **SF1 (`22/22`):** `WarpDB (FTLC)` **`3.856x` geomean speedup** (**`22/22` clean sweep**, `202.98 ms` warm / `209.93 ms` wall, **`1.034x`** wall-to-exec vs. `1.244x` in M7, vs. DuckDB `586.04 ms`); `WarpDB (GCC)` `3.144x` (`22/22`, `260.63 ms`).
    - **SF10 (`60M` `lineitem` rows, `22/22`):** `WarpDB (FTLC)` **`2.592x` geomean speedup** (**`22/22` clean sweep**, `1,240.08 ms` warm / `1,252.53 ms` wall, **`1.010x`** wall-to-exec vs. `1.100x` in M7, vs. DuckDB `2,727.66 ms`, beating GCC `1,301.17 ms` / `21/22`).
  - **Apple Silicon macOS (`18` cores, `ftlc 0.4.24`):**
    - **SF1 (`22/22`):** `WarpDB (FTLC)` **`2.390x` geomean speedup** (**`21/22`** wins, `107.63 ms` warm / **`109.46 ms`** wall, **`1.017x`** wall-to-exec vs. `1.184x` in M7, total IPC cut `10.1x` from `18.41 ms` to `1.83 ms`, vs. DuckDB `193.86 ms`); `WarpDB (Clang)` **`3.316x`** (`21/22`, `83.02 ms`).
    - **SF10 (`60M` `lineitem` rows, `22/22`):** `WarpDB (FTLC)` **`1.667x` geomean speedup** (`19/22` wins, `770.71 ms` warm / `773.26 ms` wall, **`1.003x`** wall-to-exec, `2.55 ms` total IPC across all 22 queries, vs. DuckDB `1,165.70 ms`); `WarpDB (Clang)` **`2.456x`** (`21/22`, `516.65 ms`).
- **Stateful DML, Out-of-Core Spilling, & Cancellation (locked in `v0.6.0`):**
  - `.warpdb` v4 `1M`-row DML (`VACUUM ORDER BY` restores `1` segment, `0` tombstones, `is_sorted = true`): WAL commit `0.793 ms` macOS / `5.301 ms` Linux; bulk `1M` `INSERT` `204.52 ms` macOS / `149.30 ms` Linux; `VACUUM ORDER BY` `155.26 ms` macOS / `270.95 ms` Linux; simulated crash recovery and corrupt WAL tail recovery PASS.
  - Out-of-core spilling under `SET memory_limit` (`4 MB` to `8 MB`): `2M` Radix Agg (`56 MB` spilled / `64` files), `1.5M x 60K` Grace `INNER` & `LEFT` Join (`23.8 MB` / `128` files), and `1.5M` External Merge Sort (`22.9 MB` / `13` files) all complete with `0` leaked `.spill` files and exact DuckDB parity on both platforms.
  - Cooperative SHM cancellation on `12M`-row scans: **`2.17 ms`** median on macOS and **`2.41 ms`** median on ARM64 Linux (`< 50 ms` kill gate), with persistent `--serve` workers remaining healthy across all trials.
- **Zero-Compile Fast Path & Zero-Disk 10M SHM (locked in `v0.5.0`):**
  - Cold `SELECT COUNT(*) FROM lineitem` (`60M` SF10 rows): **`0.060 ms`** macOS / **`0.043 ms`** ARM64 Linux (`0` compiles).
  - Cold `SELECT * FROM lineitem LIMIT 10` (`60M` SF10 compressed v3 rows): **`0.558 ms`** macOS / **`0.455 ms`** ARM64 Linux (`0` compiles).
  - Zero-disk `10M`-row PyArrow SHM `GROUP BY` (`0` disk bytes): **`2.24 ms`** exec / `3.34 ms` wall vs. DuckDB `10.02 ms` (**`4.47x`** / **`3.00x`**) on macOS and **`2.08 ms`** exec / `2.53 ms` wall vs. DuckDB `8.65 ms` (**`4.16x`** / **`3.41x`**) on ARM64 Linux.
  - Parallel NDJSON + compiled `json_extract*` (`100K` rows, `6.27 MB`): **`10.33 ms`** (`607.2 MB/s`, **`4.94x`** faster than DuckDB `51.07 ms`) on macOS and **`19.24 ms`** (`326.1 MB/s`, **`3.00x`** faster than DuckDB `57.72 ms`) on ARM64 Linux.
- **Operator Benchmarks (`Q5` & `Q7`, locked in `v0.4.0`):**
  - `Q7` (`10M` partitioned window): `WarpDB (FTLC)` **`113.58 ms`** on ARM64 Linux (`1.58x` faster than DuckDB `179.64 ms`, `1.32x` faster than Polars `149.36 ms`) and **`63.62 ms`** (`55.18 ms` Clang) on macOS (`2.44x` faster than DuckDB `155.09 ms`, `1.81x` faster than Polars `115.12 ms`).
  - `Q5` (`20M` Umbra German Strings): `WarpDB (FTLC)` **`32.64 ms`** on ARM64 Linux (`1.37x` faster than Polars `44.61 ms`) and **`22.12 ms`** (`17.29 ms` Clang, faster than both DuckDB `18.45 ms` and Polars `19.28 ms`) on macOS.

---

## Repository Layout

- `cpp/include/warpdb/`: Zero-dependency C++23 headers (`types.hpp`, `german_string.hpp`, `json_mini.hpp`, `lz4_mini.hpp`, `deflate_mini.hpp`, `zstd_mini.hpp`, `http_io.hpp`, `pgwire.hpp`, `storage.hpp`, `v4_storage.hpp`, `csv_io.hpp`, `parquet_io.hpp`, `json_io.hpp`, `ast.hpp`, `parser.hpp`, `ir.hpp`, `planner.hpp`, `codegen.hpp`, `codegen_internal.hpp`, `runtime.hpp`, `runtime_internal.hpp`, `warpdb_c.h`).
- `cpp/src/`: Native C++23 implementation (`storage.cpp`, `v4_storage.cpp`, `http_io.cpp`, `pgwire.cpp`, `csv_io.cpp`, `parquet_io.cpp`, `json_io.cpp`, `parser.cpp`, `planner.cpp`, `codegen_{core,expr,join,agg,stage}.cpp`, `runtime_{catalog,exec,fastpath}.cpp`, `capi.cpp`, `cli_main.cpp`).
- `src/warpdb/`: Thin Python `ctypes` client over `libwarpdb` and Arrow C Data Interface (`native.py`, `types.py`, `storage.py`, `runtime.py`, `codegen.py`, `compiler.py`, `cli.py`).
- `tests/`: `436` differential parity, official 22-query TPC-H, M8 `httpfs`/S3-SigV4/`pgwire`/UDAF/standalone-ETL/SHM-slab/Top-K, M7 stateful v4/DML/WAL/crash-recovery/spilling/cancellation, M6a/M6b rich-types/SHM/fast-path/ZSTD-GZIP-Parquet/Hive/JSON/SQL/Perf-Hunt-1, Track A compression/fusion/algebraic/prefetch, Parquet/CSV, REPL, persistent catalog, German string, multi-way join, window, `ASOF JOIN`, UDF, standalone C/CLI, and `ftlc --diff-opt` UB tests.
- `bench/` & `results/`: Reproducible benchmark suites (`run_m1_shootout.py`, `run_m2_shootout.py`, `run_m3_q5_q7.py`, `run_m6_usability_bench.py`, `run_m7_stateful_spill_bench.py`, `run_m8_ecosystem_bench.py`, `run_tpch_shootout.py`) and locked cross-platform JSONs.
- `Makefile`, `scripts/build_native.py`, `M1_VERDICT.md`, `M2_VERDICT.md`, `M3_VERDICT.md`, `M4_M5_VERDICT.md`, `M6_VERDICT.md`, `M7_VERDICT.md`, `M8_VERDICT.md`, `CHANGELOG.md`, `LICENSE` (`MITNC-1.0`).
