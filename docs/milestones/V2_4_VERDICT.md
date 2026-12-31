# WarpDB v2.4.0 Auto-Parameterized WJIT Cache and Native ALP/FSST Codecs Verdict

**Version:** `2.4.0` | **License:** `MITNC-1.0` (`LicenseRef-MITNC-1.0`, source-available) | **Author:** Charles Scott Bradley (Copyright 2026)
**Verdict:** **PASS** (added Track A pure-AST auto-parameterization with per-stage dynamic row-group pruning and runtime-bound SWAR/DICT prologues, cutting 100-query empty-cache dashboard workloads `13.45x` on Apple Silicon macOS and `17.58x` on ARM64 Linux while beating DuckDB `1.83x` to `2.87x` including cold compile; added Track B zero-dependency bit-exact `ALP_F64`/`ALP_F32` float compression and random-access `STR_FSST` string compression, trimming TPC-H SF10 storage by `400.1 MiB` to `3,359.3 MiB` (`1.246x` DuckDB, `3.402x` vs uncompressed v2) while accelerating TPC-H SF10 warm end-to-end execution to `371.79 ms` on macOS (`22/22` sweep, `2.541x` geomean vs DuckDB) and `434.91 ms` on ARM64 Linux (`22/22` sweep, `3.427x` geomean vs DuckDB); verified with `809/809` macOS pytest, `808/809` ARM64 Linux pytest (`1` macOS-only skip), Rust and Node binding tests, `0` warnings across four compilers, and `0` macOS `UBSan` / ARM64 Linux `ASan + UBSan` findings).

---

## 1. Architecture and Design Decisions

### Track A: Pure-AST Auto-Parameterized WJIT Cache

Dashboard, BI, and agent workloads routinely issue hundreds of queries with identical SQL structure and varying filter constants (`WHERE o_orderdate BETWEEN '...' AND '...' AND l_quantity < ...`). Previously, each distinct literal set missed both the L1 RAM and L2 disk `WJIT` caches and triggered a full compile.

1. **AST rewrite instead of string regex (`cpp/include/warpdb/auto_param.hpp`, `cpp/src/auto_param.cpp`):** `auto_parameterize_ast()` walks the parsed `SelectStmt` AST after parsing and before binding, replacing scalar value literals in `WHERE`, `HAVING`, `JOIN ON`, and `CASE` predicates with positional `$1`, `$2`, ... `ExprKind::Param` nodes while binding the extracted values into `param_bindings`. Structural literals stay literal: `LIMIT`, `OFFSET`, `LIKE`/`ILIKE`/`REGEXP` patterns, `GROUP BY`/`ORDER BY` ordinals, `ROUND(decimal, scale)` scale arguments, `EXTRACT`/`DATE_TRUNC` units, type modifiers, and `NULL` literals. Queries that already carry explicit `?` or `$N` parameters pass through untouched. Sessions toggle behavior cleanly via `SET auto_parameterize = on | off` (default `on`), `PRAGMA auto_parameterize`, or `warpdb_set_auto_parameterize()`.
2. **Dynamic per-stage row-group pruning (`cpp/include/warpdb/host_ctx.hpp`, `cpp/src/jit_backend.cpp`, `cpp/src/codegen_core.cpp`, `cpp/src/codegen_stage.cpp`):** Baking active row-group lists into generated source would either break cache sharing or disable zone-map pruning across runs. `WarpHostCtx` now exposes `warpdb_host_stage_active_rgs(ctx, stage_idx, out_ptr, out_count)` (strictly additive on ABI v2), letting each cached `WJIT` binary read the freshly zone-map-pruned active row-group span computed for the current run's bound parameter values across both single-stage and multi-stage CTE/subquery plans.
3. **Once-per-query runtime-bound SWAR and DICT prologues (`cpp/src/codegen_expr.cpp`, `cpp/src/codegen_join.cpp`, `cpp/src/codegen_agg.cpp`):** Parameterized predicates on `FOR_U8`/`U16`/`U32`, `SCALED_U8`/`I16`/`I32`, `RAW INT32`/`DATE32`, `DICT_U8`/`U16`, and small `IN` lists compute clamped physical bounds and dictionary code lookups once in the stage prologue before entering the SIMD worker loops. Warm TPC-H execution keeps full SWAR-8/16/32 and dictionary speed with no literal-specialization regression.

### Track B: Native Zero-Dependency `ALP_F64`/`ALP_F32` and `STR_FSST` Codecs

All new encodings are strictly additive `PhysEncoding` variants (`ALP_F64 = 11`, `ALP_F32 = 12`, `STR_FSST = 13`) inside `.warpdb` v3/v4 tables, preserving 100% backward compatibility with existing v1 through v5 on-disk directories and zero external link dependencies.

