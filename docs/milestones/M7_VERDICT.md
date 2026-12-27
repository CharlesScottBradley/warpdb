# WarpDB Milestone 7 Verdict (`v0.6.0`)

**Date:** 2026-12-26 | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley

**Overall Kill-Gate Verdict:** **PASS ACROSS ALL THREE GATES (`G7-1`, `G7-2`, `G7-3`; `396/396` Tests PASS on Both Platforms, `22/22` Clean Sweep on ARM64 Linux SF10, `ftlc 0.4.24`, `$0.00` Cloud Spend)**

Milestone 7 (`v0.6.0`) turns WarpDB from a read-heavy analytical engine into a stateful, crash-safe, memory-bounded database across Apple Silicon macOS (`18` cores) and ARM64 Linux (`20` cores). It delivers the `.warpdb` v4 multi-segment storage engine with atomic epoch manifests, CRC32-checksummed write-ahead logs, 1-bit inline deletion tombstones, full SQL DDL/DML (`CREATE TABLE`, `INSERT`, `UPDATE`, `DELETE`, `ALTER TABLE`, `TRUNCATE`, `VACUUM [ORDER BY]`, `CHECKPOINT`), out-of-core spilling for aggregation, hash joins, and external sorting under `SET memory_limit`, cooperative kernel-SHM query cancellation (`con.cancel()`, `warpdb_cancel`, CLI `SIGINT`), and Performance Hunt #2.

---

## Kill-Gate Scorecard

| Gate | Requirement | Apple Silicon macOS (`18` cores, `ftlc 0.4.24`) | ARM64 Linux (`20` cores, `ftlc 0.4.24`) | Status |
| :--- | :--- | :--- | :--- | :--- |
| **G7-1: Stateful `.warpdb` v4, DML, WAL, & Crash Recovery** | `100%` DuckDB parity on `CREATE TABLE`, `INSERT`, `UPDATE`, `DELETE`, `ALTER TABLE`, `TRUNCATE`, `VACUUM ORDER BY`; simulated crash before manifest rename and corrupt WAL tail recover prior committed epoch cleanly; concurrent MVCC snapshot consistency | `100%` parity; WAL commit `0.793 ms`, bulk `1M` `INSERT` `204.52 ms`, `DELETE` `5%` `161.26 ms`, `UPDATE` `5%` `166.06 ms`, `VACUUM ORDER BY` `155.26 ms` (`1` segment, `0` tombstones, `is_sorted=true`); crash-before-rename and corrupt WAL tail recovery PASS | `100%` parity; WAL commit `5.301 ms`, bulk `1M` `INSERT` `149.30 ms`, `DELETE` `5%` `126.02 ms`, `UPDATE` `5%` `142.12 ms`, `VACUUM ORDER BY` `270.95 ms` (`1` segment, `0` tombstones, `is_sorted=true`); crash-before-rename and corrupt WAL tail recovery PASS | **PASS** |
| **G7-2: Out-of-Core Spilling (`SET memory_limit`)** | Bounded-memory execution across 64-partition Radix Agg, 64-partition Grace Hash Join (`INNER` & `LEFT`), and External K-Way Merge Sort with `0` OOMs, `0` leaked `.spill` files, exact DuckDB parity, and `< 2%` unconstrained regression | `2M` Radix Agg (`4MB`, `56.59 MB` / `64` files), `1.5M x 60K` Grace `INNER`/`LEFT` Join (`4MB`, `23.80 MB` / `128` files), `1.5M` External Sort (`8MB`, `22.89 MB` / `13` files); `0` leaked files, `100%` DuckDB parity, `0` spill code emitted when unconstrained | `2M` Radix Agg (`4MB`, `56.02 MB` / `64` files), `1.5M x 60K` Grace `INNER`/`LEFT` Join (`4MB`, `23.80 MB` / `128` files), `1.5M` External Sort (`8MB`, `22.89 MB` / `13` files); `0` leaked files, `100%` DuckDB parity, `0` spill code emitted when unconstrained | **PASS** |
| **G7-3: Cooperative Cancellation, Perf Hunt #2, & Suite Gate** | Cancel heavy scan in `< 50 ms` while keeping persistent `--serve` workers healthy; `0` warnings across `ftlc`/`clang++`/`g++`; `0` `ftlc --diff-opt` UB diffs; zero TPC-H regression vs. M6 | Median cancel **`2.17 ms`** (max `2.62 ms`), worker healthy; **`396/396`** tests PASS (`0` warnings, `0` UB diffs, CLI build `330.4 ms`); TPC-H SF1 **`2.359x`** (`20/22` wins, `100.30 ms`), SF10 **`1.822x`** (`20/22` wins, `564.92 ms` warm; Clang **`2.366x`**, `21/22`, `435.61 ms`) | Median cancel **`2.41 ms`** (max `3.12 ms`), worker healthy; **`396/396`** tests PASS (`0` warnings, `0` UB diffs, CLI build `414.9 ms`); TPC-H SF1 **`3.505x`** (`21/22` wins, `130.06 ms`), SF10 **`2.537x`** (**`22/22` clean sweep**, `635.93 ms` warm vs. DuckDB `1,391.75 ms`, beating GCC `675.35 ms`; `Q15` `26.44 ms` -> **`12.94 ms`**) | **PASS** |

