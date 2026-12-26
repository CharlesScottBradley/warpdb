# WarpDB Milestone 8 Verdict (`v0.7.0`)

**Date:** 2026-12-26 | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley

**Overall Kill-Gate Verdict:** **PASS ACROSS ALL THREE GATES (`G8-1`, `G8-2`, `G8-3`; `436/436` Tests PASS on macOS, `435/435` Applicable Tests PASS + `1` Skipped for Absent `psql` on ARM64 Linux, `22/22` Clean Sweep on Both SF1 and SF10 ARM64 Linux, `1.017x` macOS / `1.034x` Linux SF1 Wall-to-Exec Ratio, `ftlc 0.4.24`, `$0.00` Cloud Spend)**

Milestone 8 (`v0.7.0`) extends WarpDB from a local analytical database into a networked, extensible query and ETL system with zero added link dependencies. It delivers streaming HTTP/HTTPS/S3/R2/HF Range-request Parquet with pure-C++23 AWS Signature Version 4 signing and `CREATE SECRET`, a zero-dependency PostgreSQL wire protocol (`pgwire` v3) multi-client server (`warpdb serve`), inline C++23 user-defined aggregate functions (UDAFs) and standalone CSV/NDJSON/table/`--stdin` ETL binaries, and Performance Hunt #3 (a 16 MB zero-disk kernel SHM output slab, reusable static join buffers eliminating per-query `munmap()` TLB shootdowns, dynamic thread scaling, and parallel Top-K binary-heap pushdown).

---

## Kill-Gate Scorecard

| Gate | Requirement | Apple Silicon macOS (`18` cores, `ftlc 0.4.24`) | ARM64 Linux (`20` cores, `ftlc 0.4.24`) | Status |
| :--- | :--- | :--- | :--- | :--- |
| **G8-1: Remote `httpfs`, S3 SigV4, & `CREATE SECRET`** | `< 15%` byte transfer on selective remote HTTP and mock-S3 SigV4 Parquet; `< 1%` / `0` compiles on footer `COUNT(*)`; `0` secret leaks in `PRAGMA secrets`; `100%` DuckDB parity in both `libwarpdb` and standalone FTLC `build/warpdb` | Footer `COUNT(*)`: **`0.227%`** (`52.6 KB`, `0.0 ms` compile); HTTP selective Range: **`0.568%`** (`131.7 KB`, LRU hit `0.338 ms` / `0` reqs); S3 SigV4 selective: **`0.568%`** (`5/5` verified); standalone CLI S3: **`0.227%`** (`4/4` verified); `100%` DuckDB parity | Footer `COUNT(*)`: **`0.227%`** (`52.6 KB`, `0.0 ms` compile); HTTP selective Range: **`0.568%`** (`131.7 KB`, LRU hit `0.533 ms` / `0` reqs); S3 SigV4 selective: **`0.568%`** (`5/5` verified); standalone CLI S3: **`0.227%`** (`4/4` verified); `100%` DuckDB parity | **PASS** |
| **G8-2: `pgwire` v3 Server Mode (`warpdb serve`)** | Live `psycopg` (both platforms) and `psql` (macOS) interoperability across Simple + Extended parameterized `$1..$N` queries, text & binary formats, `CancelRequest`, `pg_catalog`, DDL/DML, and concurrent clients with `0` protocol errors | `1M`-row table, **`0` protocol errors**: Simple Query **`0.852 ms` p50** (`1,174.1 QPS`); Extended `$1` Query **`0.794 ms` p50** (`1,259.2 QPS`, `0.890 ms` p95); live `psql` verified | `1M`-row table, **`0` protocol errors**: Simple Query **`0.698 ms` p50** (`1,433.1 QPS`); Extended `$1` Query **`0.682 ms` p50** (`1,467.3 QPS`, `0.886 ms` p95); `psql` not installed on host (skipped cleanly) | **PASS** |
| **G8-3: Inline C++23 UDAFs, Standalone ETL, & Perf Hunt #3** | `20M`-row C++23 UDAF compiles `< 30 ms` under FTLC and runs `> 50x` faster than DuckDB Python UDF with `0` `ftlc --diff-opt` UB diffs; SF1 wall-to-exec ratio `< 1.08x` on both platforms; `0` compiler warnings; `>= 430` passing tests | `20M`-row `wavg` UDAF: **`20.96 ms`** FTLC compile, **`4.58 ms`** exec / `4.90 ms` wall (**`275.4x`** vs. DuckDB Python UDF `1,349.6 ms`, **`2.28x`** vs. DuckDB native SQL `11.17 ms`, `diff=9.66e-13`, `diff-opt` PASS); SF1 wall-to-exec **`1.017x`** (`109.46 ms` / `107.63 ms`, `21/22` wins); SF10 **`1.003x`**; **`436/436`** PASS (`0` warnings) | `20M`-row `wavg` UDAF: **`29.62 ms`** FTLC compile, **`9.87 ms`** exec / `10.59 ms` wall (**`224.3x`** vs. DuckDB Python UDF `2,374.5 ms`, **`2.00x`** vs. DuckDB native SQL `21.19 ms`, `diff=1.14e-12`, `diff-opt` PASS); SF1 wall-to-exec **`1.034x`** (`209.93 ms` / `202.98 ms`, **`22/22` wins**); SF10 **`1.010x`** (**`22/22` wins**); **`435/435`** PASS (`1` skipped, `0` warnings) | **PASS** |

