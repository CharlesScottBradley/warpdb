# WarpDB

WarpDB is a C++23 compiled analytical SQL engine built around Rysana's **FTLC** and **[warpcc](https://github.com/CharlesScottBradley/warpcc)** (an independent MIT fork of FTLC with ARM64 NEON, frequency-weighted register allocation, and compile-time plugins), with automatic `clang++` and `g++` fallback.

For fifteen years, analytical databases split along one trade-off: vectorized interpreters (`DuckDB`, `Polars`) avoid compile lag at the cost of intermediate vectors and slow Python/FFI UDF boundaries, while LLVM JIT engines (`HyPer`, `SingleStore`) fuse loops into CPU registers at the cost of `500` to `2,000 ms` compile times. A ~24 ms single-pass C++23 compiler breaks that trade-off: WarpDB emits plain, zero-dependency C++23 for each query and inline UDF, compiles it to native machine code without LLVM, and routes small tables (`<= 8,192` rows) to an in-process evaluator (`0.14 ms` cold, `0` compiles).

**Version:** `1.5.0` | **License:** `MITNC-1.0` (source-available, SPDX `LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)

![WarpDB Benchmark Overview](docs/warpdb_v1_5_benchmarks.png)

Interactive 3-architecture benchmark explorer (100% JSON-driven, with symmetric end-to-end and kernel `exec_ms` toggle): [docs/benchmarks.html](docs/benchmarks.html).

---

## Benchmarks (Symmetric End-to-End `.fetchall()`, Verified Parity vs. DuckDB 2.0.1 and Polars 2.2.0)

All `v1.5.0` headline benchmarks time full end-to-end `.fetchall()` result materialization symmetrically for both WarpDB and warm in-memory `DuckDB 2.0.1` (`Polars 2.2.0` timed via `.collect()` in RAM), with in-worker `exec_ms` reported alongside. WarpDB scans compressed `.warpdb` v3 mmap tables (`3.67 GiB` at SF10, `3.04x` smaller than uncompressed v2), verified to `<= 2.2e-16` max relative numeric diff across all 22 TPC-H queries. All locked JSON artifacts live in [results/](results/).

| Workload | Platform | WarpDB Warm E2E (Kernel Exec) | WarpDB Compile / Cold | DuckDB 2.0.1 | Polars 2.2.0 | Speedup (E2E) |
| :--- | :--- | ---: | ---: | ---: | ---: | :--- |
| **TPC-H SF10 (60M rows, 22 queries)** | Apple Silicon M5 Max (18c, idle) | **421.5 ms** (`402.7 ms` exec, `warpcc`) / **442.4 ms** (`ftlc`) / **368.2 ms** (`clang`) | `23.9 ms` median compile (`28.5x` vs. Clang) | 829.1 ms | 1,221.6 ms | **2.05x** geomean vs. DuckDB (**22/22** sweep), **2.86x** vs. Polars (**22/22** sweep) |
| **TPC-H SF10 (60M rows, 22 queries)** | ARM64 Linux (20c, shared memory load) | **1,027.6 ms** (`971.5 ms` exec, `warpcc`) / **947.3 ms** (`ftlc`) | `41.3 ms` median compile (`32.3x` vs. GCC) | 2,883.7 ms | 3,584.5 ms | **3.40x** `warpcc` (**22/22** sweep), **3.44x** `ftlc` (**22/22**), beats GCC (`1,045.0 ms`) |
| **TPC-H SF1 (6M rows, 22 queries)** | x86_64 Linux AVX2 (2c CI, locked v1.3.0 exec) | **505.0 ms** (`ftlc` exec) / **492.8 ms** (`gcc` exec) | `81.9 ms` median compile (`18.3x` vs. GCC) | 1,214.6 ms | 1,603.2 ms | **2.78x** vs. DuckDB (21/22), **3.35x** vs. Polars (**22/22** sweep) |
| **20M-Row Inline C++23 UDAF `risk_wavg`** | Mac 18c / ARM64 Linux 20c (1-pass CTE, real 20M rows) | **5.05 ms** (`4.79 ms` exec, `3.96B rows/s`) / **6.70 ms** (`6.35 ms` exec) | `18.4 ms` / `15.4 ms` compile (`186.3` / `26.6 ms` cold e2e) | 9.26 ms SQL / 1,094 ms PyArrow / 1,316 ms Py (Mac) | N/A | **1.83x** / **1.76x** vs. 1-pass SQL, **216x** / **238x** vs. PyArrow, **260x** / **420x** vs. Python |
| **10M-Row Compile-Time DFA Regex** | Mac 18c / ARM64 Linux 20c | **8.50 ms** (`8.29 ms` exec) / **13.65 ms** (`13.10 ms` exec, `warpcc` `re`) | `21.0 ms` / `28.0 ms` compile | 30.27 ms / 49.41 ms | 24.37 ms / 36.14 ms | **3.56x** / **3.62x** vs. DuckDB RE2, **2.87x** / **2.65x** vs. Polars, **17.1x** / **15.5x** vs. `std::regex` |
| **10 Small-Table Cold Queries (`<= 4,096` rows)** | Mac 18c / ARM64 Linux 20c | **4.24 ms** / **4.41 ms** (`eval`, `0` compiles) | **4.24 ms** / **4.41 ms** cold e2e | 7.82 ms / 15.43 ms | N/A | **1.84x** macOS (9/10) / **3.50x** Linux (**10/10** sweep) cold vs. DuckDB |
| **10M-Row Zero-Disk SHM Arrow Scan** | Mac 18c / ARM64 Linux 20c (`0 B` disk) | **1.51 ms** (`1.12 ms` exec) / **2.88 ms** (`2.59 ms` exec) | `0 B` written in `db_dir` | 8.61 ms / 16.61 ms | N/A | **5.70x** / **5.77x** wall e2e (**7.66x** / **6.41x** exec) vs. DuckDB |

Notes on host state and cold latency:
- On Apple Silicon macOS, the first execution of any freshly compiled binary incurs ~120 ms of OS-enforced `amfid` Mach-O signature verification; subsequent executions run in persistent worker processes at `0.14 ms` SHM IPC overhead (`0` disk writes). On Linux ARM64, fresh binaries execute in ~1 ms without `amfid` latency.
- The `v1.5.0` ARM64 Linux SF10 run executed while the 20-core unified-memory host ran a concurrent GPU workload (all engines timed side-by-side under identical contention); locked idle `v1.3.0` ARM64 Linux kernel execution sits at `500.6 ms` (`warpcc`) vs. `1,386.2 ms` DuckDB (`3.18x`, `22/22`) and `2,035.5 ms` Polars (`4.26x`, `22/22`) in [results/v1_3_tpch_linux_a64.json](results/v1_3_tpch_linux_a64.json).

---

## Three Capabilities Unique to a Compiled C++23 Engine

### 1. Inline C++23 UDFs and UDAFs With Compile-Time Sandboxing
Custom scalar and aggregate functions compile directly into the multi-threaded scan loop in CPU registers with no FFI boundary. Under `udf_policy="checked"` (using [warpcc](https://github.com/CharlesScottBradley/warpcc)'s `[[warpdb::udf]]` plugin plus WarpDB's lexer-aware pre-check), `system()`, file/socket I/O, raw pointer casts, preprocessor `#include`, brace breakouts, namespace static initializers, and custom `State` constructors/destructors are rejected before code generation (`31/31` test vectors blocked).

```python
import warpdb

with warpdb.connect(backend="warpcc", udf_policy="checked") as con:
    con.sql("""
        CREATE AGGREGATE risk_wavg(price DOUBLE, decay DOUBLE)
        RETURNS DOUBLE LANGUAGE CPP AS $$
          struct State { double num = 0.0, den = 0.0; };
          static inline void update(State& s, double price, double decay) {
              double w = std::exp(-2.0 * decay);
              s.num += price * w; s.den += w;
          }
          static inline void merge(State& a, const State& b) { a.num += b.num; a.den += b.den; }
          static inline double finalize(const State& s) { return s.num / s.den; }
        $$;
    """)
    print(con.sql("SELECT grp, risk_wavg(price, decay) FROM 'ticks.parquet' GROUP BY grp").arrow())
```

Reproduce the full 20M-row symmetric shootout (real 20M-row single-pass CTE baselines and security check) locally:

```bash
python bench/demo_udaf.py
```

### 2. Compile Any SQL Query Into a ~100 KB Standalone Native Executable
`warpdb compile` turns a SQL query (including inline C++23 UDFs/UDAFs and multi-stage CTEs) into a self-contained native binary with zero Python or database runtime dependencies:

```bash
./build/warpdb import sales.parquet --as sales --db warehouse.db
./build/warpdb compile --db warehouse.db -o report_etl \
  "SELECT region, SUM(revenue) AS rev FROM sales GROUP BY region ORDER BY rev DESC"

cat incoming.csv | ./report_etl --stdin --format ndjson
```

### 3. Inspect the Exact Generated C++23 Loop (`--emit-cpp`)
Every compiled query emits readable, standalone C++23 that you can inspect directly from the CLI:

```bash
./build/warpdb query --db warehouse.db --emit-cpp \
  -c "SELECT region, SUM(revenue) FROM sales WHERE qty < 24 GROUP BY region"
```

---

## Quick Start

### Build From Source (FTLC, `warpcc`, or Automatic `clang++`/`g++` Fallback)

```bash
make all
# Builds with zero external link dependencies beyond libc/pthread:
#   build/warpdb                    standalone CLI, REPL, ETL compiler, and pgwire v3 server
#   build/libwarpdb.{dylib,so}      C ABI shared library with Arrow C Data Interface
#   build/libwarpdb_adbc.{dylib,so} standard C Arrow ADBC 1.1.0 driver
```

If `ftlc` or `warpcc` is not installed, `make all` and the query runtime fall back automatically to system `clang++` or `g++` (`-std=c++23 -O3`). Installing [FTLC](https://github.com/rysana-os/ftlc) or [warpcc](https://github.com/CharlesScottBradley/warpcc) drops per-query compile latency by `28x` to `43x`.

### Self-Contained Platform Python Wheel

```bash
python scripts/build_wheel.py --verify --out-dir dist --keep
```

### Python, CLI, PostgreSQL Wire (`pgwire` v3), ADBC, Rust, and Node.js

```bash
# Direct SQL over Parquet, CSV, JSON/NDJSON, Delta Lake, Iceberg, or remote s3:// / https://
./build/warpdb query "SELECT region, SUM(revenue) FROM 'sales.parquet' GROUP BY region ORDER BY 2 DESC"

# Interactive REPL over a persistent catalog
./build/warpdb warehouse.db

# Serve over PostgreSQL wire protocol (pgwire v3) for psql / psycopg / BI clients
# Network C++ UDF compilation is off by default; non-loopback binds disable local file I/O by default
./build/warpdb serve warehouse.db --host 127.0.0.1 --port 5432 --password "$WARPDB_PASSWORD"
```

```python
import warpdb

with warpdb.connect() as con:
    # Composable lazy WarpRelation over Parquet or Lakehouse tables
    top = (
        con.from_parquet("sales.parquet")
        .filter("qty < 24")
        .aggregate("region, COUNT(*) AS n, SUM(price) AS rev", "region")
        .order("rev DESC")
        .limit(10)
    )
    print(top.arrow())

    # PEP 249 DB-API 2.0 with multi-table BEGIN / COMMIT / ROLLBACK transactions
    cur = con.cursor()
    cur.execute("CREATE TABLE accounts (id INT NOT NULL, bal BIGINT)")
    con.begin()
    cur.execute("INSERT INTO accounts VALUES (1, 100), (2, 200)")
    con.commit()
    cur.execute("SELECT id, bal FROM accounts WHERE bal >= ? ORDER BY id", [150])
    print(cur.fetchall())
```

---

## Feature Summary

- **Storage & Formats (`cpp/src/{storage,v4_storage,parquet_io,json_io,csv_io,http_io,lakehouse_io}.cpp`):** Crash-safe `.warpdb` v4/v5 tables (CRC32 WAL, deletion tombstones, per-table MVCC `flock` snapshots preventing dirty reads, multi-table transactions, `CHECKPOINT`, `VACUUM`), direct-on-compressed `.warpdb` v3 codecs (`CONSTANT`, `DICT`, `FOR`, `SCALED`, parallel `STR_LZ4`), Umbra 16-byte German strings, nested columnar `LIST`/`STRUCT`/`MAP` (Dremel rep/def Parquet + Arrow round-trip + compressed leaf decoding + struct leaf pushdown), native Parquet v1/v2 (`UNCOMPRESSED`/`SNAPPY`/`GZIP`/`ZSTD`), parallel CSV/JSON/NDJSON, remote `httpfs`/S3 SigV4 Range-request Parquet with `CREATE SECRET` and 64 MB LRU block cache, and native `delta_scan()` (strict allowlisted `readerFeatures`) / `iceberg_scan()` time-travel readers.
- **SQL & Optimizer (`cpp/src/{parser,planner,codegen_*,runtime_*}.cpp`):** Full 22-query TPC-H coverage, single-binary multi-stage CTE/subquery fusion, automatic subquery decorrelation, Yannakakis semi-join reduction, `ASOF JOIN`, window functions, `QUALIFY`, `FILTER`, `ROLLUP`/`CUBE`/`GROUPING SETS`, `PIVOT`/`UNPIVOT`, `SUMMARIZE`, `VALUES`, `GENERATE_SERIES`, `LIST_TRANSFORM`/`LIST_FILTER` lambdas, compile-time DFA regex via `warpcc` `re` plugin, 64-partition out-of-core spilling under `SET memory_limit`, `< 3 ms` cooperative cancellation, and unified planner-backed in-process `eval` below `SET jit_threshold = 8192`.
- **Ecosystem & Bindings (`cpp/src/{capi,adbc_driver,pgwire}.cpp`, `src/warpdb/`, `bindings/{rust,node}`):** Stable C ABI with zero-copy Apache Arrow C Data Interface, standard C Arrow ADBC 1.1.0 driver (`cpp/include/warpdb/adbc.h`, Apache-2.0, per-connection session isolation), Arrow Flight RPC server (`warpdb flight`), hardened `pgwire` v3 server with `psql` meta-command catalog introspection, zero-dependency Rust crate (`bindings/rust`, `warpdb-rs`), and zero-`node-gyp` C++23 Node.js N-API addon (`bindings/node`, `@warpdb/node`).

---

## Honest Trade-Offs (When to Use DuckDB or Polars Instead)

WarpDB is engineered for analytical SQL, inline native C++23 UDFs/UDAFs, and standalone compiled query pipelines. DuckDB or Polars remain better choices today when you need:

- **Windows support:** WarpDB targets POSIX platforms (Apple Silicon macOS, ARM64 Linux, x86_64 Linux) and uses `mmap`, `posix_spawn`, `pthread`, and POSIX shared memory.
- **Broad third-party extensions:** DuckDB has a mature extension ecosystem (spatial/PostGIS, Excel, MySQL/Postgres/SQLite scanners, full Iceberg delete-file merge-on-read). WarpDB explicitly rejects Delta `deletionVectors` / unsupported `readerFeatures` and Iceberg position/equality delete files rather than silently returning wrong rows.
- **One-shot ad-hoc scans over multi-GB raw Parquet without pre-import:** If you run a single exploratory query over a cold multi-GB raw Parquet dataset and never touch it again, a vectorized interpreter avoids the `~24 ms` compile (and macOS `amfid` first-exec) step. WarpDB's `2.0x` to `3.4x` TPC-H advantage assumes warm or repeated queries over `.warpdb` v3 compressed storage (or heavy per-row compute such as custom UDAFs and regex).
- **High-concurrency OLTP writes:** `.warpdb` v4 supports crash-safe multi-table DML and transactions with per-table MVCC file locking, not high-QPS row-level OLTP locking.
- **OSI-approved licensing requirement:** WarpDB is licensed under `MITNC-1.0` (`LICENSE`), which is source-available rather than OSI-approved. (Its companion compiler fork [warpcc](https://github.com/CharlesScottBradley/warpcc) and `cpp/include/warpdb/adbc.h` remain MIT and Apache-2.0 respectively.)

---

## Verification & Audit History

- **`724` macOS / `723` ARM64 Linux automated tests passing** (`722` macOS / `721` Linux pytest across all `25` test modules + Rust `cargo test` + Node.js `node --test`) with `0` warnings under `-Wall -Wextra -Werror` across `ftlc`, `warpcc`, `clang++`, and `g++`.
- **`2,100 / 2,100`** differential SQL fuzzer queries vs. DuckDB (`ftlc` + `warpcc`), **`260 / 260`** 3-way `eval == compiled == DuckDB` parity queries, **`200 / 200`** `sqllogictest` cases (both `eval` and compiled), and **`44 / 44`** TPC-H `--diff-opt` O0-vs-O3 checks.
- **`0` sanitizer findings** across `11/11` audit targets under ARM64 Linux `ASan + UBSan + LSan` and macOS `UBSan`, with all 25 test modules enabled in 6-job cross-architecture CI (`ubuntu-latest`, `ubuntu-24.04-arm`, `macos-15`).
- Full milestone and audit verdicts are archived in [docs/milestones/](docs/milestones/) (latest: [docs/milestones/V1_5_VERDICT.md](docs/milestones/V1_5_VERDICT.md)), and all reproducible benchmark scripts live in [bench/](bench/).

---

## Repository Layout

- `cpp/include/warpdb/` & `cpp/src/`: Zero-dependency C++23 storage, Parquet/JSON/CSV/HTTP/S3/Delta/Iceberg I/O, SQL parser, optimizer, Neumann C++23 codegen, `pgwire` v3 server, C ABI, ADBC 1.1.0 driver, and CLI/REPL.
- `src/warpdb/`: Python client (`native.py`, `runtime.py`, `dbapi.py`, `relation.py`, `flight.py`, `cli.py`).
- `bindings/rust/` & `bindings/node/`: Native Rust (`warpdb-rs`) and Node.js N-API (`@warpdb/node`) bindings.
- `bench/` & `results/`: Reproducible symmetric benchmark suites (`demo_udaf.py`, `reproduce_all.sh`, `run_tpch_shootout.py`, `run_v1_4_daily_driver_bench.py`) and locked 3-architecture JSON artifacts.
- `docs/`: Interactive 100% JSON-driven benchmark dashboard ([benchmarks.html](docs/benchmarks.html)), benchmark summary cards, and archived milestone verdicts ([milestones/](docs/milestones/)).
- `tests/`, `scripts/`, `Formula/warpdb.rb`, `.github/workflows/`.
