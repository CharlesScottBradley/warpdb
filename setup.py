"""Setuptools build hook bundling native C++23 `libwarpdb` and `warpdb` CLI into platform wheels."""

from __future__ import annotations

import os
import platform
import shutil
import stat
import struct
import subprocess
from pathlib import Path

from setuptools import Distribution, setup
from setuptools.command.build_py import build_py as _build_py

try:
    from setuptools.command.bdist_wheel import bdist_wheel as _bdist_wheel
except ImportError:  # pragma: no cover
    from wheel.bdist_wheel import bdist_wheel as _bdist_wheel  # type: ignore[no-redef]


REPO_ROOT = Path(__file__).resolve().parent


def _binary_matches_host(path: Path) -> bool:
    """Verify an existing native binary matches the current OS and CPU architecture."""
    if not path.is_file():
        return False
    try:
        hdr = path.read_bytes()[:20]
    except OSError:
        return False
    if len(hdr) < 20:
        return False
    sys_name = platform.system()
    mach = platform.machine().lower()
    if sys_name == "Darwin":
        magic = struct.unpack("<I", hdr[:4])[0]
        # Universal (fat) Mach-O magic (big-endian 0xCAFEBABE / 0xCAFEBABF)
        if hdr[:4] in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
            return True
        if magic != 0xFEEDFACF:  # MH_MAGIC_64
            return False
        cputype = struct.unpack("<I", hdr[4:8])[0]
        if mach in ("arm64", "aarch64"):
            return cputype == 0x0100000C  # CPU_TYPE_ARM64
        if mach in ("x86_64", "amd64"):
            return cputype == 0x01000007  # CPU_TYPE_X86_64
        return True
    if sys_name == "Linux":
        if hdr[:4] != b"\x7fELF":
            return False
        endian = "<" if hdr[5] == 1 else ">"
        e_machine = struct.unpack(endian + "H", hdr[18:20])[0]
        if mach in ("x86_64", "amd64"):
            return e_machine == 62  # EM_X86_64
        if mach in ("aarch64", "arm64"):
            return e_machine == 183  # EM_AARCH64
        return True
    return True


def _sources_newer_than(artifacts: tuple[Path, Path, Path]) -> bool:
    try:
        oldest_art = min(p.stat().st_mtime for p in artifacts)
    except OSError:
        return True
    watched = [REPO_ROOT / "Makefile"]
    watched.extend((REPO_ROOT / "cpp" / "src").glob("*.cpp"))
    watched.extend((REPO_ROOT / "cpp" / "include" / "warpdb").glob("*.hpp"))
    watched.extend((REPO_ROOT / "cpp" / "include" / "warpdb").glob("*.h"))
    for src in watched:
        try:
            if src.stat().st_mtime > oldest_art:
                return True
        except OSError:
            continue
    return False


def _ensure_native_artifacts() -> tuple[Path, Path, Path]:
    ext = "dylib" if platform.system() == "Darwin" else "so"
    cli_p = REPO_ROOT / "build" / "warpdb"
    lib_p = REPO_ROOT / "build" / f"libwarpdb.{ext}"
    adbc_p = REPO_ROOT / "build" / f"libwarpdb_adbc.{ext}"
    artifacts = (cli_p, lib_p, adbc_p)

    force_rebuild = os.environ.get("WARPDB_WHEEL_REBUILD", "0") == "1"
    reuse_existing = os.environ.get("WARPDB_WHEEL_REUSE_BUILD", "0") == "1"
    all_present = all(p.is_file() for p in artifacts)
    arch_ok = all_present and all(_binary_matches_host(p) for p in artifacts)
    stale = not all_present or not arch_ok or (not reuse_existing and _sources_newer_than(artifacts))

    if force_rebuild or stale:
        env = os.environ.copy()
        if platform.system() == "Darwin" and "MACOSX_DEPLOYMENT_TARGET" not in env:
            mac_ver = platform.mac_ver()[0]
            try:
                host_major = int(mac_ver.split(".")[0]) if mac_ver else 14
            except ValueError:
                host_major = 14
            env["MACOSX_DEPLOYMENT_TARGET"] = f"{min(host_major, 14)}.0"
        if force_rebuild or (all_present and not arch_ok):
            subprocess.run(["make", "clean"], cwd=str(REPO_ROOT), env=env, check=True)
        jobs = max(1, os.cpu_count() or 4)
        subprocess.run(["make", f"-j{jobs}", "all"], cwd=str(REPO_ROOT), env=env, check=True)
    if not all(p.is_file() for p in artifacts):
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
    """Emit `py3-none-<platform>` wheels (C ABI shared library, Python-version independent).

    Note: On macOS, universal2 host Python tags are narrowed to the actual built arch
    (`arm64` or `x86_64`) and respect `MACOSX_DEPLOYMENT_TARGET`. On Linux, release
    workflows should run `auditwheel repair` to re-tag `linux_<arch>` wheels to a
    portable `manylinux_*` tag before PyPI publication.
    """

    def finalize_options(self) -> None:
        super().finalize_options()
        self.root_is_pure = False

    def get_tag(self) -> tuple[str, str, str]:
        _, _, plat = super().get_tag()
        if platform.system() == "Darwin":
            deploy = os.environ.get("MACOSX_DEPLOYMENT_TARGET", "").strip()
            if deploy and plat.startswith("macosx_"):
                parts = plat.split("_")
                if len(parts) >= 4:
                    dep_parts = deploy.split(".")
                    maj = dep_parts[0]
                    mn = dep_parts[1] if len(dep_parts) > 1 else "0"
                    plat = f"macosx_{maj}_{mn}_" + "_".join(parts[3:])
            if plat.endswith("_universal2"):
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