---

## Milestone 8 Architecture & Delivery (`v0.6.0` to `v0.7.0`)

1. **Remote `httpfs` / S3 / R2 / HF Streaming Range-Request Parquet & `CREATE SECRET` (`cpp/include/warpdb/http_io.hpp`, `cpp/src/{http_io,parquet_io,parser,runtime_catalog,runtime_exec,runtime_fastpath}.cpp`):**
   - Implemented pure-C++23 SHA-256, HMAC-SHA256, and AWS Signature Version 4 (`AWS4-HMAC-SHA256`) canonical request signing with zero OpenSSL or libcurl link dependencies.
   - Added SQL `CREATE [OR REPLACE] SECRET [name] (TYPE S3|R2|HTTP, KEY_ID ..., SECRET ..., REGION ..., ENDPOINT ..., URL_STYLE 'path'|'vhost', USE_SSL true|false)`, `DROP SECRET [IF EXISTS]`, `PRAGMA secrets` (redacting secret values), `SET http_verify_ssl = true|false`, `PRAGMA http_verify_ssl`, and `AWS_*`/`S3_*` environment variable credential fallback.
   - Dual transport: direct POSIX TCP sockets with HTTP/1.1 keep-alive `HEAD` + `Range: bytes=a-b` for `http://`; `dlopen("libcurl")` when available inside `libwarpdb` and `posix_spawnp("/usr/bin/curl")` inside standalone FTLC `build/warpdb` for `https://`, `s3://`, `r2://`, and `hf://`, backed by a thread-safe 64 MB LRU block cache.
   - Plugged `RemoteRangeReader` directly into `MappedParquet` footer parsing, row-group statistics pruning, and column-chunk reads, surfacing `http_requests` and `http_bytes_read` in `ExecStats`, Python `ExecutionStats`, and `EXPLAIN ANALYZE`.
2. **PostgreSQL Wire Protocol (`pgwire` v3) Server Mode (`cpp/include/warpdb/pgwire.hpp`, `cpp/src/{pgwire,cli_main}.cpp`):**
   - Implemented a zero-dependency multi-client TCP server launched via `./build/warpdb serve [db_dir] --host 127.0.0.1 --port 5432 [--backend ftlc|clang|gcc] [--threads N]`.
   - Supports StartupMessage, SSLRequest (`N` response), Simple Query (multi-statement semicolon splitting), Extended Query (`Parse`/`Bind`/`Describe`/`Execute`/`Sync`/`Close`/`Flush`) with text and binary result encoding and `$1..$N` parameter binding into persistent `--serve` workers at `0 ms` recompile, `CancelRequest` wired to `Session::cancel()`, and `pg_catalog` introspection (`version()`, `current_database()`, `current_schema()`, `pg_tables`, `information_schema.tables`, `pg_type`, `SHOW`).
   - Hardened `Session::compile_cpp()` with atomic temp-file writes and `rename()` (`tmp_src`, `tmp_facts`, `tmp_bin`) so concurrent `pgwire` clients compiling identical queries against a shared cache directory never race or truncate source/binary artifacts.
   - Added multi-statement `;`-splitting (respecting quotes and `$$...$$` blocks) to `warpdb -c` so shell invocations can chain `CREATE SECRET`/`SET`/`CREATE AGGREGATE` with `SELECT`.
