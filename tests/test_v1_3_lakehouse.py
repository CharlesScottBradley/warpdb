"""Tests for WarpDB v1.3.0 Stage 2.2: Pure-C++23 Open Lakehouse Readers
(Delta Lake & Apache Iceberg) including checkpoints, Avro OCF manifests,
time travel (VERSION AS OF / SNAPSHOT AS OF), partition/stats/bounds pruning,
mock-S3 SigV4 remote httpfs, and explicit errors on deletionVectors / delete files.
"""

from __future__ import annotations

import importlib.util
import json
from pathlib import Path
from typing import Dict

import pyarrow as pa
import pytest
from deltalake import DeltaTable, write_deltalake
from pyiceberg.catalog.sql import SqlCatalog
from pyiceberg.partitioning import PartitionField, PartitionSpec
from pyiceberg.schema import Schema
from pyiceberg.transforms import IdentityTransform
from pyiceberg.types import DoubleType, LongType, NestedField, StringType

import warpdb

_m8_spec = importlib.util.spec_from_file_location(
    "_m8_mod", Path(__file__).resolve().parent / "test_m8_httpfs_pgwire_udaf_shm.py"
)
assert _m8_spec and _m8_spec.loader
_m8_mod = importlib.util.module_from_spec(_m8_spec)
_m8_spec.loader.exec_module(_m8_mod)
_RangeServer = _m8_mod._RangeServer


def _tree_to_s3_files(root_dir: Path, s3_prefix: str) -> Dict[str, bytes]:
    files: Dict[str, bytes] = {}
    for p in root_dir.rglob("*"):
        if p.is_file():
            rel = p.relative_to(root_dir).as_posix()
            files[f"/{s3_prefix}/{rel}"] = p.read_bytes()
    return files


