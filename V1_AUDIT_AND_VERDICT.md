# WarpDB v1.0.0 Release Audit and Verdict

**Version:** `1.0.0` | **License:** `MITNC-1.0` (SPDX `LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)

## Verdict: PASS (Ready for Private `v1.0.0` Release Lock)

All five Milestone 9 and `v1.0.0` release-readiness gates passed across both Apple Silicon macOS (`18` cores, `ftlc 0.4.24` + `clang++`) and ARM64 Linux (`20` cores, `ftlc 0.4.24` + `g++`) at `$0.00` cloud spend, with `0` compiler warnings, `0` sanitizer findings (`ASan + UBSan + LSan` on ARM64 Linux; `UBSan` on macOS), `0` differential fuzzer failures across `1,050` seeded queries, `200 / 200` `sqllogictest` parity against `DuckDB 2.0.1`, `20 / 20` `ftlc --diff-opt` O0-vs-O3 checks, verified self-contained platform wheels on both OS/architectures, and uncontended `v1.0.0` TPC-H and ecosystem benchmarks locked in [results/v1_tpch_macos.json](results/v1_tpch_macos.json), [results/v1_tpch_linux_a64.json](results/v1_tpch_linux_a64.json), [results/v1_ecosystem_macos.json](results/v1_ecosystem_macos.json), [results/v1_ecosystem_linux_a64.json](results/v1_ecosystem_linux_a64.json), [results/v1_audit_macos.json](results/v1_audit_macos.json), and [results/v1_audit_linux_a64.json](results/v1_audit_linux_a64.json).

---

## 1. Security Audit and Bugs Found / Fixed Before `v1.0.0`

| # | Area | Finding | Fix Applied | Verification |
|---|---|---|---|---|
| 1 | `pgwire.cpp` | Unbounded `std::strlen` on untrusted network frame buffers in `StartupMessage`, `Parse`, `Bind`, `Describe`, `Execute`, and `Close` allowed heap over-reads on frames lacking a NUL terminator. | Added bounded `read_cstr_bounded()` using `std::memchr` across every client frame parser. | Hostile raw TCP frame test + Linux `ASan` + macOS `UBSan` (`0` findings). |
| 2 | `pgwire.cpp` | `Bind` and `Parse` read parameter format counts (`n_pf`), parameter counts (`n_pv`), value lengths (`vlen`), OID counts (`n_oids`), and result format counts (`n_rf`) without verifying remaining buffer length before indexing. | Added strict remaining-byte validation (`count * stride <= body_len - pos` and `vlen >= -1 && vlen <= body_len - pos`) returning SQLSTATE `08P01` on malformed packets. | 11 hostile `pgwire` TCP frames under both regular and `ASan`/`UBSan` servers (`0` crashes, `0` OOB reads). |
| 3 | `pgwire.cpp` | `BackendKeyData` cancel secret used deterministic hash `(conn_pid * 2654435761U) ^ 0x5A17BEEFU`, allowing predictable cancellation spoofing; frame limit was `64 MB`. | Replaced with OS CSPRNG (`arc4random()` on macOS, `/dev/urandom` on Linux) and tightened max client frame length to `16 MB`. | Verified unpredictable keys across connections and clean disconnect on `32 MB` frame. |
| 4 | `pgwire.cpp`, `runtime_catalog.cpp`, `cli_main.cpp` | Network `pgwire` clients could invoke `CREATE FUNCTION / AGGREGATE ... LANGUAGE CPP` (arbitrary C++ compilation on the server host) without explicit operator opt-in. | Disabled inline C++ UDF/UDAF compilation by default in `warpdb serve` (`allow_cpp_udf = false`, returning SQLSTATE `42501` `insufficient_privilege`); added explicit `--allow-cpp-udf` opt-in flag. | Verified `psycopg.errors.InsufficientPrivilege` by default and full C++ UDF/UDAF execution with `--allow-cpp-udf`. |
| 5 | `pgwire.cpp` | `BEGIN`, `COMMIT`, and `ROLLBACK` were stubbed in `try_handle_pg_builtin()`, and DML `CommandComplete` tags reported status-table row count (`1`) instead of actual affected rows. | Removed stubs, wired `pgwire` directly to `Session`'s transactional engine with `ReadyForQuery` reflecting `sess->in_transaction()`, and extracted exact row counts for `INSERT`/`UPDATE`/`DELETE` tags. | Verified multi-table `psycopg` `autocommit=False` rollback/commit and exact `cur.rowcount`. |
| 6 | `http_io.cpp`, `runtime_exec.cpp` | URLs, redirects, `CREATE SECRET` options, and `http_ca_bundle` were not checked for CR/LF/NUL control characters; `posix_spawnp(curl)` lacked explicit timeouts and `--` option terminator; error messages could include query parameters. | Added `reject_http_ctl()` across URLs, headers, redirects, secrets, and `http_ca_bundle`; added `--connect-timeout 15 --max-time 60 --` to `curl` and `CURLOPT_CONNECTTIMEOUT`/`CURLOPT_TIMEOUT` to `libcurl`; redacted query/userinfo in error text. | Verified CR/LF rejection across URLs, secrets, and `SET http_ca_bundle`, plus zero secret leakage in `PRAGMA secrets` and errors. |
| 7 | `codegen_expr.cpp` | Caught by `sqllogictest` case 105 (`SELECT CAST(c AS BIGINT)`): `FLOAT32`/`FLOAT64` to `INT32`/`INT64` emitted truncating `static_cast` instead of SQL-standard rounding. | Emitted `std::llrint(static_cast<double>(...))` (IEEE-754 round-half-to-even, matching `DuckDB` and `PostgreSQL`). | `200 / 200` `sqllogictest` parity against `DuckDB 2.0.1`. |
| 8 | `cli_main.cpp` | Three unreachable duplicate `if (mode == "serve")` blocks existed inside the REPL loop. | Removed dead blocks cleanly. | Clean `0`-warning rebuild across `ftlc`, `clang++`, and `g++`. |

---

## 2. Multi-Table Transactions, Python Ergonomics, and Compiler Fallback

- **Real Multi-Statement and Multi-Table Transactions (`v4_storage.cpp`, `runtime_catalog.cpp`, `runtime_exec.cpp`):** Implemented native `BEGIN [TRANSACTION]` / `START TRANSACTION`, `COMMIT`, and `ROLLBACK` across embedded Python, CLI, and `pgwire`. On first mutation to any table inside a transaction, `v4_capture_snapshot()` snapshots `manifest.json` and `wal.bin` under shared `flock`. On `ROLLBACK`, `v4_restore_snapshot()` atomically restores both files under exclusive `flock`, deletes newly created tables, restores stashed `DROP TABLE` directories, undoes `ALTER TABLE ... RENAME TO` in LIFO order, restores `_views.json`, and invalidates SHM caches and workers. `VACUUM` inside a transaction raises an explicit error (`SQLSTATE 25001`), and uncommitted transactions automatically roll back on `Session` destruction or client disconnect.
- **PEP 249 DB-API 2.0 (`src/warpdb/dbapi.py`):** Full `apilevel = "2.0"`, `threadsafety = 1`, `paramstyle = "qmark"` (with quote-aware rewriting of `?` and `%s` alongside `$1`), standard PEP 249 exception hierarchy (`IntegrityError`, `ProgrammingError`, `DataError`, `OperationalError`, `InterfaceError`), `Cursor` (`execute`, `executemany`, `fetchone`, `fetchmany`, `fetchall`, `description`, `rowcount`, `arraysize`, iterator/context manager), and `con.cursor()` / `con.execute()` / `con.begin()` / `con.commit()` / `con.rollback()`.
- **Composable Lazy `WarpRelation` (`src/warpdb/relation.py`):** Lazy query builder supporting `con.table()`, `con.from_parquet()`, `con.from_csv()`, `con.from_json()`, `con.from_arrow()`, `.filter()`, `.project()`, `.aggregate()`, `.order()`, `.limit()`, `.distinct()`, `.join()`, `.union()`, `.sql_query()`, `.explain()`, `.count()`, `.to_parquet()`, `.to_csv()`, `.create()`, and materializers (`.arrow()`, `.pl()`, `.df()`, `.fetchall()`, `.fetchone()`).
- **Automatic No-`ftlc` Fallback (`Makefile`, `scripts/build_native.py`, `src/warpdb/compiler.py`, `cpp/src/runtime_catalog.cpp`):** `make all` auto-detects `~/.ftlc/bin/ftlc` or `PATH` `ftlc`, and falls back to `clang++` (macOS) or `g++` (Linux) with `-std=c++23 -O3 -pthread` when `ftlc` is absent. Verified end-to-end with `FTLC=/nonexistent` and `WARPDB_FTLC_BIN=/nonexistent` on both macOS (`clang++`) and ARM64 Linux (`g++`).

---

## 3. Adversarial Verification Summary

| Verification Gate | Apple Silicon macOS (`arm64`) | ARM64 Linux (`aarch64`) | Status |
|---|---|---|---|
| Clean `make clean && make all` (`ftlc 0.4.24` + `clang++`/`g++`) | `0` warnings, `421.6 ms` CLI build | `0` warnings, `462.6 ms` CLI build | PASS |
| No-`ftlc` fallback (`make all FTLC=/nonexistent`) | `clang++` `0` warnings, runtime PASS | `g++` `0` warnings, runtime PASS | PASS |
| Full `pytest` suite (M1 through M9) | **`654 / 654` PASS** (`0` fail, `0` skip) | **`653 / 653` applicable PASS** (`1` skip: no `psql`) | PASS |
| Curated `sqllogictest` vs. `DuckDB 2.0.1` | **`200 / 200` PASS** | **`200 / 200` PASS** | PASS |
| Seeded Differential SQL Fuzzer (`seed=20260101`) vs. `DuckDB 2.0.1` | **`1,050 / 1,050` PASS** | **`1,050 / 1,050` PASS** | PASS |
| `ftlc --diff-opt` O0-vs-O3 UB audit on generated kernels | **`20 / 20` PASS** (`0` diffs) | **`20 / 20` PASS** (`0` diffs) | PASS |
| C++23 Sanitizer Audit (`run_sanitizer_audit.py`) | `UBSan` (CLI + `libwarpdb`): **`0` findings** | `ASan + UBSan + LSan`: **`0` findings** | PASS |
| Self-contained Platform Wheel (`scripts/build_wheel.py --verify`) | `warpdb-1.0.0-py3-none-macosx_26_0_arm64.whl` (`2.22 MB`, verified) | `warpdb-1.0.0-py3-none-linux_aarch64.whl` (`2.21 MB`, verified) | PASS |

Note on sanitizer scope: on macOS, the local sandboxed shell hangs during `libclang_rt.asan` process initialization, so full `ASan + UBSan + LSan` (`detect_leaks=1:strict_string_checks=1`) ran on ARM64 Linux while strict `UBSan` (`-fno-sanitize-recover=all`) ran on both CLI and `libwarpdb.dylib` on macOS.

---

## 4. Clean Idle `v1.0.0` Benchmark Lock

Measured against warm in-memory `DuckDB 2.0.1` and `psycopg 3.3.11` with zero background training contention (ARM64 Linux `load average: 1.22`; Apple Silicon macOS `18` cores). All 22 TPC-H queries run single-binary fused (`num_compiles = 1`, `temp_dirs_used = 0`, `<= 2.2e-16` max relative diff).

### Official 22-Query TPC-H Shootout (`v1.0.0`, `ftlc 0.4.24`)

| Platform & Scale | `DuckDB 2.0.1` Total | `WarpDB (FTLC)` Warm / Wall | Wall / Exec Ratio | `WarpDB (FTLC)` Geomean (Wins) | Median FTLC Compile | `WarpDB (Clang/GCC)` Warm (Geomean / Wins) |
|---|---|---|---|---|---|---|
| ARM64 Linux SF1 (`20` cores) | `324.17 ms` | **`128.50 ms` / `131.98 ms`** | **`1.027x`** | **`3.391x`** (`21/22`) | `25.71 ms` | `156.68 ms` (`2.831x`, `21/22` GCC) |
| ARM64 Linux SF10 (`60M` rows) | `1,372.60 ms` | **`615.10 ms` / `619.39 ms`** | **`1.007x`** | **`2.486x`** (**`22/22`**) | `29.39 ms` | `637.78 ms` (`2.581x`, `21/22` GCC) |
| Apple Silicon macOS SF1 (`18` cores) | `180.83 ms` | **`98.97 ms` / `100.58 ms`** | **`1.016x`** | **`2.415x`** (`19/22`) | `23.06 ms` | **`76.60 ms`** (**`3.279x`**, `20/22` Clang) |
| Apple Silicon macOS SF10 (`60M` rows) | `900.06 ms` | **`538.34 ms` / `540.82 ms`** | **`1.005x`** | **`1.827x`** (`18/22`) | `22.57 ms` | **`438.93 ms`** (**`2.271x`**, **`22/22`** Clang) |

### Ecosystem Shootout (`v1.0.0`, `ftlc 0.4.24`)

| Benchmark | Apple Silicon macOS (`18` cores) | ARM64 Linux (`20` cores) |
|---|---|---|
| Remote `23.18 MB` Parquet footer `COUNT(*)` (`0` compiles) | `0.227%` bytes (`4.36 ms`) | `0.227%` bytes (`85.17 ms`) |
| Remote `s3://` SigV4 selective Range Parquet (`WHERE grp = 7`) | `0.568%` bytes (`5/5` SigV4, `0.27 ms` LRU hit) | `0.568%` bytes (`5/5` SigV4, `0.26 ms` LRU hit) |
| Live `warpdb serve` (`pgwire` v3, `1M` rows, Extended `$1`, `0` errors) | **`0.705 ms` p50** (`1,418.5 QPS`, `psql` PASS) | **`0.738 ms` p50** (`1,355.1 QPS`) |
| `20M`-row inline C++23 UDAF `wavg(x, w)` (`64` groups) | **`4.86 ms` exec** (`4.12B rows/s`, `21.41 ms` compile, **`280.4x`** vs. DuckDB Python UDF, **`3.77x`** vs. DuckDB SQL) | **`5.01 ms` exec** (`3.99B rows/s`, `16.21 ms` compile, **`464.6x`** vs. DuckDB Python UDF, **`2.34x`** vs. DuckDB SQL) |
| 16 MB Kernel SHM output slab IPC overhead (`0` fallback files) | **`0.139 ms`** (`7.28x` vs. one-shot disk) | **`0.214 ms`** (`2.75x` vs. one-shot disk) |
| `100K`-group Radix Top-K (`ORDER BY ... LIMIT 10`) | **`3.06 ms` wall** (`2.03x` vs. DuckDB `6.21 ms`) | **`4.15 ms` wall** (`2.60x` vs. DuckDB `10.80 ms`) |

---

## 5. Honest Scope and Remaining Non-v1.0 Boundaries

WarpDB `v1.0.0` is an analytical single-node compiled SQL engine, not a distributed OLTP database:
- **Transactions:** Multi-table `BEGIN`/`COMMIT`/`ROLLBACK` provides crash-safe atomic single-writer rollback over `.warpdb` v4 tables; it does not provide Serializable Snapshot Isolation (SSI) across concurrent multi-writer transactions or `SAVEPOINT` sub-transactions.
- **SQL Types:** Core scalar, temporal (`DATE`, `TIME`, `TIMESTAMP`, `TIMESTAMPTZ`), fixed-point (`DECIMAL64`/`DECIMAL128`), and UTF-8 string types are native; nested `LIST`/`STRUCT`/`MAP` column types and recursive CTEs (`WITH RECURSIVE`) are planned for `v1.1+`.
- **Network Security:** `warpdb serve` binds to `127.0.0.1` by default, rejects inline C++ UDF/UDAF compilation unless `--allow-cpp-udf` is passed, and runs cleartext `pgwire` v3 (for non-loopback deployment, place behind SSH tunnel, WireGuard, or a TLS reverse proxy).
- **Platform Support:** Verified end-to-end on Apple Silicon macOS (`arm64`) and ARM64 Linux (`aarch64`); `x86_64` Linux is covered by the multi-arch GitHub Actions CI matrix ([.github/workflows/ci.yml](.github/workflows/ci.yml)). Native Windows is out of scope for `v1.0.0`.
