# WarpDB

**FTLC-powered native C++23 compiled analytical SQL engine with Neumann operator fusion, zero-copy `mmap` columnar storage, Umbra 16-byte German strings, Arrow C Data Interface export, and zero-FFI inline C++23 UDFs.**

**Version:** `0.2.0` | **License:** MIT + NO CLAUDE License (`MITNC-1.0`, SPDX `LicenseRef-MITNC-1.0`) | **Author:** Charles Scott Bradley (Copyright 2026)

---

## Architecture

Analytical databases typically choose between vectorized interpretation (`DuckDB`, `Polars`), which avoids compile lag at the cost of intermediate vectors and slow Python UDF boundaries, or LLVM JIT compilation (`HyPer`, `SingleStore`), which pays `100` to `2,000 ms` per query to compile.

`WarpDB` implements its entire storage reader, SQL parser, optimizer, Neumann C++23 code generator, and compiler/session driver in zero-dependency C++23 (`cpp/`). Every SQL query and inline C++23 UDF compiles directly into a flat, morsel-driven multi-threaded C++23 standalone `mmap()` executable using Rysana's **FTLC** (`-std=c++23 -O3`) as default backend (`25.56 ms` median query compile on Apple Silicon macOS, `26.55 ms` on ARM64 Linux), with portable `clang++` and `g++` fallbacks:

1. **Native C++23 Storage Engine & Umbra 16-Byte German Strings (`cpp/include/warpdb/storage.hpp`, `cpp/src/storage.cpp`):** Contiguous 64-byte-aligned `mmap` column format supporting `int32`, `int64`, `float32`, `float64`, `bool`, `date32`, `dict_string`, and native open-domain UTF-8 **Umbra 16-byte German strings** (`len`, 4-byte inline big-endian prefix, 8-byte inline tail or heap offset), optional byte validity maps, and `65,536`-row-group `[min, max, null_count]` zone maps (including 4-byte string prefix bounds).
2. **Zero-Dependency C++23 SQL Frontend & Optimizer (`cpp/src/parser.cpp`, `cpp/src/planner.cpp`):** Recursive-descent and Pratt parser plus typed relational optimizer executing in **`0.067-0.086 ms`** per query (`8x` faster than Python `sqlglot`) with zero runtime dependency on `sqlglot`. Supports `SELECT [DISTINCT]`, arithmetic and math functions, `CASE WHEN`, `COALESCE`, `CAST`, `BETWEEN`, `IN`, `LIKE`/`ILIKE`, SQL 3VL `NULL` logic, `DATE`/`INTERVAL`/`EXTRACT`, string functions, `GROUP BY` (branchless sink-slot dense array, thread-local open-addressed hash, 2-pass radix-partitioned parallel hash), `HAVING`, `COUNT(DISTINCT)`, Top-N heap `ORDER BY LIMIT`, CTEs (`WITH`), multi-way pipelined `INNER`/`LEFT`/`RIGHT`/`FULL`/`SEMI`/`ANTI`/`CROSS` joins (with zone-map Perfect Hash Join and split-block Bloom filters), parallel CSR `ASOF JOIN`, parallel partitioned Window Functions (`ROW_NUMBER`, `RANK`, `DENSE_RANK`, `LAG`, `LEAD`, `SUM`/`COUNT`/`AVG`/`MIN`/`MAX` with `ROWS BETWEEN`), `UNION`/`UNION ALL`, non-correlated derived/scalar/`IN`/`EXISTS` subqueries, parameterized queries (`$1`, `$2`), and zero-FFI inline C++23 UDFs (`CREATE FUNCTION ... LANGUAGE CPP`).
3. **Standalone FTLC-Compiled CLI, `libwarpdb` C ABI, & Zero-Copy Arrow Export (`cpp/src/cli_main.cpp`, `cpp/src/capi.cpp`, `src/warpdb/native.py`):**
   - `build/warpdb`: Full zero-Python standalone CLI compiled by `ftlc -std=c++23 -O3 -Wall -Wextra -Werror` in **`128-159 ms`** (`793-857 KB`), starting in **`0.33 ms`** (Linux) / **`3.95 ms`** (macOS).
   - `build/libwarpdb.{dylib,so}`: Stable C ABI (`cpp/include/warpdb/warpdb_c.h`) with direct **Arrow C Data Interface** export (`warpdb_result_export_arrow`) consumed zero-copy by PyArrow (`pa.Array._import_from_c`), DuckDB, Polars, or standalone C/C++ hosts.
   - Zero-`fork()` `posix_spawn()` compiler/worker execution, content-addressed binary cache, persistent `--serve` session workers keeping column `mmap` PTEs hot across warm queries, FTLC JSON diagnostics, FTLC `--facts` telemetry inside `EXPLAIN ANALYZE`, and standalone query binary export (`warpdb compile`).

