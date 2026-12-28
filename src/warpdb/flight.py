"""Arrow Flight SQL / Flight RPC server backed by WarpDB native zero-copy Arrow engine."""

from __future__ import annotations

from collections import OrderedDict
from dataclasses import dataclass
import hashlib
import hmac
import inspect
import json
import os
import re
import secrets
import sys
import threading
import time
import uuid
from pathlib import Path
from typing import Any, Dict, Iterator, List, Optional, Tuple, Union
from urllib.parse import urlparse

import pyarrow as pa
import pyarrow.flight as pa_flight

from .runtime import Connection, connect


class _EmptyFrame:
    """Sentinel frame with empty locals/globals so server queries never inspect caller stack frames."""

    f_locals: Dict[str, Any] = {}
    f_globals: Dict[str, Any] = {}


_EMPTY_CALLER_FRAME = _EmptyFrame()

_READONLY_LEADING_KEYWORDS = frozenset({
    "SELECT",
    "WITH",
    "VALUES",
    "SHOW",
    "DESCRIBE",
    "DESC",
    "EXPLAIN",
    "SUMMARIZE",
})

_MUTATING_KEYWORDS = frozenset({
    "INSERT",
    "UPDATE",
    "DELETE",
    "CREATE",
    "DROP",
    "ALTER",
    "TRUNCATE",
    "COPY",
    "VACUUM",
    "CHECKPOINT",
    "BEGIN",
    "START",
    "COMMIT",
    "ROLLBACK",
    "ABORT",
    "SET",
})

_REMOTE_SCHEME_PREFIXES = ("http://", "https://", "s3://", "r2://", "hf://")
_FILE_SCAN_FN_RE = re.compile(
    r"\b(?:read_parquet|read_csv|read_csv_auto|read_json|read_json_auto|read_ndjson|read_ndjson_auto|delta_scan|iceberg_scan)\s*\(\s*'([^']*)'",
    re.IGNORECASE,
)
_FROM_FILE_LIT_RE = re.compile(r"\b(?:FROM|JOIN)\s+'([^']*)'", re.IGNORECASE)


def _is_loopback_host(host: str) -> bool:
    h = host.strip().lower()
    return h in ("127.0.0.1", "localhost", "::1", "[::1]")


def _validate_flight_table_name(name: str) -> str:
    if not name or len(name) > 128:
        raise pa_flight.FlightServerError("Invalid table name: must be 1..128 characters")
    if name in (".", "..") or name.startswith(".") or "/" in name or "\\" in name or ".." in name or "\x00" in name:
        raise pa_flight.FlightServerError(f"Invalid table name (path traversal rejected): {name!r}")
    return name


def _split_sql_statements(sql: str) -> List[str]:
    """Split semicolon-delimited SQL statements respecting quotes, dollar-quotes, and comments."""
    stmts: List[str] = []
    start = 0
    i = 0
    n = len(sql)
    in_sq = False
    in_dq = False
    in_dollar = False
    while i < n:
        c = sql[i]
        if in_dollar:
            if c == "$" and i + 1 < n and sql[i + 1] == "$":
                in_dollar = False
                i += 2
                continue
            i += 1
            continue
        if in_sq:
            if c == "'":
                if i + 1 < n and sql[i + 1] == "'":
                    i += 2
                    continue
                in_sq = False
            i += 1
            continue
        if in_dq:
            if c == '"':
                if i + 1 < n and sql[i + 1] == '"':
                    i += 2
                    continue
                in_dq = False
            i += 1
            continue
        if c == "-" and i + 1 < n and sql[i + 1] == "-":
            j = sql.find("\n", i + 2)
            i = n if j == -1 else (j + 1)
            continue
        if c == "/" and i + 1 < n and sql[i + 1] == "*":
            j = sql.find("*/", i + 2)
            i = n if j == -1 else (j + 2)
            continue
        if c == "'" :
            in_sq = True
            i += 1
            continue
        if c == '"':
            in_dq = True
            i += 1
            continue
        if c == "$" and i + 1 < n and sql[i + 1] == "$":
            in_dollar = True
            i += 2
            continue
        if c == ";":
            part = sql[start:i].strip()
            if part:
                stmts.append(part)
            start = i + 1
        i += 1
    tail = sql[start:].strip()
    if tail:
        stmts.append(tail)
    return stmts


