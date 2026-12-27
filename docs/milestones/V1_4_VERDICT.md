# WarpDB v1.4.0 Verdict: Daily-Driver SQL Ergonomics, Native psql/BI Catalog Introspection, & Sub-Millisecond Tiny-Table Tiered Execution

**Version:** `WarpDB 1.4.0` | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`, Copyright 2026 Charles Scott Bradley; upstream `cpp/include/warpdb/adbc.h` Apache-2.0 preserved) | **Cloud Spend:** `$0.00`

## Executive Verdict: PASS (All v1.4.0 Kill Gates PASS on Apple Silicon macOS and ARM64 Linux)

WarpDB `v1.4.0` closes the interactive usability gap exposed during dogfooding: multi-statement SQL execution across every client interface, human-readable default column names, line-mapped C++23 UDF/UDAF compiler diagnostics, daily-driver SQL idioms (`INTERVAL`, `VALUES`, `GENERATE_SERIES`, `RANGE`, `SUMMARIZE`, trimming and splitting, `MAP_*`, `LIST_TRANSFORM`/`LIST_FILTER` lambdas, and extended window functions), live `psql` 18 catalog introspection over `pgwire` v3, and a tiered in-process tiny-table evaluator (`eval`) that eliminates cold compilation overhead on tables up to `8,192` rows while keeping analytical queries on the compiled FTLC/`warpcc` tier.

### Kill-Gate Scorecard

| Gate | Criterion | Measured Result | Verdict |
| :--- | :--- | :--- | :--- |
| **G1 (Multi-Statement, Naming, & Diagnostics)** | Quote/comment/`$$`-aware multi-statement `Session::execute()`, readable default column names, line-mapped C++ UDF diagnostics stripping temp paths, `SIGPIPE` + ASCII display hygiene. | Verified across Python `con.sql()` / DB-API `cur.execute()`, Rust `warpdb-rs`, Node.js `@warpdb/node`, ADBC, CLI `-c`, and `pgwire`. Multi-statement queries with bind parameters are rejected explicitly. C++ UDF errors report relative UDF line/column and source caret without leaking temp paths. | **PASS** |
| **G2 (Daily-Driver SQL Idioms)** | `INTERVAL '7 days'`, `SUMMARIZE`, `VALUES`, `GENERATE_SERIES`/`RANGE`, `LTRIM`/`RTRIM`/`BTRIM`/`TRIM(s, chars)`, `STRING_SPLIT`, `MAP_KEYS`/`MAP_VALUES`/`MAP_ENTRIES`/`CARDINALITY`, `LIST_TRANSFORM`/`LIST_FILTER` lambdas, and `FIRST_VALUE`/`LAST_VALUE`/`NTH_VALUE`/`NTILE`/`PERCENT_RANK`/`CUME_DIST`. | All idioms verified against `DuckDB 2.0.1` (`tests/test_v1_4_daily_driver.py`), including exact peer-group tie handling for `PERCENT_RANK` and `CUME_DIST`, nested lambdas, struct lambda field access, temporal `GENERATE_SERIES` with `INTERVAL`, and RAII zero-disk SHM cleanup. | **PASS** |
| **G3 (Live `psql` & BI Introspection)** | Live `psql` `\dt`, `\dt+`, `\dv`, `\d`, `\d <table>`, `\d+ <table>`, `\dn`, `\l`, `\df` (UDFs/UDAFs), and `information_schema.columns` over `pgwire` v3 with deterministic OIDs. | Verified live against `psql 18.1` (`rc = 0` on every meta-command, exact table/view/function filtering and schema/storage metadata) and `psycopg 3.3.11` with zero protocol errors and POSIX `<regex.h>` pattern matching capped at `256` bytes. | **PASS** |
| **G4 (Tiered Sub-Millisecond Tiny-Table Evaluator)** | Zero-compile `eval` tier (`SET jit_threshold = 8192`, `0` compiles) matching compiled WarpDB and `DuckDB 2.0.1`, beating `DuckDB 2.0.1` on cold exploratory latency while routing large/analytical queries to FTLC/`warpcc`. | `260 / 260` 3-way differential parity queries (`eval == compiled == DuckDB 2.0.1`) PASS on both platforms. Idle 10-query cold exploratory total: **`4.843 ms`** vs. `1,464.548 ms` compiled (**`302.41x`**) and `9.230 ms` DuckDB (**`1.91x`**, `9/10` wins) on macOS; **`4.242 ms`** vs. `176.733 ms` compiled (**`41.66x`**) and `14.711 ms` DuckDB (**`3.47x`**, `10/10` wins) on ARM64 Linux. `5/5` TPC-H SF1 sanity queries route strictly to `ftlc` with `100%` parity. | **PASS** |
| **G5 (Dual-Platform Regression, Sanitizer, & Packaging Audit)** | `0` compiler warnings (`ftlc`, `clang++`, `g++`), `9/9` ASan/UBSan/LSan (`0` findings), full pytest (`0` regressions), `2,100/2,100` fuzz (`ftlc` + `warpcc`), Rust + Node.js tests, isolated wheel verify, `6/6` GREEN CI. | **macOS 18c:** `693/693` pytest PASS, `9/9` UBSan (`0` findings), `warpcc` fuzz PASS, Rust `cargo test` PASS, Node.js `node --test` PASS, isolated wheel `warpdb-1.4.0-py3-none-macosx_26_0_arm64.whl` (`4,486,725 B`) verified. **ARM64 Linux 20c:** `692/692` applicable pytest PASS (`1` skipped for absent `psql`), `9/9` ASan+UBSan+LSan (`0` leaks, `0` findings), `warpcc` fuzz PASS, isolated wheel `warpdb-1.4.0-py3-none-linux_aarch64.whl` (`4,526,794 B`) verified. Zero prior locked result files touched; zero path leaks. | **PASS** |

---

## Cold Exploratory Microbenchmark (`v1.4.0` Locked Idle Artifacts)

Locked files: [results/v1_4_daily_driver_macos.json](results/v1_4_daily_driver_macos.json) (`18`-core Apple Silicon macOS) and [results/v1_4_daily_driver_linux_a64.json](results/v1_4_daily_driver_linux_a64.json) (`20`-core ARM64 Linux). Each query runs cold (fresh process / cleared compile cache) comparing WarpDB default `eval` (`jit_threshold = 8192`, `num_compiles = 0`), WarpDB forced compiled FTLC (`jit_threshold = 0`, including macOS `amfid` first-exec verification on macOS), and `DuckDB 2.0.1` (`10/10` exact parity on both hosts).

### Apple Silicon macOS (18 Cores, Idle)

| Query | Description | Rows In | `eval` Cold (ms) | Compiled FTLC Cold (ms) | `DuckDB 2.0.1` Cold (ms) | `eval` vs. Compiled | `eval` vs. DuckDB |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **E01** | 5-row filter + sort | `5` | **`0.142`** | `141.657` | `0.555` | `997.58x` | `3.91x` |
| **E02** | 5-row inline `VALUES` + `ORDER BY` | `5` | **`0.130`** | `154.147` | `0.451` | `1,185.75x` | `3.47x` |
| **E03** | 100-row `GENERATE_SERIES` filter + agg | `100` | **`0.158`** | `142.169` | `0.461` | `899.80x` | `2.92x` |
| **E04** | 256-row `GROUP BY` + `HAVING` + `ORDER BY` | `256` | **`0.221`** | `139.372` | `0.839` | `630.64x` | `3.80x` |
| **E05** | 256-row `DATE` + `INTERVAL` + `EXTRACT` | `256` | **`0.158`** | `141.056` | `0.747` | `892.76x` | `4.73x` |
| **E06** | 500-row direct CSV exploratory `GROUP BY` | `500` | **`0.614`** | `148.910` | `2.374` | `242.52x` | `3.87x` |
| **E07** | 4,096-row global agg + `FILTER` | `4,096` | **`0.602`** | `143.622` | `0.827` | `238.57x` | `1.37x` |
| **E08** | 4,096-row 16-group `GROUP BY` + `ORDER BY` | `4,096` | **`0.663`** | `165.132` | `0.941` | `249.07x` | `1.42x` |
| **E09** | 4,096-row string `LIKE` + `CASE` + `LIMIT` | `4,096` | **`0.829`** | `145.359` | `0.890` | `175.34x` | `1.07x` |
| **E10** | 4,096-row direct Parquet exploratory `GROUP BY` | `4,096` | `1.326` | `143.124` | **`1.145`** | `107.94x` | `0.86x` |
| **Total** | **10 Cold Exploratory Queries (Median)** | | **`4.843` (`0.411`)** | `1,464.548` (`143.373`) | `9.230` (`0.833`) | **`302.41x`** | **`1.91x`** |

### ARM64 Linux (20 Cores, Idle)

| Query | Description | Rows In | `eval` Cold (ms) | Compiled FTLC Cold (ms) | `DuckDB 2.0.1` Cold (ms) | `eval` vs. Compiled | `eval` vs. DuckDB |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **E01** | 5-row filter + sort | `5` | **`0.084`** | `17.441` | `0.943` | `207.63x` | `11.23x` |
| **E02** | 5-row inline `VALUES` + `ORDER BY` | `5` | **`0.123`** | `18.428` | `0.657` | `149.82x` | `5.34x` |
| **E03** | 100-row `GENERATE_SERIES` filter + agg | `100` | **`0.132`** | `15.638` | `0.735` | `118.47x` | `5.57x` |
| **E04** | 256-row `GROUP BY` + `HAVING` + `ORDER BY` | `256` | **`0.115`** | `16.737` | `1.311` | `145.54x` | `11.40x` |
| **E05** | 256-row `DATE` + `INTERVAL` + `EXTRACT` | `256` | **`0.138`** | `15.915` | `1.163` | `115.33x` | `8.43x` |
| **E06** | 500-row direct CSV exploratory `GROUP BY` | `500` | **`0.304`** | `20.078` | `4.471` | `66.05x` | `14.71x` |
| **E07** | 4,096-row global agg + `FILTER` | `4,096` | **`0.762`** | `15.558` | `1.121` | `20.42x` | `1.47x` |
| **E08** | 4,096-row 16-group `GROUP BY` + `ORDER BY` | `4,096` | **`0.879`** | `17.037` | `1.523` | `19.38x` | `1.73x` |
| **E09** | 4,096-row string `LIKE` + `CASE` + `LIMIT` | `4,096` | **`1.051`** | `20.344` | `1.118` | `19.36x` | `1.06x` |
| **E10** | 4,096-row direct Parquet exploratory `GROUP BY` | `4,096` | **`0.654`** | `19.557` | `1.669` | `29.90x` | `2.55x` |
| **Total** | **10 Cold Exploratory Queries (Median)** | | **`4.242` (`0.221`)** | `176.733` (`17.239`) | `14.711` (`1.142`) | **`41.66x`** | **`3.47x`** |

### Analytical Tier Routing Sanity (TPC-H SF1, Uncompressed Registered Tables)

All 5 sanity queries (`Q01`, `Q03`, `Q06`, `Q09`, `Q18`) bypass `eval` automatically and compile through `ftlc` with `100%` parity:

- **ARM64 Linux (`20c`):** `Q01` `1.82` vs. `10.96 ms`, `Q03` `3.34` vs. `12.72 ms`, `Q06` `1.34` vs. `6.52 ms`, `Q09` `9.82` vs. `30.10 ms`, `Q18` `6.40` vs. `18.67 ms` (`5/5` wins).
- **Apple Silicon macOS (`18c`):** `Q01` `2.23` vs. `7.89 ms`, `Q03` `3.65` vs. `7.66 ms`, `Q06` `0.93` vs. `1.84 ms`, `Q09` `39.03` vs. `18.57 ms` (uncompressed stock `ftlc` v2 tables; compressed v3 + `warpcc` SF1/SF10 remain locked in `results/v1_3_tpch_*.json`), `Q18` `5.14` vs. `12.84 ms`.

---

## Bugs Caught & Fixed During Verification

1. **Pre-Existing `TRY_CAST(dict_string AS BIGINT)` Codegen Miss (`cpp/include/warpdb/codegen_internal.hpp`):** Caught by the 260-query 3-way parity suite (`eval == compiled == DuckDB`). `expr_uses_german_or_strfunc()` did not inspect `Cast` nodes sourced from `DICT_STRING`, omitting `warp_try_parse_i64` from the emitted preamble.
2. **Python `con.sql()` Default Backend Bypass (`src/warpdb/runtime.py`):** `con.sql()` previously forwarded `"backend": backend or self.backend` on every query, which the C++ session interpreted as an explicit per-query compiler override that bypassed `eval`. Forwarding `""` when no per-query override is requested lets session-tier dispatch work automatically across Python, DB-API, and `WarpRelation`.
3. **Scaled Codec Rounding & Strict `TRY_CAST` Edge Cases (`cpp/src/runtime_fastpath.cpp`, `cpp/src/runtime_eval.cpp`):** Full 693-test execution under `eval` exposed a `SCALED_U8`/`I16`/`I32` float precision mismatch (`sv * (1.0 / denom)` vs. `static_cast<double>(sv) / denom`), strict trailing-character validation for `TRY_CAST(varchar AS DECIMAL)`, `llrint` rounding on `TRY_CAST('99.5' AS BIGINT)`, empty `dict_values` `IN` comparison, and missing `http_requests`/`http_bytes_read` telemetry propagation on `eval` stats.
4. **Live `psql \d <table>` Regex Matching & GCC 13 ASan `<regex>` Hygiene (`cpp/src/pgwire.cpp`):** `extract_pg_regex_pattern()` originally matched `c.relname` in the `SELECT` list instead of after `WHERE`, causing `\d sales` to match `big_sales`. In addition, `g++ 13 -O1 -fsanitize=address,undefined -Werror` on Linux triggered a `libstdc++` `<regex>` `-Werror=maybe-uninitialized` warning; replacing `#include <regex>` with POSIX `<regex.h>` (`REG_EXTENDED | REG_ICASE | REG_NOSUB`, capped at `256` bytes) eliminated the warning, removed template bloat, and matched PostgreSQL ERE semantics directly.
5. **DB-API Multi-Statement Cursor Detection (`src/warpdb/dbapi.py`):** Switched cursor row-returning detection from the first statement keyword to the last non-empty statement keyword (adding `SUMMARIZE` and `VALUES`) so `cur.execute("CREATE ...; INSERT ...; SELECT ...")` populates `cur.description` and `cur.fetchall()`.

