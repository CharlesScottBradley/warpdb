"""Pluggable compiler backends (`ftlc`, `warpcc`, `clang`, `gcc`), query cache, `--facts`, and `--diff-opt`."""

from __future__ import annotations

import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple


def spawn_capture(cmd: Sequence[str], *, capture_stdout: bool = False) -> Tuple[int, str, str]:
    """Run a child executable without `fork()` via `os.posix_spawn()` to avoid macOS page-table copies."""
    if not (hasattr(os, "posix_spawn") and hasattr(os, "POSIX_SPAWN_OPEN")):
        proc = subprocess.run(list(cmd), capture_output=True, text=True)
        return proc.returncode, proc.stdout, proc.stderr

    exe = cmd[0]
    if not os.path.isabs(exe):
        exe = shutil.which(exe) or exe

    err_fd, err_path = tempfile.mkstemp(prefix="warpdb_err_")
    os.close(err_fd)
    out_path: Optional[str] = None
    if capture_stdout:
        out_fd, out_path = tempfile.mkstemp(prefix="warpdb_out_")
        os.close(out_fd)

    flags = os.O_WRONLY | os.O_CREAT | os.O_TRUNC
    actions = [
        (os.POSIX_SPAWN_OPEN, 2, err_path, flags, 0o600),
        (os.POSIX_SPAWN_OPEN, 1, out_path if out_path is not None else os.devnull, flags, 0o600),
    ]
    try:
        pid = os.posix_spawn(exe, list(cmd), os.environ, file_actions=actions)
        _, status = os.waitpid(pid, 0)
        rc = os.waitstatus_to_exitcode(status)
        stdout_s = Path(out_path).read_text(encoding="utf-8", errors="replace") if out_path is not None else ""
        stderr_s = Path(err_path).read_text(encoding="utf-8", errors="replace") if rc != 0 else ""
        return rc, stdout_s, stderr_s
    finally:
        try:
            os.unlink(err_path)
        except OSError:
            pass
        if out_path is not None:
            try:
                os.unlink(out_path)
            except OSError:
                pass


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
        for cand in (Path.home() / ".local" / "bin" / "warpcc", Path.home() / "warpcc" / "warpcc"):
            if cand.is_file() and os.access(cand, os.X_OK):
                return str(cand)
        raise FileNotFoundError(
            "warpcc binary not found in $WARPCC_BIN, PATH, or ~/.local/bin/warpcc."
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


def compile_cpp_source(
    cpp_source: str,
    *,
    cache_dir: Path,
    backend: str = "ftlc",
    use_cache: bool = True,
    emit_facts: bool = False,
    output_path: Optional[Path] = None,
) -> CompileArtifact:
    """Compile generated C++23 query source into a standalone executable."""
    cache_dir.mkdir(parents=True, exist_ok=True)
    comp_bin = resolve_compiler_binary(backend)
    b = backend.strip().lower()
    if b == "clang++":
        b = "clang"
    elif b == "g++":
        b = "gcc"

    key_hash = hashlib.sha256(f"{b}|{comp_bin}|{cpp_source}".encode("utf-8")).hexdigest()[:24]
    src_path = cache_dir / f"q_{key_hash}.cpp"
    bin_path = output_path if output_path is not None else (cache_dir / f"q_{key_hash}_{b}.bin")
    facts_path = cache_dir / f"q_{key_hash}_{b}.facts.json"

    is_ftl = b in ("ftlc", "warpcc")
    if use_cache and output_path is None and bin_path.is_file():
        facts_obj = None
        if emit_facts and facts_path.is_file():
            try:
                facts_obj = json.loads(facts_path.read_text(encoding="utf-8"))
            except Exception:
                facts_obj = None
        if not emit_facts or facts_obj is not None or not is_ftl:
            return CompileArtifact(
                binary_path=bin_path,
                source_path=src_path,
                backend=b,
                compile_ms=0.0,
                cache_hit=True,
                binary_bytes=int(bin_path.stat().st_size),
                facts=facts_obj,
            )

    src_path.write_text(cpp_source, encoding="utf-8")
    if output_path is not None:
        output_path.parent.mkdir(parents=True, exist_ok=True)

    cmd: List[str]
    if is_ftl:
        cmd = [comp_bin, "-std=c++23", "-O3", "--diagnostics-format=json"]
        if b == "warpcc":
            cmd.append("-ffp-contract=on")
        if b == "warpcc" and output_path is None and sys.platform == "linux" and platform.machine() in ("aarch64", "arm64"):
            cmd.append("-march=native")
        elif output_path is None and sys.platform == "linux" and platform.machine() in ("x86_64", "amd64"):
            cmd.append("-march=native")
        if emit_facts:
            cmd.append(f"--facts={facts_path}")
        cmd.extend([str(src_path), "-o", str(bin_path)])
    elif b == "clang":
        cmd = [comp_bin, "-std=c++20", "-O3", "-pthread", str(src_path), "-o", str(bin_path)]
    else:
        cmd = [comp_bin, "-std=c++20", "-O3", "-pthread", str(src_path), "-o", str(bin_path)]

    t0 = time.perf_counter()
    rc, stdout_s, stderr_s = spawn_capture(cmd, capture_stdout=False)
    compile_ms = (time.perf_counter() - t0) * 1000.0

    if rc != 0:
        diags: List[Dict[str, Any]] = []
        if is_ftl:
            for ln in stderr_s.splitlines():
                ln = ln.strip()
                if ln.startswith("{") and ln.endswith("}"):
                    try:
                        diags.append(json.loads(ln))
                    except Exception:
                        pass
        msg = f"WarpDB compilation failed ({b}, exit {rc}):\n{stderr_s.strip() or stdout_s.strip()}"
        raise CompileError(msg, diagnostics=diags)

    facts_obj = None
    if emit_facts and is_ftl and facts_path.is_file():
        try:
            facts_obj = json.loads(facts_path.read_text(encoding="utf-8"))
        except Exception:
            facts_obj = None

    return CompileArtifact(
        binary_path=bin_path,
        source_path=src_path,
        backend=b,
        compile_ms=compile_ms,
        cache_hit=False,
        binary_bytes=int(bin_path.stat().st_size),
        facts=facts_obj,
    )


def verify_ftlc_diff_opt(source_path: Path, run_args: List[str], *, backend: str = "ftlc") -> Tuple[bool, str]:
    """Run FTLC/warpcc's built-in `--diff-opt` (`-O0` vs `-O3`) UB verification on a generated query."""
    comp_bin = resolve_compiler_binary(backend)
    cmd = [comp_bin, "-std=c++23", "--diff-opt", str(source_path), "--"] + list(run_args)
    proc = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True)
    if proc.returncode == 0:
        return True, (proc.stdout + proc.stderr).strip()
    return False, (proc.stdout + "\n" + proc.stderr).strip()
