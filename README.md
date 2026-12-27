# WarpDB

**Native C++23 compiled analytical SQL engine powered by FTLC and `warpcc` (with automatic `clang++`/`g++` fallback) and a tiered sub-millisecond in-process evaluator for small tables (`<= 8,192` rows), featuring zero-FFI inline C++23 UDFs and UDAFs, nested columnar types (`LIST`/`STRUCT`/`MAP`), native Delta Lake and Apache Iceberg lakehouse readers, standard C Arrow ADBC 1.1.0 driver and Arrow Flight RPC server, native Rust (`warpdb-rs`) and Node.js (`@warpdb/node`) bindings, stateful crash-safe `.warpdb` v4/v5 storage with multi-table `BEGIN`/`COMMIT`/`ROLLBACK` transactions, direct-on-compressed `.warpdb` v3 columnar codecs, remote `httpfs`/S3 SigV4 streaming Range-request Parquet, PostgreSQL wire protocol (`pgwire` v3) server mode with live `psql` catalog introspection, PEP 249 DB-API 2.0, composable lazy `WarpRelation`, standalone ETL binary compilation, full 22-query TPC-H coverage, and Umbra 16-byte German strings.**

**Version:** `1.4.0` | **License:** MIT + NO CLAUDE License (`MITNC-1.0`, SPDX `LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)

---

## Architecture

Analytical databases typically choose between vectorized interpretation (`DuckDB`, `Polars`), which avoids compile lag at the cost of intermediate vectors and slow Python UDF boundaries, or LLVM JIT compilation (`HyPer`, `SingleStore`), which pays `100` to `2,000 ms` per query to compile.

`WarpDB` implements its entire compressed columnar storage engine, Parquet v1/v2, JSON/NDJSON, and CSV I/O, SQL parser, algebraic and cost-based join-graph optimizer, subquery decorrelator, single-binary multi-stage Neumann C++23 code generator, persistent catalog, interactive REPL, `pgwire` v3 server, and compiler/session driver in zero-dependency C++23 (`cpp/`). Every SQL query (including multi-stage CTEs, derived tables, and correlated subqueries) and inline C++23 UDF/UDAF compiles directly into a single flat, morsel-driven multi-threaded C++23 standalone `mmap()` executable using Rysana's **FTLC** (`-std=c++23 -O3 --cache=off`) by default or **`--backend warpcc`** (independent MIT fork of FTLC with native ARM64 optimizations; `21.2-39.2 ms` median TPC-H compile, `29-32x` faster than Clang/GCC, `0` register spill slots across all 22 queries), or falling back automatically to system `clang++` or `g++` when neither is present:

1. **Stateful `.warpdb` v4/v5 Storage, Nested Columnar Types, Lakehouse Readers, Direct-on-Compressed v3 Codecs, & Pure-C++23 Parquet/JSON/CSV Engine (`cpp/src/{storage,v4_storage,http_io,parquet_io,json_io,csv_io,lakehouse_io}.cpp`):**
   - Append-only multi-segment `.warpdb` v4 mutable tables with CRC32-checksummed binary `wal.bin`, per-segment 1-bit deletion tombstones (`tombstone.bin`, checked inline only when present), atomic `fsync -> rename -> fsync(dir)` epoch `manifest.json`, POSIX `flock` MVCC snapshots, `CHECKPOINT`, `VACUUM [ORDER BY]`, and real multi-statement, multi-table `BEGIN` / `COMMIT` / `ROLLBACK` transactions (including DDL rollback and automatic rollback on disconnect).
   - Additive `.warpdb` v5 nested columnar storage (`LIST<T>`, `STRUCT<...>`, `MAP<K,V>`) with full 2-level/3-level Dremel repetition/definition Parquet reader & writer, nested JSON preservation, bidirectional Arrow C Data Interface round-trip, `UNNEST`, `ARRAY_AGG`/`LIST`, and `STRUCT` leaf projection pushdown that reads only referenced field files and emits `0` nested overhead on flat queries and pushed-down scalar struct fields.
   - Native zero-dependency **Delta Lake (`delta_scan`) & Apache Iceberg (`iceberg_scan`)** readers supporting multi-commit `_delta_log`, Parquet checkpoints, pure-C++23 Avro OCF manifests (`null`, `deflate`, `snappy`, `zstd`), `VERSION AS OF` / `SNAPSHOT AS OF` time travel, partition and min/max stats pruning locally and over remote S3 SigV4 `httpfs`, and explicit errors on Delta `deletionVectors` and Iceberg delete files.
   - Contiguous 64-byte-aligned `.warpdb` v3 `mmap` segments with lossless per-column codecs (`CONSTANT`, `DICT_U8`/`U16`, `FOR_U8`/`U16`/`U32`, exact integer-scaled `SCALED_U8`/`I16`/`I32`, and parallel pure-C++23 `STR_LZ4`), `3.04x` compression over uncompressed v2 (`3.67 GiB` vs. `11.16 GiB` at TPC-H SF10), `TIMESTAMP`, `TIMESTAMPTZ`, `TIME`, `DECIMAL64`, `DECIMAL128`, native UTF-8 **Umbra 16-byte German strings**, `65,536`-row-group zone maps, and certified `is_sorted`/`is_unique` metadata.
   - Pure C++23 **Parquet v1/v2 Reader & Writer** (`UNCOMPRESSED`, `SNAPPY`, RFC-1951 `GZIP`, RFC-8878 `ZSTD` with zero `dlopen` in standalone FTLC CLI), streaming column projection, row-group statistics pruning, footer-only `COUNT(*)`, recursive `**` globs, Hive partition pruning, and remote `http://`, `https://`, `s3://`, `r2://`, and `hf://` Range-request reads with pure-C++23 AWS SigV4 signing, `CREATE SECRET`, CR/LF injection protection, and a 64 MB LRU block cache.
   - Pure C++23 **Parallel JSON/NDJSON & RFC-4180 CSV Engines** with compiled zero-allocation `json_extract*` / `->` / `->>`, zero-disk kernel SHM FD replacement scans over Python Arrow/Polars/Pandas/NumPy objects, and native `COPY TO` (Parquet, JSON/NDJSON, CSV).
2. **SQL Compiler, Tiered Zero-Compile Evaluator, & Algebraic Optimizer (`cpp/src/{parser,planner}.cpp`, `cpp/src/codegen_{core,expr,join,agg,stage}.cpp`, `cpp/src/runtime_{catalog,exec,fastpath,eval}.cpp`):**
   - Recursive-descent and Pratt SQL parser supporting multi-statement `;`-separated scripts across all clients, readable default column names, `SELECT [DISTINCT]`, `* EXCLUDE`/`REPLACE`, `QUALIFY`, `AGG(...) FILTER (WHERE ...)`, `GROUP BY ALL`, `ORDER BY ALL`, `ROLLUP`/`CUBE`/`GROUPING SETS`, `PIVOT`/`UNPIVOT`, `JOIN ... USING`, `VALUES`, `GENERATE_SERIES`/`RANGE` (integer and temporal with `INTERVAL`), `SUMMARIZE`, `TRY_CAST`, `CASE WHEN`, `COALESCE`, `NULLIF`, `IF`, `GREATEST`, `LEAST`, `BETWEEN`, `IN`, `LIKE`/`ILIKE`, `LTRIM`/`RTRIM`/`BTRIM`/`TRIM`, `STRING_SPLIT`, `MAP_KEYS`/`MAP_VALUES`/`MAP_ENTRIES`/`CARDINALITY`, `LIST_TRANSFORM`/`LIST_FILTER` lambdas (`x -> expr` and `lambda x: expr`), `REGEXP_MATCHES`/`REGEXP_REPLACE`/`REGEXP_EXTRACT`/`REGEXP_COUNT`/`~`/`!~` (compiled into zero-allocation compile-time Thompson DFAs via `warpcc`'s `re` plugin on constant patterns, with hoisted `std::regex` fallback), `||`, SQL 3VL `NULL` logic, full temporal (`INTERVAL '7 days'`) and decimal expressions, statistical/ordered aggregates (`STRING_AGG`, `STDDEV_*`, `VAR_*`, `MEDIAN`, `QUANTILE`, `PERCENTILE_CONT`, `ARG_MAX`, `ARG_MIN`, `FIRST`, `LAST`), `WITH` CTEs, `INNER`/`LEFT`/`RIGHT`/`FULL`/`SEMI`/`ANTI`/`CROSS`/`ASOF` joins, full Window Functions (`ROW_NUMBER`, `RANK`, `DENSE_RANK`, `LAG`, `LEAD`, `FIRST_VALUE`, `LAST_VALUE`, `NTH_VALUE`, `NTILE`, `PERCENT_RANK`, `CUME_DIST`, running aggregates), `UNION`/`INTERSECT`/`EXCEPT`, DML/DDL, `BEGIN`/`COMMIT`/`ROLLBACK`, `CREATE SECRET`, parameterized queries (`$1`, `?`, `%s`), zero-FFI inline C++23 scalar UDFs (`CREATE FUNCTION ... LANGUAGE CPP`) with line-mapped compiler diagnostics, zero-FFI inline C++23 UDAFs (`CREATE AGGREGATE ... LANGUAGE CPP`), and compile-time `[[warpdb::udf]]` capability enforcement (`udf_policy=off|checked|unrestricted`).
   - **Tiered Zero-Compile Fast Path & Tiny-Table Evaluator (`runtime_fastpath.cpp`, `runtime_eval.cpp`):** Answers constant `SELECT`, unfiltered `COUNT(*)`, unfiltered `LIMIT k` (`k <= 1024`), and general single-table flat queries up to `SET jit_threshold = 8192` rows in-process with `0` compiles (`0.08-1.33 ms` cold across `.warpdb` v1-v4, SHM, `VALUES`, `GENERATE_SERIES`, CSV, and Parquet), while automatically routing large or complex analytical queries to the compiled FTLC/`warpcc` tier.
   - **Single-Binary Multi-Stage Fusion & FTLC-Native Codegen:** Compiles multi-stage CTEs, derived tables, and decorrelated subqueries into one in-RAM binary (`num_compiles == 1`, `temp_dirs_used == 0`), with constant folding, `OR`-interval coalescing, equivalence-class transitive closure, cascading Yannakakis semi-join reduction, late-build bushy join inversion with outer-slot hoisting, `EXTRACT(YEAR)` dense-array `GROUP BY`, certified `is_sorted` streaming `GROUP BY`, portable 64-bit SWAR-8 compressed predicate filtering (including `InList` and outer join-probe filtering), overflow-certified per-morsel `int64_t` + exact `__int128` accumulation with aggregate CSE, Pigeonhole Identity-Indexed Joins, key-aligned zero-atomic sorted witness scans, RG-hoisted `STR_LZ4` substring masks, 8/16-byte compact zero-init hash buckets, 64-row `WARP_PREFETCH` batch probing, zero-disk 16 MB kernel SHM output slab IPC, reusable join buffers, parallel Radix Top-K pushdown, 64-partition out-of-core spilling under `SET memory_limit`, and `< 3 ms` cooperative SHM cancellation.
3. **Standalone CLI, Hardened `pgwire` v3 Server, ADBC 1.1.0 + Flight, & Multi-Language Clients (`cpp/src/{cli_main,pgwire,capi,adbc_driver}.cpp`, `src/warpdb/{dbapi,relation,runtime,native,flight}.py`, `bindings/{rust,node}`):**
   - `build/warpdb`: Zero-Python standalone CLI, interactive REPL, standalone `--stdin`/`--format` ETL binary compiler, and multi-client PostgreSQL wire protocol (`pgwire` v3) TCP server (`warpdb serve`, disabling network C++ UDF compilation by default unless `--allow-cpp-udf` is passed, with bounded frame parsing, `16 MB` frame cap, and OS CSPRNG cancel keys).
   - `build/libwarpdb.{dylib,so}` & `build/libwarpdb_adbc.{dylib,so}`: Stable C ABI (`cpp/include/warpdb/warpdb_c.h`) with bidirectional zero-copy Apache Arrow C Data Interface AND standard C Arrow ADBC 1.1.0 driver (`cpp/include/warpdb/adbc.h`, Apache-2.0) compatible with `adbc-driver-manager` and `polars.read_database`, plus `warpdb flight` Arrow Flight RPC server.
   - Multi-language clients: Python (`warpdb.connect()`, `warpdb.sql()`, PEP 249 DB-API 2.0, composable lazy `WarpRelation`, `con.from_delta()`, `con.from_iceberg()`), zero-dependency Rust crate (`bindings/rust`, `warpdb-rs`), and zero-`node-gyp` C++23 Node.js N-API addon (`bindings/node`, `@warpdb/node`).

---

## Quick Start

### Building from Source (FTLC or Automatic `clang++`/`g++` Fallback)

```bash
make all
# Uses ~/.ftlc/bin/ftlc or PATH ftlc if installed; otherwise builds cleanly with clang++/g++ (-std=c++23 -O3).
# Produces:
#   build/warpdb                    (zero-Python standalone CLI, REPL, ETL compiler, and pgwire server)
#   build/libwarpdb.{dylib,so}      (C ABI shared library with Arrow C Data Interface)
#   build/libwarpdb_adbc.{dylib,so} (standard C Arrow ADBC 1.1.0 driver)
```

### Building a Self-Contained Platform Python Wheel

```bash
python scripts/build_wheel.py --verify --out-dir dist --keep
# Bundles libwarpdb, libwarpdb_adbc, and the native warpdb CLI into a single py3-none-<platform>.whl
```

### Zero-Python Standalone CLI, REPL, Standalone ETL, & `pgwire` Server

```bash
# Direct SQL over local or remote Parquet / CSV / JSON
./build/warpdb query "SELECT region, SUM(revenue) FROM 'sales.parquet' GROUP BY region ORDER BY 2 DESC"

# Persistent catalog + interactive REPL
./build/warpdb import sales.parquet --as sales --db my_warehouse.db
./build/warpdb my_warehouse.db

# Compile SQL + C++23 UDF/UDAF pipeline into a standalone static ETL executable
./build/warpdb compile --table sales=my_warehouse.db/sales -o report_bin "SELECT region, SUM(revenue) FROM sales GROUP BY region"
cat incoming.csv | ./report_bin --stdin --format ndjson

# Serve WarpDB over PostgreSQL wire protocol (pgwire v3) for psql / psycopg / BI tools
# Inline C++ UDFs are disabled over the network by default (pass --allow-cpp-udf to opt in)
./build/warpdb serve my_warehouse.db --host 127.0.0.1 --port 5432
```

### Python Client (Arrow C Data Interface, PEP 249 DB-API 2.0, & Lazy `WarpRelation`)

```python
import warpdb

with warpdb.connect() as con:
    # Lazy composable WarpRelation API over Parquet
    top = (
        con.from_parquet("sales.parquet")
        .filter("qty < 24")
        .aggregate("region, COUNT(*) AS n, SUM(price) AS rev", "region")
        .order("rev DESC")
        .limit(10)
    )
    print(top.arrow())

    # PEP 249 DB-API 2.0 with ? placeholders and multi-table transactions
    cur = con.cursor()
    cur.execute("CREATE TABLE accounts (id INT NOT NULL, bal BIGINT)")
    con.begin()
    cur.execute("INSERT INTO accounts VALUES (1, 100), (2, 200)")
    con.commit()
    cur.execute("SELECT id, bal FROM accounts WHERE bal >= ? ORDER BY id", [150])
    print(cur.fetchall())

    # Zero-FFI inline C++23 scalar UDFs and UDAFs
    con.sql("""
        CREATE FUNCTION risk_score(price DOUBLE, disc DOUBLE)
        RETURNS DOUBLE LANGUAGE CPP AS $$
            return price * std::exp(-2.0 * disc);
        $$;
    """)
```

---

## Verified `v1.4.0` Audit & `v1.3.0` 3-Architecture Benchmarks (`$0.00` Cloud Spend)

![WarpDB v1.3.0 Benchmark Overview](docs/warpdb_v1_3_benchmarks.png)

Interactive 3-architecture benchmark explorer: [docs/benchmarks.html](docs/benchmarks.html). Full `v1.4.0` daily-driver audit and tiered-execution results are documented in [V1_4_VERDICT.md](V1_4_VERDICT.md) (with 3-architecture TPC-H and earlier milestones in [V1_3_VERDICT.md](V1_3_VERDICT.md), [V1_2_VERDICT.md](V1_2_VERDICT.md), [FIX_D_VERDICT.md](FIX_D_VERDICT.md), and [V1_1_VERDICT.md](V1_1_VERDICT.md)), backed by locked artifacts in [results/v1_4_daily_driver_macos.json](results/v1_4_daily_driver_macos.json), [results/v1_4_daily_driver_linux_a64.json](results/v1_4_daily_driver_linux_a64.json), [results/v1_3_tpch_macos.json](results/v1_3_tpch_macos.json), [results/v1_3_tpch_linux_a64.json](results/v1_3_tpch_linux_a64.json), [results/v1_3_tpch_linux_x64.json](results/v1_3_tpch_linux_x64.json), [results/v1_2_plugins_macos.json](results/v1_2_plugins_macos.json), and [results/v1_2_plugins_linux_a64.json](results/v1_2_plugins_linux_a64.json) (all prior `v1.3.0`, `v1.2.0`, `v1.1.0`, `v1.0.0`, and Milestone 1 through 8 baselines remain untouched in `results/`). All comparisons run against warm in-memory `DuckDB 2.0.1`, `Polars 2.2.0`, and `psycopg 3.3.11`.

- **Verification & Security Audit (`v1.4.0`):**
  - **`693 / 693` tests PASS** on Apple Silicon macOS (`ftlc 0.4.24` + `warpcc` + `clang++`, including live `psql 18.1` meta-command introspection) and **`692 / 692` applicable PASS** (`1` skipped for absent `psql`) on ARM64 Linux (`ftlc 0.4.24` + `warpcc` + `g++`), plus Rust `cargo test` and Node.js N-API `node --test`, with `0` compiler warnings under `-Wall -Wextra -Werror`.
  - **`260 / 260`** 3-way differential parity queries (`eval == compiled == DuckDB 2.0.1`), **`200 / 200`** curated `sqllogictest` cases, **`2,100 / 2,100`** deterministic differential fuzzer queries (`1,050` on `ftlc` + `1,050` on `warpcc`), and **`44 / 44`** TPC-H `--diff-opt` O0-vs-O3 UB checks pass on both platforms.
  - **`[[warpdb::udf]]` Compile-Time Capability Gate (`udf_policy=checked`):** Blocks **`25 / 25`** adversarial C++ attacks in `warpcc` and **`18 / 18`** SQL UDF/UDAF attacks in WarpDB before code generation, while allowing pure math and safe German-string helpers.
  - **`0` sanitizer findings** across `9/9` audit checks (DML/TX/DDL, I/O/UDF/UDAF, spill/joins/ASOF, httpfs/SigV4, hostile `pgwire`, nested Dremel/JSON, Delta/Iceberg Avro, C ADBC 1.1.0 driver, and daily-driver idioms + `eval` tier) under ARM64 Linux `ASan + UBSan + LSan` (`detect_leaks=1:strict_string_checks=1`) and macOS `UBSan` (`-fno-sanitize-recover=all`).
- **Tiered Tiny-Table Cold Exploratory Shootout (`v1.4.0`, `10` Queries, `5` to `4,096` Rows, Idle Hosts):**
  - **Apple Silicon macOS (`18` cores):** Total cold latency **`4.843 ms`** (`0.411 ms` median, `0` compiles) vs. `1,464.548 ms` forced compiled FTLC (**`302.41x`** faster) and `9.230 ms` `DuckDB 2.0.1` (**`1.91x`** faster, `9/10` wins; `5`-row query `0.142 ms` vs. `0.555 ms`, `256`-row `GROUP BY` `0.221 ms` vs. `0.839 ms`, `500`-row CSV `0.614 ms` vs. `2.374 ms`).
  - **ARM64 Linux (`20` cores):** Total cold latency **`4.242 ms`** (`0.221 ms` median, `0` compiles) vs. `176.733 ms` forced compiled FTLC (**`41.66x`** faster) and `14.711 ms` `DuckDB 2.0.1` (**`3.47x`** faster, **`10/10` clean sweep**; `5`-row query `0.084 ms` vs. `0.943 ms`, `256`-row `GROUP BY` `0.115 ms` vs. `1.311 ms`, `500`-row CSV `0.304 ms` vs. `4.471 ms`, `4,096`-row Parquet `0.654 ms` vs. `1.669 ms`).
- **Official 22-Query TPC-H Shootout Across 3 Architectures (`v1.3.0`):**
  - **ARM64 Linux (`20` cores, idle host, SF10 `60M` rows):**
    - `WarpDB (warpcc, -march=native -ffp-contract=on)`: **`500.58 ms`** warm (**`3.178x` geomean** vs. DuckDB `1,386.19 ms`, **`22/22` clean sweep**; **`4.263x`** vs. Polars `2,035.52 ms`, **`22/22` clean sweep**; **beats `GCC -O3` (`507.06 ms`) on total SF10 time** at **`22.68 ms`** median compile, **`42.9x` faster** than GCC `972.89 ms`). On SF1: **`3.826x`** vs. DuckDB, **`4.609x`** vs. Polars, **`1.121x` geomean faster than `GCC -O3`** (`124.53 ms` vs. `129.41 ms`).
    - `WarpDB (FTLC 0.4.24)`: **`513.54 ms`** warm (`3.127x` vs. DuckDB `22/22`, `4.196x` vs. Polars `22/22`, median compile **`22.29 ms`**).
    - `WarpDB (GCC -O3)`: **`507.06 ms`** warm (`3.293x` vs. DuckDB `22/22`, median compile `972.89 ms`).
  - **Apple Silicon macOS (`18` cores, idle host, SF10 `60M` rows):**
    - `WarpDB (warpcc, -ffp-contract=on)`: **`333.84 ms`** warm (new idle record; **`2.360x` geomean** vs. DuckDB `759.84 ms`, **`21/22` wins**; **`3.169x`** vs. Polars `1,096.56 ms`, **`22/22` clean sweep**; **`+3.6%`** over stock FTLC `352.06 ms`; median compile **`21.70 ms`**, **`27.3x` faster** than Clang `591.39 ms`). Standouts: `Q01` `8.31 ms` (beats Clang `9.53 ms`), `Q03` `15.70 ms` (beats Clang `17.75 ms`), `Q12` `13.97 ms`, `Q19` `2.69 ms` (`14.04x` vs. DuckDB, `17.76x` vs. Polars).
    - `WarpDB (FTLC 0.4.24)`: **`352.06 ms`** warm (`2.278x` vs. DuckDB `21/22`, `3.059x` vs. Polars `22/22`, median compile **`20.25 ms`**).
    - `WarpDB (Clang -O3)`: **`299.30 ms`** warm (`2.627x` vs. DuckDB, **`22/22` clean sweep**).
  - **x86_64 Linux AVX2 (`2` cores, native GitHub Actions runner, SF1 `6M` rows):**
    - `WarpDB (FTLC 0.4.24)`: **`504.97 ms`** warm (**`2.778x` geomean** vs. DuckDB `1,214.56 ms`, **`21/22` wins**; **`3.352x`** vs. Polars `1,603.17 ms`, **`22/22` clean sweep**; median compile **`81.86 ms`**, **`18.3x` faster** than GCC `1,499.42 ms`).
    - `WarpDB (GCC -O3)`: **`492.76 ms`** warm (`2.988x` vs. DuckDB `21/22`).
- **Compile-Time DFA Regex Plugin (`10M` rows, `warpcc` `re` plugin vs. `DuckDB` RE2, `Polars`, and `std::regex`):**
  - `REGEXP_MATCHES` filter (`10M` rows): **`7.81 ms`** (`23.8 ms` compile) on macOS (**`4.00x`** vs. DuckDB `31.24 ms`, **`3.14x`** vs. Polars `24.54 ms`, **`24.22x`** vs. `ftlc` `std::regex` `189.03 ms`, `148.4x` vs. `Clang` `std::regex`); **`10.21 ms`** (`20.4 ms` compile) on ARM64 Linux (**`4.77x`** vs. DuckDB `48.70 ms`, **`3.77x`** vs. Polars `38.51 ms`, **`25.51x`** vs. `ftlc` `std::regex` `260.44 ms`).
  - Alternation + latency regex (`10M` rows): **`18.61 ms`** macOS (**`3.45x`** vs. DuckDB, `13.03x` vs. `std::regex`) and **`20.72 ms`** Linux (**`4.71x`** vs. DuckDB, `15.32x` vs. `std::regex`).
  - Selective `REGEXP_REPLACE` (`10M` rows): **`20.67 ms`** macOS (**`1.82x`** vs. DuckDB, `5.18x` vs. Polars) and **`36.11 ms`** Linux (**`1.42x`** vs. DuckDB, `4.11x` vs. Polars).
  - **11-Kernel ARM64 NEON + `ccmp` Microbenchmark (`warpcc` Fix D vs. stock FTLC `0.4.24`):** `12.80x` (`i8_sdot`, `1.38x` faster than Clang; `4.47x` faster than GCC on Linux), `11.95x` (`u8_udot`, `1.23x` vs. Clang; `4.42x` vs. GCC), `15.11x` (`u8_search`, `15.02x` vs. Clang; `9.55x` vs. GCC), `11.24x` (`u8_sad`), `5.10x` (`i16_q15_mac`, `1.87x` vs. GCC), `4.47x` (`i32_arith_select`), `2.55x` (`i32_wide_mac`, `1.89x` vs. GCC), and `2.34x` (`fp32_fma_saxpy`) with `100%` bit-exact checksum parity.
- **Ecosystem Shootout (`v1.0.0` locked, `ftlc 0.4.24`):**
  - **Remote `httpfs` / S3 SigV4 (`23.18 MB` Parquet):** Footer `COUNT(*)` transfers **`0.227%`** of file bytes (`0.0 ms` compile); selective `WHERE grp = 7` transfers **`0.568%`** (`5/5` SigV4 verified, `0.26-0.27 ms` LRU cache hit with `0` network bytes).
  - **Live `pgwire` v3 (`warpdb serve`, `1M` rows, `0` errors):** Extended `$1` queries run at **`0.705 ms` p50** (**`1,418.5 QPS`**) on macOS and **`0.738 ms` p50** (**`1,355.1 QPS`**) on ARM64 Linux.
  - **`20M`-Row Inline C++23 UDAF `wavg(x, w)` (`64` groups):** Compiles in **`21.41 ms`** macOS / **`16.21 ms`** Linux under FTLC, executes in **`4.86 ms`** macOS (`4.12B rows/s`, **`280.4x`** vs. DuckDB Python UDF, **`3.77x`** vs. DuckDB native SQL) and **`5.01 ms`** Linux (`3.99B rows/s`, **`464.6x`** vs. DuckDB Python UDF, **`2.34x`** vs. DuckDB native SQL).
  - **16 MB Kernel SHM Output Slab & Radix Top-K:** **`0.139 ms`** macOS (`7.28x` vs. one-shot) / **`0.214 ms`** Linux (`2.75x` vs. one-shot) IPC overhead with `0` fallback files; `100K`-group Radix Top-K runs **`2.03x`** faster than DuckDB on macOS (`3.06 ms` vs. `6.21 ms`) and **`2.60x`** faster on ARM64 Linux (`4.15 ms` vs. `10.80 ms`).

---

## Repository Layout

- `cpp/include/warpdb/` & `cpp/src/`: Zero-dependency C++23 storage, `.warpdb` v4/v5 WAL/MVCC/transactions/nested types, Parquet/JSON/CSV/HTTP/S3/Avro/Delta/Iceberg I/O, SQL parser, optimizer, multi-stage Neumann codegen, `pgwire` v3 server, C ABI, ADBC 1.1.0 driver, and CLI/REPL.
- `src/warpdb/`: Python client over `libwarpdb` (`native.py`, `runtime.py`, `dbapi.py`, `relation.py`, `storage.py`, `compiler.py`, `types.py`, `flight.py`, `cli.py`).
- `bindings/rust/` & `bindings/node/`: Native zero-dependency Rust (`warpdb-rs`) and C++23 Node.js N-API (`@warpdb/node`) bindings.
- `tests/`: `693` automated tests including M1 through `v1.4.0` (daily-driver SQL idioms, 260-query 3-way `eval == compiled == DuckDB` parity, live `psql` catalog introspection, nested types, Delta/Iceberg, ADBC/Flight, plugins, UDF capability gate, `-ffp-contract`, join/agg codegen), `200`-case `sqllogictest`, `1,050`-query seeded differential SQL fuzzer vs. `DuckDB` (verified on both `ftlc` and `warpcc`), security/protocol-bounds tests, multi-table transactions, PEP 249, `WarpRelation`, and concurrent MVCC stress.
- `scripts/`: `build_native.py`, `build_wheel.py`, `run_sanitizer_audit.py`, `generate_benchmark_card.py`, `generate_benchmark_html.py`, and `verify_x64_docker.sh`.
- `bench/` & `results/`: Reproducible benchmark suites (`bench/reproduce_all.sh`, `run_v1_4_daily_driver_bench.py`, `run_tpch_shootout.py`, `run_m10_plugins_bench.py`, `run_m8_ecosystem_bench.py`, and historical M1-M7 scripts) plus locked 3-architecture JSON results.
- `Formula/warpdb.rb`, `.github/workflows/{ci,x64_bench}.yml`, `setup.py`, `Makefile`, `V1_4_VERDICT.md`, `V1_3_VERDICT.md`, `V1_2_VERDICT.md`, `FIX_D_VERDICT.md`, `V1_1_VERDICT.md`, `V1_AUDIT_AND_VERDICT.md`, `CHANGELOG.md`, `LICENSE` (`MITNC-1.0`).