---

## Milestone 7 Architecture & Delivery (`v0.5.0` to `v0.6.0`)

1. **Stateful Multi-Segment `.warpdb` v4 Engine, Atomic Manifest, & CRC32 WAL (`cpp/include/warpdb/{storage,v4_storage}.hpp`, `cpp/src/{v4_storage,storage}.cpp`):**
   - Stores mutable tables as append-only immutable `.warpdb` v3 segments (`seg_XXXXXX/`), a CRC32-checksummed binary write-ahead log (`wal.bin`) for micro-batch `INSERT VALUES`, per-segment 1-bit deletion tombstones (`tombstone.bin`), and an atomic epoch-versioned `manifest.json` updated strictly via `fsync(file) -> rename() -> fsync(dir)`.
   - Coordinates multi-connection MVCC readers and serialized writers via POSIX `flock` on `.lock`; active readers see consistent epoch snapshots and automatically refresh when a writer advances the epoch.
   - Emits an inline 1-bit tombstone skip (`if ((s0_tomb[i >> 6] >> (i & 63)) & 1ULL) continue;`) inside generated scan loops only when `tombstone_file` is non-empty, adding zero instructions to immutable `.warpdb` v1/v2/v3 tables and read-only TPC-H scans.
   - Zero-compile `COUNT(*)` reads exact `live_rows()` (`num_rows - deleted_count`) directly from metadata.
2. **Full SQL DDL/DML, `VACUUM`, `CHECKPOINT`, `SET`, & `PRAGMA` (`cpp/src/{parser,runtime_catalog,runtime_exec}.cpp`):**
   - Supports `CREATE TABLE [IF NOT EXISTS]` with `NOT NULL` and `DEFAULT` constraints, `INSERT INTO ... VALUES` (with optional column lists), `INSERT INTO ... SELECT`, `UPDATE ... SET ... [WHERE ...]`, `DELETE FROM ... [WHERE ...]`, `ALTER TABLE` (`ADD COLUMN`, `DROP COLUMN`, `RENAME COLUMN`, `RENAME TO`), `TRUNCATE TABLE`, `CHECKPOINT`, and `VACUUM [table] [ORDER BY col]`.
   - `VACUUM ORDER BY` merges WAL + segments, filters tombstoned rows, sorts by the target key, re-encodes into a single compressed `.warpdb` v3 segment with `is_sorted = true` restored, and garbage-collects superseded segments.
   - Supports `SET memory_limit = '...'`, `SET temp_directory = '...'`, `SET threads = N`, and `PRAGMA` (`memory_limit`, `temp_directory`, `threads`, `version`, `table_info('t')`, `show_tables`).
3. **Out-of-Core Spilling Under `SET memory_limit` (`cpp/src/{codegen_core,codegen_join,codegen_agg,runtime_exec}.cpp`):**
   - Guarded behind `memory_limit_bytes > 0` so unconstrained queries emit zero spill code and incur zero overhead.
   - **64-Partition Radix Aggregation Spill (`codegen_agg.cpp`):** Flushes partitioned `RadixItem` chunks to `.spill` files whenever in-flight partition memory exceeds budget, then aggregates one partition at a time and unlinks spill files on exit.
   - **64-Partition Grace Hash Join Spill (`codegen_join.cpp`):** Partitions both build and probe inputs into 64 hash buckets on disk for `INNER` and `LEFT` joins, then joins partition by partition in bounded RAM.
   - **External K-Way Merge Sort Spill (`codegen_core.cpp`):** Sorts bounded in-memory runs into temporary run files and merges them with a min-heap (honoring `LIMIT`/`OFFSET` early termination).
   - Surfaces `spilled_bytes` and `spill_files` across `ExecStats`, `libwarpdb` C ABI, Python `ExecutionStats`, and `EXPLAIN ANALYZE`.
