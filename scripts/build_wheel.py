"""Build and optionally smoke-test a self-contained WarpDB platform wheel in an isolated venv."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import venv
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent


def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def build_and_verify(
    out_dir: Path,
    *,
    verify: bool,
    rebuild: bool,
    keep_wheel: bool,
    owns_out_dir: bool = False,
) -> dict:
    out_dir.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    if rebuild:
        env["WARPDB_WHEEL_REBUILD"] = "1"

    subprocess.run(
        [sys.executable, "-m", "pip", "wheel", "--no-deps", "--no-build-isolation", "-w", str(out_dir), str(REPO_ROOT)],
        cwd=str(REPO_ROOT),
        env=env,
        check=True,
    )
    wheels = sorted(out_dir.glob("warpdb-*.whl"), key=lambda p: p.stat().st_mtime, reverse=True)
    if not wheels:
        raise RuntimeError(f"No warpdb wheel generated in {out_dir}")
    whl = wheels[0]

    info = {
        "wheel_name": whl.name,
        "size_bytes": whl.stat().st_size,
        "sha256": _sha256(whl),
        "verified": False,
    }

    if verify:
        with tempfile.TemporaryDirectory(prefix="warpdb_whl_test_") as td:
            vdir = Path(td) / "venv"
            # Reuse system-site-packages from current venv's numpy/pyarrow cleanly when offline
            builder = venv.EnvBuilder(with_pip=True, system_site_packages=False)
            builder.create(vdir)
            vpy = vdir / "bin" / "python"
            vcli = vdir / "bin" / "warpdb"

            # Link host venv's site-packages via a .pth file ONLY for third-party deps (numpy/pyarrow),
            # never exposing the repo's editable src/warpdb directory.
            host_sp = Path(sys.prefix) / "lib" / f"python{sys.version_info.major}.{sys.version_info.minor}" / "site-packages"
            venv_sp = vdir / "lib" / f"python{sys.version_info.major}.{sys.version_info.minor}" / "site-packages"
            subprocess.run(
                [str(vpy), "-m", "pip", "install", "--no-deps", "--force-reinstall", str(whl.resolve())],
                cwd=td,
                check=True,
            )
            # Provide numpy & pyarrow offline from host venv without exposing editable warpdb
            dep_shim = venv_sp / "_host_deps_shim"
            dep_shim.mkdir(exist_ok=True)
            for pkg in ("numpy", "pyarrow"):
                src_pkg = host_sp / pkg
                if src_pkg.exists():
                    os.symlink(src_pkg, dep_shim / pkg)
            for lib_d in host_sp.glob("*.libs"):
                os.symlink(lib_d, dep_shim / lib_d.name)
            (venv_sp / "z_offline_deps.pth").write_text(str(dep_shim) + "\n", encoding="utf-8")

            # Run strictly from td (outside REPO_ROOT!) and verify bundled _bin/ is loaded
            smoke_py = (
                "import pathlib, warpdb; "
                "lib = warpdb.native_lib_path(); "
                "cli = warpdb.native_cli_path(); "
                "adbc = warpdb.native_adbc_lib_path(); "
                "assert '_bin' in lib.parts, f'Expected wheel _bin lib, got {lib}'; "
                "assert '_bin' in cli.parts, f'Expected wheel _bin cli, got {cli}'; "
                "assert '_bin' in adbc.parts, f'Expected wheel _bin adbc, got {adbc}'; "
                "con = warpdb.connect(); "
                "cur = con.execute('SELECT ? * ? AS prod', [6, 7]); "
                "assert cur.fetchall() == [(42,)]; "
                "con.sql('CREATE TABLE wt (k INT, v DOUBLE)'); "
                "con.begin(); con.sql('INSERT INTO wt VALUES (1, 9.5)'); con.rollback(); "
                "assert con.execute('SELECT COUNT(*) FROM wt').fetchone() == (0,); "
                "con.close(); "
                "print('WHEEL_PYTHON_OK')"
            )
            res_py = subprocess.run([str(vpy), "-c", smoke_py], cwd=td, capture_output=True, text=True, check=True)
            assert "WHEEL_PYTHON_OK" in res_py.stdout, res_py.stdout

            res_ver = subprocess.run([str(vcli), "--version"], cwd=td, capture_output=True, text=True, check=True)
            assert "warpdb" in res_ver.stdout.lower(), res_ver.stdout

            res_sql = subprocess.run(
                [str(vcli), "--format", "csv", "-c", "SELECT 20 + 22 AS ans"],
                cwd=td,
                capture_output=True,
                text=True,
                check=True,
            )
            assert "42" in res_sql.stdout, res_sql.stdout
            info["verified"] = True

    if not keep_wheel:
        if owns_out_dir:
            shutil.rmtree(out_dir, ignore_errors=True)
        else:
            whl.unlink(missing_ok=True)
    return info


def main() -> int:
    ap = argparse.ArgumentParser(description="Build and verify a self-contained WarpDB platform wheel.")
    ap.add_argument("--out-dir", default="", help="Output directory (default: temporary dir cleaned up unless --keep)")
    ap.add_argument("--verify", action="store_true", help="Install and smoke-test wheel in an isolated temp venv")
    ap.add_argument("--rebuild", action="store_true", help="Force `make all` before wheel bundling")
    ap.add_argument("--keep", action="store_true", help="Keep built wheel artifact in --out-dir")
    args = ap.parse_args()

    if args.out_dir:
        out_dir = Path(args.out_dir).resolve()
        owns_out_dir = False
        keep = True if not args.verify else args.keep
    else:
        out_dir = Path(tempfile.mkdtemp(prefix="warpdb_wheel_out_"))
        owns_out_dir = True
        keep = args.keep

    info = build_and_verify(
        out_dir,
        verify=args.verify,
        rebuild=args.rebuild,
        keep_wheel=keep,
        owns_out_dir=owns_out_dir,
    )
    print(json.dumps(info, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
