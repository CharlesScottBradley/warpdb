"""Execution runtime, zero-copy result reader, EXPLAIN / EXPLAIN ANALYZE, and DuckDB-like Connection API."""

from __future__ import annotations

import atexit
from collections import OrderedDict
import json
import os
import re
import signal
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple, Union

import numpy as np
import pyarrow as pa
import sqlglot
from sqlglot import exp

from .codegen import generate_query_cpp
from .compiler import CompileArtifact, compile_cpp_source, default_backend, spawn_capture
from .planner import OutputCol, QueryPlan, SQLPlanner, parse_date_literal
from .storage import TableHandle, ingest_object, write_arrow_table
from .types import WarpType, warp_to_arrow
from .udf import CppUdfSpec, make_udf_spec, try_parse_create_cpp_function


@dataclass
class ExecutionStats:
    backend: str
    compile_ms: float
    exec_ms: float
    wall_exec_ms: float
    cold_total_ms: float
    cache_hit: bool
    binary_bytes: int
    rows_returned: int
    row_groups_total: int
    row_groups_scanned: int
    row_groups_pruned: int
    facts: Optional[Dict[str, Any]] = None


class QueryResult:
    """Ergonomic result wrapper supporting `.arrow()`, `.df()`, `.pl()`, `.fetchall()`, and `.stats`."""

    def __init__(self, table: pa.Table, stats: ExecutionStats, plan: Optional[QueryPlan] = None) -> None:
        self._table = table
        self.stats = stats
        self.plan = plan

    def arrow(self) -> pa.Table:
        return self._table

    def to_arrow(self) -> pa.Table:
        return self._table

    def df(self) -> Any:
        return self._table.to_pandas()

    def pl(self) -> Any:
        import polars as pl

        return pl.from_arrow(self._table)

    def fetchall(self) -> List[Tuple[Any, ...]]:
        if self._table.num_rows == 0:
            return []
        cols = [self._table.column(i).to_pylist() for i in range(self._table.num_columns)]
        return list(zip(*cols))

    def fetchone(self) -> Optional[Tuple[Any, ...]]:
        rows = self.fetchall()
        return rows[0] if rows else None

    @property
    def num_rows(self) -> int:
        return int(self._table.num_rows)

    def __repr__(self) -> str:
        return (
            f"QueryResult(rows={self.num_rows}, cols={self._table.column_names}, "
            f"backend={self.stats.backend!r}, compile_ms={self.stats.compile_ms:.2f}, "
            f"exec_ms={self.stats.exec_ms:.2f})"
        )


def _read_result_dir(out_dir: Path, visible_outputs: List[OutputCol]) -> Tuple[pa.Table, float]:
    meta = json.loads((out_dir / "result.meta.json").read_text(encoding="utf-8"))
    n_rows = int(meta["num_rows"])
    exec_ms = float(meta["exec_ms"])
    arrays: List[pa.Array] = []
    names: List[str] = []

    for i, out_col in enumerate(visible_outputs):
        names.append(out_col.name)
        dt = out_col.expr.dtype
        if n_rows == 0:
            arrays.append(pa.array([], type=warp_to_arrow(dt)))
            continue
        raw = np.fromfile(out_dir / f"out_{i}.data.bin", dtype=dt.np_dtype, count=n_rows)
        mask: Optional[np.ndarray] = None
        if out_col.expr.nullable:
            valid = np.fromfile(out_dir / f"out_{i}.valid.bin", dtype=np.uint8, count=n_rows)
            mask = valid == 0
        if dt is WarpType.DICT_STRING:
            dict_arr = pa.array(list(out_col.dict_values), type=pa.string())
            idx_arr = pa.array(raw, mask=mask, type=pa.int32())
            arrays.append(pa.DictionaryArray.from_arrays(idx_arr, dict_arr).cast(pa.string()))
        elif dt is WarpType.BOOL:
            arrays.append(pa.array(raw.astype(np.bool_), mask=mask, type=pa.bool_()))
        elif dt is WarpType.DATE32:
            arrays.append(pa.array(raw, mask=mask, type=pa.int32()).cast(pa.date32()))
        else:
            arrays.append(pa.array(raw, mask=mask))

    return pa.Table.from_arrays(arrays, names=names), exec_ms