def _strip_sql_comments_and_literals(sql: str) -> str:
    """Replace string literals, dollar-strings, and SQL comments with spaces for keyword inspection."""
    out: List[str] = []
    i = 0
    n = len(sql)
    while i < n:
        c = sql[i]
        if c == "-" and i + 1 < n and sql[i + 1] == "-":
            j = sql.find("\n", i + 2)
            out.append(" ")
            i = n if j == -1 else (j + 1)
            continue
        if c == "/" and i + 1 < n and sql[i + 1] == "*":
            j = sql.find("*/", i + 2)
            out.append(" ")
            i = n if j == -1 else (j + 2)
            continue
        if c == "$" and i + 1 < n and sql[i + 1] == "$":
            j = sql.find("$$", i + 2)
            out.append(" ")
            i = n if j == -1 else (j + 2)
            continue
        if c == "'":
            i += 1
            while i < n:
                if sql[i] == "'":
                    if i + 1 < n and sql[i + 1] == "'":
                        i += 2
                        continue
                    i += 1
                    break
                i += 1
            out.append(" '' ")
            continue
        if c == '"':
            i += 1
            while i < n:
                if sql[i] == '"':
                    if i + 1 < n and sql[i + 1] == '"':
                        i += 2
                        continue
                    i += 1
                    break
                i += 1
            out.append(' "" ')
            continue
        out.append(c)
        i += 1
    return "".join(out)


def _leading_sql_keywords(sql: str, count: int = 2) -> List[str]:
    stripped = _strip_sql_comments_and_literals(sql)
    toks = re.findall(r"[A-Za-z_][A-Za-z0-9_]*", stripped.lstrip(" \t\r\n("))
    return [t.upper() for t in toks[:count]]


def _assert_readonly_single_sql(sql: str) -> str:
    stmts = _split_sql_statements(sql)
    if len(stmts) != 1:
        raise pa_flight.FlightServerError(
            "insufficient_privilege: get_flight_info accepts exactly one read-only SQL statement"
        )
    single = stmts[0]
    kws = _leading_sql_keywords(single, 2)
    if not kws or kws[0] not in _READONLY_LEADING_KEYWORDS:
        raise pa_flight.FlightServerError(
            "insufficient_privilege: get_flight_info is read-only; DML/DDL statements are forbidden"
        )
    if kws[0] == "EXPLAIN" and len(kws) >= 2 and kws[1] == "ANALYZE":
        raise pa_flight.FlightServerError(
            "insufficient_privilege: EXPLAIN ANALYZE is forbidden in get_flight_info"
        )
    # Also guard against writable CTEs (WITH ... INSERT/UPDATE/DELETE/CREATE/DROP/COPY)
    if kws[0] == "WITH":
        stripped_words = {w.upper() for w in re.findall(r"\b[A-Za-z_][A-Za-z0-9_]*\b", _strip_sql_comments_and_literals(single))}
        if stripped_words & _MUTATING_KEYWORDS:
            raise pa_flight.FlightServerError(
                "insufficient_privilege: get_flight_info is read-only; mutating CTEs are forbidden"
            )
    return single


def _assert_no_local_io_sql(sql: str) -> None:
    """Defense-in-depth SQL check when native warpdb_set_allow_local_io is unavailable."""
    for stmt in _split_sql_statements(sql):
        kws = _leading_sql_keywords(stmt, 2)
        if not kws:
            continue
        if kws[0] == "COPY":
            raise pa_flight.FlightServerError(
                "insufficient_privilege: local filesystem I/O (COPY) is disabled on this Flight server"
            )
        if kws[0] in ("SET", "PRAGMA") and len(kws) >= 2 and kws[1] in ("TEMP_DIRECTORY", "HTTP_CA_BUNDLE"):
            raise pa_flight.FlightServerError(
                f"insufficient_privilege: {kws[0]} {kws[1].lower()} is disabled on this Flight server"
            )
        for rx in (_FILE_SCAN_FN_RE, _FROM_FILE_LIT_RE):
            for m in rx.finditer(stmt):
                path_arg = m.group(1).strip().lower()
                if not path_arg.startswith(_REMOTE_SCHEME_PREFIXES):
                    raise pa_flight.FlightServerError(
                        "insufficient_privilege: local filesystem I/O is disabled on this Flight server"
                    )


class _BearerAuthMiddleware(pa_flight.ServerMiddleware):
    def __init__(self, authenticated: bool) -> None:
        self.authenticated = authenticated

    def sending_headers(self) -> Dict[str, str]:
        return {}

    def call_completed(self, exception: Any) -> None:
        return None


