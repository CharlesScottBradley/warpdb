"""Milestone 3 tests: zero-dependency C++23 Parquet/CSV reader & writer, CTAS/VIEW, and interactive CLI REPL."""

from __future__ import annotations

import datetime
import subprocess
from pathlib import Path

import duckdb
import polars as pl
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

import warpdb

REPO_ROOT = Path(__file__).resolve().parent.parent
CLI_BIN = REPO_ROOT / "build" / "warpdb"


def _make_rich_source(dcon: duckdb.DuckDBPyConnection) -> None:
    dcon.execute(
        """
        CREATE TABLE src AS SELECT * FROM (VALUES
            (1, 10000000001::BIGINT, 12.34::DECIMAL(10,2), 1.5::FLOAT, DATE '2026-01-15', true, 'hello_world_long_string_12345'),
            (2, 10000000002::BIGINT, -56.78::DECIMAL(10,2), -2.25::FLOAT, DATE '2026-06-30', false, 'café'),
            (3, NULL::BIGINT, NULL::DECIMAL(10,2), NULL::FLOAT, NULL::DATE, NULL::BOOLEAN, NULL::VARCHAR),
            (4, 10000000004::BIGINT, 0.00::DECIMAL(10,2), 0.0::FLOAT, DATE '1999-12-31', true, 'short'),
            (5, -42::BIGINT, 99999.99::DECIMAL(10,2), 3.125::FLOAT, DATE '2020-02-29', false, 'another_long_utf8_🚀_value')
        ) t(id, big, amt, flt, dt, flag, txt)
        """
    )


def _assert_same_table(expected, actual) -> None:
    assert len(actual) == len(expected)
    for r1, r2 in zip(expected, actual):
        for a, b in zip(r1, r2):
            if a is None or b is None:
                assert a is None and b is None, f"NULL mismatch: {a!r} vs {b!r}"
            elif isinstance(a, bool):
                assert bool(b) == a
            elif isinstance(a, (int, float)) or hasattr(a, "__float__"):
                assert abs(float(a) - float(b)) <= 1e-5 * max(1.0, abs(float(a)))
            elif isinstance(a, datetime.datetime) and isinstance(b, datetime.date):
                assert a.date() == b
            else:
                assert str(a) == str(b)


@pytest.mark.parametrize("codec", ["uncompressed", "snappy", "zstd"])
def test_native_parquet_duckdb_codecs(tmp_path: Path, codec: str) -> None:
    dcon = duckdb.connect(":memory:")
    _make_rich_source(dcon)
    p = tmp_path / f"duck_{codec}.parquet"
    dcon.execute(f"COPY src TO '{p}' (FORMAT PARQUET, COMPRESSION '{codec}')")

    expected = dcon.execute("SELECT id, big, CAST(amt AS DOUBLE), flt, dt, flag, txt FROM src ORDER BY id").fetchall()
    with warpdb.connect(tmp_path / "db") as wcon:
        got = wcon.sql(f"SELECT id, big, amt, flt, dt, flag, txt FROM '{p}' ORDER BY id").fetchall()
        _assert_same_table(expected, got)
        got2 = wcon.sql(f"SELECT id, amt FROM read_parquet('{p}') WHERE id <= 2 ORDER BY id").fetchall()
        assert len(got2) == 2 and abs(float(got2[0][1]) - 12.34) < 1e-9


def test_native_parquet_pyarrow_and_polars_v2(tmp_path: Path) -> None:
    dcon = duckdb.connect(":memory:")
    _make_rich_source(dcon)
    tbl = dcon.sql("SELECT * FROM src").to_arrow_table()
    expected = dcon.execute("SELECT id, big, CAST(amt AS DOUBLE), flt, dt, flag, txt FROM src ORDER BY id").fetchall()

    p_pa_v1 = tmp_path / "pa_v1.parquet"
    p_pa_v2 = tmp_path / "pa_v2.parquet"
    p_pl_zstd = tmp_path / "pl_zstd.parquet"
    pq.write_table(tbl, p_pa_v1, compression="snappy", version="1.0")
    pq.write_table(tbl, p_pa_v2, compression="zstd", version="2.6")
    pl.from_arrow(tbl).write_parquet(p_pl_zstd, compression="zstd")

    with warpdb.connect(tmp_path / "db") as wcon:
        for p in [p_pa_v1, p_pa_v2, p_pl_zstd]:
            got = wcon.sql(f"SELECT id, big, amt, flt, dt, flag, txt FROM '{p}' ORDER BY id").fetchall()
            _assert_same_table(expected, got)