1. **`ALP_F64` and `ALP_F32` (`WALP0001`, `cpp/include/warpdb/alp_codec.hpp`, `cpp/src/alp_codec.cpp`):** Lossless bit-exact IEEE-754 float compression operating on 1024-value mini-vectors (`(e, f)` decimal scaling to integer deltas, bitpacked with exact raw bit patches for exceptions including `-0.0`, `NaN`, subnormals, and `+/-Inf`). Encoding order deliberately keeps `CONSTANT`, `SCALED_U8`, `SCALED_I16`, and `SCALED_I32` ahead of `ALP_F64` so fixed-precision decimal/currency floats retain direct integer `SWAR-32` and `MorselDense` `int64_t` accumulation, while general scientific, wider-scale, `NaN`/`Inf`, and `FLOAT32` columns compress losslessly under `ALP`.
2. **`STR_FSST` (`WFST0001`, `cpp/include/warpdb/fsst_codec.hpp`, `cpp/src/fsst_codec.cpp`):** Zero-dependency Fast Static Symbol Table compression with a 255-entry 1-to-8-byte symbol table trained over sampled column rows and parallel per-row-group encoding. Each row group stores either compact `uint8_t` lengths with 64-row `uint32_t` checkpoints (`rg_flags = 1`, cutting per-row offset metadata to ~1.06 bytes/row) or `uint32_t` offsets (`rg_flags = 0`) for rows exceeding 255 compressed bytes, giving O(1) random-access single-row decoding without decompressing surrounding rows.
3. **Compressed-domain and zero-arena query execution (`cpp/src/codegen_core.cpp`, `cpp/src/codegen_expr.cpp`, `cpp/src/codegen_agg.cpp`, `cpp/src/codegen_join.cpp`):**
   - `=` and `!=` on `STR_FSST` encode the target constant once in the prologue (`fsst_encode_const`) and compare compressed bytes directly (`memcmp`) before decoding anything.
   - `LIKE`/`ILIKE` prefix and substring filters decode into a tiny L1 stack scratch buffer (`char _fsst_tmp[512]`), avoiding heap allocation and arena pressure on non-matching rows.
   - `SUBSTRING` and `LENGTH` (`fsst_substr`, `fsst_utf8_len`) stop decoding as soon as the requested slice finishes and avoid copying into the string arena when the result fits inline in a 16-byte `GermanString`.
   - `FsstColView` caches its worker `GSArena*` once per worker entry (eliminating per-row dynamic TLS lookups in `WJIT`), and Top-K `LIMIT` stages keep `STR_FSST` payload columns lazy so only the winning `K` rows materialize full strings.
   - Join-build thread sizing (`req_threads`) was also fixed to honor explicit small-build thread budgets cleanly alongside a unified static `GSArena` worker array in subprocess mode so arena memory remains valid after worker `pthread_join`.

---

## 2. Locked v2.4.0 Benchmark Results

All prior locked artifacts (`results/m*.json`, `results/v1_*.json`, `results/v2_{0,1,2,3}_*.json`, `results/warpcc_neon_*.json`) remain completely untouched. New locked artifacts live in:
- `results/v2_4_autoparam_{macos,linux_a64}.json`
- `results/v2_4_codecs_{macos,linux_a64}.json`
- `results/v2_4_tpch_{macos,linux_a64}.json`

All benchmarks ran on `warpcc v0.4.0` (`FTLC 0.5.10`), `DuckDB 2.0.1`, Apple Silicon Mac M5 Max (18 cores), and ARM64 Linux (20 cores).

### 2.1 Track A: 100-Query Varying-Literal Workload (Empty Cache, Symmetric `.fetchall()`)

100 TPC-H Q06-style queries varying shipdate windows, discount ranges, and quantity thresholds sequentially from an empty cache:

| Scale / Platform | Auto-Param ON (`1` compile, `99` hits) | Auto-Param OFF (`100` compiles) | DuckDB 2.0.1 | Speedup ON vs. OFF | Speedup ON vs. DuckDB |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **SF1 Apple Silicon M5 Max (18c)** | **57.89 ms** (`0.402 ms` med hit, `10.18 ms` cmp) | 778.75 ms (`677.93 ms` cmp) | 105.98 ms (`0.977 ms` med) | **13.45x** | **1.83x** |
| **SF10 Apple Silicon M5 Max (18c)** | **168.87 ms** (`1.030 ms` med hit, `10.71 ms` cmp) | 898.91 ms (`718.38 ms` cmp) | 337.47 ms (`3.328 ms` med) | **5.32x** | **2.00x** |
| **SF1 ARM64 Linux (20c)** | **69.28 ms** (`0.473 ms` med hit, `16.19 ms` cmp) | 1,218.20 ms (`1,094.81 ms` cmp) | 161.89 ms (`1.584 ms` med) | **17.58x** | **2.34x** |
| **SF10 ARM64 Linux (20c)** | **133.26 ms** (`1.190 ms` med hit, `12.40 ms` cmp) | 1,254.39 ms (`1,105.27 ms` cmp) | 383.06 ms (`3.760 ms` med) | **9.41x** | **2.87x** |

