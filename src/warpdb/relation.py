"""Composable lazy relational query builder (`WarpRelation`) for WarpDB."""

from __future__ import annotations

import re
from pathlib import Path
from typing import TYPE_CHECKING, Any, List, Optional, Tuple, Union

import pyarrow as pa

if TYPE_CHECKING:
    from .runtime import Connection, QueryResult

_SIMPLE_IDENT_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
_VALID_JOIN_TYPES = frozenset({"INNER", "LEFT", "RIGHT", "FULL", "SEMI", "ANTI", "CROSS", "ASOF", "LEFT ASOF"})


def _quote_ident(name: str) -> str:
    if _SIMPLE_IDENT_RE.match(name):
        return name
    return '"' + name.replace('"', '""') + '"'


def _strip_trailing_semicolon(sql: str) -> str:
    """Strip trailing SQL semicolons and outer whitespace without breaking trailing comments."""
    s = sql.strip()
    while s.endswith(";"):
        s = s[:-1].rstrip()
    # If SQL ends with a line comment containing no trailing newline, append a newline so wrapping in (...) is valid
    lines = s.splitlines()
    if lines and "--" in lines[-1]:
        # Check if -- appears outside single/double quotes on the last line
        ln = lines[-1]
        in_sq = False
        in_dq = False
        for i, ch in enumerate(ln):
            if ch == "'" and not in_dq:
                in_sq = not in_sq
            elif ch == '"' and not in_sq:
                in_dq = not in_dq
            elif not in_sq and not in_dq and ch == "-" and i + 1 < len(ln) and ln[i + 1] == "-":
                s = s + "\n"
                break
    return s


