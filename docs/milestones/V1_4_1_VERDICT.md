# WarpDB v1.4.1 Pre-Release Hardening & Launch Readiness Verdict

**Date:** 2026-12-27
**Version:** `1.4.1`
**License:** `MITNC-1.0` (source-available, SPDX `LicenseRef-MITNC-1.0`, Copyright 2026 Charles Scott Bradley)
**Verdict:** **PASS (READY FOR PUBLIC FLIP AFTER USER SIGN-OFF)**

---

## 1. Red-Team Security & Bug Remediation Summary (Pass 1)

Prior to publishing WarpDB, we ran an adversarial audit across the C++23 engine (`cpp/src/`, `cpp/include/`), the Python/Flight/DB-API bindings (`src/warpdb/`), the Rust and Node.js bindings (`bindings/`), the `warpcc` `[[warpdb::udf]]` capability plugin, and repository git metadata. Every identified vulnerability and functional defect was fixed and covered by permanent regression tests in `tests/test_v1_4_1_security_hardening.py` plus Check 10 of `scripts/run_sanitizer_audit.py`.

| Severity | Finding | Remediation | Regression Gate |
| :--- | :--- | :--- | :--- |
| Critical | Scalar UDF brace breakout (`return x; } ...`) escaped `[[warpdb::udf]]` scope | Added C++ lexer-aware pre-validator (`validate_checked_udf_source`) blocking brace depth `< 0`, comments/raw-string tricks, and re-validating on compile | `test_udf_sandbox_blocks_structural_escapes` + `31/31` `warpcc` plugin vectors |
| Critical | UDAF namespace static initializers and custom `State` constructors/destructors bypassed `[[warpdb::udf]]` | Blocked in WarpDB lexer pre-check AND extended `warpcc` `plugins/warpdb/udf_guard.cpp` to audit `warp_udaf_*` namespace vars, referenced struct ctors/dtors/member initializers, and `[[gnu::constructor]]` / `[[gnu::destructor]]` | `test_udf_sandbox_blocks_structural_escapes` + `warpcc` commit `5da2606` (`31/31` blocked) |
| Critical | Table and CTE name path traversal (`CREATE`/`DROP`/`RENAME TABLE "../victim"`) allowed out-of-root directory deletion | Added centralized `validate_safe_table_name()`, `safe_table_dir_path()`, and `safe_dir_inside_db()` across all table DDL, import, transaction trash/rollback, and hashed CTE temp dirs | `test_table_path_traversal_blocked` |
| Critical | `WarpFlightServer` defaulted to `udf_policy="unrestricted"`, allowed unauthenticated `do_action("shutdown")`, and shared `"__flight_put_tmp"` | Defaulted `WarpFlightServer` to `udf_policy="off"` and `allow_shutdown=False`, validated `do_put` table names, used per-call UUID temp names, and advertised bound host | `test_flight_server_defaults_and_path_hardening` |
| Critical | `std::printf("<hdr>\n")` on user-supplied CSV column headers in standalone binaries (`codegen_core.cpp`) | Replaced with `std::fputs(..., stdout)` and audited all `printf`/`fprintf`/`snprintf` sites across `cpp/` | `test_standalone_compile_csv_format_string_and_v4_table` |
| High | `#include "/etc/..."` preprocessor directives in checked UDF bodies disclosed local file lines via compiler diagnostics | Blocked `#`, `%:` digraph, and `??=` trigraph preprocessor lines in checked mode and stripped host temp/cache paths via `sanitize_compiler_diag()` | `test_udf_sandbox_blocks_structural_escapes` |
| High | Delta Lake and Apache Iceberg manifests allowed remote-to-local file inclusion and local `../` directory escapes | Added `validate_contained_local_path()`, `join_uri()`, and `resolve_iceberg_uri()` containment checks in `cpp/src/lakehouse_io.cpp` | `test_lakehouse_path_and_remote_containment` |
| High | Unbounded recursion in SQL parser, JSON parser, and Parquet Thrift `skip()` caused stack-overflow `SIGSEGV` | Added explicit depth guards (`kMaxSqlDepth = 256`, `kMaxJsonDepth = 128`, `kMaxThriftDepth = 64`) | `test_parser_json_parquet_depth_and_overflow_guards` + Check 10 sanitizer |
| High | Parquet `ThriftReader` signed/wraparound length checks (`pos + n > len`) and `snappy_decompress` varint shift / OOM risks | Replaced with `n > len - pos`, added `shift > 63` guard, `256 MiB` Snappy page cap, and overflow-safe literal copy bounds | `test_parser_json_parquet_depth_and_overflow_guards` + Check 10 sanitizer |
| High | `pgwire` unbounded `std::vector<std::thread>` growth, missing timeouts/caps, `Close('S')` before `Execute('P')` failure, and unrestricted remote local-file I/O | Reaped detached workers with atomic `active_workers` + `max_connections` (`128`, SQLSTATE `53300`), added `SO_RCVTIMEO`/`SO_SNDTIMEO`, capped `stmts`/`portals` (`1024`), snapshotted SQL at `Bind`, added `--allow-local-io` (disabled by default on non-loopback binds) and optional `--password` / `WARPDB_PASSWORD` auth | `test_pgwire_hardening_portal_snapshot_auth_and_local_io` |
| High | `http_io.cpp` passed `/usr/bin/curl` auth headers in `-H` CLI argv (`ps aux` exposure), allowed unbounded response bodies and cross-origin redirect auth leaks | Passed headers via `curl -K -` stdin pipe, restricted protocols to `http,https`, disabled automatic redirect auth forwarding across origins, capped response bodies at `512 MiB`, and redacted URLs in all error text | `test_http_curl_stdin_and_error_redaction` |
| Medium | `warpdb compile` failed on mutable v4 tables (`CREATE TABLE` + `INSERT`) with missing segment mmap errors | Auto-checkpointed/compacted active v4 segments inside `Session::generate_cpp_for_sql()` so standalone binaries bake valid segment paths | `test_standalone_compile_csv_format_string_and_v4_table` |
| Medium | Integer modulo `% 0` and `INT64_MIN % -1` caused UB / divergence between `eval` and compiled execution | Guarded both `codegen_expr.cpp` and `runtime_eval.cpp` (`% 0` returns SQL `NULL`, `INT64_MIN % -1` returns `0`) and marked nullable in `planner.cpp` | `test_modulo_edge_cases_eval_and_compiled_parity` + Check 10 sanitizer |
| Medium | `cpp_escape` emitted `\x%02x` (merging with trailing hex digits such as `\x01deadbeef`) and `re` plugin broke on leading/trailing backticks | Switched `cpp_escape` to fixed 3-digit octal (`\\%03o`) and fell back to `std::regex` on leading/trailing backtick patterns | `test_codegen_escape_backtick_regex_and_lexer_unterminated` |
| Medium | Lexer silently accepted unterminated `'...` strings and `"...` quoted identifiers; `SET backend` accepted unknown strings | Raised `line:col` syntax error on unterminated literals and validated `SET backend` against the 6-backend allowlist immediately | `test_codegen_escape_backtick_regex_and_lexer_unterminated` |
| Medium | Predictable `/tmp/warpdb_{adbc,node}_<pid>_<seq>` temp dirs and close-then-reopen TOCTOU in `posix_spawn_capture` | Switched ADBC and Node.js default scratch dirs to `Session` `mkdtemp` (`0700`) and passed open `mkstemp` FDs via `posix_spawn_file_actions_adddup2` | Code audit + `adbc_driver_sanitizer` + Node test |
| Medium | `try_write_for_int` in `cpp/src/storage.cpp` performed signed `gmax - gmin` subtraction, triggering UBSan overflow on columns spanning `INT64_MIN` to positive values | Converted span and offset deltas to unsigned `uint64_t` arithmetic with `gmax < gmin` guard | Caught and verified fixed by Check 10 macOS `UBSan` and ARM64 Linux `ASan+UBSan+LSan` |
| High | JSON UTF-16 surrogate pairs (`\uD800`-`\uDBFF` + `\uDC00`-`\uDFFF`, e.g., 4-byte emojis) decoded one unit at a time into invalid 6-byte CESU-8 (`0xed 0xa0 ...`), breaking `read_json`, `DICT_STRING` `meta.json` round-trips, and compiled `json_extract_string` | Implemented RFC 8259 surrogate pair combining to 4-byte UTF-8 (and `U+FFFD` replacement for unpaired surrogates) across `cpp/src/json_io.cpp`, `cpp/include/warpdb/json_mini.hpp`, and `warp_json_extract` in `cpp/src/codegen_core.cpp` | `test_json_utf16_surrogate_pairs_jsonl_dict_and_extract` + Check 10 sanitizer |
| Critical | Silent wrong results on `GROUP BY` with a unique probe-table key (`fd_tracked_slots` slot-0): `codegen_agg.cpp` passed `"0"` instead of `"i"` into `emit_expr()` (returning row 0 values for every group), and `runtime_eval.cpp` evaluated `HAVING`/outputs against row `0` instead of each group's representative row | Passed `r0_var = has_fd_slot0 ? "i" : "0"` across all 4 emission sites in `cpp/src/codegen_agg.cpp` (`emit_group_entry_to_row`, `push_done`, `emit_done`, `flush_b`) and tracked `GroupEntry::rep_row` in `cpp/src/runtime_eval.cpp` | `test_group_by_unique_probe_key_fd_tracked_slot0` (sorted + unsorted + joins, `eval` + JIT vs. DuckDB) + Check 10 sanitizer |
| High | `eval` vs. compiled divergence on `SUBSTR(TIMESTAMP, ...)` and `CAST(TIMESTAMP AS VARCHAR)`: `as_gs()` and `CAST` in `codegen_expr.cpp` fell through to `gs_from_num(double)` (formatting microseconds as scientific notation) | Added `gs_from_date32`, `gs_from_time`, and `gs_from_timestamp` matching `types.hpp` byte-for-byte in `cpp/src/codegen_core.cpp`, wired all 4 temporal types in `as_gs()`, `CAST(... AS VARCHAR)`, and `STRING_AGG` | `test_substr_and_cast_on_temporal_types_eval_jit_and_standalone` (`eval` == JIT == standalone `warpdb compile`) + Check 10 sanitizer |
| Low | Relative `--out-dir` in `scripts/build_wheel.py --verify` broke inside isolated verification tempdir; `bench/demo_udaf.py` referenced unloaded `duckdb.typing` | Resolved `out_dir` and wheel path before changing `cwd` in `scripts/build_wheel.py`; passed `"DOUBLE"` type names in `bench/demo_udaf.py` | Verified both scripts live on macOS and ARM64 Linux |
| Hygiene | Single historical commit (`91e95d0`, `v0.1.1`) and three early annotated tags (`v0.2.0`, `v0.3.0`, `v0.3.1`) in private `warpdb` git history carried a personal email; AWS docs example key in `tests/test_m8_httpfs_pgwire_udaf_shm.py` triggered secret-scanner noise | Rewrote private `warpdb` git commits and tags so 100% of commits and tags carry `Charles Scott Bradley <194036460+CharlesScottBradley@users.noreply.github.com>`; renamed test fixture string to `TESTACCESSKEY0000001` | `git log --all` + `git for-each-ref refs/tags` audit + tracked-file leak sweep |

