"""PEP 249 (Python Database API Specification v2.0) interface for WarpDB."""

from __future__ import annotations

import datetime
import time
from typing import TYPE_CHECKING, Any, Iterable, Iterator, List, Mapping, Optional, Sequence, Tuple, Union

import pyarrow as pa

if TYPE_CHECKING:
    from .runtime import Connection, QueryResult

apilevel = "2.0"
threadsafety = 1
paramstyle = "qmark"


class Warning(Exception):  # noqa: A001
    """PEP 249 Warning base class."""


class Error(Exception):
    """PEP 249 Error base class."""


class InterfaceError(Error):
    """Error related to the database interface rather than the database itself."""


class DatabaseError(Error):
    """Error related to the database."""


class DataError(DatabaseError):
    """Error due to problems with processed data (e.g., division by zero, out of range)."""


class OperationalError(DatabaseError):
    """Error related to database operation (e.g., disconnect, transaction failure)."""


class IntegrityError(DatabaseError):
    """Error affecting relational integrity (e.g., NOT NULL constraint violation)."""


class InternalError(DatabaseError):
    """Internal database error."""


class ProgrammingError(DatabaseError):
    """SQL syntax, schema, binding, or compilation error."""


class NotSupportedError(DatabaseError):
    """Unsupported operation or method."""


class _DBAPITypeObject:
    def __init__(self, *values: str) -> None:
        self.values = frozenset(values)

    def __eq__(self, other: object) -> bool:
        if isinstance(other, _DBAPITypeObject):
            return self.values == other.values
        return str(other) in self.values

    def __repr__(self) -> str:
        return f"DBAPIType({sorted(self.values)!r})"


STRING = _DBAPITypeObject("string", "large_string", "utf8", "dict_string", "german_string")
BINARY = _DBAPITypeObject("binary", "large_binary")
NUMBER = _DBAPITypeObject(
    "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64",
    "float", "float32", "float64", "double", "bool", "decimal", "decimal128",
)
DATETIME = _DBAPITypeObject("date32", "date64", "time64", "timestamp", "timestamptz")
ROWID = _DBAPITypeObject("int64")


def Date(year: int, month: int, day: int) -> datetime.date:
    return datetime.date(year, month, day)


def Time(hour: int, minute: int, second: int) -> datetime.time:
    return datetime.time(hour, minute, second)


def Timestamp(
    year: int, month: int, day: int, hour: int, minute: int, second: int
) -> datetime.datetime:
    return datetime.datetime(year, month, day, hour, minute, second)


def DateFromTicks(ticks: float) -> datetime.date:
    return Date(*time.localtime(ticks)[:3])


def TimeFromTicks(ticks: float) -> datetime.time:
    return Time(*time.localtime(ticks)[3:6])


def TimestampFromTicks(ticks: float) -> datetime.datetime:
    return Timestamp(*time.localtime(ticks)[:6])


def Binary(string: Union[bytes, bytearray, str]) -> bytes:
    if isinstance(string, bytes):
        return string
    if isinstance(string, bytearray):
        return bytes(string)
    return str(string).encode("utf-8")


_ROW_RETURNING_KW = frozenset({"SELECT", "WITH", "SHOW", "PRAGMA", "DESCRIBE", "DESC", "EXPLAIN", "SUMMARIZE", "VALUES"})
_DML_COUNT_KW = frozenset({"INSERT", "UPDATE", "DELETE"})

# SQL keywords after which `%s` begins an expression/placeholder rather than binary modulo `%`.
_EXPR_PREFIX_KEYWORDS = frozenset({
    "SELECT", "ALL", "DISTINCT", "WHERE", "AND", "OR", "NOT", "XOR",
    "IN", "LIKE", "ILIKE", "SIMILAR", "TO", "BETWEEN", "IS", "OF",
    "HAVING", "QUALIFY", "ON", "USING", "WHEN", "THEN", "ELSE", "CASE",
    "VALUES", "SET", "LIMIT", "OFFSET", "FETCH", "FIRST", "NEXT", "ONLY",
    "RETURN", "RETURNING", "AS", "BY", "ORDER", "GROUP", "PARTITION",
    "FROM", "JOIN", "INNER", "LEFT", "RIGHT", "FULL", "CROSS", "OUTER",
    "ANY", "SOME", "EXISTS", "OVER", "FILTER", "DEFAULT", "COLLATE",
    "ESCAPE", "AT", "INTERVAL", "CAST", "TRY_CAST", "GLOB", "REGEXP", "RLIKE",
})