class WarpRelation:
    """Lazy composable SQL relation that compiles and executes only on materialization."""

    def __init__(self, con: "Connection", sql: str, alias_name: Optional[str] = None) -> None:
        self._con = con
        self._sql = _strip_trailing_semicolon(sql)
        self._alias = alias_name

    def sql_query(self) -> str:
        """Return the underlying SQL query representing this relation."""
        return self._sql

    def alias(self, name: str) -> "WarpRelation":
        """Attach an alias used when joining this relation with another relation."""
        return WarpRelation(self._con, self._sql, alias_name=name)

    def _as_subquery(self, default_alias: str) -> Tuple[str, str]:
        al = _quote_ident(self._alias or default_alias)
        return f"({self._sql}) AS {al}", al

    def filter(self, predicate: str) -> "WarpRelation":
        """Apply a WHERE predicate lazily."""
        sub, _ = self._as_subquery("_rel")
        return WarpRelation(self._con, f"SELECT * FROM {sub} WHERE {predicate}")

    def project(self, *exprs: str) -> "WarpRelation":
        """Project one or more SQL expressions lazily."""
        if not exprs:
            raise ValueError("project() requires at least one column or expression")
        proj = ", ".join(e.strip() for e in exprs if e and e.strip())
        if not proj:
            raise ValueError("project() requires non-empty expressions")
        sub, _ = self._as_subquery("_rel")
        return WarpRelation(self._con, f"SELECT {proj} FROM {sub}")

    def aggregate(self, aggr_expr: str, group_expr: str = "") -> "WarpRelation":
        """Apply GROUP BY / aggregate expressions lazily."""
        sub, _ = self._as_subquery("_rel")
        grp = group_expr.strip()
        if grp:
            return WarpRelation(self._con, f"SELECT {aggr_expr} FROM {sub} GROUP BY {grp}")
        return WarpRelation(self._con, f"SELECT {aggr_expr} FROM {sub}")

    def order(self, order_expr: str) -> "WarpRelation":
        """Apply ORDER BY lazily."""
        sub, _ = self._as_subquery("_rel")
        return WarpRelation(self._con, f"SELECT * FROM {sub} ORDER BY {order_expr}")

    def limit(self, n: int, offset: int = 0) -> "WarpRelation":
        """Apply LIMIT (and optional OFFSET) lazily."""
        if int(n) < 0 or int(offset) < 0:
            raise ValueError("limit and offset must be non-negative")
        sub, _ = self._as_subquery("_rel")
        if int(offset) > 0:
            return WarpRelation(self._con, f"SELECT * FROM {sub} LIMIT {int(n)} OFFSET {int(offset)}")
        return WarpRelation(self._con, f"SELECT * FROM {sub} LIMIT {int(n)}")

    def distinct(self) -> "WarpRelation":
        """Apply SELECT DISTINCT lazily."""
        sub, _ = self._as_subquery("_rel")
        return WarpRelation(self._con, f"SELECT DISTINCT * FROM {sub}")

    def union(self, other: "WarpRelation", *, all: bool = True) -> "WarpRelation":  # noqa: A002
        """Combine two relations with UNION [ALL] lazily."""
        if other._con is not self._con:
            raise ValueError("Cannot union WarpRelations bound to different Connection instances")
        op = "UNION ALL" if all else "UNION"
        return WarpRelation(self._con, f"SELECT * FROM ({self._sql}) AS _u1 {op} SELECT * FROM ({other._sql}) AS _u2")

    def join(self, other: "WarpRelation", condition: str = "", how: str = "inner") -> "WarpRelation":
        """Join this relation with another `WarpRelation` lazily."""
        if other._con is not self._con:
            raise ValueError("Cannot join WarpRelations bound to different Connection instances")
        jtype = " ".join(how.strip().upper().split())
        if jtype not in _VALID_JOIN_TYPES:
            raise ValueError(f"Unsupported join type {how!r}; expected one of {sorted(_VALID_JOIN_TYPES)}")
        l_sub, l_al = self._as_subquery("_l")
        r_default = "_r" if l_al != "_r" else "_r2"
        r_sub, r_al = other._as_subquery(r_default)
        if jtype == "CROSS":
            return WarpRelation(self._con, f"SELECT * FROM {l_sub} CROSS JOIN {r_sub}")
        cond = condition.strip()
        if not cond:
            raise ValueError(f"{jtype} JOIN requires a join condition")
        if _SIMPLE_IDENT_RE.match(cond):
            q_col = _quote_ident(cond)
            cond = f"{l_al}.{q_col} = {r_al}.{q_col}"
        return WarpRelation(self._con, f"SELECT * FROM {l_sub} {jtype} JOIN {r_sub} ON {cond}")

    def explain(self, *, analyze: bool = False) -> str:
        """Return the physical query plan (or EXPLAIN ANALYZE telemetry)."""
        kw = "EXPLAIN ANALYZE" if analyze else "EXPLAIN"
        row = self._con.sql(f"{kw} {self._sql}").fetchone()
        return str(row[0]) if row else ""

    def execute(self, **kwargs: Any) -> "QueryResult":
        """Compile and execute this relation, returning a `QueryResult`."""
        return self._con.sql(self._sql, **kwargs)

    def arrow(self, **kwargs: Any) -> pa.Table:
        return self.execute(**kwargs).arrow()

    def to_arrow(self, **kwargs: Any) -> pa.Table:
        return self.execute(**kwargs).arrow()

    def pl(self, **kwargs: Any) -> Any:
        return self.execute(**kwargs).pl()

    def df(self, **kwargs: Any) -> Any:
        return self.execute(**kwargs).df()

    def fetchall(self, **kwargs: Any) -> List[Tuple[Any, ...]]:
        return self.execute(**kwargs).fetchall()

    def fetchone(self, **kwargs: Any) -> Optional[Tuple[Any, ...]]:
        return self.execute(**kwargs).fetchone()

    def count(self, **kwargs: Any) -> int:
        sub, _ = self._as_subquery("_cnt")
        row = self._con.sql(f"SELECT COUNT(*) FROM {sub}", **kwargs).fetchone()
        return int(row[0]) if row else 0

    def create(self, table_name: str, *, replace: bool = False) -> None:
        """Materialize this relation as a persistent table in the session catalog."""
        hdr = "CREATE OR REPLACE TABLE" if replace else "CREATE TABLE"
        self._con.sql(f"{hdr} {_quote_ident(table_name)} AS {self._sql}")

    def to_parquet(self, path: Union[str, Path]) -> None:
        """Export this relation directly to Parquet via native C++23 COPY TO."""
        p_esc = str(path).replace("'", "''")
        self._con.sql(f"COPY ({self._sql}) TO '{p_esc}' (FORMAT PARQUET)")

    def to_csv(self, path: Union[str, Path]) -> None:
        """Export this relation directly to CSV via native C++23 COPY TO."""
        p_esc = str(path).replace("'", "''")
        self._con.sql(f"COPY ({self._sql}) TO '{p_esc}' (FORMAT CSV)")

    def __repr__(self) -> str:
        preview = self._sql if len(self._sql) <= 120 else self._sql[:117] + "..."
        return f"WarpRelation({preview!r})"