def test_native_parquet_large_dictionary_and_multi_rowgroup(tmp_path: Path) -> None:
    n = 25_000
    tbl = pa.table(
        {
            "k": pa.array(list(range(n)), type=pa.int32()),
            "grp": pa.array([f"cat_{i % 50}" for i in range(n)], type=pa.string()),
            "v": pa.array([float(i % 100) * 0.5 for i in range(n)], type=pa.float64()),
        }
    )
    p = tmp_path / "multi_rg.parquet"
    pq.write_table(tbl, p, row_group_size=8_192, compression="snappy", use_dictionary=True)

    dcon = duckdb.connect(":memory:")
    sql = f"SELECT grp, COUNT(*) AS n, SUM(v) AS s FROM '{p}' WHERE k >= 1000 GROUP BY grp ORDER BY s DESC, grp ASC LIMIT 10"
    exp = dcon.execute(sql).fetchall()
    with warpdb.connect(tmp_path / "db") as wcon:
        got = wcon.sql(sql).fetchall()
    _assert_same_table(exp, got)


def test_native_csv_reader_and_copy_to_roundtrip(tmp_path: Path) -> None:
    dcon = duckdb.connect(":memory:")
    _make_rich_source(dcon)
    p_csv = tmp_path / "src.csv"
    dcon.execute(f"COPY src TO '{p_csv}' (HEADER, DELIMITER ',')")
    expected = dcon.execute("SELECT id, big, CAST(amt AS DOUBLE), dt, flag, txt FROM src ORDER BY id").fetchall()

    out_pq = tmp_path / "copied.parquet"
    out_csv = tmp_path / "copied.csv"
    with warpdb.connect(tmp_path / "db") as wcon:
        got = wcon.sql(f"SELECT id, big, amt, dt, flag, txt FROM read_csv('{p_csv}') ORDER BY id").fetchall()
        _assert_same_table(expected, got)
        wcon.sql(f"COPY (SELECT id, big, amt, dt, flag, txt FROM '{p_csv}' ORDER BY id) TO '{out_pq}'")
        wcon.sql(f"COPY (SELECT id, big, amt, dt, flag, txt FROM '{p_csv}' ORDER BY id) TO '{out_csv}'")

    # DuckDB, PyArrow, and Polars must all read WarpDB's emitted Parquet cleanly
    _assert_same_table(expected, dcon.execute(f"SELECT * FROM '{out_pq}' ORDER BY id").fetchall())
    assert pq.read_table(out_pq).num_rows == 5
    assert pl.read_parquet(out_pq).height == 5
    _assert_same_table(expected, dcon.execute(f"SELECT * FROM read_csv_auto('{out_csv}') ORDER BY id").fetchall())


def test_ctas_views_drop_show_describe_persistence(tmp_path: Path) -> None:
    db_dir = tmp_path / "catalog_db"
    dcon = duckdb.connect(":memory:")
    _make_rich_source(dcon)
    p = tmp_path / "src.parquet"
    dcon.execute(f"COPY src TO '{p}' (FORMAT PARQUET, COMPRESSION 'snappy')")

    with warpdb.connect(db_dir) as wcon:
        wcon.sql(f"CREATE TABLE items AS SELECT id, amt, txt FROM '{p}' WHERE amt IS NOT NULL")
        wcon.sql("CREATE VIEW pos_items AS SELECT id, txt FROM items WHERE amt > 0")
        tables = wcon.sql("SHOW TABLES").fetchall()
        names = {r[0]: r[1] for r in tables}
        assert names["items"] == "TABLE" and names["pos_items"] == "VIEW"
        desc = wcon.sql("DESCRIBE items").fetchall()
        assert [r[0] for r in desc] == ["id", "amt", "txt"]
        assert len(wcon.sql("SELECT * FROM pos_items").fetchall()) == 2

    # Reopen persisted db_dir cleanly in a fresh Connection
    with warpdb.connect(db_dir) as wcon2:
        got = wcon2.sql("SELECT id, txt FROM pos_items ORDER BY id").fetchall()
        assert [r[0] for r in got] == [1, 5]
        wcon2.sql("DROP VIEW pos_items")
        wcon2.sql("DROP TABLE items")
        assert wcon2.sql("SHOW TABLES").fetchall() == []


