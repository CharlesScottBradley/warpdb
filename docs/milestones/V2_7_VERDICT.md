# WarpDB v2.7.0 Milestone Verdict

## Scope
WarpDB v2.7.0 expands the core SQL and type engine to close the Wave 1 PostgreSQL compatibility gaps required for `pg_warp v0.10.0` while preserving `WARPDB_C_ABI_VERSION == 2u`, `.warpdb` v1 through v5 backward compatibility, and zero external link dependencies.

## Implemented Capabilities
1. **Additive Capability Bits (`warpdb_capabilities() == 0x3FFF`):**
   - Preserved `WARPDB_C_ABI_VERSION == 2u` and added bits 8 through 13 in `cpp/include/warpdb/warpdb_c.h`: `WARPDB_CAP_UTF8_CASEFOLD`, `WARPDB_CAP_BYTEA_INET`, `WARPDB_CAP_GROUPING_TIES`, `WARPDB_CAP_REGEX_FULL`, `WARPDB_CAP_INTERVAL_RANGE_WIN`, and `WARPDB_CAP_JSONB_AGG`.
2. **PostgreSQL `C.UTF-8` Exact Unicode Case Folding:**
   - Added `cpp/include/warpdb/utf8_case_table.hpp` containing range-compressed 1:1 case-mapping tables matching PostgreSQL `C.UTF-8` across all `1,114,112` Unicode codepoints (`178` lowercase ranges, `199` uppercase ranges, `0` multi-character expansions, ~3 KB total).
   - Wired `LOWER()`, `UPPER()`, and `ILIKE` across `runtime_eval` and WJIT codegen with an 8-byte SWAR `utf8_is_pure_ascii()` fast path so pure-ASCII strings incur zero additional work.
3. **First-Class `BYTEA` and `INET`/`CIDR`:**
   - Added `WarpType::BYTEA = 18` backed by raw 16-byte `GermanString` plus blob storage (never text-compressed), `\x...` hex literals, `OCTET_LENGTH()` and `LENGTH(bytea)`, unsigned bytewise ordering, `.warpdb` v4 persistence, Arrow `"z"`/`"Z"` import/export, and typed JSON parameter binding.
   - Added `WarpType::INET = 19` backed by 24-byte `WarpInet` `{family, prefix_len, is_cidr, addr[16]}` with exact PostgreSQL `network_cmp_internal` ordering, subnet containment operators (`<<`, `<<=`, `>>`, `>>=`), `FAMILY()`/`MASKLEN()`/`HOST()`, Arrow `"w:24"` import/export, `.warpdb` v4 persistence, and typed JSON parameter binding.
4. **PostgreSQL SQL Surface:**
   - Added `GROUPING(...)` bitmask folding for `ROLLUP`, `CUBE`, `GROUPING SETS`, and plain `GROUP BY`.
   - Added `FETCH FIRST|NEXT N ROW|ROWS ONLY|WITH TIES` and `LIMIT N WITH TIES` across `eval` and compiled backends, disabling top-K heap truncation when `with_ties` is active.
   - Added `~*`, `!~*`, `REGEXP_LIKE(s, pat[, flags])`, and 3-argument `REGEXP_MATCHES(s, pat, flags)`.
   - Added `JSONB_AGG` / `JSON_AGG` and in-aggregate `ORDER BY` sorting (with `DISTINCT` and `FILTER`) on `STRING_AGG`, `ARRAY_AGG`, and `JSONB_AGG` (resolving dictionary strings to lexicographic string comparisons).
   - Extended `RANGE BETWEEN ... PRECEDING AND ... FOLLOWING` window frames to support `INTERVAL` offsets over `DATE`, `TIMESTAMP`, and `TIMESTAMPTZ` using overflow-clamped `warp_date_add_iv` and `warp_ts_add_iv`.

## Verification Gates
- **Compiler Warnings:** `0` warnings under `-std=c++23 -O3 -Wall -Wextra -Werror` across `ftlc 0.6.1`, `clang++` (macOS ARM64), and `g++` (Linux ARM64).
- **Dynamic Dependencies:** `otool -L` (macOS) and `ldd` (Linux) confirm zero external link dependencies beyond libc, libstdc++/libc++, libm, pthread, and dl.
- **Test Suites:**
  - macOS ARM64: full pytest regression suite (`0` regressions), `20/20` `tests/test_v2_7_sql_types.py` (`eval` + `warpcc-jit` + C ABI Arrow), Rust `cargo test` passed, Node `node --test` passed, macOS `UBSan` `20/20` passed (`0` findings).
  - Linux ARM64 + NVIDIA Blackwell GB10: `20/20` `tests/test_v2_7_sql_types.py` + `9/9` `tests/test_v2_6_cuda.py` passed; Linux `ASan + UBSan` `20/20` passed (`0` findings).
