"""WarpDB: FTLC-powered compiled analytical SQL engine with Neumann operator fusion and zero-FFI C++23 UDFs."""

from .compiler import CompileArtifact, CompileError, default_backend, resolve_compiler_binary, verify_ftlc_diff_opt
from .planner import QueryPlan, SQLPlanner, ZoneMapStats
from .runtime import Connection, ExecutionStats, QueryResult, connect, format_explain
from .storage import ROW_GROUP_SIZE, TableHandle, ingest_object, open_table, write_arrow_table, write_numpy_columns
from .types import ColumnMeta, WarpType
from .udf import CppUdfSpec, make_udf_spec

__version__ = "0.1.1"

__all__ = [
    "ROW_GROUP_SIZE",
    "ColumnMeta",
    "CompileArtifact",
    "CompileError",
    "Connection",
    "CppUdfSpec",
    "ExecutionStats",
    "QueryPlan",
    "QueryResult",
    "SQLPlanner",
    "TableHandle",
    "WarpType",
    "ZoneMapStats",
    "__version__",
    "connect",
    "default_backend",
    "format_explain",
    "ingest_object",
    "make_udf_spec",
    "open_table",
    "resolve_compiler_binary",
    "verify_ftlc_diff_opt",
    "write_arrow_table",
    "write_numpy_columns",
]
