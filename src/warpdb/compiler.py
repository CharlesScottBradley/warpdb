"""Pluggable compiler backends (`ftlc`, `clang`, `gcc`), query cache, `--facts`, and `--diff-opt`."""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, List, Optional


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
        if env_bin and Path(env_bin).is_file():
            return env_bin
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
    raise ValueError(f"Unsupported WarpDB compiler backend: {backend!r} (expected 'ftlc', 'clang', or 'gcc')")


def default_backend() -> str:
    try:
        resolve_compiler_binary("ftlc")
        return "ftlc"
    except FileNotFoundError:
        for fb in ("clang", "gcc"):
            try:
                resolve_compiler_binary(fb)
                return fb
            except FileNotFoundError:
                continue
    raise FileNotFoundError("No supported C++ compiler found (ftlc, clang++, or g++)")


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

    if use_cache and output_path is None and bin_path.is_file():
        facts_obj = None
        if emit_facts and facts_path.is_file():
            try:
                facts_obj = json.loads(facts_path.read_text(encoding="utf-8"))
            except Exception:
                facts_obj = None
        if not emit_facts or facts_obj is not None or b != "ftlc":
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
    if b == "ftlc":
        cmd = [comp_bin, "-std=c++23", "-O3", "--diagnostics-format=json"]
        if emit_facts:
            cmd.append(f"--facts={facts_path}")
        cmd.extend([str(src_path), "-o", str(bin_path)])
    elif b == "clang":
        cmd = [comp_bin, "-std=c++20", "-O3", "-pthread", str(src_path), "-o", str(bin_path)]
    else:
        cmd = [comp_bin, "-std=c++20", "-O3", "-pthread", str(src_path), "-o", str(bin_path)]

    t0 = time.perf_counter()
    proc = subprocess.run(cmd, capture_output=True, text=True)
    compile_ms = (time.perf_counter() - t0) * 1000.0

    if proc.returncode != 0:
        diags: List[Dict[str, Any]] = []
        if b == "ftlc":
            for ln in proc.stderr.splitlines():
                ln = ln.strip()
                if ln.startswith("{") and ln.endswith("}"):
                    try:
                        diags.append(json.loads(ln))
                    except Exception:
                        pass
        msg = f"WarpDB compilation failed ({b}, exit {proc.returncode}):\n{proc.stderr.strip() or proc.stdout.strip()}"
        raise CompileError(msg, diagnostics=diags)

    facts_obj = None
    if emit_facts and b == "ftlc" and facts_path.is_file():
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


def verify_ftlc_diff_opt(source_path: Path, run_args: List[str]) -> Tuple[bool, str]:
    """Run FTLC's built-in `--diff-opt` (`-O0` vs `-O3`) UB verification on a generated query."""
    comp_bin = resolve_compiler_binary("ftlc")
    cmd = [comp_bin, "-std=c++23", "--diff-opt", str(source_path), "--"] + list(run_args)
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode == 0:
        return True, (proc.stdout + proc.stderr).strip()
    return False, (proc.stdout + "\n" + proc.stderr).strip()