3. **Zero-FFI Inline C++23 UDAFs & Standalone ETL CLI (`cpp/include/warpdb/{ir,warpdb_c.h,codegen_internal.hpp}`, `cpp/src/{parser,planner,codegen_core,codegen_expr,codegen_agg,runtime_catalog,runtime_exec,capi}.cpp`, `src/warpdb/{native,runtime}.py`):**
   - Added `CREATE [OR REPLACE] AGGREGATE name(args) RETURNS ret_type LANGUAGE CPP AS $$ ... $$`, `DROP AGGREGATE [IF EXISTS]`, C ABI `warpdb_register_udaf()`, and Python `con.register_cpp_udaf()`.
   - Embeds `State` directly inside generated `AggState` across global aggregation, `FlatGroupMap`, dense-array `GROUP BY`, sorted streaming `GROUP BY`, and 2-pass 64-partition Radix `GROUP BY`, including `FILTER (WHERE ...)`, `HAVING`, SQL NULL handling (all-NULL groups yield `NULL`), and scalar subqueries.
   - Extended standalone compiled binaries (`warpdb compile`) with `--format csv|ndjson|table`, `--no-header`, and `--stdin` CSV streaming pipe mode (supporting quoted fields, auto header detection, `NULL` cells, `GERMAN_STRING`, `DICT_STRING`, `FOR_*`, and `SCALED_*` schemas) without requiring the original `.warpdb` directory on disk.
   - Fixed a latent `ORDER BY ... LIMIT 0` out-of-bounds heap bug in `emit_post_sort_limit()`, guarded `<string>` and `--format table` behind `bake_paths_` so hot query binaries incur zero header bloat under `gcc` and `ftlc`, and added `stdin=subprocess.DEVNULL` in `verify_ftlc_diff_opt()` so `ftlc --diff-opt` never blocks on open pipes over SSH.
4. **Performance Hunt #3: Zero-Disk 16 MB Kernel SHM Output Slab, Reusable Join Buffers, & Top-K Pushdown (`cpp/include/warpdb/{runtime,runtime_internal}.hpp`, `cpp/src/{runtime_catalog,runtime_exec,codegen_core,codegen_join,codegen_agg,codegen_stage}.cpp`):**
   - Allocated a 16 MB unlinked kernel SHM result slab inherited by persistent `--serve` workers via `--out-shm-fd` / `--out-shm-bytes`. Workers write aligned headers and column arrays directly into SHM (`OK_SHM <bytes>`) with zero temp directories or files per query, falling back transparently to pre-created `_out_fb` files when a result exceeds 16 MB.
   - Reused unconstrained `JoinBuildTable`, `PerfectJoinTable`, and `LateProbeHashTable` buffers in place (`static` capacity reuse via `.clear()` and `.assign()`) across `--serve` executions, eliminating 256-vector `munmap()` TLB shootdowns after `write_output_rows()` (cutting SF1 `Q12` wall-to-exec gap from `2.38 ms` to `0.02 ms` on macOS and from `17.97 ms` to `0.06 ms` on ARM64 Linux, and flipping macOS SF1 `Q12` from a `0.85x` loss to a `1.20x` win).
   - Added parallel Top-K binary-heap pushdown (`ORDER BY ... LIMIT k`, `k <= 4096`) inside dense-array and 64-partition Radix `GROUP BY` merge workers, dynamic thread scaling for small join builds and dense/radix merges, and folded lazy `STR_LZ4` output decode time directly into `exec_ms` for exact wall-to-exec accounting.

---

## Part A: Ecosystem, `pgwire`, Inline UDAF, & SHM IPC Benchmarks

All numbers verbatim from [results/m8_ecosystem_macos.json](results/m8_ecosystem_macos.json) and [results/m8_ecosystem_linux_a64.json](results/m8_ecosystem_linux_a64.json) against `DuckDB 2.0.1` and `psycopg 3.3.11`.

### G8-1: Remote `httpfs` & Mock-S3 SigV4 Streaming Range Parquet (`524,288` Rows, `64` RGs, `23.18 MB` Snappy)