4. **Cooperative Kernel-SHM Query Cancellation (`cpp/include/warpdb/warpdb_c.h`, `cpp/src/{capi,cli_main,codegen_core,codegen_agg,codegen_join,codegen_stage,runtime_catalog,runtime_exec}.cpp`, `src/warpdb/{native,runtime}.py`):**
   - Allocates a 64-byte immediately-unlinked kernel SHM cancel flag inherited via `--cancel-fd` by both persistent `--serve` workers and one-shot binaries.
   - `con.cancel()`, `warpdb_cancel()`, and interactive CLI `SIGINT` (installed via `sigaction` with `SA_RESTART`) atomically flip the SHM flag; hot loops check `WARP_CANCELLED()` per morsel/partition and abort cleanly (`CANCELLED` reply / exit code `130`) in `~2 ms` without tearing down persistent workers.
5. **Performance Hunt #2 (`cpp/src/{codegen_expr,codegen_agg}.cpp`):**
   - Added parallel first-touch allocation for per-thread dense-array group tables (`d_aggs[tid]` / `d_seen[tid]`) inside worker threads.
   - Added overflow-proven L2/L3-resident shared atomic `int64_t` dense-array accumulation (`sh_sum` + 1-bit `sh_seen` bitset with `__builtin_ctzll` parallel extraction) when zone-map bounds prove `max_abs * num_rows < 4.0e18` for scaled single-`SUM` dense aggregations (`>= 16,384` slots), shrinking `Q15` Stage 0's working set by `82x` (`66 MB -> 0.8 MB`) and cutting ARM64 Linux SF10 `Q15` from `26.44 ms` to `12.94 ms` (`2.04x` faster).

---

## Part A: Stateful DML, Crash Recovery, Out-of-Core Spill, & Cancellation Benchmarks

All numbers verbatim from [results/m7_stateful_spill_macos.json](results/m7_stateful_spill_macos.json) and [results/m7_stateful_spill_linux_a64.json](results/m7_stateful_spill_linux_a64.json) against `DuckDB 2.0.1`.

### G7-1: `.warpdb` v4 Stateful DML & Crash Recovery (`1M` Rows)

| Operation / Verification | Apple Silicon macOS (`18` cores) | ARM64 Linux (`20` cores) | Status |
| :--- | ---: | ---: | :--- |
| **WAL Micro-Batch `INSERT VALUES` (`100` commits x `10` rows)** | **`0.793 ms/commit`** (`79.30 ms` total) | **`5.301 ms/commit`** (`530.06 ms` total) | Exact parity |
| **Bulk `INSERT INTO ... SELECT` (`1,000,000` rows -> v3 segment)** | **`204.52 ms`** | **`149.30 ms`** | Exact parity |
| **`CHECKPOINT` (WAL flush -> segment)** | **`0.51 ms`** | **`0.23 ms`** | Exact parity |
| **`DELETE` (`5%` rows tombstoned)** | **`161.26 ms`** | **`126.02 ms`** | Exact parity |
| **`UPDATE` (`5%` rows via tombstone + delta)** | **`166.06 ms`** | **`142.12 ms`** | Exact parity |
| **`VACUUM ORDER BY id` (`1M` rows compacted)** | **`155.26 ms`** (`1` seg, `0` tomb, `is_sorted=true`) | **`270.95 ms`** (`1` seg, `0` tomb, `is_sorted=true`) | Exact parity |
| **Simulated Crash Before Manifest Rename** | **PASS** (exact prior epoch) | **PASS** (exact prior epoch) | Verified |
| **Corrupt / Truncated WAL Tail Replay** | **PASS** (CRC32 stops cleanly) | **PASS** (CRC32 stops cleanly) | Verified |

### G7-2: Out-of-Core Spilling Under `SET memory_limit`

| Operator & Dataset | Memory Limit | macOS Unconstrained / Spilling (`Spilled MB`, `Files`) | Linux Unconstrained / Spilling (`Spilled MB`, `Files`) | Leaked Files / Parity |
| :--- | :---: | :--- | :--- | :--- |
| **64-Partition Radix Agg (`2M` rows, `120K` groups)** | `4 MB` | `4.71 ms` / `98.56 ms` (`56.59 MB`, `64` files) | `7.09 ms` / `36.48 ms` (`56.02 MB`, `64` files) | `0` leaked, DuckDB PASS |
| **64-Partition Grace `INNER JOIN` (`1.5M x 60K`)** | `4 MB` | `0.59 ms` / `49.88 ms` (`23.80 MB`, `128` files) | `0.76 ms` / `32.05 ms` (`23.80 MB`, `128` files) | `0` leaked, DuckDB PASS |
| **64-Partition Grace `LEFT JOIN` (`1.5M x 60K`)** | `4 MB` | `0.59 ms` / `51.73 ms` (`23.80 MB`, `128` files) | `0.73 ms` / `33.57 ms` (`23.80 MB`, `128` files) | `0` leaked, DuckDB PASS |
| **External K-Way Merge Sort (`1.5M` rows, `LIMIT 5000`)** | `8 MB` | `88.13 ms` / `109.64 ms` (`22.89 MB`, `13` files) | `80.26 ms` / `104.30 ms` (`22.89 MB`, `13` files) | `0` leaked, DuckDB PASS |

