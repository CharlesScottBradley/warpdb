"""Core type system for WarpDB columnar storage and native C++23 engine."""

from __future__ import annotations

from dataclasses import dataclass
from enum import Enum
from typing import Dict

import numpy as np
import pyarrow as pa


class WarpType(str, Enum):
    INT32 = "int32"
    INT64 = "int64"
    FLOAT32 = "float32"
    FLOAT64 = "float64"
    BOOL = "bool"
    DATE32 = "date32"
    DICT_STRING = "dict_string"
    GERMAN_STRING = "string"
    TIMESTAMP = "timestamp"
    TIMESTAMPTZ = "timestamptz"
    TIME = "time"
    DECIMAL64 = "decimal64"
    DECIMAL128 = "decimal128"
    LIST = "list"
    STRUCT = "struct"
    MAP = "map"
    UUID = "uuid"
    INTERVAL = "interval"
    BYTEA = "bytea"
    INET = "inet"

    @property
    def cpp_type(self) -> str:
        return _CPP_TYPES[self]

    @property
    def np_dtype(self) -> np.dtype:
        return _NP_DTYPES[self]

    @property
    def itemsize(self) -> int:
        return int(self.np_dtype.itemsize)

    @property
    def is_integer(self) -> bool:
        return self in (
            WarpType.INT32,
            WarpType.INT64,
            WarpType.DATE32,
            WarpType.TIMESTAMP,
            WarpType.TIMESTAMPTZ,
            WarpType.TIME,
        )

    @property
    def is_decimal(self) -> bool:
        return self in (WarpType.DECIMAL64, WarpType.DECIMAL128)

    @property
    def is_float(self) -> bool:
        return self in (WarpType.FLOAT32, WarpType.FLOAT64)

    @property
    def is_numeric(self) -> bool:
        return self in (
            WarpType.INT32,
            WarpType.INT64,
            WarpType.FLOAT32,
            WarpType.FLOAT64,
            WarpType.BOOL,
            WarpType.DECIMAL64,
            WarpType.DECIMAL128,
        )

    @property
    def is_string(self) -> bool:
        return self in (WarpType.DICT_STRING, WarpType.GERMAN_STRING)

    @property
    def is_nested(self) -> bool:
        return self in (WarpType.LIST, WarpType.STRUCT, WarpType.MAP)


_CPP_TYPES: Dict[WarpType, str] = {
    WarpType.INT32: "int32_t",
    WarpType.INT64: "int64_t",
    WarpType.FLOAT32: "float",
    WarpType.FLOAT64: "double",
    WarpType.BOOL: "uint8_t",
    WarpType.DATE32: "int32_t",
    WarpType.DICT_STRING: "int32_t",
    WarpType.GERMAN_STRING: "GSView",
    WarpType.TIMESTAMP: "int64_t",
    WarpType.TIMESTAMPTZ: "int64_t",
    WarpType.TIME: "int64_t",
    WarpType.DECIMAL64: "int64_t",
    WarpType.DECIMAL128: "__int128",
    WarpType.UUID: "WarpUuid",
    WarpType.INTERVAL: "WarpInterval",
    WarpType.BYTEA: "GSView",
    WarpType.INET: "WarpInet",
    WarpType.LIST: "WarpNested",
    WarpType.STRUCT: "WarpNested",
    WarpType.MAP: "WarpNested",
}