---

## 2. Launch Polish Summary (Pass 2)

- **Repository Root & Documentation:** Archived all 13 prior root `*_VERDICT.md` reports into `docs/milestones/`, rewrote `README.md` with cold and warm 3-architecture numbers, the 3 unique compiled-engine workflows, and an explicit "Honest Trade-Offs (When to Use DuckDB or Polars Instead)" section, and updated `CHANGELOG.md` and `Formula/warpdb.rb` to `1.4.1`.
- **`--emit-cpp` CLI Flag:** Added `--emit-cpp` to `warpdb query` and `warpdb explain` (`cpp/src/cli_main.cpp`) so readers can inspect generated C++23 query loops directly; verified compilation of emitted C++ in `tests/test_v1_4_1_security_hardening.py` and Check 10 of `scripts/run_sanitizer_audit.py`.
- **Self-Contained `bench/demo_udaf.py` Reproducer:** Verified live end-to-end on 20,000,000 rows (64 groups) plus `[[warpdb::udf]]` compile-time `std::system("id")` blocking on both platforms:
  - Apple Silicon Mac M5 Max (`18` cores, `2.1 s` total script runtime): WarpDB `ftlc` **`5.30 ms`** warm (`18.20 ms` compile, `166.92 ms` cold including macOS `amfid`), DuckDB native SQL `9.90 ms` (`1.87x`), DuckDB PyArrow UDF `1,228.67 ms` (`231.7x` warm / `7.4x` cold), DuckDB Python scalar UDF `1,865.39 ms` (`351.8x`), max diff `1.19e-12`.
  - ARM64 Linux (`20` cores): WarpDB `ftlc` **`6.49 ms`** warm (`22.58 ms` compile, **`31.38 ms` cold total**), DuckDB native SQL `11.87 ms` (`1.83x`), DuckDB PyArrow UDF `1,527.89 ms` (`235.5x` warm / **`48.7x` cold**), DuckDB Python scalar UDF `2,885.61 ms` (`444.7x`), max diff `6.25e-13`.