def _try_dollar_tag(sql: str, pos: int) -> Optional[str]:
    """Match PostgreSQL dollar-quote delimiter (`$$` or `$tag$` with alpha/_ start, never `$1`)."""
    n = len(sql)
    if pos >= n or sql[pos] != "$":
        return None
    if pos + 1 < n and sql[pos + 1] == "$":
        return "$$"
    if pos + 1 < n and (sql[pos + 1].isalpha() or sql[pos + 1] == "_"):
        j = pos + 2
        while j < n and (sql[j].isalnum() or sql[j] == "_"):
            j += 1
        if j < n and sql[j] == "$":
            return sql[pos : j + 1]
    return None


def _lex_sql_tokens(sql: str) -> List[Tuple[str, str]]:
    """Canonical SQL lexer preserving all text verbatim (handles quotes, tagged dollar-quotes, nested comments)."""
    tokens: List[Tuple[str, str]] = []
    i = 0
    n = len(sql)
    while i < n:
        ch = sql[i]
        if ch.isspace():
            j = i + 1
            while j < n and sql[j].isspace():
                j += 1
            tokens.append(("ws", sql[i:j]))
            i = j
            continue
        if ch == "-" and i + 1 < n and sql[i + 1] == "-":
            j = sql.find("\n", i + 2)
            end = n if j == -1 else (j + 1)
            tokens.append(("comment", sql[i:end]))
            i = end
            continue
        if ch == "/" and i + 1 < n and sql[i + 1] == "*":
            depth = 1
            j = i + 2
            while j < n and depth > 0:
                if sql[j] == "/" and j + 1 < n and sql[j + 1] == "*":
                    depth += 1
                    j += 2
                elif sql[j] == "*" and j + 1 < n and sql[j + 1] == "/":
                    depth -= 1
                    j += 2
                else:
                    j += 1
            tokens.append(("comment", sql[i:j]))
            i = j
            continue
        if ch == "'":
            j = i + 1
            while j < n:
                if sql[j] == "'":
                    if j + 1 < n and sql[j + 1] == "'":
                        j += 2
                        continue
                    j += 1
                    break
                j += 1
            tokens.append(("sq", sql[i:j]))
            i = j
            continue
        if ch == '"':
            j = i + 1
            while j < n:
                if sql[j] == '"':
                    if j + 1 < n and sql[j + 1] == '"':
                        j += 2
                        continue
                    j += 1
                    break
                j += 1
            tokens.append(("dq", sql[i:j]))
            i = j
            continue
        if ch == "$":
            tag = _try_dollar_tag(sql, i)
            if tag is not None:
                end_pos = sql.find(tag, i + len(tag))
                end = n if end_pos == -1 else (end_pos + len(tag))
                tokens.append(("dollar", sql[i:end]))
                i = end
                continue
            if i + 1 < n and sql[i + 1].isdigit():
                j = i + 1
                while j < n and sql[j].isdigit():
                    j += 1
                tokens.append(("param", sql[i:j]))
                i = j
                continue
            tokens.append(("punct", ch))
            i += 1
            continue
        if ch == "?":
            tokens.append(("qmark", ch))
            i += 1
            continue
        if ch.isalpha() or ch == "_":
            j = i + 1
            while j < n and (sql[j].isalnum() or sql[j] == "_"):
                j += 1
            tokens.append(("word", sql[i:j]))
            i = j
            continue
        if ch.isdigit() or (ch == "." and i + 1 < n and sql[i + 1].isdigit()):
            j = i + 1
            while j < n and (sql[j].isdigit() or sql[j] == "."):
                j += 1
            if j < n and sql[j] in ("e", "E"):
                k = j + 1
                if k < n and sql[k] in ("+", "-"):
                    k += 1
                if k < n and sql[k].isdigit():
                    j = k + 1
                    while j < n and sql[j].isdigit():
                        j += 1
            tokens.append(("number", sql[i:j]))
            i = j
            continue
        tokens.append(("punct", ch))
        i += 1
    return tokens