_NP_DTYPES: Dict[WarpType, np.dtype] = {
    WarpType.INT32: np.dtype("<i4"),
    WarpType.INT64: np.dtype("<i8"),
    WarpType.FLOAT32: np.dtype("<f4"),
    WarpType.FLOAT64: np.dtype("<f8"),
    WarpType.BOOL: np.dtype("u1"),
    WarpType.DATE32: np.dtype("<i4"),
    WarpType.DICT_STRING: np.dtype("<i4"),
    WarpType.GERMAN_STRING: np.dtype([("len", "<u4"), ("prefix", "<u4"), ("tail_or_off", "<u8")]),
    WarpType.TIMESTAMP: np.dtype("<i8"),
    WarpType.TIMESTAMPTZ: np.dtype("<i8"),
    WarpType.TIME: np.dtype("<i8"),
    WarpType.DECIMAL64: np.dtype("<i8"),
    WarpType.DECIMAL128: np.dtype("V16"),
    WarpType.UUID: np.dtype("V16"),
    WarpType.INTERVAL: np.dtype([("months", "<i4"), ("days", "<i4"), ("micros", "<i8")]),
    WarpType.BYTEA: np.dtype([("len", "<u4"), ("prefix", "<u4"), ("tail_or_off", "<u8")]),
    WarpType.INET: np.dtype("V24"),
    WarpType.LIST: np.dtype("<i4"),
    WarpType.STRUCT: np.dtype("u1"),
    WarpType.MAP: np.dtype("<i4"),
}


def arrow_type_to_warp(arrow_type: pa.DataType) -> WarpType:
    if pa.types.is_int8(arrow_type) or pa.types.is_int16(arrow_type) or pa.types.is_int32(arrow_type):
        return WarpType.INT32
    if pa.types.is_uint8(arrow_type) or pa.types.is_uint16(arrow_type):
        return WarpType.INT32
    if pa.types.is_int64(arrow_type) or pa.types.is_uint32(arrow_type) or pa.types.is_uint64(arrow_type):
        return WarpType.INT64
    if pa.types.is_float16(arrow_type) or pa.types.is_float32(arrow_type):
        return WarpType.FLOAT32
    if pa.types.is_float64(arrow_type):
        return WarpType.FLOAT64
    if pa.types.is_decimal(arrow_type):
        return WarpType.DECIMAL64 if arrow_type.precision <= 18 else WarpType.DECIMAL128
    if pa.types.is_boolean(arrow_type):
        return WarpType.BOOL
    if pa.types.is_date32(arrow_type) or pa.types.is_date64(arrow_type):
        return WarpType.DATE32
    if pa.types.is_timestamp(arrow_type):
        return WarpType.TIMESTAMPTZ if arrow_type.tz else WarpType.TIMESTAMP
    if pa.types.is_time(arrow_type):
        return WarpType.TIME
    if (
        pa.types.is_string(arrow_type)
        or pa.types.is_large_string(arrow_type)
        or pa.types.is_string_view(arrow_type)
        or pa.types.is_dictionary(arrow_type)
    ):
        return WarpType.DICT_STRING
    if pa.types.is_binary(arrow_type) or pa.types.is_large_binary(arrow_type):
        return WarpType.BYTEA
    if pa.types.is_fixed_size_binary(arrow_type) and arrow_type.byte_width == 16:
        return WarpType.UUID
    if pa.types.is_fixed_size_binary(arrow_type) and arrow_type.byte_width == 24:
        return WarpType.INET
    if arrow_type == pa.month_day_nano_interval():
        return WarpType.INTERVAL
    if pa.types.is_list(arrow_type) or pa.types.is_large_list(arrow_type):
        return WarpType.LIST
    if pa.types.is_struct(arrow_type):
        return WarpType.STRUCT
    if pa.types.is_map(arrow_type):
        return WarpType.MAP
    raise TypeError(f"Unsupported Arrow type for WarpDB: {arrow_type}")