def test_zero_python_cli_parquet_import_and_repl(tmp_path: Path) -> None:
    assert CLI_BIN.exists(), f"Missing native CLI: {CLI_BIN}"
    dcon = duckdb.connect(":memory:")
    _make_rich_source(dcon)
    p = tmp_path / "data.parquet"
    dcon.execute(f"COPY src TO '{p}' (FORMAT PARQUET, COMPRESSION 'snappy')")

    # 1. Direct query on Parquet with ZERO Python
    r1 = subprocess.run(
        [str(CLI_BIN), "query", "--format", "csv", "-c", f"SELECT COUNT(*) AS n, SUM(amt) AS s FROM '{p}' WHERE amt > 0"],
        capture_output=True,
        text=True,
        check=True,
    )
    assert "2," in r1.stdout

    # 2. Import + REPL dot-commands + multi-line SQL + persistence across restarts
    pdb = tmp_path / "repl_db"
    subprocess.run([str(CLI_BIN), "import", str(p), "--as", "orders", "--db", str(pdb)], capture_output=True, text=True, check=True)

    repl_in = """
.tables
.schema orders
.timer on
.mode box
CREATE TABLE hi AS
SELECT id, amt, txt
FROM orders
WHERE amt >= 10;
CREATE VIEW v_hi AS SELECT COUNT(*) AS cnt FROM hi;
.explain SELECT * FROM hi
SELECT * FROM v_hi;
.mode csv
SELECT id, txt FROM hi ORDER BY id;
.quit
"""
    r2 = subprocess.run([str(CLI_BIN), str(pdb)], input=repl_in, capture_output=True, text=True, check=True)
    assert "TABLE orders" in r2.stdout
    assert "WarpDB Physical Execution Plan" in r2.stdout
    assert "Run Time:" in r2.stdout
    assert "1,hello_world_long_string_12345" in r2.stdout

    # 3. Verify persistence in a brand-new CLI invocation
    r3 = subprocess.run(
        [str(CLI_BIN), "query", "--db", str(pdb), "--format", "csv", "-c", "SELECT cnt FROM v_hi"],
        capture_output=True,
        text=True,
        check=True,
    )
    assert "\n2\n" in r3.stdout


@pytest.mark.parametrize(
    "sql",
    [
        "SELECT COUNT(*) FROM src",
        "SELECT SUM(amt), AVG(amt), MIN(amt), MAX(amt) FROM src",
        "SELECT id, txt FROM src WHERE txt LIKE 'hello%'",
        "SELECT id, txt FROM src WHERE txt LIKE '%utf8%'",
        "SELECT id, EXTRACT(YEAR FROM dt) AS yr FROM src WHERE dt IS NOT NULL ORDER BY id",
        "SELECT id, DATE_TRUNC('month', dt) AS dm FROM src WHERE dt IS NOT NULL ORDER BY id",
        "SELECT id, SUBSTRING(txt FROM 1 FOR 5) AS s5 FROM src WHERE txt IS NOT NULL ORDER BY id",
        "SELECT flag, COUNT(*) AS n FROM src WHERE flag IS NOT NULL GROUP BY flag ORDER BY flag",
        "SELECT id FROM src WHERE amt > 0 UNION SELECT id FROM src WHERE id = 4 ORDER BY id",
        "SELECT id FROM src WHERE amt IS NOT NULL INTERSECT SELECT id FROM src WHERE id >= 2 ORDER BY id",
        "SELECT id FROM src WHERE amt IS NOT NULL EXCEPT SELECT id FROM src WHERE id = 2 ORDER BY id",
        "SELECT id FROM src WHERE EXISTS (SELECT 1 FROM src s2 WHERE s2.id = src.id AND s2.amt > 0) ORDER BY id",
    ],
)
def test_direct_parquet_query_matrix(tmp_path: Path, sql: str) -> None:
    dcon = duckdb.connect(":memory:")
    _make_rich_source(dcon)
    p = tmp_path / "matrix.parquet"
    dcon.execute(f"COPY src TO '{p}' (FORMAT PARQUET, COMPRESSION 'snappy')")
    exp = dcon.execute(sql).fetchall()
    wsql = sql.replace("FROM src s2", f"FROM '{p}' s2").replace("FROM src", f"FROM '{p}' AS src")
    with warpdb.connect(tmp_path / "db") as wcon:
        got = wcon.sql(wsql).fetchall()
    _assert_same_table(exp, got)