def _first_keyword_from_tokens(tokens: Sequence[Tuple[str, str]]) -> str:
    for kind, text in tokens:
        if kind in ("ws", "comment"):
            continue
        if kind == "punct" and text == "(":
            continue
        if kind == "word":
            return text.upper()
        return ""
    return ""


def _first_keyword(sql: str) -> str:
    return _first_keyword_from_tokens(_lex_sql_tokens(sql))


def _last_statement_keyword(sql: str) -> str:
    """Return the leading SQL keyword of the last non-empty statement in a `;`-separated script."""
    tokens = _lex_sql_tokens(sql)
    stmts: List[List[Tuple[str, str]]] = []
    cur: List[Tuple[str, str]] = []
    has_sig = False
    for tok in tokens:
        if tok == ("punct", ";"):
            if has_sig:
                stmts.append(cur)
            cur = []
            has_sig = False
            continue
        cur.append(tok)
        if tok[0] not in ("ws", "comment"):
            has_sig = True
    if has_sig:
        stmts.append(cur)
    if not stmts:
        return ""
    return _first_keyword_from_tokens(stmts[-1])


def _prev_token_is_value(prev_sig: Optional[Tuple[str, str]]) -> bool:
    """Return True if prev_sig ends a SQL value expression (so a following `%` is binary modulo)."""
    if prev_sig is None:
        return False
    kind, text = prev_sig
    if kind in ("number", "dq", "sq", "dollar", "param"):
        return True
    if kind == "punct" and text in (")", "]"):
        return True
    if kind == "word":
        return text.upper() not in _EXPR_PREFIX_KEYWORDS
    return False


def _rewrite_param_placeholders(sql: str) -> str:
    """Rewrite PEP 249 `?` and psycopg `%s` placeholders outside quotes/comments to `$1`, `$2`, ..."""
    tokens = _lex_sql_tokens(sql)
    out: List[str] = []
    idx = 0
    prev_sig: Optional[Tuple[str, str]] = None
    k = 0
    nt = len(tokens)
    while k < nt:
        kind, text = tokens[k]
        if kind in ("ws", "comment"):
            out.append(text)
            k += 1
            continue
        if kind == "qmark":
            idx += 1
            p = f"${idx}"
            out.append(p)
            prev_sig = ("param", p)
            k += 1
            continue
        if (
            kind == "punct"
            and text == "%"
            and k + 1 < nt
            and tokens[k + 1] == ("word", "s")
            and not _prev_token_is_value(prev_sig)
        ):
            idx += 1
            p = f"${idx}"
            out.append(p)
            prev_sig = ("param", p)
            k += 2
            continue
        out.append(text)
        prev_sig = (kind, text)
        k += 1
    return "".join(out)


def _arrow_type_code(dtype: pa.DataType) -> str:
    if pa.types.is_string(dtype) or pa.types.is_large_string(dtype) or pa.types.is_dictionary(dtype):
        return "string"
    if pa.types.is_boolean(dtype):
        return "bool"
    if pa.types.is_int32(dtype):
        return "int32"
    if pa.types.is_int64(dtype):
        return "int64"
    if pa.types.is_float32(dtype):
        return "float32"
    if pa.types.is_float64(dtype):
        return "float64"
    if pa.types.is_date32(dtype):
        return "date32"
    if pa.types.is_time64(dtype):
        return "time64"
    if pa.types.is_timestamp(dtype):
        return "timestamptz" if dtype.tz else "timestamp"
    if pa.types.is_decimal(dtype):
        return "decimal"
    return str(dtype)


def _map_exception(exc: Exception) -> DatabaseError:
    msg = str(exc)
    low = msg.lower()
    if "not null constraint" in low or "constraint" in low:
        return IntegrityError(msg)
    if (
        "syntax error" in low
        or "parse error" in low
        or "unknown table" in low
        or "unknown column" in low
        or "compilation failed" in low
        or "already exists" in low
        or "does not exist" in low
        or "mismatch" in low
        or "expected " in low
    ):
        return ProgrammingError(msg)
    if "overflow" in low or "division by zero" in low or "invalid date" in low:
        return DataError(msg)
    return OperationalError(msg)