class _BearerAuthMiddlewareFactory(pa_flight.ServerMiddlewareFactory):
    def __init__(self, expected_token: str) -> None:
        self._expected_token = expected_token

    def start_call(
        self,
        info: Any,
        headers: Dict[str, List[str]],
    ) -> _BearerAuthMiddleware:
        auth_vals: List[str] = []
        for k, vals in headers.items():
            if k.lower() == "authorization":
                if isinstance(vals, (list, tuple)):
                    auth_vals.extend(str(v) for v in vals)
                else:
                    auth_vals.append(str(vals))
        for raw in auth_vals:
            if len(raw) > 7 and raw[:7].lower() == "bearer ":
                cand = raw[7:].strip()
                if hmac.compare_digest(cand, self._expected_token):
                    return _BearerAuthMiddleware(True)
        raise pa_flight.FlightUnauthenticatedError(
            "authentication required: missing or invalid Authorization Bearer token"
        )


@dataclass
class _TicketEntry:
    expires_at: float
    nbytes: int = 0
    table: Optional[pa.Table] = None
    readonly_table_name: Optional[str] = None
    readonly_sql: Optional[str] = None


class WarpFlightServer(pa_flight.FlightServerBase):
    """High-throughput Arrow Flight server exposing WarpDB over gRPC zero-copy RecordBatch streams."""

    def __init__(
        self,
        location: str = "grpc://127.0.0.1:8815",
        *,
        db_dir: Optional[Union[str, Path]] = None,
        backend: Optional[str] = None,
        threads: Optional[int] = None,
        udf_policy: str = "off",
        allow_shutdown: bool = False,
        auth_token: Optional[str] = None,
        allow_local_io: Optional[bool] = None,
        max_tickets: int = 1024,
        max_ticket_cache_bytes: int = 64 * 1024 * 1024,
        ticket_ttl_sec: float = 300.0,
        connection: Optional[Connection] = None,
        **kwargs: Any,
    ) -> None:
        parsed_loc = urlparse(location)
        advertised_scheme = parsed_loc.scheme or "grpc"
        advertised_host = parsed_loc.hostname or "127.0.0.1"

        eff_token = auth_token if auth_token is not None else os.environ.get("WARPDB_FLIGHT_TOKEN")
        self._auth_token: Optional[str] = eff_token if eff_token else None

        middleware = dict(kwargs.pop("middleware", None) or {})
        if self._auth_token is not None:
            middleware["warpdb_auth"] = _BearerAuthMiddlewareFactory(self._auth_token)
        elif not _is_loopback_host(advertised_host):
            print(
                f"WarpFlightServer WARNING: binding non-loopback address {advertised_host!r} "
                "without auth_token / WARPDB_FLIGHT_TOKEN (local I/O and C++ UDFs are disabled by default)",
                file=sys.stderr,
                flush=True,
            )

        super().__init__(location, middleware=middleware, **kwargs)
        self._location_uri = location
        self._advertised_scheme = advertised_scheme
        self._advertised_host = advertised_host
        self._allow_shutdown = bool(allow_shutdown)
        self._allow_local_io = False if allow_local_io is None else bool(allow_local_io)
        self._lock = threading.RLock()
        self._ticket_hmac_key = secrets.token_bytes(32)
        self._ticket_cache: "OrderedDict[str, _TicketEntry]" = OrderedDict()
        self._ticket_cache_bytes = 0
        self._max_tickets = max(1, int(max_tickets))
        self._max_ticket_cache_bytes = max(1024 * 1024, int(max_ticket_cache_bytes))
        self._ticket_ttl_sec = max(1.0, float(ticket_ttl_sec))
        self._owns_con = connection is None

        if connection is not None:
            self._con: Connection = connection
            if allow_local_io is not None and hasattr(self._con, "set_allow_local_io"):
                self._con.set_allow_local_io(self._allow_local_io)
        else:
            con_sig = inspect.signature(connect).parameters
            con_kwargs: Dict[str, Any] = {
                "db_dir": db_dir,
                "backend": backend,
                "threads": threads,
                "udf_policy": udf_policy,
            }
            if "allow_local_io" in con_sig:
                con_kwargs["allow_local_io"] = self._allow_local_io
            if "allow_replacement_scans" in con_sig:
                con_kwargs["allow_replacement_scans"] = False
            self._con = connect(**con_kwargs)
            if hasattr(self._con, "set_allow_local_io"):
                self._con.set_allow_local_io(self._allow_local_io)

        self._native_local_io_enforced = hasattr(self._con, "set_allow_local_io")

    @property
    def connection(self) -> Connection:
        return self._con

    @property
    def allow_local_io(self) -> bool:
        return self._allow_local_io

    def _require_auth(self, context: pa_flight.ServerCallContext) -> None:
        if self._auth_token is None:
            return
        mw = context.get_middleware("warpdb_auth")
        if mw is None or not getattr(mw, "authenticated", False):
            raise pa_flight.FlightUnauthenticatedError(
                "authentication required: missing or invalid Authorization Bearer token"
            )

    def _exec_sql(self, sql: str) -> Any:
        if not self._allow_local_io and not self._native_local_io_enforced:
            _assert_no_local_io_sql(sql)
        # Always pass empty caller frame so server mode NEVER performs Python stack replacement scans
        return self._con.sql(sql, _caller_frame=_EMPTY_CALLER_FRAME)

    def _sign_ticket(self, tid: str) -> pa_flight.Ticket:
        sig = hmac.new(self._ticket_hmac_key, tid.encode("ascii"), hashlib.sha256).hexdigest()
        return pa_flight.Ticket(json.dumps({"tid": tid, "sig": sig}, separators=(",", ":")).encode("utf-8"))

    def _verify_ticket_id(self, ticket: pa_flight.Ticket) -> str:
        try:
            raw = ticket.ticket.decode("utf-8")
            obj = json.loads(raw)
        except Exception as exc:
            raise pa_flight.FlightServerError("Invalid or forged Flight ticket") from exc
        if not isinstance(obj, dict):
            raise pa_flight.FlightServerError("Invalid or forged Flight ticket")
        tid = obj.get("tid")
        sig = obj.get("sig")
        if not isinstance(tid, str) or not isinstance(sig, str) or not tid or not sig:
            raise pa_flight.FlightServerError("Invalid or forged Flight ticket")
        expected = hmac.new(self._ticket_hmac_key, tid.encode("ascii"), hashlib.sha256).hexdigest()
        if not hmac.compare_digest(sig, expected):
            raise pa_flight.FlightServerError("Invalid or forged Flight ticket signature")
        return tid

    def _purge_expired_tickets_locked(self, now: float) -> None:
        expired = [k for k, v in self._ticket_cache.items() if now >= v.expires_at]
        for k in expired:
            ent = self._ticket_cache.pop(k, None)
            if ent is not None:
                self._ticket_cache_bytes = max(0, self._ticket_cache_bytes - ent.nbytes)

    def _store_ticket_locked(
        self,
        *,
        table: Optional[pa.Table] = None,
        readonly_table_name: Optional[str] = None,
        readonly_sql: Optional[str] = None,
    ) -> pa_flight.Ticket:
        now = time.monotonic()
        self._purge_expired_tickets_locked(now)
        entry_bytes = int(table.nbytes) if table is not None else 0
        # If a single materialized table exceeds cache byte budget, keep validated server-side SQL instead
        if table is not None and entry_bytes > self._max_ticket_cache_bytes and readonly_sql is not None:
            table = None
            entry_bytes = 0
        while self._ticket_cache and (
            len(self._ticket_cache) >= self._max_tickets
            or (entry_bytes > 0 and self._ticket_cache_bytes + entry_bytes > self._max_ticket_cache_bytes)
        ):
            _, old = self._ticket_cache.popitem(last=False)
            self._ticket_cache_bytes = max(0, self._ticket_cache_bytes - old.nbytes)
        tid = secrets.token_hex(16)
        self._ticket_cache[tid] = _TicketEntry(
            expires_at=now + self._ticket_ttl_sec,
            nbytes=entry_bytes,
            table=table,
            readonly_table_name=readonly_table_name,
            readonly_sql=readonly_sql,
        )
        self._ticket_cache_bytes += entry_bytes
        return self._sign_ticket(tid)

    def _descriptor_to_sql(self, descriptor: pa_flight.FlightDescriptor) -> str:
        if descriptor.descriptor_type == pa_flight.DescriptorType.CMD:
            raw = descriptor.command.decode("utf-8").strip()
            if raw.startswith("{"):
                try:
                    obj = json.loads(raw)
                    if isinstance(obj, dict) and "sql" in obj:
                        return str(obj["sql"])
                except Exception:
                    pass
            return raw
        if descriptor.descriptor_type == pa_flight.DescriptorType.PATH and descriptor.path:
            tname = _validate_flight_table_name(descriptor.path[0].decode("utf-8"))
            q_ident = '"' + tname.replace('"', '""') + '"'
            return f"SELECT * FROM {q_ident}"
        raise pa_flight.FlightServerError("Unsupported FlightDescriptor; supply SQL command or table path")

    def get_flight_info(
        self,
        context: pa_flight.ServerCallContext,
        descriptor: pa_flight.FlightDescriptor,
    ) -> pa_flight.FlightInfo:
        self._require_auth(context)
        raw_sql = self._descriptor_to_sql(descriptor)
        sql = _assert_readonly_single_sql(raw_sql)
        with self._lock:
            res = self._exec_sql(sql)
            tbl = res.arrow()
            ticket = self._store_ticket_locked(table=tbl, readonly_sql=sql)
        ep_host = "127.0.0.1" if self._advertised_host in ("0.0.0.0", "::") else self._advertised_host
        endpoints = [pa_flight.FlightEndpoint(ticket, [f"{self._advertised_scheme}://{ep_host}:{self.port}"])]
        return pa_flight.FlightInfo(
            tbl.schema,
            descriptor,
            endpoints,
            int(tbl.num_rows),
            int(tbl.nbytes),
        )

    def do_get(
        self,
        context: pa_flight.ServerCallContext,
        ticket: pa_flight.Ticket,
    ) -> pa_flight.FlightDataStream:
        self._require_auth(context)
        tid = self._verify_ticket_id(ticket)
        now = time.monotonic()
        with self._lock:
            self._purge_expired_tickets_locked(now)
            entry = self._ticket_cache.pop(tid, None)
            if entry is None or now >= entry.expires_at:
                raise pa_flight.FlightServerError("Unknown or expired Flight ticket")
            self._ticket_cache_bytes = max(0, self._ticket_cache_bytes - entry.nbytes)
            if entry.table is not None:
                return pa_flight.RecordBatchStream(entry.table)
            if entry.readonly_table_name is not None:
                tname = _validate_flight_table_name(entry.readonly_table_name)
                q_ident = '"' + tname.replace('"', '""') + '"'
                tbl = self._exec_sql(f"SELECT * FROM {q_ident}").arrow()
                return pa_flight.RecordBatchStream(tbl)
            if entry.readonly_sql is not None:
                sql = _assert_readonly_single_sql(entry.readonly_sql)
                tbl = self._exec_sql(sql).arrow()
                return pa_flight.RecordBatchStream(tbl)
        raise pa_flight.FlightServerError("Invalid Flight ticket state")

    def do_put(
        self,
        context: pa_flight.ServerCallContext,
        descriptor: pa_flight.FlightDescriptor,
        reader: pa_flight.MetadataRecordBatchReader,
        writer: pa_flight.FlightMetadataWriter,
    ) -> None:
        self._require_auth(context)
        table_name = ""
        mode = "replace"
        if descriptor.descriptor_type == pa_flight.DescriptorType.PATH and descriptor.path:
            table_name = descriptor.path[0].decode("utf-8")
        elif descriptor.descriptor_type == pa_flight.DescriptorType.CMD:
            raw = descriptor.command.decode("utf-8").strip()
            if raw.startswith("{"):
                obj = json.loads(raw)
                table_name = str(obj.get("table", ""))
                mode = str(obj.get("mode", "replace")).lower()
            else:
                table_name = raw
        if not table_name:
            raise pa_flight.FlightServerError("do_put requires target table name in descriptor path or command")
        if mode not in ("replace", "append", "create"):
            raise pa_flight.FlightServerError(f"Unsupported do_put mode: {mode!r} (expected 'replace', 'append', or 'create')")
        _validate_flight_table_name(table_name)
        tbl = reader.read_all()
        q_ident = '"' + table_name.replace('"', '""') + '"'
        tmp_name = f"__flight_put_{uuid.uuid4().hex[:12]}"
        with self._lock:
            self._con.register_arrow(tmp_name, tbl)
            try:
                if mode == "append":
                    self._exec_sql(f"INSERT INTO {q_ident} SELECT * FROM {tmp_name}")
                elif mode == "create":
                    self._exec_sql(f"CREATE TABLE {q_ident} AS SELECT * FROM {tmp_name}")
                else:
                    self._exec_sql(f"CREATE OR REPLACE TABLE {q_ident} AS SELECT * FROM {tmp_name}")
            finally:
                try:
                    self._exec_sql(f"DROP TABLE IF EXISTS {tmp_name}")
                except Exception:
                    pass
        writer.write(json.dumps({"table": table_name, "rows": int(tbl.num_rows)}).encode("utf-8"))

    def list_flights(
        self,
        context: pa_flight.ServerCallContext,
        criteria: bytes,
    ) -> Iterator[pa_flight.FlightInfo]:
        self._require_auth(context)
        ep_host = "127.0.0.1" if self._advertised_host in ("0.0.0.0", "::") else self._advertised_host
        ep_loc = f"{self._advertised_scheme}://{ep_host}:{self.port}"
        with self._lock:
            rows = self._exec_sql("SHOW TABLES").fetchall()
            infos = []
            for row in rows:
                tname = str(row[0])
                row_cnt = int(row[2]) if len(row) > 2 and row[2] is not None else -1
                q_ident = '"' + tname.replace('"', '""') + '"'
                schema_tbl = self._exec_sql(f"SELECT * FROM {q_ident} LIMIT 0").arrow()
                desc = pa_flight.FlightDescriptor.for_path(tname)
                ticket = self._store_ticket_locked(readonly_table_name=tname)
                infos.append(
                    pa_flight.FlightInfo(
                        schema_tbl.schema,
                        desc,
                        [pa_flight.FlightEndpoint(ticket, [ep_loc])],
                        row_cnt,
                        -1,
                    )
                )
        for info in infos:
            yield info

    def list_actions(
        self,
        context: pa_flight.ServerCallContext,
    ) -> Iterator[pa_flight.ActionType]:
        self._require_auth(context)
        yield pa_flight.ActionType("health", "Check server health")
        yield pa_flight.ActionType("tables", "List registered tables and views")
        yield pa_flight.ActionType("execute", "Execute a SQL statement")
        if self._allow_shutdown:
            yield pa_flight.ActionType("shutdown", "Gracefully shut down the Flight server")

    def do_action(
        self,
        context: pa_flight.ServerCallContext,
        action: pa_flight.Action,
    ) -> Iterator[pa_flight.Result]:
        self._require_auth(context)
        if action.type == "health":
            yield pa_flight.Result(b"ok")
            return
        if action.type == "tables":
            with self._lock:
                names = [str(r[0]) for r in self._exec_sql("SHOW TABLES").fetchall()]
            yield pa_flight.Result(json.dumps(names).encode("utf-8"))
            return
        if action.type == "execute":
            sql = action.body.to_pybytes().decode("utf-8")
            with self._lock:
                res = self._exec_sql(sql)
            payload = {"rows": int(res.num_rows), "exec_ms": float(res.stats.exec_ms)}
            yield pa_flight.Result(json.dumps(payload).encode("utf-8"))
            return
        if action.type == "shutdown":
            if not self._allow_shutdown:
                raise pa_flight.FlightServerError("insufficient_privilege: Flight shutdown action is disabled by default")
            yield pa_flight.Result(b"shutting_down")
            threading.Thread(target=self.shutdown, daemon=True).start()
            return
        raise pa_flight.FlightServerError(f"Unknown Flight action: {action.type}")

    def close(self) -> None:
        self.shutdown()
        if self._owns_con:
            self._con.close()


def serve_flight(
    *,
    host: str = "127.0.0.1",
    port: int = 8815,
    db_dir: Optional[Union[str, Path]] = None,
    backend: Optional[str] = None,
    threads: Optional[int] = None,
    udf_policy: str = "off",
    allow_shutdown: bool = False,
    auth_token: Optional[str] = None,
    allow_local_io: Optional[bool] = None,
    max_tickets: int = 1024,
) -> None:
    """Start a blocking WarpDB Arrow Flight server until interrupted."""
    uri = f"grpc://{host}:{int(port)}"
    server = WarpFlightServer(
        uri,
        db_dir=db_dir,
        backend=backend,
        threads=threads,
        udf_policy=udf_policy,
        allow_shutdown=allow_shutdown,
        auth_token=auth_token,
        allow_local_io=allow_local_io,
        max_tickets=max_tickets,
    )
    try:
        print(f"WarpDB Arrow Flight server listening on grpc://{host}:{server.port}", flush=True)
        server.serve()
    except KeyboardInterrupt:
        pass
    finally:
        server.close()