def test_delta_lake_multicommit_checkpoint_timetravel_and_pruning(tmp_path: Path) -> None:
    dt_dir = tmp_path / "orders_delta"

    # Version 0: initial partitioned write
    t0 = pa.table(
        {
            "id": pa.array([1, 2, 3], type=pa.int64()),
            "region": pa.array(["us", "us", "eu"], type=pa.string()),
            "amount": pa.array([10.5, 20.0, 30.25], type=pa.float64()),
        }
    )
    write_deltalake(str(dt_dir), t0, partition_by=["region"])

    # Version 1: append a new partition
    t1 = pa.table(
        {
            "id": pa.array([4, 5], type=pa.int64()),
            "region": pa.array(["apac", "eu"], type=pa.string()),
            "amount": pa.array([40.0, 50.5], type=pa.float64()),
        }
    )
    write_deltalake(str(dt_dir), t1, mode="append", partition_by=["region"])

    # Version 2: delete row id = 2 (generates remove + add in _delta_log)
    dt = DeltaTable(str(dt_dir))
    dt.delete("id = 2")

    # Write a real Parquet checkpoint at version 2!
    dt.create_checkpoint()
    assert (dt_dir / "_delta_log" / "_last_checkpoint").exists()

    # Version 3: append after checkpoint so both checkpoint Parquet + post-checkpoint JSON are exercised
    t3 = pa.table(
        {
            "id": pa.array([6], type=pa.int64()),
            "region": pa.array(["us"], type=pa.string()),
            "amount": pa.array([60.75], type=pa.float64()),
        }
    )
    write_deltalake(str(dt_dir), t3, mode="append", partition_by=["region"])

    wcon = warpdb.connect()

    # Latest state (version 3) must match deltalake exact rows
    expected_latest = sorted(
        [(r["id"], r["region"], r["amount"]) for r in DeltaTable(str(dt_dir)).to_pyarrow_table().to_pylist()]
    )
    got_latest = wcon.sql(f"SELECT id, region, amount FROM delta_scan('{dt_dir}') ORDER BY id").fetchall()
    assert got_latest == expected_latest
    assert got_latest == [(1, "us", 10.5), (3, "eu", 30.25), (4, "apac", 40.0), (5, "eu", 50.5), (6, "us", 60.75)]

    # Time travel: named parameter syntax & VERSION AS OF syntax
    got_v0 = wcon.sql(f"SELECT id, region, amount FROM delta_scan('{dt_dir}', version => 0) ORDER BY id").fetchall()
    assert got_v0 == [(1, "us", 10.5), (2, "us", 20.0), (3, "eu", 30.25)]

    got_v1 = wcon.sql(f"SELECT id, region, amount FROM delta_scan('{dt_dir}') VERSION AS OF 1 ORDER BY id").fetchall()
    assert got_v1 == [(1, "us", 10.5), (2, "us", 20.0), (3, "eu", 30.25), (4, "apac", 40.0), (5, "eu", 50.5)]

    got_v2 = wcon.sql(f"SELECT id, region, amount FROM delta_scan('{dt_dir}') VERSION AS OF 2 ORDER BY id").fetchall()
    assert got_v2 == [(1, "us", 10.5), (3, "eu", 30.25), (4, "apac", 40.0), (5, "eu", 50.5)]

    # Partition & stats pruning including 0-row pruned result
    assert wcon.sql(f"SELECT id, amount FROM delta_scan('{dt_dir}') WHERE region = 'eu' ORDER BY id").fetchall() == [
        (3, 30.25),
        (5, 50.5),
    ]
    assert wcon.sql(f"SELECT id, amount FROM delta_scan('{dt_dir}') WHERE id > 1000").fetchall() == []

    # Remote mock-S3 SigV4 test + prove partition pruning skips non-matching Parquet files over HTTP!
    s3_files = _tree_to_s3_files(dt_dir, "lake/orders_delta")
    srv = _RangeServer(s3_files, require_sigv4=("AKIA_DELTA", "SECRET_DELTA", "us-east-1"))
    try:
        rcon = warpdb.connect()
        rcon.sql(
            f"CREATE SECRET s3_delta (TYPE S3, KEY_ID 'AKIA_DELTA', SECRET 'SECRET_DELTA', "
            f"REGION 'us-east-1', ENDPOINT '127.0.0.1:{srv.port}', URL_STYLE 'path', USE_SSL false)"
        )
        r_rows = rcon.sql(
            "SELECT id, region, amount FROM delta_scan('s3://lake/orders_delta') WHERE region = 'apac' ORDER BY id"
        ).fetchall()
        assert r_rows == [(4, "apac", 40.0)]
        assert srv.sigv4_verified > 0
        # Verify non-apac partition Parquet files were pruned and never requested!
        requested_paths = list(srv.paths)
        assert any("region=apac" in p for p in requested_paths)
        assert not any("region=eu" in p for p in requested_paths)
        assert not any("region=us" in p for p in requested_paths)
    finally:
        srv.close()


def test_delta_lake_deletion_vector_rejected_explicitly(tmp_path: Path) -> None:
    dt_dir = tmp_path / "dv_delta"
    write_deltalake(str(dt_dir), pa.table({"id": [1, 2, 3]}))

    # Append a commit 1 with an active deletionVector on a file
    dv_commit = dt_dir / "_delta_log" / "00000000000000000001.json"
    dv_action = {
        "add": {
            "path": "part-dv.parquet",
            "partitionValues": {},
            "size": 123,
            "modificationTime": 1700000000000,
            "dataChange": True,
            "deletionVector": {
                "storageType": "u",
                "pathOrInlineDv": "ab^-aqEH.-t@S}K{vb[*k^",
                "offset": 1,
                "sizeInBytes": 36,
                "cardinality": 1,
            },
        }
    }
    dv_commit.write_text(json.dumps(dv_action) + "\n", encoding="utf-8")

    wcon = warpdb.connect()
    with pytest.raises(RuntimeError, match="deletionVectors"):
        wcon.sql(f"SELECT * FROM delta_scan('{dt_dir}')")