def _format_param_cli(pidx: int, val: Any, ptype: WarpType, plan: QueryPlan) -> List[str]:
    if ptype is WarpType.DATE32 and isinstance(val, str):
        val = parse_date_literal(val)
    elif ptype is WarpType.DICT_STRING and isinstance(val, str):
        # Resolve string value against referenced dict column
        code = -1
        for c in plan.probe_cols_used + plan.build_cols_used:
            if c.dtype is WarpType.DICT_STRING and val in c.dict_values:
                code = c.dict_values.index(val)
                break
        val = code
    return [f"--p{pidx}", str(val)]


def format_explain(plan: QueryPlan, stats: Optional[ExecutionStats] = None) -> str:
    lines: List[str] = []
    lines.append("WarpDB Physical Execution Plan")
    lines.append(f"  Probe Table: {plan.probe_table.name} ({plan.probe_table.num_rows:,} rows)")
    lines.append(f"  Pruned Probe Cols: {[c.name for c in plan.probe_cols_used]}")
    zm = plan.zone_maps
    lines.append(
        f"  Zone Maps: {zm.active_row_groups}/{zm.total_row_groups} row groups scanned "
        f"({zm.pruned_row_groups} pruned)"
    )
    if plan.join is not None:
        jp = plan.join
        jmode = (
            f"PERFECT HASH JOIN (span={jp.perfect_join_range[1] - jp.perfect_join_range[0] + 1:,})"
            if jp.perfect_join_range is not None
            else f"HASH JOIN (bloom_pushdown={jp.use_bloom_filter})"
        )
        lines.append(
            f"  Join: {jp.join_type} {jmode} build={jp.build_table.name} ({jp.build_table.num_rows:,} rows, "
            f"swapped={jp.swapped})"
        )
        lines.append(f"  Pruned Build Cols: {[c.name for c in plan.build_cols_used]}")
    if plan.is_aggregate:
        mode = (
            f"Direct-Indexed Dense Array Agg (span={plan.dense_agg_range[1] - plan.dense_agg_range[0] + 1:,})"
            if plan.dense_agg_range is not None
            else (
                "Radix-Partitioned Parallel HashAgg (64 parts)"
                if plan.use_radix_agg
                else ("Thread-Local Open-Addressed HashAgg" if plan.group_keys else "Global Parallel Agg")
            )
        )
        lines.append(
            f"  Aggregation: {mode} (keys={len(plan.group_keys)}, aggs={len(plan.aggregates)}, est_groups={plan.est_groups:,})"
        )
    if plan.udfs_used:
        lines.append(f"  Inline C++23 UDFs: {[u.name for u in plan.udfs_used]}")
    if plan.order_by:
        sort_mode = (
            f"Top-N Heap (k={plan.limit + plan.offset})"
            if (plan.limit is not None and plan.limit + plan.offset <= 4096)
            else "Full Sort"
        )
        lines.append(f"  Sort: {sort_mode}")
    if stats is not None:
        lines.append("Execution Telemetry (EXPLAIN ANALYZE)")
        lines.append(
            f"  Backend: {stats.backend} | Compile: {stats.compile_ms:.2f} ms (cache_hit={stats.cache_hit}) | "
            f"Exec: {stats.exec_ms:.2f} ms (wall={stats.wall_exec_ms:.2f} ms) | Binary: {stats.binary_bytes / 1024:.1f} KB"
        )
        if stats.facts and "functions" in stats.facts:
            user_fns = [f for f in stats.facts["functions"] if not f.get("runtime")]
            tot_bytes = sum(int(f.get("code_bytes", 0)) for f in user_fns)
            tot_ir_b = sum(int(f.get("ir_before", 0)) for f in user_fns)
            tot_ir_a = sum(int(f.get("ir_after", 0)) for f in user_fns)
            tot_spills = sum(int(f.get("spill_slots", 0)) for f in user_fns)
            lines.append(
                f"  FTLC --facts: user_fns={len(user_fns)}, ir={tot_ir_b}->{tot_ir_a}, "
                f"code_bytes={tot_bytes}, spill_slots={tot_spills}"
            )
    return "\n".join(lines)