| Workload | Apple Silicon macOS (`18` cores) | ARM64 Linux (`20` cores) | Kill Gate |
| :--- | :--- | :--- | :--- |
| **Footer `COUNT(*)` (`http://`)** | **`0.227%`** (`52.6 KB`, `3` reqs, `0.0 ms` compile, `4.78 ms` wall) | **`0.227%`** (`52.6 KB`, `3` reqs, `0.0 ms` compile, `85.90 ms` wall) | `< 1%`, `0` compiles PASS |
| **Selective Range (`http://`, `grp = 7`)** | **`0.568%`** (`131.7 KB`, `5` reqs, LRU hit **`0.338 ms`** / `0` reqs) | **`0.568%`** (`131.7 KB`, `5` reqs, LRU hit **`0.533 ms`** / `0` reqs) | `< 15%`, `100%` parity PASS |
| **Selective Mock-S3 SigV4 (`s3://`, `grp = 7`)** | **`0.568%`** (`131.7 KB`, `5/5` SigV4 verified, `7.74 ms` wall) | **`0.568%`** (`131.7 KB`, `5/5` SigV4 verified, `129.10 ms` wall) | `< 15%`, SigV4 PASS |
| **Standalone FTLC CLI (`s3://` SigV4)** | **`0.227%`** (`4/4` SigV4 verified, exact parity) | **`0.227%`** (`4/4` SigV4 verified, exact parity) | `< 15%`, exact parity PASS |

### G8-2: Live `warpdb serve` PostgreSQL Wire Protocol (`1,000,000`-Row Table, `psycopg 3.3.11`)

| Metric | Apple Silicon macOS (`18` cores) | ARM64 Linux (`20` cores) | Status |
| :--- | ---: | ---: | :--- |
| **Simple Query (`50` iterations)** | **`0.852 ms` p50** (`1.130 ms` p95, **`1,174.1 QPS`**) | **`0.698 ms` p50** (`0.894 ms` p95, **`1,433.1 QPS`**) | `0` protocol errors |
| **Extended Parameterized `$1` (`100` iterations)** | **`0.794 ms` p50** (`0.890 ms` p95, **`1,259.2 QPS`**) | **`0.682 ms` p50** (`0.886 ms` p95, **`1,467.3 QPS`**) | `0` protocol errors |
| **Live `psql` CLI Client** | **PASS** | Skipped (`psql` not installed) | Verified |

### G8-3: `20,000,000`-Row Inline C++23 UDAF (`wavg(x, w)`, `64` Groups) & Perf Hunt #3 SHM / Top-K

| Benchmark / Metric | Apple Silicon macOS (`18` cores) | ARM64 Linux (`20` cores) | Kill Gate |
| :--- | ---: | ---: | :--- |
| **UDAF FTLC Cold Compile Time** | **`20.96 ms`** | **`29.62 ms`** | `< 30 ms` PASS |
| **UDAF Warm Exec / Wall (`20M` rows)** | **`4.58 ms`** / `4.90 ms` (`4.36B rows/s`) | **`9.87 ms`** / `10.59 ms` (`2.03B rows/s`) | `diff <= 1.14e-12` PASS |
| **DuckDB Python Scalar UDF (`20M` rows)** | `1,349.59 ms` (**`275.4x`** WarpDB speedup) | `2,374.54 ms` (**`224.3x`** WarpDB speedup) | `> 50x` PASS |
| **DuckDB Native SQL `SUM(x*w)/SUM(w)`** | `11.17 ms` (**`2.28x`** WarpDB speedup) | `21.19 ms` (**`2.00x`** WarpDB speedup) | Faster than native SQL |
| **`ftlc --diff-opt` Zero-UB Verification** | **PASS** | **PASS** | `0` UB diffs PASS |
| **Zero-Disk SHM IPC (`1M` rows, `0` fallback files)** | **`0.724 ms`** wall / `0.579 ms` exec (`0.145 ms` IPC, **`6.99x`** vs. one-shot `5.063 ms`) | **`0.875 ms`** wall / `0.644 ms` exec (`0.231 ms` IPC, **`2.41x`** vs. one-shot `2.108 ms`) | Zero disk I/O PASS |
| **100K-Group Radix Top-K (`ORDER BY ... LIMIT 20`)** | **`3.57 ms`** wall (`2.38 ms` exec) vs. DuckDB `5.98 ms` (**`1.67x`**) | **`9.78 ms`** wall (`6.32 ms` exec) vs. DuckDB `19.85 ms` (**`2.03x`**) | Exact parity PASS |

---

## Part B: Official 22-Query TPC-H Regression & Wall-to-Exec Check (SF1 & SF10)