class Cursor:
    """PEP 249 DB-API 2.0 Cursor over a WarpDB Connection."""

    def __init__(self, connection: "Connection") -> None:
        self._con = connection
        self._closed = False
        self.arraysize: int = 1
        self.description: Optional[List[Tuple[str, str, None, None, None, None, None]]] = None
        self.rowcount: int = -1
        self._rows: List[Tuple[Any, ...]] = []
        self._pos: int = 0
        self._last_result: Optional["QueryResult"] = None

    def _check_open(self) -> None:
        if self._closed or self._con._sess is None:
            raise InterfaceError("Cursor or Connection is closed")

    def execute(
        self,
        operation: str,
        parameters: Optional[Union[Sequence[Any], Mapping[int, Any]]] = None,
    ) -> "Cursor":
        self._check_open()
        sql_text = _rewrite_param_placeholders(operation) if parameters is not None else operation
        kw = _last_statement_keyword(sql_text)
        try:
            res = self._con.sql(sql_text, params=parameters)
        except Exception as exc:
            raise _map_exception(exc) from exc

        self._last_result = res
        self._pos = 0
        tbl = res.arrow()

        if kw in _ROW_RETURNING_KW:
            self.description = [
                (field.name, _arrow_type_code(field.type), None, None, None, None, None)
                for field in tbl.schema
            ]
            self._rows = res.fetchall()
            self.rowcount = len(self._rows)
        else:
            self.description = None
            self._rows = []
            if kw in _DML_COUNT_KW and tbl.num_rows == 1 and tbl.num_columns >= 1:
                try:
                    self.rowcount = int(tbl.column(0)[0].as_py())
                except Exception:
                    self.rowcount = -1
            else:
                self.rowcount = -1
        return self

    def executemany(
        self,
        operation: str,
        seq_of_parameters: Iterable[Union[Sequence[Any], Mapping[int, Any]]],
    ) -> "Cursor":
        self._check_open()
        total = 0
        saw_count = False
        for params in seq_of_parameters:
            self.execute(operation, params)
            if self.rowcount >= 0:
                total += self.rowcount
                saw_count = True
        self.rowcount = total if saw_count else -1
        return self

    def fetchone(self) -> Optional[Tuple[Any, ...]]:
        self._check_open()
        if self._pos >= len(self._rows):
            return None
        row = self._rows[self._pos]
        self._pos += 1
        return row

    def fetchmany(self, size: Optional[int] = None) -> List[Tuple[Any, ...]]:
        self._check_open()
        n = self.arraysize if size is None else int(size)
        if n <= 0 or self._pos >= len(self._rows):
            return []
        end = min(len(self._rows), self._pos + n)
        out = self._rows[self._pos : end]
        self._pos = end
        return out

    def fetchall(self) -> List[Tuple[Any, ...]]:
        self._check_open()
        if self._pos >= len(self._rows):
            return []
        out = self._rows[self._pos :]
        self._pos = len(self._rows)
        return out

    def arrow(self) -> pa.Table:
        self._check_open()
        if self._last_result is None:
            raise InterfaceError("No query has been executed on this cursor")
        return self._last_result.arrow()

    def df(self) -> Any:
        self._check_open()
        if self._last_result is None:
            raise InterfaceError("No query has been executed on this cursor")
        return self._last_result.df()

    def pl(self) -> Any:
        self._check_open()
        if self._last_result is None:
            raise InterfaceError("No query has been executed on this cursor")
        return self._last_result.pl()

    def setinputsizes(self, sizes: Any) -> None:
        del sizes

    def setoutputsize(self, size: int, column: Optional[int] = None) -> None:
        del size, column

    def close(self) -> None:
        self._closed = True
        self._rows = []
        self._last_result = None

    def __iter__(self) -> Iterator[Tuple[Any, ...]]:
        return self

    def __next__(self) -> Tuple[Any, ...]:
        row = self.fetchone()
        if row is None:
            raise StopIteration
        return row

    def __enter__(self) -> "Cursor":
        return self

    def __exit__(self, *_: Any) -> None:
        self.close()