def test_iceberg_multisnap_avro_timetravel_bounds_pruning_and_s3(tmp_path: Path) -> None:
    warehouse = tmp_path / "iceberg_wh"
    warehouse.mkdir()
    cat = SqlCatalog(
        "local_test",
        **{
            "uri": f"sqlite:///{tmp_path / 'catalog.db'}",
            "warehouse": f"file://{warehouse}",
        },
    )
    cat.create_namespace("ns")

    schema = Schema(
        NestedField(1, "id", LongType(), required=False),
        NestedField(2, "region", StringType(), required=False),
        NestedField(3, "val", DoubleType(), required=False),
    )
    pspec = PartitionSpec(PartitionField(source_id=2, field_id=1000, transform=IdentityTransform(), name="region"))
    tbl = cat.create_table("ns.events", schema=schema, partition_spec=pspec)

    # Snapshot 1: us rows
    tbl.append(
        pa.table(
            {
                "id": pa.array([1, 2, 3], type=pa.int64()),
                "region": pa.array(["us", "us", "us"], type=pa.string()),
                "val": pa.array([10.0, 20.0, 30.0], type=pa.float64()),
            }
        )
    )
    snap1_id = tbl.current_snapshot().snapshot_id

    # Snapshot 2: eu rows
    tbl.append(
        pa.table(
            {
                "id": pa.array([100, 200], type=pa.int64()),
                "region": pa.array(["eu", "eu"], type=pa.string()),
                "val": pa.array([100.5, 200.5], type=pa.float64()),
            }
        )
    )
    snap2_id = tbl.current_snapshot().snapshot_id

    # Snapshot 3: apac rows
    tbl.append(
        pa.table(
            {
                "id": pa.array([500], type=pa.int64()),
                "region": pa.array(["apac"], type=pa.string()),
                "val": pa.array([500.25], type=pa.float64()),
            }
        )
    )

    tbl_root = warehouse / "ns" / "events"
    wcon = warpdb.connect()

    # Latest snapshot parity vs PyIceberg
    exp_latest = sorted([(r["id"], r["region"], r["val"]) for r in tbl.scan().to_arrow().to_pylist()])
    got_latest = wcon.sql(f"SELECT id, region, val FROM iceberg_scan('{tbl_root}') ORDER BY id").fetchall()
    assert got_latest == exp_latest
    assert got_latest == [
        (1, "us", 10.0),
        (2, "us", 20.0),
        (3, "us", 30.0),
        (100, "eu", 100.5),
        (200, "eu", 200.5),
        (500, "apac", 500.25),
    ]

    # Time travel: named parameter syntax & SNAPSHOT AS OF syntax
    got_s1 = wcon.sql(f"SELECT id, region, val FROM iceberg_scan('{tbl_root}', snapshot_id => {snap1_id}) ORDER BY id").fetchall()
    assert got_s1 == [(1, "us", 10.0), (2, "us", 20.0), (3, "us", 30.0)]

    got_s2 = wcon.sql(f"SELECT id, region, val FROM iceberg_scan('{tbl_root}') SNAPSHOT AS OF {snap2_id} ORDER BY id").fetchall()
    assert got_s2 == [(1, "us", 10.0), (2, "us", 20.0), (3, "us", 30.0), (100, "eu", 100.5), (200, "eu", 200.5)]

    # Bounds pruning including 0-row pruned result
    assert wcon.sql(f"SELECT id, val FROM iceberg_scan('{tbl_root}') WHERE id >= 400 ORDER BY id").fetchall() == [(500, 500.25)]
    assert wcon.sql(f"SELECT id, val FROM iceberg_scan('{tbl_root}') WHERE id > 9999").fetchall() == []

    # Remote mock-S3 SigV4 test + prove bounds/partition pruning skips irrelevant Parquet data files!
    meta_files = sorted((tbl_root / "metadata").glob("*.metadata.json"))
    latest_meta_name = meta_files[-1].name
    s3_files = _tree_to_s3_files(tbl_root, "lake/iceberg_events")
    # Also expose version-hint.text pointing at latest metadata file for root-directory S3 scan
    s3_files["/lake/iceberg_events/metadata/version-hint.text"] = latest_meta_name.encode("utf-8")

    srv = _RangeServer(s3_files, require_sigv4=("AKIA_ICE", "SECRET_ICE", "us-east-1"))
    try:
        rcon = warpdb.connect()
        rcon.sql(
            f"CREATE SECRET s3_ice (TYPE S3, KEY_ID 'AKIA_ICE', SECRET 'SECRET_ICE', "
            f"REGION 'us-east-1', ENDPOINT '127.0.0.1:{srv.port}', URL_STYLE 'path', USE_SSL false)"
        )
        r_rows = rcon.sql(
            "SELECT id, region, val FROM iceberg_scan('s3://lake/iceberg_events') WHERE id >= 400 ORDER BY id"
        ).fetchall()
        assert r_rows == [(500, "apac", 500.25)]
        assert srv.sigv4_verified > 0
        requested_paths = list(srv.paths)
        # Only apac data file should be fetched; us and eu data files must be pruned by Iceberg bounds!
        data_reqs = [p for p in requested_paths if "/data/" in p]
        assert len(data_reqs) > 0
        assert all("region=apac" in p for p in data_reqs)
    finally:
        srv.close()