def sql_type_to_warp(sql_type_name: str) -> WarpType:
    t = sql_type_name.strip().upper()
    if t in ("INT", "INTEGER", "INT4", "INT32", "SMALLINT", "TINYINT"):
        return WarpType.INT32
    if t in ("BIGINT", "INT8", "INT64", "LONG"):
        return WarpType.INT64
    if t in ("FLOAT", "REAL", "FLOAT4", "FLOAT32"):
        return WarpType.FLOAT32
    if t in ("DOUBLE", "DOUBLE PRECISION", "FLOAT8", "FLOAT64"):
        return WarpType.FLOAT64
    if t in ("DECIMAL", "NUMERIC", "DECIMAL64"):
        return WarpType.DECIMAL64
    if t == "DECIMAL128":
        return WarpType.DECIMAL128
    if t in ("BOOL", "BOOLEAN"):
        return WarpType.BOOL
    if t in ("DATE", "DATE32"):
        return WarpType.DATE32
    if t in ("TIMESTAMP", "DATETIME", "TIMESTAMP_US"):
        return WarpType.TIMESTAMP
    if t in ("TIMESTAMPTZ", "TIMESTAMP WITH TIME ZONE"):
        return WarpType.TIMESTAMPTZ
    if t in ("TIME", "TIME64"):
        return WarpType.TIME
    if t == "UUID":
        return WarpType.UUID
    if t == "INTERVAL":
        return WarpType.INTERVAL
    if t in ("BYTEA", "BINARY", "VARBINARY", "BLOB"):
        return WarpType.BYTEA
    if t in ("INET", "CIDR"):
        return WarpType.INET
    if t in ("VARCHAR", "TEXT", "STRING", "CHAR", "JSON", "JSONB"):
        return WarpType.GERMAN_STRING
    raise ValueError(f"Unsupported SQL type: {sql_type_name!r}")


def promote_numeric(a: WarpType, b: WarpType) -> WarpType:
    if a == b:
        return a
    if a is WarpType.GERMAN_STRING or b is WarpType.GERMAN_STRING:
        return WarpType.GERMAN_STRING
    if a is WarpType.FLOAT64 or b is WarpType.FLOAT64:
        return WarpType.FLOAT64
    if a is WarpType.FLOAT32 or b is WarpType.FLOAT32:
        if a is WarpType.INT64 or b is WarpType.INT64:
            return WarpType.FLOAT64
        return WarpType.FLOAT32
    if a is WarpType.INT64 or b is WarpType.INT64:
        return WarpType.INT64
    if a is WarpType.INT32 or b is WarpType.INT32:
        return WarpType.INT32
    if a is WarpType.DATE32 and b is WarpType.DATE32:
        return WarpType.DATE32
    return WarpType.FLOAT64


def warp_to_arrow(wt: WarpType, decimal_precision: int = 18, decimal_scale: int = 0) -> pa.DataType:
    if wt is WarpType.INT32:
        return pa.int32()
    if wt is WarpType.INT64:
        return pa.int64()
    if wt is WarpType.FLOAT32:
        return pa.float32()
    if wt is WarpType.FLOAT64:
        return pa.float64()
    if wt is WarpType.BOOL:
        return pa.bool_()
    if wt is WarpType.DATE32:
        return pa.date32()
    if wt is WarpType.TIMESTAMP:
        return pa.timestamp("us")
    if wt is WarpType.TIMESTAMPTZ:
        return pa.timestamp("us", tz="UTC")
    if wt is WarpType.TIME:
        return pa.time64("us")
    if wt is WarpType.DECIMAL64:
        return pa.decimal128(decimal_precision or 18, decimal_scale)
    if wt is WarpType.DECIMAL128:
        return pa.decimal128(decimal_precision or 38, decimal_scale)
    if wt is WarpType.UUID:
        return pa.binary(16)
    if wt is WarpType.INTERVAL:
        return pa.month_day_nano_interval()
    if wt is WarpType.BYTEA:
        return pa.binary()
    if wt is WarpType.INET:
        return pa.binary(24)
    if wt in (WarpType.DICT_STRING, WarpType.GERMAN_STRING):
        return pa.string()
    raise ValueError(f"Unknown WarpType: {wt}")


@dataclass(frozen=True)
class ColumnMeta:
    index: int
    name: str
    dtype: WarpType
    has_nulls: bool
    data_file: str
    valid_file: str | None
    blob_file: str | None = None
    dict_values: tuple[str, ...] = ()
    zone_maps: tuple[tuple[int | float | None, int | float | None, int], ...] = ()
    phys_encoding: str = "RAW"
    phys_base: int = 0
    phys_base_d: float = 0.0
    phys_scale: int = 0
    decimal_precision: int = 0
    decimal_scale: int = 0
    is_sorted: bool = False
    is_unique: bool = False
