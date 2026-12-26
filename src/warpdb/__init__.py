"""WarpDB: Native C++23 FTLC-powered compiled analytical SQL engine."""

from .compiler import CompileArtifact, CompileError, default_backend, resolve_compiler_binary, verify_ftlc_diff_opt
from .native import native_cli_path, native_lib_path
from .runtime import (
    Connection,
    ExecutionStats,
    PlanSummary,
    QueryResult,
    connect,
    format_explain,
    read_csv,
    read_json,
    read_parquet,
    sql,
)
from .storage import ROW_GROUP_SIZE, TableHandle, ingest_object, open_table, write_arrow_table, write_numpy_columns
from .types import ColumnMeta, WarpType

__version__ = "0.6.0"

__all__ = [
    "ROW_GROUP_SIZE",
    "ColumnMeta",
    "CompileArtifact",
    "CompileError",
    "Connection",
    "ExecutionStats",
    "PlanSummary",
    "QueryResult",
    "TableHandle",
    "WarpType",
    "__version__",
    "connect",
    "default_backend",
    "format_explain",
    "ingest_object",
    "native_cli_path",
    "native_lib_path",
    "open_table",
    "read_csv",
    "read_json",
    "read_parquet",
    "resolve_compiler_binary",
    "sql",
    "verify_ftlc_diff_opt",
    "write_arrow_table",
    "write_numpy_columns",
]
