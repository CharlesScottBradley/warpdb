"""Pluggable compiler backends (`ftlc`, `warpcc`, `clang`, `gcc`), query cache, `--facts`, and `--diff-opt`."""

from __future__ import annotations

import os
import shutil
import subprocess
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


class CompileError(RuntimeError):
    def __init__(self, message: str, diagnostics: Optional[List[Dict[str, Any]]] = None) -> None:
        super().__init__(message)
        self.diagnostics = diagnostics or []


@dataclass
class CompileArtifact:
    binary_path: Path
    source_path: Path
    backend: str
    compile_ms: float
    cache_hit: bool
    binary_bytes: int
    facts: Optional[Dict[str, Any]] = None


def resolve_compiler_binary(backend: str) -> str:
    b = backend.strip().lower()
    if b == "ftlc":
        env_bin = os.environ.get("WARPDB_FTLC_BIN") or os.environ.get("FTLC")
        if env_bin is not None:
            if env_bin and Path(env_bin).is_file() and os.access(env_bin, os.X_OK):
                return env_bin
            raise FileNotFoundError(
                f"Configured FTLC binary not executable ({env_bin!r}). "
                "Unset WARPDB_FTLC_BIN/FTLC or pass backend='clang' or backend='gcc'."
            )
        home_bin = Path.home() / ".ftlc" / "bin" / "ftlc"
        if home_bin.is_file():
            return str(home_bin)
        found = shutil.which("ftlc")
        if found:
            return found
        raise FileNotFoundError(
            "FTLC binary not found in $WARPDB_FTLC_BIN, ~/.ftlc/bin/ftlc, or PATH. "
            "Install FTLC or pass backend='clang' or backend='gcc'."
        )
    if b == "warpcc":
        env_bin = os.environ.get("WARPDB_WARPCC_BIN") or os.environ.get("WARPCC_BIN") or os.environ.get("WARPCC")
        if env_bin is not None:
            if env_bin and Path(env_bin).is_file() and os.access(env_bin, os.X_OK):
                return env_bin
            raise FileNotFoundError(
                f"Configured warpcc binary not executable ({env_bin!r}). "
                "Unset WARPDB_WARPCC_BIN/WARPCC_BIN/WARPCC or pass backend='ftlc', 'clang', or 'gcc'."
            )
        found = shutil.which("warpcc")
        if found:
            return found
        for cand in (
            Path.home() / ".ftlc" / "bin" / "warpcc",
            Path.home() / ".local" / "bin" / "warpcc",
            Path.home() / "warpcc" / "warpcc",
        ):
            if cand.is_file() and os.access(cand, os.X_OK):
                return str(cand)
        raise FileNotFoundError(
            "warpcc binary not found in $WARPCC_BIN, PATH, ~/.ftlc/bin/warpcc, or ~/.local/bin/warpcc."
        )
    if b in ("clang", "clang++"):
        found = shutil.which("clang++")
        if not found:
            raise FileNotFoundError("clang++ not found in PATH")
        return found
    if b in ("gcc", "g++"):
        found = shutil.which("g++")
        if not found:
            raise FileNotFoundError("g++ not found in PATH")
        return found
    raise ValueError(f"Unsupported WarpDB compiler backend: {backend!r} (expected 'ftlc', 'warpcc', 'clang', or 'gcc')")


def default_backend() -> str:
    try:
        resolve_compiler_binary("ftlc")
        return "ftlc"
    except FileNotFoundError:
        for fb in ("warpcc", "clang", "gcc"):
            try:
                resolve_compiler_binary(fb)
                return fb
            except FileNotFoundError:
                continue
    raise FileNotFoundError("No supported C++ compiler found (ftlc, warpcc, clang++, or g++)")


def verify_ftlc_diff_opt(source_path: Path, run_args: List[str], *, backend: str = "ftlc") -> Tuple[bool, str]:
    """Run FTLC/warpcc's built-in `--diff-opt` (`-O0` vs `-O3`) UB verification on a generated query."""
    comp_bin = resolve_compiler_binary(backend)
    cmd = [comp_bin, "-std=c++23", "--diff-opt", str(source_path), "--"] + list(run_args)
    proc = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True)
    if proc.returncode == 0:
        return True, (proc.stdout + proc.stderr).strip()
    return False, (proc.stdout + "\n" + proc.stderr).strip()