### G7-3: Cooperative SHM Query Cancellation (`12M` Rows, `5` Trials)

| Metric | Apple Silicon macOS (`18` cores) | ARM64 Linux (`20` cores) | Kill Gate |
| :--- | ---: | ---: | :---: |
| **Median Cancel Latency (`con.cancel()`)** | **`2.17 ms`** | **`2.41 ms`** | `< 50 ms` PASS |
| **Max Cancel Latency (`5` trials)** | **`2.62 ms`** | **`3.12 ms`** | `< 50 ms` PASS |
| **Persistent `--serve` Worker Healthy After Cancel** | **PASS (`5/5`)** | **PASS (`5/5`)** | PASS |

---

## Part B: Official 22-Query TPC-H Regression & Performance Hunt #2 Check (SF1 & SF10)

All numbers verbatim from [results/m7_tpch_macos.json](results/m7_tpch_macos.json) and [results/m7_tpch_linux_a64.json](results/m7_tpch_linux_a64.json) (`ftlc 0.4.24` vs. warm in-memory `DuckDB 2.0.1`). All `22/22` queries on both scales execute as a single fused binary (`num_compiles = 1`, `temp_dirs_used = 0`) with `<= 2.2e-16` max relative diff.

| Scale | Platform | DuckDB 2.0.1 Total | v0.5.0 FTLC Warm | v0.6.0 FTLC Warm | v0.6.0 FTLC Wall | v0.5.0 -> v0.6.0 Geomean | FTLC Wins | Median Compile | Fallback Warm Total & Geomean |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **SF1** | ARM64 Linux (`20` cores) | `318.05 ms` | `138.71 ms` | **`130.06 ms`** | **`161.82 ms`** | `3.084x` -> **`3.505x`** | **`21 / 22`** | **`24.62 ms`** | `GCC`: `140.69 ms` (`2.904x`, `22/22`) |
| **SF1** | Apple Silicon macOS (`18` cores) | `183.86 ms` | `106.31 ms` | **`100.30 ms`** | **`118.71 ms`** | `2.145x` -> **`2.359x`** | **`20 / 22`** | **`22.66 ms`** | `Clang`: **`76.77 ms`** (**`3.239x`**, `21/22`) |
| **SF10** | ARM64 Linux (`20` cores) | `1,391.75 ms` | `650.65 ms` | **`635.93 ms`** | **`699.75 ms`** | `2.459x` -> **`2.537x`** | **`22 / 22`** | **`28.11 ms`** | `GCC`: `675.35 ms` (`2.488x`, `21/22`) |
| **SF10** | Apple Silicon macOS (`18` cores) | `947.99 ms` | `575.36 ms` | **`564.92 ms`** | **`592.68 ms`** | `1.700x` -> **`1.822x`** | **`20 / 22`** | **`22.48 ms`** | `Clang`: **`435.61 ms`** (**`2.366x`**, `21/22`) |

Standalone CLI (`build/warpdb`, compiled with `ftlc 0.4.24 -std=c++23 -O3 -Wall -Wextra -Werror`, `0` warnings): `330.4 ms` build (`2,502.4 KB`, `3.64 ms` startup) on macOS; `414.9 ms` build (`2,350.5 KB`, `0.27 ms` startup) on ARM64 Linux.

On ARM64 Linux SF10, the shared atomic `int64_t` dense-array path cut `Q15` from `26.44 ms` to `12.94 ms` (`2.04x` faster, `1.99x` vs. DuckDB `25.75 ms`), restoring a `22/22` clean sweep against DuckDB and extending FTLC's lead over GCC (`635.93 ms` vs. `675.35 ms`). On Apple Silicon macOS SF10, `Q15` remained a win (`14.92 ms` vs. DuckDB `17.62 ms`, `1.18x`) and total warm time dropped from `575.36 ms` to `564.92 ms` (`20/22` wins).

---

## Remaining Work (Tracked for Milestone 8 / `v0.7.0`)

1. **Nested Types (`LIST`, `STRUCT`, `MAP`), `UNNEST`, & Schema Evolution:** Arrow-compatible nested column storage, Parquet nested group decoding, and `LIST`/`STRUCT`/`MAP` SQL functions.
2. **Ecosystem Connectivity & Packaging:** Python DB-API 2.0 (`PEP 249`), `ADBC` driver, `PostgreSQL` wire-protocol server (`warpdb serve --pg-port`), and multi-statement `BEGIN`/`COMMIT`/`ROLLBACK` transactions across multiple tables.
