"""Shared pytest helpers for cross-platform compiler backend availability."""

from __future__ import annotations

import platform
from typing import List

from warpdb.compiler import default_backend as _default_backend
from warpdb.compiler import resolve_compiler_binary


def fallback_backend() -> str:
    return "clang" if platform.system() == "Darwin" else "gcc"


def has_ftlc() -> bool:
    try:
        resolve_compiler_binary("ftlc")
        return True
    except FileNotFoundError:
        return False


def has_warpcc() -> bool:
    try:
        resolve_compiler_binary("warpcc")
        return True
    except FileNotFoundError:
        return False


def default_backend() -> str:
    return _default_backend()


def available_parity_backends() -> List[str]:
    fb = fallback_backend()
    if has_ftlc():
        return ["ftlc", fb]
    return [fb]