### 2.2 Track B: Storage Compression and 1M-Row Synthetic Codec Shootout

#### TPC-H Full Database On-Disk Footprint

| Scale | Uncompressed v2 | v2.3 (`v3` codecs) | v2.4 (`v3` + `STR_FSST`) | Saved vs. v2.3 | DuckDB 2.0.1 | v2.4 / DuckDB | v2 / v2.4 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **TPC-H SF1** | 1,104.54 MiB | 362.29 MiB | **318.79 MiB** | **-43.50 MiB** | 267.26 MiB | **1.193x** | **3.465x** |
| **TPC-H SF10** | 11,428.74 MiB | 3,759.34 MiB | **3,359.28 MiB** | **-400.06 MiB** | 2,695.76 MiB | **1.246x** | **3.402x** |

Selected SF10 string columns: `lineitem.l_comment` `757.74 -> 558.48 MiB` (`1.357x` smaller than `STR_LZ4`), `orders.o_comment` `301.88 -> 222.66 MiB` (`1.356x`), `partsupp.ps_comment` `366.40 -> 282.75 MiB` (`1.296x`), `part.p_name` `30.60 -> 18.60 MiB` (`1.645x`), `part.p_comment` `49.07 -> 11.68 MiB` (`4.200x` vs `RAW`), `customer.c_phone` `15.47 -> 11.38 MiB` (`1.359x`).

Honest codec note: on SF10, three highly structured fixed-prefix ID strings (`supplier.s_name`, `customer.c_name`, `orders.o_clerk`) have strong sliding-window repetition across consecutive rows and compressed smaller under block `STR_LZ4` (`53.41 -> 76.67 MiB` on `o_clerk`, `5.78 -> 11.94 MiB` on `c_name`), while prose and general text columns saved over `429 MiB` for a net `400.06 MiB` reduction across SF10. Selecting the smaller of `STR_FSST` vs `STR_LZ4` per column is a clean future refinement once `STR_FSST` random-access priority is parameterized.

#### 1M-Row Synthetic Float and URL Shootout (`ALP_F64`, `ALP_F32`, `STR_FSST`)

| Metric | Apple Silicon M5 Max (18c) | ARM64 Linux (20c) |
| :--- | ---: | ---: |
| `ALP_F64` size (raw `7.63 MiB`) | **2.65 MiB** (**2.88x** lossless) | **2.65 MiB** (**2.88x** lossless) |
| `ALP_F64` `SUM` scan (raw vs. ALP) | `0.304 ms` raw vs. `0.345 ms` ALP | `0.410 ms` raw vs. **0.403 ms** ALP |
| `ALP_F32` size (raw `3.81 MiB`) | **2.05 MiB** (**1.86x** lossless) | **2.05 MiB** (**1.86x** lossless) |
| `ALP_F32` `SUM` scan (raw vs. ALP) | `0.257 ms` raw vs. `0.369 ms` ALP | `0.510 ms` raw vs. **0.479 ms** ALP |
| `STR_FSST` URL size (raw GS+blob `83.92 MiB`) | **45.99 MiB** (**1.82x**) | **45.88 MiB** (**1.83x**) |
| `STR_FSST` `=` compressed-domain (raw vs. FSST) | `1.035 ms` raw vs. **0.812 ms** FSST (`1.27x` faster) | `0.700 ms` raw vs. `0.891 ms` FSST |
| `STR_FSST` prefix `LIKE` (raw vs. FSST) | `0.724 ms` raw vs. `1.561 ms` FSST | `1.054 ms` raw vs. `2.291 ms` FSST |
| `STR_FSST` Top-K `LIMIT` (raw vs. FSST) | `0.954 ms` raw vs. `1.139 ms` FSST | `0.889 ms` raw vs. **0.881 ms** FSST |

Honest scan note: raw `GermanString` stores an inline 4-byte prefix directly in its 16-byte slot, so short prefix `LIKE 'https://...'` checks skip the heap blob on uncompressed rows while `STR_FSST` decodes the leading prefix bytes into L1 stack scratch (`1.561 ms` vs `0.724 ms` on Mac). On real analytical queries that filter or group over compressed string columns (TPC-H `Q10`, `Q13`, `Q22`), `STR_FSST` random-access decoding, cached worker arenas, and lazy Top-K output beat both `STR_LZ4` and DuckDB cleanly.

### 2.3 Full 22-Query TPC-H SF1 and SF10 (Symmetric `.fetchall()` E2E, `max_rel_diff <= 2.17e-16`)