All numbers verbatim from [results/m8_tpch_macos.json](results/m8_tpch_macos.json) and [results/m8_tpch_linux_a64.json](results/m8_tpch_linux_a64.json) (`ftlc 0.4.24` vs. warm in-memory `DuckDB 2.0.1`). Every query on both scales executes as a single fused binary (`num_compiles = 1`, `temp_dirs_used = 0`) with `<= 2.2e-16` max relative diff.

*Measurement note:* On the ARM64 Linux host, a separate GPU LLM evaluation process shared the unified LPDDR5X memory bus during the TPC-H run, inflating both DuckDB and WarpDB absolute wall times proportionally by roughly `1.9x`; on macOS, system background `mediaanalysisd` consumed ~`115%` CPU (1 of 18 cores) during SF10. Relative speedups, win counts, and wall-to-exec ratios are reported verbatim without adjustment.

| Scale | Platform | DuckDB 2.0.1 Total | v0.7.0 FTLC Warm | v0.7.0 FTLC Wall | Wall/Exec Ratio (M7 -> M8) | FTLC Geomean | FTLC Wins | Median Compile | Fallback Warm Total & Geomean |
| :--- | :--- | ---: | ---: | ---: | :---: | ---: | ---: | ---: | :--- |
| **SF1** | ARM64 Linux (`20` cores) | `586.04 ms` | **`202.98 ms`** | **`209.93 ms`** | `1.244x` -> **`1.034x`** | **`3.856x`** | **`22 / 22`** | `35.94 ms` | `GCC`: `260.63 ms` (`3.144x`, `22/22`) |
| **SF1** | Apple Silicon macOS (`18` cores) | `193.86 ms` | **`107.63 ms`** | **`109.46 ms`** | `1.184x` -> **`1.017x`** | **`2.390x`** | **`21 / 22`** | `24.95 ms` | `Clang`: **`83.02 ms`** (**`3.316x`**, `21/22`) |
| **SF10** | ARM64 Linux (`20` cores) | `2,727.66 ms` | **`1,240.08 ms`** | **`1,252.53 ms`** | `1.100x` -> **`1.010x`** | **`2.592x`** | **`22 / 22`** | `47.05 ms` | `GCC`: `1,301.17 ms` (`2.596x`, `21/22`) |
| **SF10** | Apple Silicon macOS (`18` cores) | `1,165.70 ms` | **`770.71 ms`** | **`773.26 ms`** | `1.049x` -> **`1.003x`** | **`1.667x`** | **`19 / 22`** | `29.38 ms` | `Clang`: **`516.65 ms`** (**`2.456x`**, `21/22`) |

Standalone CLI (`build/warpdb`, compiled with `ftlc 0.4.24 -std=c++23 -O3 -Wall -Wextra -Werror`, `0` warnings, zero `-lcurl`/`-lssl`/`-lcrypto` link flags): `428.3 ms` build (`2,760.9 KB`, `4.10 ms` startup) on macOS; `824.5 ms` build (`2,598.1 KB`, `0.48 ms` startup) on ARM64 Linux.

Total IPC overhead across all 22 TPC-H SF1 queries on macOS fell by `10.1x` (`18.41 ms` in Milestone 7 to `1.83 ms` in Milestone 8, cutting SF1 total wall time from `118.71 ms` to `109.46 ms` and flipping `Q12` to a `1.20x` win). At SF10 on macOS, total IPC overhead across all 22 queries dropped by `10.9x` (`27.76 ms` to `2.55 ms`, `1.0033x` ratio). On ARM64 Linux, wall-to-exec dropped from `1.244x` to `1.034x` at SF1 and `1.100x` to `1.010x` at SF10, with `22/22` clean sweeps on both scales.

---

## Remaining Work (Tracked for Milestone 9 / `v0.8.0` to `v1.0.0`)

1. **Nested Types (`LIST`, `STRUCT`, `MAP`), `UNNEST`, & Schema Evolution:** Arrow-compatible nested column storage, Parquet nested group decoding, and `LIST`/`STRUCT`/`MAP` SQL functions.
2. **Packaging, Python DB-API 2.0 / ADBC, & Public Release Prep:** PEP 249 DB-API cursor layer, ADBC driver wrapper, multi-table transactional `BEGIN`/`COMMIT`/`ROLLBACK`, and wheel/binary distribution packaging.
