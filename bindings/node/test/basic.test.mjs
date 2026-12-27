import test from "node:test";
import assert from "node:assert/strict";
import warpdb from "../index.js";

test("WarpDB Node.js N-API SQL, transactions, nested types, params, and inline C++23 UDF", () => {
  const con = warpdb.connect();
  try {
    con.sql("CREATE TABLE sales (id BIGINT, grp VARCHAR, amt DOUBLE)");
    con.sql("INSERT INTO sales VALUES (1, 'a', 10.5), (2, 'b', 20.0), (3, 'a', 30.5)");

    const agg = con.sql("SELECT grp, COUNT(*) AS n, SUM(amt) AS s FROM sales GROUP BY grp ORDER BY grp");
    assert.equal(agg.numRows, 2);
    assert.deepEqual(agg.columns(), ["grp", "n", "s"]);
    assert.deepEqual(agg.toObjects(), [
      { grp: "a", n: 2, s: 41.0 },
      { grp: "b", n: 1, s: 20.0 },
    ]);

    // Parameterized query
    const paramRes = con.sql("SELECT id FROM sales WHERE amt >= $1 ORDER BY id", [20.0]);
    assert.deepEqual(paramRes.rows(), [[2], [3]]);

    // Transactional rollback
    con.sql("BEGIN");
    con.sql("INSERT INTO sales VALUES (99, 'z', 500.0)");
    con.sql("ROLLBACK");
    assert.deepEqual(con.sql("SELECT COUNT(*) FROM sales").rows(), [[3]]);

    // Nested LIST, STRUCT, MAP mapped to native JS Array & Object
    const nested = con.sql("SELECT [1, 2, 3] AS arr, {'x': 42, 'y': 'hi'} AS st, MAP {'k1': 10, 'k2': 20} AS mp");
    assert.deepEqual(nested.toObjects(), [
      { arr: [1, 2, 3], st: { x: 42, y: "hi" }, mp: { k1: 10, k2: 20 } },
    ]);

    // Inline C++23 UDF
    con.registerCppUdf("square_i64", [["x", "int64"]], "int64", "return x * x;");
    assert.deepEqual(
      con.sql("SELECT id, square_i64(id) AS sq FROM sales ORDER BY id").rows(),
      [[1, 1], [2, 4], [3, 9]]
    );
  } finally {
    con.close();
  }
});
