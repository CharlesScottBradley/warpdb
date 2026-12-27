# WarpDB

**Native C++23 compiled analytical SQL engine powered by FTLC and `warpcc` (with automatic `clang++`/`g++` fallback), featuring zero-FFI inline C++23 UDFs and UDAFs, stateful crash-safe `.warpdb` v4 storage with multi-table `BEGIN`/`COMMIT`/`ROLLBACK` transactions, direct-on-compressed `.warpdb` v3 columnar codecs, remote `httpfs`/S3 SigV4 streaming Range-request Parquet, PostgreSQL wire protocol (`pgwire` v3) server mode, PEP 249 DB-API 2.0, composable lazy `WarpRelation`, standalone ETL binary compilation, full 22-query TPC-H coverage, and Umbra 16-byte German strings.**

**Version:** `1.1.0` | **License:** MIT + NO CLAUDE License (`MITNC-1.0`, SPDX `LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)

---

## Architecture

Analytical databases typically choose between vectorized interpretation (`DuckDB`, `Polars`), which avoids compile lag at the cost of intermediate vectors and slow Python UDF boundaries, or LLVM JIT compilation (`HyPer`, `SingleStore`), which pays `100` to `2,000 ms` per query to compile.

`WarpDB` implements its entire compressed columnar storage engine, Parquet v1/v2, JSON/NDJSON, and CSV I/O, SQL parser, algebraic and cost-based join-graph optimizer, subquery decorrelator, single-binary multi-stage Neumann C++23 code generator, persistent catalog, interactive REPL, `pgwire` v3 server, and compiler/session driver in zero-dependency C++23 (`cpp/`). Every SQL query (including multi-stage CTEs, derived tables, and correlated subqueries) and inline C++23 UDF/UDAF compiles directly into a single flat, morsel-driven multi-threaded C++23 standalone `mmap()` executable using Rysana's **FTLC** (`-std=c++23 -O3 --cache=off`) by default or **`--backend warpcc`** (independent MIT fork of FTLC with native ARM64 optimizations; `21.2-39.2 ms` median TPC-H compile, `29-32x` faster than Clang/GCC, `0` register spill slots across all 22 queries), or falling back automatically to system `clang++` or `g++` when neither is present:

1. **Stateful `.warpdb` v4 Storage, Multi-Table Transactions, Direct-on-Compressed v3 Codecs, & Pure-C++23 Parquet/JSON/CSV Engine (`cpp/src/{storage,v4_storage,http_io,parquet_io,json_io,csv_io}.cpp`):**
   - Append-only multi-segment `.warpdb` v4 mutable tables with CRC32-checksummed binary `wal.bin`, per-segment 1-bit deletion tombstones (`tombstone.bin`, checked inline only when present), atomic `fsync -> rename -> fsync(dir)` epoch `manifest.json`, POSIX `flock` MVCC snapshots, `CHECKPOINT`, `VACUUM [ORDER BY]`, and real multi-statement, multi-table `BEGIN` / `COMMIT` / `ROLLBACK` transactions (including DDL rollback and automatic rollback on disconnect).
   - Contiguous 64-byte-aligned `.warpdb` v3 `mmap` segments with lossless per-column codecs (`CONSTANT`, `DICT_U8`/`U16`, `FOR_U8`/`U16`/`U32`, exact integer-scaled `SCALED_U8`/`I16`/`I32`, and parallel pure-C++23 `STR_LZ4`), `3.04x` compression over uncompressed v2 (`3.67 GiB` vs. `11.16 GiB` at TPC-H SF10), `TIMESTAMP`, `TIMESTAMPTZ`, `TIME`, `DECIMAL64`, `DECIMAL128`, native UTF-8 **Umbra 16-byte German strings**, `65,536`-row-group zone maps, and certified `is_sorted`/`is_unique` metadata.
   - Pure C++23 **Parquet v1/v2 Reader & Writer** (`UNCOMPRESSED`, `SNAPPY`, RFC-1951 `GZIP`, RFC-8878 `ZSTD` with zero `dlopen` in standalone FTLC CLI), streaming column projection, row-group statistics pruning, footer-only `COUNT(*)`, recursive `**` globs, Hive partition pruning, and remote `http://`, `https://`, `s3://`, `r2://`, and `hf://` Range-request reads with pure-C++23 AWS SigV4 signing, `CREATE SECRET`, CR/LF injection protection, and a 64 MB LRU block cache.
   - Pure C++23 **Parallel JSON/NDJSON & RFC-4180 CSV Engines** with compiled zero-allocation `json_extract*` / `->` / `->>`, zero-disk kernel SHM FD replacement scans over Python Arrow/Polars/Pandas/NumPy objects, and native `COPY TO` (Parquet, JSON/NDJSON, CSV).
2. **SQL Compiler, Zero-Compile Fast Path, & Algebraic Optimizer (`cpp/src/{parser,planner}.cpp`, `cpp/src/codegen_{core,expr,join,agg,stage}.cpp`, `cpp/src/runtime_{catalog,exec,fastpath}.cpp`):**
   - Recursive-descent and Pratt SQL parser supporting `SELECT [DISTINCT]`, `* EXCLUDE`/`REPLACE`, `QUALIFY`, `AGG(...) FILTER (WHERE ...)`, `GROUP BY ALL`, `ORDER BY ALL`, `ROLLUP`/`CUBE`/`GROUPING SETS`, `PIVOT`/`UNPIVOT`, `JOIN ... USING`, `TRY_CAST`, `CASE WHEN`, `COALESCE`, `NULLIF`, `IF`, `GREATEST`, `LEAST`, `BETWEEN`, `IN`, `LIKE`/`ILIKE`, `REGEXP_MATCHES`/`REGEXP_REPLACE`, `||`, SQL 3VL `NULL` logic, full temporal and decimal expressions, statistical/ordered aggregates (`STRING_AGG`, `STDDEV_*`, `VAR_*`, `MEDIAN`, `QUANTILE`, `PERCENTILE_CONT`, `ARG_MAX`, `ARG_MIN`, `FIRST`, `LAST`), `WITH` CTEs, `INNER`/`LEFT`/`RIGHT`/`FULL`/`SEMI`/`ANTI`/`CROSS`/`ASOF` joins, Window Functions, `UNION`/`INTERSECT`/`EXCEPT`, DML/DDL, `BEGIN`/`COMMIT`/`ROLLBACK`, `CREATE SECRET`, parameterized queries (`$1`, `?`, `%s`), zero-FFI inline C++23 scalar UDFs (`CREATE FUNCTION ... LANGUAGE CPP`), and zero-FFI inline C++23 UDAFs (`CREATE AGGREGATE ... LANGUAGE CPP`).
   - **Zero-Compile Fast Path (`runtime_fastpath.cpp`):** Answers constant `SELECT`, unfiltered `COUNT(*)`, and unfiltered `LIMIT k` (`k <= 1024`) in `< 0.6 ms` cold with `0` compiles across `.warpdb`, SHM, and local or remote Parquet footers.
   - **Single-Binary Multi-Stage Fusion & FTLC-Native Codegen:** Compiles multi-stage CTEs, derived tables, and decorrelated subqueries into one in-RAM binary (`num_compiles == 1`, `temp_dirs_used == 0`), with constant folding, `OR`-interval coalescing, equivalence-class transitive closure, cascading Yannakakis semi-join reduction, late-build bushy join inversion with outer-slot hoisting, `EXTRACT(YEAR)` dense-array `GROUP BY`, certified `is_sorted` streaming `GROUP BY`, portable 64-bit SWAR-8 compressed predicate filtering (including `InList` and outer join-probe filtering), overflow-certified per-morsel `int64_t` + exact `__int128` accumulation with aggregate CSE, Pigeonhole Identity-Indexed Joins, key-aligned zero-atomic sorted witness scans, RG-hoisted `STR_LZ4` substring masks, 8/16-byte compact zero-init hash buckets, 64-row `WARP_PREFETCH` batch probing, zero-disk 16 MB kernel SHM output slab IPC, reusable join buffers, parallel Radix Top-K pushdown, 64-partition out-of-core spilling under `SET memory_limit`, and `< 3 ms` cooperative SHM cancellation.
3. **Standalone CLI, Hardened `pgwire` v3 Server, & Python Client (`cpp/src/{cli_main,pgwire,capi}.cpp`, `src/warpdb/{dbapi,relation,runtime,native}.py`):**
   - `build/warpdb`: Zero-Python standalone CLI, interactive REPL, standalone `--stdin`/`--format` ETL binary compiler, and multi-client PostgreSQL wire protocol (`pgwire` v3) TCP server (`warpdb serve`, disabling network C++ UDF compilation by default unless `--allow-cpp-udf` is passed, with bounded frame parsing, `16 MB` frame cap, and OS CSPRNG cancel keys).
   - `build/libwarpdb.{dylib,so}`: Stable C ABI (`cpp/include/warpdb/warpdb_c.h`) with bidirectional zero-copy Apache Arrow C Data Interface wrapped by a Python client supporting `warpdb.connect()`, `warpdb.sql()`, PEP 249 DB-API 2.0 (`con.cursor()`, `con.execute()`, `con.commit()`, `con.rollback()`), and composable lazy `WarpRelation` (`con.from_parquet().filter().aggregate().order().limit()`).

---

## Quick Start

### Building from Source (FTLC or Automatic `clang++`/`g++` Fallback)

```bash
make all
# Uses ~/.ftlc/bin/ftlc or PATH ftlc if installed; otherwise builds cleanly with clang++/g++ (-std=c++23 -O3).
# Produces:
#   build/warpdb               (zero-Python standalone CLI, REPL, ETL compiler, and pgwire server)
#   build/libwarpdb.{dylib,so} (C ABI shared library with Arrow C Data Interface)
```

### Building a Self-Contained Platform Python Wheel

```bash
python scripts/build_wheel.py --verify --out-dir dist --keep
# Bundles libwarpdb and the native warpdb CLI into a single py3-none-<platform>.whl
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

## Verified `v1.1.0` Benchmarks & Audit (`ftlc 0.4.24` / `warpcc`, `$0.00` Cloud Spend)

![WarpDB v1.1.0 Benchmark Overview](docs/warpdb_v1_1_benchmarks.png)

Full `v1.1.0` and Fix D comparisons, per-query SF10 breakdowns, 11-kernel NEON shootout tables, and sanitizer logs are documented in [FIX_D_VERDICT.md](FIX_D_VERDICT.md) and [V1_1_VERDICT.md](V1_1_VERDICT.md), with locked artifacts in [results/v1_1_fixd_tpch_macos.json](results/v1_1_fixd_tpch_macos.json), [results/v1_1_fixd_tpch_linux_a64.json](results/v1_1_fixd_tpch_linux_a64.json), [results/warpcc_neon_shootout_macos.json](results/warpcc_neon_shootout_macos.json), and [results/warpcc_neon_shootout_linux_a64.json](results/warpcc_neon_shootout_linux_a64.json) (prior `v1.1.0` pre-Fix-D, `v1.0.0`, and Milestone 1 through 8 baselines remain untouched in `results/`). All comparisons run against warm in-memory `DuckDB 2.0.1`, `Polars 2.2.0`, and `psycopg 3.3.11`.

- **Verification & Sanitizer Audit (`v1.1.0`):**
  - **`660 / 660` tests PASS** on Apple Silicon macOS (`ftlc 0.4.24` + `warpcc` + `clang++`) and **`659 / 659` applicable PASS** (`1` skipped for absent `psql`) on ARM64 Linux (`ftlc 0.4.24` + `warpcc` + `g++`), with `0` compiler warnings under `-Wall -Wextra -Werror`.
  - **`200 / 200`** curated `sqllogictest` cases and **`2,100 / 2,100`** deterministic differential fuzzer queries (`1,050` on `ftlc` + `1,050` on `warpcc`) match `DuckDB 2.0.1`, plus **`44 / 44`** TPC-H `--diff-opt` O0-vs-O3 UB checks (`22` on `ftlc` + `22` on `warpcc`).
  - **`0` sanitizer findings** across ARM64 Linux `ASan + UBSan + LSan` (`detect_leaks=1:strict_string_checks=1`) and macOS `UBSan` (`-fno-sanitize-recover=all`).
- **Official 22-Query TPC-H SF10 (60M `lineitem` rows) Shootout (`v1.1.0` + `warpcc` Fix D ARM64 NEON & `ccmp`):**
  - **Apple Silicon macOS (`18` cores):**
    - `WarpDB (warpcc Fix D)`: **`399.17 ms`** warm (**`2.189x` geomean** vs. DuckDB `814.46 ms`, **`21/22` wins**; **`2.716x`** vs. Polars `1,095.92 ms`, `20/22` wins; **`1.043x`** vs. stock FTLC `424.35 ms`; **`0.898x`** geomean / `0.906x` total of Clang `361.62 ms`, up from `0.849x` pre-Fix-D; median compile **`22.22 ms`**, **`27.8x` faster** than Clang `617.97 ms`). Standouts: `Q01` `8.52 ms` (beats Clang `10.16 ms`), `Q03` `19.12 ms` (beats Clang `23.83 ms`), `Q12` `15.39 ms` (`1.50x` faster than FTLC `23.09 ms`, `0.96x` of Clang `14.83 ms`), `Q21` `49.69 ms` (`1.11x` faster than FTLC).
    - `WarpDB (FTLC 0.4.24)`: **`424.35 ms`** warm (`2.100x` vs. DuckDB, `2.605x` vs. Polars, median compile **`21.41 ms`**).
    - `WarpDB (Clang -O3)`: **`361.62 ms`** warm (`2.438x` vs. DuckDB, `22/22` wins).
  - **ARM64 Linux (`20` cores, idle host):**
    - `WarpDB (warpcc Fix D, -march=native)`: **`528.75 ms`** warm (**`3.005x` geomean** vs. DuckDB `1,377.68 ms`, **`22/22` clean sweep**; **`4.113x`** vs. Polars `2,055.68 ms`, `21/22` wins; **beats `GCC -O3` (`544.09 ms`) on total SF10 time** at **`23.89 ms`** median compile, **`38.8x` faster** than GCC `926.02 ms`). On SF1: **`3.815x`** vs. DuckDB, **`4.492x`** vs. Polars, **`1.234x` faster than `GCC -O3`** (`123.79 ms` vs. `139.11 ms`).
  - **11-Kernel ARM64 NEON + `ccmp` Microbenchmark (`warpcc` Fix D vs. stock FTLC `0.4.24`):** `12.80x` (`i8_sdot`, `1.38x` faster than Clang; `4.47x` faster than GCC on Linux), `11.95x` (`u8_udot`, `1.23x` vs. Clang; `4.42x` vs. GCC), `15.11x` (`u8_search`, `15.02x` vs. Clang; `9.55x` vs. GCC), `11.24x` (`u8_sad`), `5.10x` (`i16_q15_mac`, `1.87x` vs. GCC), `4.47x` (`i32_arith_select`), `2.55x` (`i32_wide_mac`, `1.89x` vs. GCC), and `2.34x` (`fp32_fma_saxpy`) with `100%` bit-exact checksum parity.
- **Ecosystem Shootout (`v1.0.0` locked, `ftlc 0.4.24`):**
  - **Remote `httpfs` / S3 SigV4 (`23.18 MB` Parquet):** Footer `COUNT(*)` transfers **`0.227%`** of file bytes (`0.0 ms` compile); selective `WHERE grp = 7` transfers **`0.568%`** (`5/5` SigV4 verified, `0.26-0.27 ms` LRU cache hit with `0` network bytes).
  - **Live `pgwire` v3 (`warpdb serve`, `1M` rows, `0` errors):** Extended `$1` queries run at **`0.705 ms` p50** (**`1,418.5 QPS`**) on macOS and **`0.738 ms` p50** (**`1,355.1 QPS`**) on ARM64 Linux.
  - **`20M`-Row Inline C++23 UDAF `wavg(x, w)` (`64` groups):** Compiles in **`21.41 ms`** macOS / **`16.21 ms`** Linux under FTLC, executes in **`4.86 ms`** macOS (`4.12B rows/s`, **`280.4x`** vs. DuckDB Python UDF, **`3.77x`** vs. DuckDB native SQL) and **`5.01 ms`** Linux (`3.99B rows/s`, **`464.6x`** vs. DuckDB Python UDF, **`2.34x`** vs. DuckDB native SQL).
  - **16 MB Kernel SHM Output Slab & Radix Top-K:** **`0.139 ms`** macOS (`7.28x` vs. one-shot) / **`0.214 ms`** Linux (`2.75x` vs. one-shot) IPC overhead with `0` fallback files; `100K`-group Radix Top-K runs **`2.03x`** faster than DuckDB on macOS (`3.06 ms` vs. `6.21 ms`) and **`2.60x`** faster on ARM64 Linux (`4.15 ms` vs. `10.80 ms`).

---

## Repository Layout

- `cpp/include/warpdb/` & `cpp/src/`: Zero-dependency C++23 storage, `.warpdb` v4 WAL/MVCC/transactions, Parquet/JSON/CSV/HTTP/S3 I/O, SQL parser, optimizer, multi-stage Neumann codegen, `pgwire` v3 server, C ABI, and CLI/REPL.
- `src/warpdb/`: Python client over `libwarpdb` (`native.py`, `runtime.py`, `dbapi.py`, `relation.py`, `storage.py`, `compiler.py`, `types.py`, `cli.py`).
- `tests/`: `660` automated tests including M1 through M9 and `v1.1.0` suites, `200`-case `sqllogictest`, `1,050`-query seeded differential SQL fuzzer vs. `DuckDB` (verified on both `ftlc` and `warpcc`), security/protocol-bounds tests, multi-table transactions, PEP 249, `WarpRelation`, and concurrent MVCC stress.
- `scripts/`: `build_native.py`, `build_wheel.py`, `run_sanitizer_audit.py`, and `generate_benchmark_card.py`.
- `bench/` & `results/`: Reproducible benchmark suites (`bench/reproduce_all.sh`, `run_tpch_shootout.py`, `run_m8_ecosystem_bench.py`, and historical M1-M7 scripts) plus locked cross-platform JSON results.
- `Formula/warpdb.rb`, `.github/workflows/ci.yml`, `setup.py`, `Makefile`, `FIX_D_VERDICT.md`, `V1_1_VERDICT.md`, `V1_AUDIT_AND_VERDICT.md`, `CHANGELOG.md`, `LICENSE` (`MITNC-1.0`).
