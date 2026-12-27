"""Arrow Flight SQL / Flight RPC server backed by WarpDB native zero-copy Arrow engine."""

from __future__ import annotations

from collections import OrderedDict
import json
import threading
import uuid
from pathlib import Path
from typing import Any, Iterator, Optional, Union
from urllib.parse import urlparse

import pyarrow as pa
import pyarrow.flight as pa_flight

from .runtime import Connection, connect


def _validate_flight_table_name(name: str) -> str:
    if not name or len(name) > 128:
        raise pa_flight.FlightServerError("Invalid table name: must be 1..128 characters")
    if name in (".", "..") or name.startswith(".") or "/" in name or "\\" in name or ".." in name or "\x00" in name:
        raise pa_flight.FlightServerError(f"Invalid table name (path traversal rejected): {name!r}")
    return name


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
        connection: Optional[Connection] = None,
        **kwargs: Any,
    ) -> None:
        super().__init__(location, **kwargs)
        self._location_uri = location
        parsed_loc = urlparse(location)
        self._advertised_scheme = parsed_loc.scheme or "grpc"
        self._advertised_host = parsed_loc.hostname or "127.0.0.1"
        self._allow_shutdown = bool(allow_shutdown)
        self._lock = threading.RLock()
        self._ticket_cache: "OrderedDict[str, pa.Table]" = OrderedDict()
        self._ticket_cache_max = 64
        self._owns_con = connection is None
        self._con: Connection = (
            connection
            if connection is not None
            else connect(db_dir=db_dir, backend=backend, threads=threads, udf_policy=udf_policy)
        )

    @property
    def connection(self) -> Connection:
        return self._con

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
        sql = self._descriptor_to_sql(descriptor)
        with self._lock:
            res = self._con.sql(sql)
            tbl = res.arrow()
            tid = uuid.uuid4().hex
            self._ticket_cache[tid] = tbl
            while len(self._ticket_cache) > self._ticket_cache_max:
                self._ticket_cache.popitem(last=False)
        ticket = pa_flight.Ticket(json.dumps({"tid": tid, "sql": sql}).encode("utf-8"))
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
        raw = ticket.ticket.decode("utf-8").strip()
        sql = raw
        tid: Optional[str] = None
        if raw.startswith("{"):
            try:
                obj = json.loads(raw)
                if isinstance(obj, dict):
                    if "tid" in obj:
                        tid = str(obj["tid"])
                    if "sql" in obj:
                        sql = str(obj["sql"])
            except Exception:
                pass
        with self._lock:
            if tid is not None and tid in self._ticket_cache:
                tbl = self._ticket_cache.pop(tid)
                return pa_flight.RecordBatchStream(tbl)
            tbl = self._con.sql(sql).arrow()
        return pa_flight.RecordBatchStream(tbl)

    def do_put(
        self,
        context: pa_flight.ServerCallContext,
        descriptor: pa_flight.FlightDescriptor,
        reader: pa_flight.MetadataRecordBatchReader,
        writer: pa_flight.FlightMetadataWriter,
    ) -> None:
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
                    self._con.sql(f"INSERT INTO {q_ident} SELECT * FROM {tmp_name}")
                elif mode == "create":
                    self._con.sql(f"CREATE TABLE {q_ident} AS SELECT * FROM {tmp_name}")
                else:
                    self._con.sql(f"CREATE OR REPLACE TABLE {q_ident} AS SELECT * FROM {tmp_name}")
            finally:
                try:
                    self._con.sql(f"DROP TABLE IF EXISTS {tmp_name}")
                except Exception:
                    pass
        writer.write(json.dumps({"table": table_name, "rows": int(tbl.num_rows)}).encode("utf-8"))

    def list_flights(
        self,
        context: pa_flight.ServerCallContext,
        criteria: bytes,
    ) -> Iterator[pa_flight.FlightInfo]:
        ep_host = "127.0.0.1" if self._advertised_host in ("0.0.0.0", "::") else self._advertised_host
        ep_loc = f"{self._advertised_scheme}://{ep_host}:{self.port}"
        with self._lock:
            rows = self._con.sql("SHOW TABLES").fetchall()
            infos = []
            for row in rows:
                tname = str(row[0])
                row_cnt = int(row[2]) if len(row) > 2 and row[2] is not None else -1
                q_ident = '"' + tname.replace('"', '""') + '"'
                schema_tbl = self._con.sql(f"SELECT * FROM {q_ident} LIMIT 0").arrow()
                desc = pa_flight.FlightDescriptor.for_path(tname)
                ticket = pa_flight.Ticket(json.dumps({"sql": f"SELECT * FROM {q_ident}"}).encode("utf-8"))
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

    def do_action(
        self,
        context: pa_flight.ServerCallContext,
        action: pa_flight.Action,
    ) -> Iterator[pa_flight.Result]:
        if action.type == "health":
            yield pa_flight.Result(b"ok")
            return
        if action.type == "tables":
            with self._lock:
                names = [str(r[0]) for r in self._con.sql("SHOW TABLES").fetchall()]
            yield pa_flight.Result(json.dumps(names).encode("utf-8"))
            return
        if action.type == "execute":
            sql = action.body.to_pybytes().decode("utf-8")
            with self._lock:
                res = self._con.sql(sql)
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
    )
    try:
        print(f"WarpDB Arrow Flight server listening on grpc://{host}:{server.port}", flush=True)
        server.serve()
    except KeyboardInterrupt:
        pass
    finally:
        server.close()