class _PersistentWorker:
    """Zero-fork persistent `--serve` query worker keeping column mmap PTEs hot across warm queries."""

    def __init__(self, cmd: List[str]) -> None:
        self.pid: Optional[int] = None
        self._in_f: Any = None
        self._out_f: Any = None
        if hasattr(os, "posix_spawn") and hasattr(os, "POSIX_SPAWN_DUP2"):
            r_in, w_in = os.pipe()
            r_out, w_out = os.pipe()
            actions = [
                (os.POSIX_SPAWN_DUP2, r_in, 0),
                (os.POSIX_SPAWN_DUP2, w_out, 1),
                (os.POSIX_SPAWN_CLOSE, r_in),
                (os.POSIX_SPAWN_CLOSE, w_in),
                (os.POSIX_SPAWN_CLOSE, r_out),
                (os.POSIX_SPAWN_CLOSE, w_out),
            ]
            try:
                self.pid = os.posix_spawn(cmd[0], cmd, os.environ, file_actions=actions)
            except Exception:
                for fd in (r_in, w_in, r_out, w_out):
                    os.close(fd)
                raise
            os.close(r_in)
            os.close(w_out)
            self._in_f = os.fdopen(w_in, "w", encoding="utf-8", buffering=1)
            self._out_f = os.fdopen(r_out, "r", encoding="utf-8", buffering=1)
        else:
            import subprocess

            self._proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
            self.pid = self._proc.pid
            self._in_f = self._proc.stdin
            self._out_f = self._proc.stdout

    def request(self, line: str) -> None:
        self._in_f.write(line + "\n")
        self._in_f.flush()
        resp = self._out_f.readline()
        if resp.strip() != "OK":
            raise RuntimeError(f"WarpDB persistent worker failed (got {resp!r})")

    def close(self) -> None:
        if self._in_f is not None:
            try:
                self._in_f.write("QUIT\n")
                self._in_f.flush()
            except Exception:
                pass
            try:
                self._in_f.close()
            except Exception:
                pass
            self._in_f = None
        if self._out_f is not None:
            try:
                self._out_f.close()
            except Exception:
                pass
            self._out_f = None
        if self.pid is not None:
            try:
                os.waitpid(self.pid, 0)
            except ChildProcessError:
                pass
            except Exception:
                try:
                    os.kill(self.pid, signal.SIGTERM)
                    os.waitpid(self.pid, 0)
                except Exception:
                    pass
            self.pid = None


