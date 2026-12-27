"""Tests for WarpDB v1.3.0 Stage 3.1: Standard C Arrow ADBC 1.1.0 Driver
(`libwarpdb_adbc`) verified via `adbc_driver_manager` and `polars.read_database`,
plus Arrow Flight RPC server (`WarpFlightServer` + `pyarrow.flight.FlightClient`).
"""

from __future__ import annotations

import json
import threading
from pathlib import Path

import adbc_driver_manager.dbapi as adbc_dbapi
import polars as pl
import pyarrow as pa
import pyarrow.flight as pa_flight
import pytest

import warpdb
from warpdb.flight import WarpFlightServer


def _adbc_driver() -> str:
    p = warpdb.native_adbc_lib_path()
    assert p.is_file(), f"Missing ADBC driver library at {p}; run `make adbc`"
    return str(p)


def test_adbc_queries_ingest_prepared_transactions_and_metadata(tmp_path: Path) -> None:
    db_path = tmp_path / "adbc_db"
    conn = adbc_dbapi.connect(
        driver=_adbc_driver(),
        entrypoint="WarpdbAdbcDriverInit",
        db_kwargs={"path": str(db_path)},
        autocommit=True,
    )
    try:
        cur = conn.cursor()

        # 1. Bulk Arrow ingestion (create, append, replace, duplicate-create error)
        t1 = pa.table(
            {
                "id": pa.array([1, 2, 3], type=pa.int64()),
                "tag": pa.array(["a", "b", "a"], type=pa.string()),
                "val": pa.array([10.5, 20.0, 30.5], type=pa.float64()),
            }
        )
        n_ing = cur.adbc_ingest("metrics", t1, mode="create")
        assert n_ing == 3

        with pytest.raises(Exception):
            cur.adbc_ingest("metrics", t1, mode="create")

        t2 = pa.table(
            {
                "id": pa.array([4, 5], type=pa.int64()),
                "tag": pa.array(["c", "a"], type=pa.string()),
                "val": pa.array([40.0, 50.0], type=pa.float64()),
            }
        )
        assert cur.adbc_ingest("metrics", t2, mode="append") == 2

        # 2. Query & zero-copy Arrow result
        cur.execute("SELECT tag, COUNT(*) AS n, SUM(val) AS s FROM metrics GROUP BY tag ORDER BY tag")
        out_tbl = cur.fetch_arrow_table()
        assert out_tbl.to_pydict() == {"tag": ["a", "b", "c"], "n": [3, 1, 1], "s": [91.0, 20.0, 40.0]}

        # 3. Prepared statement with positional `?` parameter binding
        cur.adbc_prepare("SELECT id, tag FROM metrics WHERE val >= ? ORDER BY id")
        cur.execute("SELECT id, tag FROM metrics WHERE val >= ? ORDER BY id", parameters=(30.0,))
        assert cur.fetchall() == [(3, "a"), (4, "c"), (5, "a")]

        # 4. Nested LIST/STRUCT query over ADBC zero-copy stream
        cur.execute("SELECT [1, 2, 3] AS arr, {'k': 'v', 'n': 7} AS st")
        nt = cur.fetch_arrow_table()
        assert nt["arr"].to_pylist() == [[1, 2, 3]]
        assert nt["st"].to_pylist() == [{"k": "v", "n": 7}]

        # 5. ADBC Metadata APIs: GetTableTypes, GetTableSchema, GetObjects, GetInfo
        ttypes = conn.adbc_get_table_types()
        assert set(ttypes) == {"TABLE", "VIEW"}

        schema = conn.adbc_get_table_schema("metrics")
        assert schema.names == ["id", "tag", "val"]

        objs = conn.adbc_get_objects().read_all()
        assert objs.num_rows == 1
        db_schemas = objs["catalog_db_schemas"][0].as_py()
        tbl_names = [t["table_name"] for t in db_schemas[0]["db_schema_tables"]]
        assert "metrics" in tbl_names

        # 6. Replace mode
        t_rep = pa.table({"id": [99], "tag": ["z"], "val": [999.0]})
        assert cur.adbc_ingest("metrics", t_rep, mode="replace") == 1
        cur.execute("SELECT id, tag, val FROM metrics")
        assert cur.fetchall() == [(99, "z", 999.0)]
        cur.close()
    finally:
        conn.close()


