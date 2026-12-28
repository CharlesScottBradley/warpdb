"""Command-line entry point for WarpDB (delegates to bundled native C++23 CLI when available)."""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path
from typing import List, Optional

from .native import native_cli_path
from .runtime import connect


def _parse_table_args(pairs: List[str]) -> List[tuple[str, str]]:
    out = []
    for item in pairs:
        if "=" not in item:
            raise ValueError(f"--table expects NAME=PATH, got {item!r}")
        k, v = item.split("=", 1)
        out.append((k.strip(), v.strip()))
    return out


def main(argv: Optional[List[str]] = None) -> int:
    raw_args = list(sys.argv[1:] if argv is None else argv)
    cli_bin = native_cli_path()

    # Handle Python-hosted Arrow Flight server subcommand
    if raw_args and raw_args[0] == "flight":
        fp = argparse.ArgumentParser(prog="warpdb flight", description="Start WarpDB Arrow Flight gRPC server.")
        fp.add_argument("--host", default="127.0.0.1")
        fp.add_argument("--port", type=int, default=8815)
        fp.add_argument("--db", default=None, help="Persistent WarpDB directory (omit for temporary in-memory DB)")
        fp.add_argument("--backend", default=None, choices=["warpcc-jit", "jit", "ftlc", "warpcc", "clang", "gcc"])
        fp.add_argument("--threads", type=int, default=None)
        fp.add_argument(
            "--auth-token-env",
            default=None,
            help="Environment variable name containing the Bearer auth token (defaults to WARPDB_FLIGHT_TOKEN)",
        )
        fp.add_argument(
            "--allow-local-io",
            action=argparse.BooleanOptionalAction,
            default=False,
            help="Allow local filesystem reads/writes on the Flight server (default: disabled)",
        )
        fp.add_argument(
            "--udf-policy",
            default="off",
            choices=["off", "checked", "unrestricted"],
            help="Inline C++ UDF/UDAF compilation policy (default: off)",
        )
        fargs = fp.parse_args(raw_args[1:])
        auth_token: Optional[str] = None
        if fargs.auth_token_env is not None:
            auth_token = os.environ.get(fargs.auth_token_env)
            if not auth_token:
                print(
                    f"warpdb flight: environment variable {fargs.auth_token_env!r} is unset or empty",
                    file=sys.stderr,
                )
                return 2
        from .flight import serve_flight

        serve_flight(
            host=fargs.host,
            port=fargs.port,
            db_dir=fargs.db,
            backend=fargs.backend,
            threads=fargs.threads,
            udf_policy=fargs.udf_policy,
            auth_token=auth_token,
            allow_local_io=bool(fargs.allow_local_io),
        )
        return 0

    # Delegate directly to the native C++23 binary unless invoking the Python `run` subcommand
    if cli_bin.is_file() and (not raw_args or raw_args[0] != "run"):
        proc = subprocess.run([str(cli_bin), *raw_args], env=os.environ.copy())
        return int(proc.returncode)

    parser = argparse.ArgumentParser(prog="warpdb", description="FTLC-powered compiled analytical SQL engine.")
    sub = parser.add_subparsers(dest="cmd", required=True)

    for name in ("run", "compile", "explain"):
        sp = sub.add_parser(name)
        sp.add_argument("sql_or_file", help="SQL query string or path to a .sql file")
        sp.add_argument("--table", action="append", default=[], help="Register table NAME=PATH (.warpdb dir, .parquet, or .csv)")
        sp.add_argument("--backend", default=None, choices=["warpcc-jit", "jit", "ftlc", "warpcc", "clang", "gcc"])
        if name == "compile":
            sp.add_argument("-o", "--output", required=True, help="Output standalone executable path")
            sp.add_argument("--no-bake-paths", action="store_true", help="Do not bake default table paths into binary")
        if name == "explain":
            sp.add_argument("--analyze", action="store_true", help="Run EXPLAIN ANALYZE with FTLC --facts")

    args = parser.parse_args(raw_args)
    q_raw = args.sql_or_file
    if Path(q_raw).is_file():
        sql_text = Path(q_raw).read_text(encoding="utf-8")
    else:
        sql_text = q_raw

    with connect(backend=args.backend) as con:
        for tname, tpath in _parse_table_args(args.table):
            con.register(tname, tpath)

        if args.cmd == "compile":
            art, _ = con.compile_standalone(
                sql_text,
                args.output,
                backend=args.backend,
                bake_table_paths=not args.no_bake_paths,
            )
            print(
                f"compiled {art.binary_path} ({art.binary_bytes / 1024:.1f} KB, "
                f"backend={art.backend}, compile_ms={art.compile_ms:.2f})"
            )
            return 0

        if args.cmd == "explain":
            prefix = "EXPLAIN ANALYZE " if args.analyze else "EXPLAIN "
            res = con.sql(prefix + sql_text, backend=args.backend)
            print(res.fetchone()[0])
            return 0

        res = con.sql(sql_text, backend=args.backend)
        tbl = res.arrow()
        print(",".join(tbl.column_names))
        for row in res.fetchall():
            print(",".join("NULL" if v is None else str(v) for v in row))
        print(
            f"# rows={res.num_rows} backend={res.stats.backend} "
            f"compile_ms={res.stats.compile_ms:.2f} exec_ms={res.stats.exec_ms:.2f}",
            file=sys.stderr,
        )
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
