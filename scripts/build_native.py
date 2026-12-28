"""Build helper for WarpDB native C++23 CLI (`build/warpdb`) and C ABI library (`build/libwarpdb.*`)."""

from __future__ import annotations

import argparse
import os
import subprocess
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser(description="Build WarpDB native C++23 CLI and shared library.")
    parser.add_argument(
        "target",
        nargs="?",
        default="all",
        choices=["all", "cli", "lib", "adbc", "asan", "ubsan", "clean"],
    )
    parser.add_argument("--ftlc", default=None, help="Explicit path to ftlc binary (or empty/nonexistent for C++ fallback)")
    parser.add_argument("--cxx", default=None, help="Override C++23 compiler (clang++ or g++)")
    parser.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4, help="Parallel make jobs")
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    cmd = ["make"]
    if args.target != "clean" and args.jobs > 1:
        cmd.append(f"-j{args.jobs}")
    cmd.append(args.target)
    if args.ftlc is not None:
        cmd.append(f"FTLC={args.ftlc}")
    if args.cxx is not None:
        cmd.append(f"CXX_SHARED={args.cxx}")
    subprocess.run(cmd, cwd=str(root), env=os.environ.copy(), check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