def test_adbc_transactions_and_polars_read_database(tmp_path: Path) -> None:
    db_path = tmp_path / "adbc_tx_db"
    # Default AdbcDriverInit entrypoint + autocommit=False transactions
    conn = adbc_dbapi.connect(
        driver=_adbc_driver(),
        db_kwargs={"path": str(db_path)},
        autocommit=False,
    )
    try:
        cur = conn.cursor()
        cur.execute("CREATE TABLE accounts (id BIGINT, bal DOUBLE)")
        cur.execute("INSERT INTO accounts VALUES (1, 100.0), (2, 200.0)")
        conn.commit()

        # Transactional insert then ROLLBACK
        cur.execute("INSERT INTO accounts VALUES (3, 999.0)")
        conn.rollback()

        cur.execute("SELECT id, bal FROM accounts ORDER BY id")
        assert cur.fetchall() == [(1, 100.0), (2, 200.0)]

        # Transactional insert then COMMIT
        cur.execute("INSERT INTO accounts VALUES (3, 300.0)")
        conn.commit()

        # Native Polars read_database over WarpDB ADBC connection!
        df = pl.read_database("SELECT id, bal * 2 AS bal2 FROM accounts ORDER BY id", connection=conn)
        assert df.to_dict(as_series=False) == {"id": [1, 2, 3], "bal2": [200.0, 400.0, 600.0]}
        cur.close()
    finally:
        conn.close()


def test_arrow_flight_server_do_put_do_get_list_and_actions(tmp_path: Path) -> None:
    server = WarpFlightServer("grpc://127.0.0.1:0", db_dir=tmp_path / "flight_db")
    srv_thread = threading.Thread(target=server.serve, daemon=True)
    srv_thread.start()
    try:
        client = pa_flight.FlightClient(f"grpc://127.0.0.1:{server.port}")

        # 1. Health action
        health = [r.body.to_pybytes() for r in client.do_action(pa_flight.Action("health", b""))]
        assert health == [b"ok"]

        # 2. do_put replace + append
        t1 = pa.table(
            {
                "id": pa.array([1, 2, 3], type=pa.int64()),
                "region": pa.array(["us", "eu", "us"], type=pa.string()),
                "tags": pa.array([["a", "b"], ["c"], []], type=pa.list_(pa.string())),
            }
        )
        desc = pa_flight.FlightDescriptor.for_path("events")
        writer, reader = client.do_put(desc, t1.schema)
        writer.write_table(t1)
        writer.done_writing()
        meta_ack = json.loads(reader.read().to_pybytes().decode("utf-8"))
        assert meta_ack == {"table": "events", "rows": 3}
        writer.close()

        # 3. list_flights & tables action
        tables = json.loads(next(client.do_action(pa_flight.Action("tables", b""))).body.to_pybytes().decode("utf-8"))
        assert "events" in tables
        flights = list(client.list_flights())
        assert any(f.descriptor.path == [b"events"] for f in flights)

        # 4. get_flight_info + do_get SQL query (including nested LIST column!)
        q_desc = pa_flight.FlightDescriptor.for_command(
            b"SELECT id, region, tags, LEN(tags) AS n_tags FROM events WHERE region = 'us' ORDER BY id"
        )
        info = client.get_flight_info(q_desc)
        assert info.total_records == 2
        got_tbl = client.do_get(info.endpoints[0].ticket).read_all()
        assert got_tbl.to_pydict() == {
            "id": [1, 3],
            "region": ["us", "us"],
            "tags": [["a", "b"], []],
            "n_tags": [2, 0],
        }

        # 5. Execute DDL/DML action
        act_res = json.loads(
            next(client.do_action(pa_flight.Action("execute", b"CREATE TABLE kv AS SELECT 42 AS k"))).body.to_pybytes().decode("utf-8")
        )
        assert act_res["rows"] >= 0
        kv_info = client.get_flight_info(pa_flight.FlightDescriptor.for_path("kv"))
        assert client.do_get(kv_info.endpoints[0].ticket).read_all().to_pydict() == {"k": [42]}
        client.close()
    finally:
        server.close()
        srv_thread.join(timeout=5.0)