def _avro_zigzag(n: int) -> bytes:
    u = (n << 1) ^ (n >> 63)
    out = bytearray()
    while u >= 0x80:
        out.append((u & 0x7F) | 0x80)
        u >>= 7
    out.append(u)
    return bytes(out)


def _avro_bytes(b: bytes) -> bytes:
    return _avro_zigzag(len(b)) + b


def _write_mini_avro_ocf(path: Path, schema_dict: dict, payload: bytes, obj_count: int, codec: str = "deflate") -> None:
    import zlib

    sync = b"WARPDB_SYNC_1234"
    schema_bytes = json.dumps(schema_dict).encode("utf-8")
    meta = {
        b"avro.schema": schema_bytes,
        b"avro.codec": codec.encode("utf-8"),
    }
    hdr = bytearray(b"Obj\x01")
    hdr += _avro_zigzag(len(meta))
    for k, v in meta.items():
        hdr += _avro_bytes(k) + _avro_bytes(v)
    hdr += _avro_zigzag(0)
    hdr += sync
    if codec == "deflate":
        comp = zlib.compressobj(level=6, wbits=-zlib.MAX_WBITS)
        blk = comp.compress(payload) + comp.flush()
    else:
        blk = payload
    hdr += _avro_zigzag(obj_count) + _avro_zigzag(len(blk)) + blk + sync
    path.write_bytes(bytes(hdr))


def test_iceberg_delete_file_rejected_explicitly(tmp_path: Path) -> None:
    """Verify Apache Iceberg position/equality delete manifests (content == 1) fail cleanly with a clear error."""
    tbl_root = tmp_path / "iceberg_del"
    meta_dir = tbl_root / "metadata"
    meta_dir.mkdir(parents=True)

    ml_schema = {
        "type": "record",
        "name": "manifest_file",
        "fields": [
            {"name": "manifest_path", "type": "string"},
            {"name": "manifest_length", "type": "long"},
            {"name": "partition_spec_id", "type": "int"},
            {"name": "content", "type": "int"},
            {"name": "added_files_count", "type": "int"},
            {"name": "existing_files_count", "type": "int"},
        ],
    }
    ml_path = meta_dir / "snap-1-ml.avro"
    rec_payload = (
        _avro_bytes(str(meta_dir / "del-manifest.avro").encode("utf-8"))
        + _avro_zigzag(100)
        + _avro_zigzag(0)
        + _avro_zigzag(1)  # content = 1 (DELETES!)
        + _avro_zigzag(1)
        + _avro_zigzag(0)
    )
    _write_mini_avro_ocf(ml_path, ml_schema, rec_payload, 1, codec="deflate")

    meta_json = {
        "format-version": 2,
        "table-uuid": "00000000-0000-0000-0000-000000000001",
        "location": str(tbl_root),
        "current-snapshot-id": 1001,
        "schemas": [{"schema-id": 0, "type": "struct", "fields": [{"id": 1, "name": "id", "required": False, "type": "long"}]}],
        "current-schema-id": 0,
        "snapshots": [
            {
                "snapshot-id": 1001,
                "manifest-list": str(ml_path),
            }
        ],
    }
    (meta_dir / "v1.metadata.json").write_text(json.dumps(meta_json), encoding="utf-8")
    (meta_dir / "version-hint.text").write_text("1\n", encoding="utf-8")

    wcon = warpdb.connect()
    with pytest.raises(RuntimeError, match="delete files"):
        wcon.sql(f"SELECT * FROM iceberg_scan('{tbl_root}')")
