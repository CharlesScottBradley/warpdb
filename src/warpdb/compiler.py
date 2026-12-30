"""Pluggable compiler backends (`ftlc`, `warpcc`, `clang`, `gcc`), query cache, `--facts`, and `--diff-opt`."""

from __future__ import annotations

import ctypes
import os
import platform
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


def _is_executable_file(path: str | Path) -> bool:
    if not path:
        return False
    p = Path(path)
    return p.is_file() and os.access(p, os.X_OK)


def resolve_compiler_binary(backend: str) -> str:
    b = backend.strip().lower()
    if b == "ftlc":
        for var in ("WARPDB_FTLC_BIN", "FTLC"):
            if var in os.environ:
                env_bin = os.environ[var]
                if _is_executable_file(env_bin):
                    return env_bin
                raise FileNotFoundError(
                    f"Configured {var} binary not executable ({env_bin!r}). "
                    "Unset WARPDB_FTLC_BIN/FTLC or pass backend='clang' or backend='gcc'."
                )
        home_bin = Path.home() / ".ftlc" / "bin" / "ftlc"
        if _is_executable_file(home_bin):
            return str(home_bin)
        found = shutil.which("ftlc")
        if found and _is_executable_file(found):
            return found
        local_bin = Path.home() / ".local" / "bin" / "ftlc"
        if _is_executable_file(local_bin):
            return str(local_bin)
        raise FileNotFoundError(
            "FTLC binary not found in $WARPDB_FTLC_BIN, $FTLC, ~/.ftlc/bin/ftlc, PATH, or ~/.local/bin/ftlc. "
            "Install FTLC or pass backend='clang' or backend='gcc'."
        )
    if b in ("warpcc", "warpcc-jit", "jit"):
        for var in ("WARPDB_WARPCC_BIN", "WARPCC_BIN", "WARPCC"):
            if var in os.environ:
                env_bin = os.environ[var]
                if _is_executable_file(env_bin):
                    return env_bin
                raise FileNotFoundError(
                    f"Configured {var} binary not executable ({env_bin!r}). "
                    "Unset WARPDB_WARPCC_BIN/WARPCC_BIN/WARPCC or pass backend='ftlc', 'clang', or 'gcc'."
                )
        home_bin = Path.home() / ".ftlc" / "bin" / "warpcc"
        if _is_executable_file(home_bin):
            return str(home_bin)
        found = shutil.which("warpcc")
        if found and _is_executable_file(found):
            return found
        for cand in (
            Path.home() / ".local" / "bin" / "warpcc",
            Path.home() / "warpcc" / "warpcc",
        ):
            if _is_executable_file(cand):
                return str(cand)
        raise FileNotFoundError(
            "warpcc binary not found in $WARPDB_WARPCC_BIN, $WARPCC_BIN, $WARPCC, ~/.ftlc/bin/warpcc, PATH, or ~/.local/bin/warpcc."
        )
    if b in ("clang", "clang++"):
        found = shutil.which("clang++")
        if not found or not _is_executable_file(found):
            raise FileNotFoundError("clang++ not found in PATH")
        return found
    if b in ("gcc", "g++"):
        found = shutil.which("g++")
        if not found or not _is_executable_file(found):
            raise FileNotFoundError("g++ not found in PATH")
        return found
    raise ValueError(
        f"Unsupported WarpDB compiler backend: {backend!r} (expected 'warpcc-jit', 'jit', 'ftlc', 'warpcc', 'clang', or 'gcc')"
    )


def has_libwarpcc() -> bool:
    """Return True when both `warpcc` and `libwarpcc.{dylib,so}` are available for in-process JIT."""
    try:
        wbin = resolve_compiler_binary("warpcc")
    except FileNotFoundError:
        return False
    lib_name = "libwarpcc.dylib" if platform.system() == "Darwin" else "libwarpcc.so"
    env_lib = os.environ.get("WARPCC_JIT_LIB")
    if env_lib is not None:
        if not env_lib or not Path(env_lib).is_file():
            return False
        cands = [env_lib]
    else:
        wdir = Path(wbin).resolve().parent
        cands = [
            str(wdir.parent / "lib" / lib_name),
            str(wdir / lib_name),
            str(Path.home() / ".ftlc" / "lib" / lib_name),
            str(Path.home() / ".local" / "lib" / lib_name),
            lib_name,
        ]
    for p in cands:
        if "/" in p and not Path(p).is_file():
            continue
        try:
            lib = ctypes.CDLL(p)
            abi_fn = getattr(lib, "warpcc_jit_abi_version", None)
            if abi_fn is None:
                continue
            abi_fn.restype = ctypes.c_uint32
            if int(abi_fn()) != 1:
                continue
            if (
                hasattr(lib, "warpcc_jit_opts_init")
                and hasattr(lib, "warpcc_jit_create")
                and hasattr(lib, "warpcc_jit_load_blob")
            ):
                return True
        except OSError:
            continue
    return False


def default_backend() -> str:
    if has_libwarpcc():
        return "warpcc-jit"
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
    raise FileNotFoundError("No supported C++ compiler found (warpcc-jit, ftlc, warpcc, clang++, or g++)")


def verify_ftlc_diff_opt(source_path: Path, run_args: List[str], *, backend: str = "ftlc") -> Tuple[bool, str]:
    """Run FTLC/warpcc's built-in `--diff-opt` (`-O0` vs `-O3`) UB verification on a generated query."""
    comp_bin = resolve_compiler_binary(backend)
    cmd = [comp_bin, "-std=c++23", "--diff-opt", str(source_path), "--"] + list(run_args)
    proc = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True)
    if proc.returncode == 0:
        return True, (proc.stdout + proc.stderr).strip()
    return False, (proc.stdout + "\n" + proc.stderr).strip()