---

## Quick Start

### Building the Native C++23 Engine

```bash
make all
# Produces:
#   build/warpdb              (FTLC-compiled zero-Python standalone CLI, ~130-160 ms build)
#   build/libwarpdb.{dylib,so} (C ABI shared library with Arrow C Data Interface)
```

### Zero-Python Standalone CLI

```bash
./build/warpdb --version
./build/warpdb query --table sales=data/sales "SELECT region, SUM(price) FROM sales GROUP BY region ORDER BY 2 DESC LIMIT 10"
./build/warpdb compile --table sales=data/sales -o report_bin "SELECT COUNT(*) FROM sales WHERE qty < 24"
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

## Verified Milestone 2 Benchmarks (`10M-50M` Rows, `$0.00` Cloud Spend)

Full results and gate verdicts are locked in [M2_VERDICT.md](M2_VERDICT.md), [results/m2_shootout_linux_a64.json](results/m2_shootout_linux_a64.json), and [results/m2_shootout_macos.json](results/m2_shootout_macos.json) (Milestone 1 baselines remain locked in [M1_VERDICT.md](M1_VERDICT.md) and `results/m1_shootout_*.json`). All comparisons are against warm in-memory `DuckDB 2.0.1` and `Polars 2.2.0`.

- **Parity & UB Verification:** `183/183` tests pass on both Apple Silicon macOS (`ftlc` + `clang++`) and ARM64 Linux (`ftlc` + `g++`), covering all 89 Milestone 1 tests plus 94 Milestone 2 tests (Umbra German strings, multi-way joins, `RIGHT`/`FULL`/`CROSS` joins, window functions, `ASOF JOIN`, `UNION`, subqueries, standalone C Arrow client, and `ftlc --diff-opt` UB checks with `0` diffs).
- **Native Engine Overhead:** `build/warpdb` compiles in `128.0 ms` (macOS) / `159.4 ms` (Linux), starts in `3.95 ms` / `0.33 ms`, and runs C++23 parse + plan + codegen in `0.067 ms` / `0.086 ms`. Median FTLC query compile is `25.56 ms` on macOS (`24.0x` faster than `clang++`) and `26.55 ms` on ARM64 Linux (`30.2x` faster than `g++`).
- **ARM64 Linux (`20` cores):**
  - **M1 Non-Regression (`5/5` sweep):** `Q1` **`7.68 ms`** (vs. DuckDB `11.51 ms`, Polars `12.56 ms`), `Q2a` **`9.64 ms`** (vs. `19.41 ms` / `21.19 ms`), `Q2b` **`37.08 ms`** warm / **`74.03 ms`** cold (vs. `113.70 ms` / `109.75 ms`), `Q3` **`11.42 ms`** (vs. `16.49 ms` / `23.42 ms`), `Q4` **`30.73 ms`** warm / **`48.84 ms`** cold (vs. DuckDB SQL `58.83 ms`).
  - **M2 New Operators (`4/4` beat >= 1 incumbent, `2/4` beat both):**
    - `Q5` (`20M` Umbra German Strings): `WarpDB (FTLC)` **`37.05 ms`** vs. Polars `46.01 ms` (`1.24x`), DuckDB `23.13 ms`.
    - `Q6` (`20M x 1M x 100K` 3-way star join): `WarpDB (FTLC)` **`10.25 ms`** vs. DuckDB `12.22 ms` (`1.19x`) and Polars `25.73 ms` (`2.51x`).
    - `Q7` (`10M` partitioned window): `WarpDB (FTLC)` **`171.97 ms`** vs. DuckDB `179.23 ms` (`1.04x`), Polars `148.47 ms`.
    - `Q8` (`10M x 10M` time-series `ASOF JOIN`): `WarpDB (FTLC)` **`58.10 ms`** warm / **`79.98 ms`** cold total vs. warm DuckDB `230.49 ms` (**`3.97x` warm / `2.88x` cold**) and warm Polars `358.59 ms` (**`6.17x` warm / `4.48x` cold**).
- **Apple Silicon macOS (`18` cores):**
  - **M1 Non-Regression (`5/5` sweep):** `Q1` **`6.27 ms`** (vs. DuckDB `9.80 ms`, Polars `6.41 ms`), `Q2a` **`8.47 ms`** (vs. `15.10 ms` / `20.55 ms`), `Q2b` **`18.92 ms`** (vs. `104.83 ms` / `85.93 ms`), `Q3` **`13.12 ms`** (vs. `13.87 ms` / `14.36 ms`), `Q4` **`26.94 ms`** (Clang `15.82 ms`, vs. DuckDB SQL `50.64 ms`).
  - **M2 New Operators (`3/4` beat >= 1 incumbent under FTLC, `2/4` beat both; `3/4` beat both under Clang):**
    - `Q5` (`20M` Umbra German Strings): `WarpDB (FTLC)` `29.92 ms`, `WarpDB (Clang)` **`21.96 ms`** vs. DuckDB `22.56 ms` and Polars `29.48 ms`.
    - `Q6` (`20M x 1M x 100K` 3-way star join): `WarpDB (FTLC)` **`8.64 ms`** vs. Polars `17.46 ms` (`2.02x`), DuckDB `8.07 ms`.
    - `Q7` (`10M` partitioned window): `WarpDB (FTLC)` **`143.51 ms`** (`Clang` **`102.29 ms`**) vs. DuckDB `190.33 ms` (`1.33x`) and Polars `175.06 ms` (`1.22x`).
    - `Q8` (`10M x 10M` time-series `ASOF JOIN`): `WarpDB (FTLC)` **`63.06 ms`** (`Clang` **`41.42 ms`**) vs. DuckDB `211.77 ms` (**`3.36x`**) and Polars `304.24 ms` (**`4.82x`**). Note: macOS `amfid` adds `~128-175 ms` on first launch of newly compiled Mach-O binaries unless Developer Tools is enabled for the terminal.

---

## Repository Layout

- `cpp/include/warpdb/`: Zero-dependency C++23 headers (`types.hpp`, `german_string.hpp`, `json_mini.hpp`, `storage.hpp`, `ast.hpp`, `parser.hpp`, `ir.hpp`, `planner.hpp`, `codegen.hpp`, `runtime.hpp`, `warpdb_c.h`).
- `cpp/src/`: Native C++23 implementation (`storage.cpp`, `parser.cpp`, `planner.cpp`, `codegen.cpp`, `runtime.cpp`, `capi.cpp`, `cli_main.cpp`).
- `src/warpdb/`: Thin Python `ctypes` client over `libwarpdb` and Arrow C Data Interface (`native.py`, `types.py`, `storage.py`, `runtime.py`, `codegen.py`, `compiler.py`, `cli.py`).
- `tests/`: `183` differential parity, German string, multi-way join, window, `ASOF JOIN`, UDF, standalone C/CLI, and `ftlc --diff-opt` UB tests.
- `bench/` & `results/`: Reproducible `10M-50M` row shootout suites (`run_m1_shootout.py`, `run_m2_shootout.py`) and locked cross-platform JSONs.
- `Makefile`, `scripts/build_native.py`, `M1_VERDICT.md`, `M2_VERDICT.md`, `CHANGELOG.md`, `LICENSE` (`MITNC-1.0`).