- **Interactive Benchmark Explorer:** Regenerated `docs/benchmarks.html` for `v1.4.1` via `scripts/generate_benchmark_html.py`, adding the `v1.4` tiered tiny-table cold shootout (`4.84 ms` macOS / `4.24 ms` ARM64 Linux vs. DuckDB `9.23 ms` / `14.71 ms`), `20M`-row UDAF race, and updated `docs/milestones/` + `warpcc` links.
- **Version Alignment (`1.4.1`):** Synchronized across `pyproject.toml`, `src/warpdb/__init__.py`, `cpp/src/cli_main.cpp`, `cpp/src/pgwire.cpp`, `cpp/src/adbc_driver.cpp`, `cpp/src/runtime_exec.cpp` (`PRAGMA version`), `bindings/rust/Cargo.toml`, `bindings/node/package.json`, and `Formula/warpdb.rb`.

---

## 3. Dual-Platform Verification Matrix

| Gate | Apple Silicon macOS (18c) | ARM64 Linux (20c) |
| :--- | :--- | :--- |
| Compiler build (`-std=c++23 -O3 -Wall -Wextra -Werror`) | `ftlc`, `warpcc`, `clang++`: `0` warnings | `ftlc`, `warpcc`, `g++`: `0` warnings |
| Python + C ABI + ADBC + CLI + `pgwire` + Security `pytest` | **`710 / 710` PASS** (`0` failures) | **`709 / 709` applicable PASS** (`1` skipped: `psql` absent) |
| `warpcc` `[[warpdb::udf]]` plugin suite (`5da2606`) | **`31 / 31` attacks blocked**, `stage2 == stage3` bit-exact | **`31 / 31` attacks blocked** |
| Rust (`warpdb-rs`) & Node.js (`@warpdb/node`) | `cargo test` PASS; `npm run build && node --test` PASS | Verified via GitHub Actions Linux runners |
| Sanitizer audit (`scripts/run_sanitizer_audit.py`) | **`10 / 10` `UBSan` PASS** (`0` findings, `4.15 s`) | **`10 / 10` `ASan + UBSan + LSan` PASS** (`0` leaks/UB/ASan findings, `7.44 s`) |
| Isolated platform wheel (`scripts/build_wheel.py --verify`) | `warpdb-1.4.1-py3-none-macosx_26_0_arm64.whl` (`4,561,833 B`, `verified: true`) | `warpdb-1.4.1-py3-none-linux_aarch64.whl` (`4,596,435 B`, `verified: true`) |
| Locked prior `results/*.json` artifacts | Untouched (`0` diffs) | Untouched (`0` diffs) |

---

## 4. Residual Notes & Public-Flip Gate

- `CharlesScottBradley/warpdb` remains **PRIVATE** pending the user's explicit go-ahead to toggle public visibility on GitHub.
- `CharlesScottBradley/warpcc` (already public, MIT) carries the `udf_guard.cpp` hardening at commit `5da2606` with zero history rewrite.
- All prose files (`README.md`, `CHANGELOG.md`, `docs/benchmarks.html`, `docs/milestones/V1_4_1_VERDICT.md`) passed automated checks for zero em/en dashes, zero prose exclamation points, zero emojis, zero personal/local paths, and zero secret material.