---

## Honest Scope & Limitations

- **`eval` Tier Scope:** `runtime_eval.cpp` handles single-table flat scalar queries (`<= jit_threshold`, default `8,192` rows) covering `WHERE`, SQL 3VL, `CAST`/`TRY_CAST`, `CASE`, `BETWEEN`, `IN`, `LIKE`/`ILIKE`, math/string/date expressions, bind parameters, `DISTINCT`, global and `GROUP BY` aggregates (`COUNT(*)`, `COUNT`, `COUNT(DISTINCT)`, `SUM`, `AVG`, `MIN`, `MAX`, `FILTER`, `HAVING`), `ORDER BY`, and `LIMIT`/`OFFSET` over `.warpdb` v1 through v4, SHM, `VALUES`, `GENERATE_SERIES`/`RANGE`, and small CSV/Parquet files. Multi-table joins, window functions, nested `LIST`/`STRUCT`/`MAP` queries, statistical aggregates (`MEDIAN`/`QUANTILE`/`STDDEV`), regex functions, and inline C++23 UDFs/UDAFs fall back transparently to the compiled FTLC/`warpcc` tier.
- **macOS 4,096-Row Direct Parquet (`E10`):** On macOS, `E10` (`1.326 ms` vs. DuckDB `1.145 ms`) spends most of its time decoding the 4,096-row Parquet file through WarpDB's general Parquet reader before passing into `eval`; on ARM64 Linux, `E10` runs in `0.654 ms` vs. DuckDB `1.669 ms` (`2.55x`).
- **`pgwire` Introspection Surface:** `pgwire` catalog emulation targets standard `psql` 16 through 18 meta-commands (`\dt`, `\dt+`, `\dv`, `\d`, `\d <table>`, `\d+ <table>`, `\dn`, `\l`, `\df`) and standard `information_schema.tables`/`columns` queries used by BI tools. Arbitrary joins across internal PostgreSQL system catalogs (`pg_constraint`, `pg_index`, `pg_triggers`) are outside scope.
