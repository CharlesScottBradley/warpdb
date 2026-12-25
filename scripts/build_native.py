"""Build helper for WarpDB native C++23 CLI (`build/warpdb`) and C ABI library (`build/libwarpdb.*`)."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    subprocess.run(["make", "all"], cwd=str(root), check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