class Connection:
    """DuckDB-ergonomic WarpDB session owning `.warpdb` tables, C++23 UDFs, and query cache."""

    def __init__(
        self,
        db_dir: Optional[Union[str, Path]] = None,
        *,
        backend: Optional[str] = None,
        cache_dir: Optional[Union[str, Path]] = None,
        threads: Optional[int] = None,
        persistent_workers: bool = True,
        max_workers: int = 8,
    ) -> None:
        self._tmp_ctx: Optional[tempfile.TemporaryDirectory[str]] = None
        if db_dir is None:
            self._tmp_ctx = tempfile.TemporaryDirectory(prefix="warpdb_")
            self.db_dir = Path(self._tmp_ctx.name)
        else:
            self.db_dir = Path(db_dir)
            self.db_dir.mkdir(parents=True, exist_ok=True)

        self.cache_dir = Path(cache_dir) if cache_dir is not None else (self.db_dir / "_cache")
        self.cache_dir.mkdir(parents=True, exist_ok=True)
        self.backend = backend if backend is not None else default_backend()
        self.threads = threads
        self.persistent_workers = persistent_workers
        self.max_workers = max(1, int(max_workers))
        self._workers: "OrderedDict[Tuple[str, str, int, str, int], _PersistentWorker]" = OrderedDict()
        self.tables: Dict[str, TableHandle] = {}
        self.udfs: Dict[str, CppUdfSpec] = {}
        atexit.register(self._close_workers)

        # Auto-discover persisted tables in db_dir
        for child in self.db_dir.iterdir():
            if child.is_dir() and not child.name.startswith("_") and (child / "table.meta.json").exists():
                from .storage import open_table

                h = open_table(child)
                self.tables[h.name.lower()] = h

    def _close_workers(self) -> None:
        while self._workers:
            _, w = self._workers.popitem(last=False)
            w.close()

    def close(self) -> None:
        self._close_workers()
        if self._tmp_ctx is not None:
            self._tmp_ctx.cleanup()
            self._tmp_ctx = None

    def __enter__(self) -> "Connection":
        return self

    def __exit__(self, *_: Any) -> None:
        self.close()

    def register(self, name: str, obj: Any) -> TableHandle:
        dest = self.db_dir / name.lower()
        handle = ingest_object(obj, dest, name)
        self.tables[name.lower()] = handle
        return handle

    def register_cpp_udf(
        self,
        name: str,
        args: Sequence[Tuple[str, Union[str, WarpType]]],
        ret_type: Union[str, WarpType],
        body: str,
        *,
        helpers: str = "",
    ) -> CppUdfSpec:
        spec = make_udf_spec(name, args, ret_type, body, helpers=helpers)
        self.udfs[spec.name.lower()] = spec
        return spec

    def sql(
        self,
        query: str,
        *,
        params: Optional[Union[Sequence[Any], Mapping[int, Any]]] = None,
        backend: Optional[str] = None,
        use_cache: bool = True,
        emit_facts: bool = False,
        threads: Optional[int] = None,
        use_worker: Optional[bool] = None,
    ) -> QueryResult:
        """Execute SQL (SELECT, WITH CTE, EXPLAIN [ANALYZE], or CREATE FUNCTION ... LANGUAGE CPP)."""
        q_strip = query.strip()

        # 1. CREATE FUNCTION ... LANGUAGE CPP
        udf_spec = try_parse_create_cpp_function(q_strip)
        if udf_spec is not None:
            self.udfs[udf_spec.name.lower()] = udf_spec
            empty = pa.table({"status": [f"registered_udf:{udf_spec.name}"]})
            st = ExecutionStats(backend or self.backend, 0.0, 0.0, 0.0, 0.0, False, 0, 1, 0, 0, 0)
            return QueryResult(empty, st)

        # 2. EXPLAIN / EXPLAIN ANALYZE
        m_exp = re.match(r"^\s*EXPLAIN\s+(ANALYZE\s+)?(.+)$", q_strip, re.IGNORECASE | re.DOTALL)
        if m_exp:
            is_analyze = bool(m_exp.group(1))
            inner_sql = m_exp.group(2).strip()
            p_map = self._normalize_params(params)
            if is_analyze:
                res = self.sql(inner_sql, params=p_map, backend=backend, use_cache=use_cache, emit_facts=True, threads=threads)
                assert res.plan is not None
                txt = format_explain(res.plan, res.stats)
                return QueryResult(pa.table({"explain_plan": [txt]}), res.stats, res.plan)
            plan, _ = self._prepare_plan(inner_sql, p_map, backend=backend, use_cache=use_cache, threads=threads)
            txt = format_explain(plan, None)
            st = ExecutionStats(backend or self.backend, 0.0, 0.0, 0.0, 0.0, False, 0, 1, plan.zone_maps.total_row_groups, plan.zone_maps.active_row_groups, plan.zone_maps.pruned_row_groups)
            return QueryResult(pa.table({"explain_plan": [txt]}), st, plan)

        # 3. Normal SELECT (with optional CTEs)
        p_map = self._normalize_params(params)
        b = backend or self.backend
        th = threads if threads is not None else self.threads
        plan, cte_compile_ms = self._prepare_plan(q_strip, p_map, backend=b, use_cache=use_cache, threads=th)

        cpp_src = generate_query_cpp(plan, bake_table_paths=False)
        art = compile_cpp_source(
            cpp_src,
            cache_dir=self.cache_dir,
            backend=b,
            use_cache=use_cache,
            emit_facts=emit_facts,
        )

        worker_enabled = (self.persistent_workers if use_worker is None else use_worker) and use_cache
        return self._run_artifact(
            plan,
            art,
            p_map,
            extra_compile_ms=cte_compile_ms,
            threads=th,
            use_worker=worker_enabled,
        )

    def compile_standalone(
        self,
        query: str,
        output_path: Union[str, Path],
        *,
        backend: Optional[str] = None,
        bake_table_paths: bool = True,
    ) -> Tuple[CompileArtifact, QueryPlan]:
        """Compile SQL + C++23 UDFs into a standalone zero-dependency executable."""
        b = backend or self.backend
        plan, _ = self._prepare_plan(query.strip(), {}, backend=b, use_cache=True, threads=self.threads)
        cpp_src = generate_query_cpp(plan, bake_table_paths=bake_table_paths)
        art = compile_cpp_source(
            cpp_src,
            cache_dir=self.cache_dir,
            backend=b,
            use_cache=False,
            emit_facts=False,
            output_path=Path(output_path),
        )
        return art, plan

    def _normalize_params(self, params: Optional[Union[Sequence[Any], Mapping[int, Any]]]) -> Dict[int, Any]:
        if params is None:
            return {}
        if isinstance(params, Mapping):
            return {int(k): v for k, v in params.items()}
        return {i + 1: v for i, v in enumerate(params)}

    def _prepare_plan(
        self,
        sql: str,
        p_map: Dict[int, Any],
        *,
        backend: Optional[str],
        use_cache: bool,
        threads: Optional[int],
    ) -> Tuple[QueryPlan, float]:
        parsed = sqlglot.parse_one(sql, read="duckdb")
        with_clause = parsed.args.get("with_")
        cte_compile_ms = 0.0
        local_tables = dict(self.tables)

        if with_clause is not None:
            # Materialize CTEs sequentially so arbitrary nested/joined CTEs work faithfully
            for cte in with_clause.expressions:
                cte_name = cte.alias_or_name
                cte_sql = cte.this.sql(dialect="duckdb")
                sub_con = Connection(
                    self.db_dir,
                    backend=backend or self.backend,
                    cache_dir=self.cache_dir,
                    threads=threads,
                    persistent_workers=False,
                )
                sub_con.tables = dict(local_tables)
                sub_con.udfs = dict(self.udfs)
                sub_res = sub_con.sql(cte_sql, params=p_map, backend=backend or self.backend, use_cache=use_cache, threads=threads)
                sub_con.close()
                cte_compile_ms += sub_res.stats.compile_ms
                cte_dir = self.db_dir / f"_cte_{cte_name.lower()}"
                local_tables[cte_name.lower()] = write_arrow_table(sub_res.arrow(), cte_dir, cte_name)
            parsed.set("with_", None)
            final_sql = parsed.sql(dialect="duckdb")
        else:
            final_sql = sql

        planner = SQLPlanner(local_tables, self.udfs)
        return planner.plan(final_sql, params=p_map), cte_compile_ms

    def _get_or_start_worker(self, plan: QueryPlan, art: CompileArtifact) -> _PersistentWorker:
        r_path = str(plan.join.build_table.path) if plan.join is not None else ""
        r_rows = int(plan.join.build_table.num_rows) if plan.join is not None else 0
        key = (str(art.binary_path), str(plan.probe_table.path), int(plan.probe_table.num_rows), r_path, r_rows)
        w = self._workers.get(key)
        if w is not None:
            self._workers.move_to_end(key)
            return w
        while len(self._workers) >= self.max_workers:
            _, old_w = self._workers.popitem(last=False)
            old_w.close()
        cmd = [
            str(art.binary_path),
            "--serve",
            "--left",
            str(plan.probe_table.path),
            "--left-rows",
            str(plan.probe_table.num_rows),
        ]
        if plan.join is not None:
            cmd.extend(["--right", r_path, "--right-rows", str(r_rows)])
        w = _PersistentWorker(cmd)
        self._workers[key] = w
        return w

    def _run_artifact(
        self,
        plan: QueryPlan,
        art: CompileArtifact,
        p_map: Dict[int, Any],
        *,
        extra_compile_ms: float = 0.0,
        threads: Optional[int] = None,
        use_worker: bool = False,
    ) -> QueryResult:
        visible_outputs = [o for o in plan.outputs if not o.name.startswith("__ord_")]
        with tempfile.TemporaryDirectory(prefix="warpdb_run_") as tmp:
            out_dir = Path(tmp) / "out"
            out_dir.mkdir()
            zm = plan.zone_maps
            rg_path_str: Optional[str] = None
            if zm.pruned_row_groups > 0:
                rg_path = Path(tmp) / "active_rgs.bin"
                arr_rg = np.asarray(zm.active_rg_indices, dtype="<i4")
                arr_rg.tofile(rg_path)
                rg_path_str = str(rg_path)

            param_vals: List[Tuple[int, str]] = []
            for pidx, ptype in sorted(plan.params.items()):
                if pidx not in p_map:
                    raise ValueError(f"Missing parameter binding for ${pidx}")
                _, val_s = _format_param_cli(pidx, p_map[pidx], ptype, plan)
                param_vals.append((pidx, val_s))

            if use_worker:
                fields = [
                    str(out_dir),
                    rg_path_str if rg_path_str is not None else "-",
                    str(threads if threads is not None else 0),
                ] + [v for _, v in param_vals]
                req_line = "\t".join(fields)
                t0 = time.perf_counter()
                worker = self._get_or_start_worker(plan, art)
                worker.request(req_line)
                wall_exec_ms = (time.perf_counter() - t0) * 1000.0
            else:
                cmd: List[str] = [
                    str(art.binary_path),
                    "--left",
                    str(plan.probe_table.path),
                    "--left-rows",
                    str(plan.probe_table.num_rows),
                    "--out-dir",
                    str(out_dir),
                ]
                if plan.join is not None:
                    cmd.extend(["--right", str(plan.join.build_table.path), "--right-rows", str(plan.join.build_table.num_rows)])
                if threads is not None:
                    cmd.extend(["--threads", str(threads)])
                if rg_path_str is not None:
                    cmd.extend(["--rg-file", rg_path_str])
                for pidx, val_s in param_vals:
                    cmd.extend([f"--p{pidx}", val_s])

                t0 = time.perf_counter()
                rc, _, stderr_s = spawn_capture(cmd, capture_stdout=False)
                wall_exec_ms = (time.perf_counter() - t0) * 1000.0
                if rc != 0:
                    raise RuntimeError(f"WarpDB binary failed (exit {rc}): {stderr_s.strip()}")

            tbl, exec_ms = _read_result_dir(out_dir, visible_outputs)
            tot_compile = art.compile_ms + extra_compile_ms
            stats = ExecutionStats(
                backend=art.backend,
                compile_ms=tot_compile,
                exec_ms=exec_ms,
                wall_exec_ms=wall_exec_ms,
                cold_total_ms=tot_compile + exec_ms,
                cache_hit=art.cache_hit,
                binary_bytes=art.binary_bytes,
                rows_returned=int(tbl.num_rows),
                row_groups_total=zm.total_row_groups,
                row_groups_scanned=zm.active_row_groups,
                row_groups_pruned=zm.pruned_row_groups,
                facts=art.facts,
            )
            return QueryResult(tbl, stats, plan)


def connect(
    db_dir: Optional[Union[str, Path]] = None,
    *,
    backend: Optional[str] = None,
    cache_dir: Optional[Union[str, Path]] = None,
    threads: Optional[int] = None,
    persistent_workers: bool = True,
) -> Connection:
    return Connection(db_dir, backend=backend, cache_dir=cache_dir, threads=threads, persistent_workers=persistent_workers)