| Scale / Platform | WarpDB v2.4 (`warpcc-jit`) Warm E2E (Exec) | Cold E2E (Empty Cache) | DuckDB 2.0.1 (Warm RAM) | Speedup vs. DuckDB (Wins) |
| :--- | ---: | ---: | ---: | :--- |
| **SF10 Apple Silicon M5 Max (18c)** | **371.79 ms** (`347.99 ms` exec) | **646.87 ms** (`10.55 ms` med cmp) | 906.77 ms | **2.541x** e2e / **2.854x** exec (**22/22** sweep) |
| **SF1 Apple Silicon M5 Max (18c)** | **68.15 ms** (`49.45 ms` exec) | **342.24 ms** (`11.78 ms` med cmp) | 185.77 ms | **2.837x** e2e (`21/22`) / **4.538x** exec |
| **SF10 ARM64 Linux (20c)** | **434.91 ms** (`393.31 ms` exec) | **987.91 ms** (`20.78 ms` med cmp) | 1,355.80 ms | **3.427x** e2e / **3.916x** exec (**22/22** sweep) |
| **SF1 ARM64 Linux (20c)** | **92.46 ms** (`69.68 ms` exec) | **522.21 ms** (`17.33 ms` med cmp) | 280.53 ms | **3.528x** e2e / **5.057x** exec (**22/22** sweep) |

Key string-heavy and overall improvements versus `v2.3.0`:
- **Apple Silicon M5 Max:** SF1 total warm E2E dropped from `87.59 ms` to `68.15 ms` (`-22.2%`, exec `73.14 -> 49.45 ms`, `-32.4%`), and SF10 dropped from `423.66 ms` to `371.79 ms` (`-12.2%`, achieving a `22/22` sweep vs DuckDB, including `Q10` `18.50 ms` vs `56.86 ms` = `3.07x`, `Q13` `40.59 ms` vs `111.93 ms` = `2.76x`, `Q18` `18.66 ms` vs `106.15 ms` = `5.69x`, `Q19` `4.88 ms` vs `47.17 ms` = `9.67x`, `Q22` `5.87 ms` vs `16.38 ms` = `2.79x`).
- **ARM64 Linux (20c):** SF1 total warm E2E dropped from `124.16 ms` (`v2.3.0`) / `112.15 ms` (`v2.3.2`) to `92.46 ms` (`-25.5%` vs `v2.3.0`, exec `69.68 ms`), and SF10 dropped from `466.11 ms` (`v2.3.0`) / `458.89 ms` (`v2.3.2`) to `434.91 ms` (exec `393.31 ms`, `22/22` sweep vs DuckDB, with `Q01` `8.95 ms` = `9.79x`, `Q10` `24.58 ms` = `4.05x`, `Q14` `5.74 ms` = `6.12x`, `Q18` `20.99 ms` = `6.29x`, `Q19` `5.20 ms` = `10.36x`, `Q22` `5.80 ms` = `5.89x`).

---

## 3. Verification and Sanitizer Matrix

- **Compiler Matrix (`-std=c++23 -O3 -Wall -Wextra -Werror`):** `0` warnings across stock `ftlc 0.5.10`, `warpcc v0.4.0`, `clang++`, and `g++` on Apple Silicon macOS and ARM64 Linux.
- **Dynamic Dependencies (`otool -L` / `ldd`):** `0` hard link dependencies on `libwarpcc` or third-party compression libraries; `build/warpdb`, `build/libwarpdb.{dylib,so}`, and `build/libwarpdb_adbc.{dylib,so}` link only system libc/pthread/dl (plus `libwarpdb` for ADBC).
- **Test Suites:** `809/809` macOS pytest across all `35` modules (including `tests/test_v2_4_autoparam_codecs.py`), `808/809` ARM64 Linux pytest (`1` macOS-only skip), Rust `cargo test` (`warpdb 2.4.0`), and Node.js `npm test` (`@warpdb/node@2.4.0`).
- **Sanitizers:** Genuine macOS `UBSan` (`WARPDB_LIB_PATH=build/libwarpdb_ubsan.dylib`, `-fno-sanitize-recover=all`, `124/124` targeted + TPC-H + Track A/B tests, `0` findings) and genuine ARM64 Linux `ASan + UBSan` (`WARPDB_LIB_PATH=build/libwarpdb_asan.so`, `LD_PRELOAD` with `libasan.so` + `libstdc++.so.6`, `124/124` tests, `0` findings). Two real issues caught during sanitizer runs were fixed at the root cause: subprocess `GSArena` worker lifetime after `pthread_join` (`static GSArena g_str_arenas[256]`) and unaligned `uint64_t` bitpacking writes in `alp_codec.cpp` (replaced with stack-aligned `uint64_t` buffer + `std::memcpy`).
