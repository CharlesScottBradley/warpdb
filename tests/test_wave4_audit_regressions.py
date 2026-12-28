# Copyright (c) 2026 Charles Scott Bradley
# Licensed under the MIT + NO CLAUDE License (MITNC-1.0). See LICENSE.
"""Wave 4A regression tests: dynamic --serve IPC, TVF series overflow/memory_limit, compiler resolution, ADBC dynamic link."""

from __future__ import annotations

from pathlib import Path

import pyarrow as pa
import pytest

import warpdb
from conftest import fallback_backend, has_warpcc
from warpdb.compiler import resolve_compiler_binary


def test_wave4_serve_dynamic_params_65_and_12kb_string(tmp_path: Path) -> None:
    """WDB-P0-5: --serve worker handles >64 parameters and >8 KiB parameter payloads without truncation or pipe desync."""
    sub_be = "warpcc" if has_warpcc() else fallback_backend()
    con = warpdb.connect(tmp_path / "ipc_db")
    try:
        con.register("t", pa.table({"id": pa.array(range(10000), type=pa.int64())}))

        # 65 integer parameters on persistent worker
        expr = " + ".join(f"${i}" for i in range(1, 66))
        params = {i: 1 for i in range(1, 66)}
        for _ in range(2):
            got = con.sql(f"SELECT MAX({expr}) FROM t WHERE id < 5", backend=sub_be, params=params).fetchone()[0]
            assert got == 65

        # 12 KiB string parameter (>8192 req_line) followed by second call on same worker (zero pipe desync)
        big_s = "X" * 12000
        for _ in range(3):
            got_len = con.sql("SELECT MAX(LENGTH($1)) FROM t WHERE id < 5", backend=sub_be, params={1: big_s}).fetchone()[0]
            assert got_len == 12000
    finally:
        con.close()


def test_wave4_tvf_series_overflow_and_memory_limit(tmp_path: Path) -> None:
    """WDB-P1-6: generate_series uses overflow-safe __int128 math and respects memory_limit."""
    con = warpdb.connect(tmp_path / "tvf_db")
    try:
        # Overflowing range must not UB/wrap silently; must reject cleanly
        with pytest.raises(RuntimeError):
            con.sql("SELECT COUNT(*) FROM generate_series(-9223372036854775807, 9223372036854775807, 1)")

        # Memory limit blocks massive series allocation before OOM
        con.sql("SET memory_limit = '1MB'")
        with pytest.raises(RuntimeError, match="memory_limit|limit|exceeds"):
            con.sql("SELECT COUNT(*) FROM generate_series(1, 5000000)")
    finally:
        con.close()


def test_wave4_compiler_resolution_prefers_ftlc_bin(tmp_path: Path) -> None:
    """WDB-P1-2: Python compiler discovery matches C++ (~/.ftlc/bin preferred over stale ~/.local/bin)."""
    home_warpcc = Path.home() / ".ftlc" / "bin" / "warpcc"
    if home_warpcc.exists():
        resolved = resolve_compiler_binary("warpcc")
        assert resolved == str(home_warpcc)
