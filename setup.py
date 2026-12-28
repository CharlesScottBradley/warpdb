"""Setuptools build hook bundling native C++23 `libwarpdb` and `warpdb` CLI into platform wheels."""

from __future__ import annotations

import os
import platform
import shutil
import stat
import subprocess
from pathlib import Path

from setuptools import Distribution, setup
from setuptools.command.build_py import build_py as _build_py

try:
    from setuptools.command.bdist_wheel import bdist_wheel as _bdist_wheel
except ImportError:  # pragma: no cover
    from wheel.bdist_wheel import bdist_wheel as _bdist_wheel  # type: ignore[no-redef]


REPO_ROOT = Path(__file__).resolve().parent


def _ensure_native_artifacts() -> tuple[Path, Path, Path]:
    ext = "dylib" if platform.system() == "Darwin" else "so"
    cli_p = REPO_ROOT / "build" / "warpdb"
    lib_p = REPO_ROOT / "build" / f"libwarpdb.{ext}"
    adbc_p = REPO_ROOT / "build" / f"libwarpdb_adbc.{ext}"
    force_rebuild = os.environ.get("WARPDB_WHEEL_REBUILD", "0") == "1"
    if force_rebuild or not (cli_p.is_file() and lib_p.is_file() and adbc_p.is_file()):
        subprocess.run(["make", "all"], cwd=str(REPO_ROOT), check=True)
    if not (cli_p.is_file() and lib_p.is_file() and adbc_p.is_file()):
        raise FileNotFoundError(f"Expected native build artifacts at {cli_p}, {lib_p}, and {adbc_p}")
    return cli_p, lib_p, adbc_p


class WarpDBDistribution(Distribution):
    def has_ext_modules(self) -> bool:
        return True


class BuildPyWithNative(_build_py):
    def run(self) -> None:
        super().run()
        cli_p, lib_p, adbc_p = _ensure_native_artifacts()
        dest_dir = Path(self.build_lib) / "warpdb" / "_bin"
        dest_dir.mkdir(parents=True, exist_ok=True)
        for src in (cli_p, lib_p, adbc_p):
            dst = dest_dir / src.name
            shutil.copy2(src, dst)
            mode = dst.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH
            dst.chmod(mode)


class PlatformAbiNoneWheel(_bdist_wheel):
    """Emit `py3-none-<platform>` wheels (C ABI shared library, Python-version independent)."""

    def finalize_options(self) -> None:
        super().finalize_options()
        self.root_is_pure = False

    def get_tag(self) -> tuple[str, str, str]:
        _, _, plat = super().get_tag()
        if platform.system() == "Darwin" and plat.endswith("_universal2"):
            arch = platform.machine().lower()
            if arch in ("arm64", "x86_64"):
                plat = plat[: -len("universal2")] + arch
        return ("py3", "none", plat)


setup(
    distclass=WarpDBDistribution,
    cmdclass={
        "build_py": BuildPyWithNative,
        "bdist_wheel": PlatformAbiNoneWheel,
    },
)
