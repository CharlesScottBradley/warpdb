use warpdb::{Connection, Value};

#[test]
fn test_sql_dml_transactions_nested_and_udf() {
    let con = Connection::open_in_memory().expect("open in-memory warpdb");

    con.execute("CREATE TABLE items (id BIGINT, grp VARCHAR, price DOUBLE)")
        .expect("create table");
    con.execute("INSERT INTO items VALUES (1, 'a', 10.5), (2, 'b', 20.0), (3, 'a', 30.5)")
        .expect("insert");

    let res = con
        .execute("SELECT grp, COUNT(*) AS n, SUM(price) AS total FROM items GROUP BY grp ORDER BY grp")
        .expect("group by");
    assert_eq!(res.num_rows(), 2);
    assert_eq!(res.column_names(), vec!["grp", "n", "total"]);
    assert_eq!(
        res.rows(),
        vec![
            vec![Value::String("a".into()), Value::Int64(2), Value::Float64(41.0)],
            vec![Value::String("b".into()), Value::Int64(1), Value::Float64(20.0)],
        ]
    );

    // Transactional rollback & commit
    con.execute("BEGIN").expect("begin");
    con.execute("INSERT INTO items VALUES (4, 'z', 999.0)").expect("tx insert");
    con.execute("ROLLBACK").expect("rollback");
    let cnt = con.execute("SELECT COUNT(*) FROM items").expect("count");
    assert_eq!(cnt.rows(), vec![vec![Value::Int64(3)]]);

    // Nested LIST, STRUCT, MAP round-trip through Arrow C Data Interface
    let nested = con
        .execute("SELECT [10, 20, 30] AS nums, {'k': 'ok', 'v': 7} AS info, MAP {'x': 1, 'y': 2} AS m")
        .expect("nested");
    assert_eq!(
        nested.rows(),
        vec![vec![
            Value::List(vec![Value::Int64(10), Value::Int64(20), Value::Int64(30)]),
            Value::Struct(vec![
                ("k".into(), Value::String("ok".into())),
                ("v".into(), Value::Int64(7)),
            ]),
            Value::Map(vec![
                (Value::String("x".into()), Value::Int64(1)),
                (Value::String("y".into()), Value::Int64(2)),
            ]),
        ]]
    );

    // Inline C++23 UDF registration & execution
    con.register_cpp_udf("triple_x", &[("x", "int64")], "int64", "return x * 3;", "")
        .expect("register udf");
    let ures = con
        .execute("SELECT id, triple_x(id) AS t FROM items ORDER BY id")
        .expect("udf query");
    assert_eq!(
        ures.rows(),
        vec![
            vec![Value::Int64(1), Value::Int64(3)],
            vec![Value::Int64(2), Value::Int64(6)],
            vec![Value::Int64(3), Value::Int64(9)],
        ]
    );

    // Raw Arrow C Data Interface handoff ownership test
    let (schema, array) = ures.into_arrow_c();
    assert_eq!(array.length, 3);
    assert_eq!(schema.n_children, 2);
}
