"""Zero-copy mmap-backed `.warpdb` v2 columnar table storage with zone maps and Umbra 16-byte German strings."""

from __future__ import annotations

import json
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Union

import numpy as np
import pyarrow as pa
import pyarrow.csv as pa_csv
import pyarrow.parquet as pa_parquet

from .native import write_german_col_native
from .types import ColumnMeta, WarpType, arrow_type_to_warp, warp_to_arrow

ROW_GROUP_SIZE = 65_536
DICT_CARDINALITY_LIMIT = 4_096


@dataclass
class TableHandle:
    """In-memory handle pointing to an on-disk `.warpdb` mmap columnar table directory."""

    name: str
    path: Path
    num_rows: int
    row_group_size: int
    columns: List[ColumnMeta]
    _col_by_name: Dict[str, ColumnMeta]

    def col(self, name: str) -> ColumnMeta:
        key = name.lower()
        if key not in self._col_by_name:
            raise KeyError(f"Column {name!r} not found in table {self.name!r} (available: {[c.name for c in self.columns]})")
        return self._col_by_name[key]

    def has_col(self, name: str) -> bool:
        return name.lower() in self._col_by_name

    @property
    def num_row_groups(self) -> int:
        if self.num_rows == 0:
            return 0
        return (self.num_rows + self.row_group_size - 1) // self.row_group_size

    def data_path(self, col: ColumnMeta) -> Path:
        return self.path / col.data_file

    def valid_path(self, col: ColumnMeta) -> Optional[Path]:
        if col.valid_file is None:
            return None
        return self.path / col.valid_file

    def to_arrow(self) -> pa.Table:
        arrays: List[pa.Array] = []
        names: List[str] = []
        for c in self.columns:
            names.append(c.name)
            if self.num_rows == 0:
                arrays.append(pa.array([], type=warp_to_arrow(c.dtype)))
                continue
            mask: Optional[np.ndarray] = None
            if c.has_nulls and c.valid_file is not None:
                valid = np.fromfile(self.path / c.valid_file, dtype=np.uint8, count=self.num_rows)
                mask = valid == 0
            if c.dtype is WarpType.GERMAN_STRING:
                raw_gs = np.fromfile(self.data_path(c), dtype=c.dtype.np_dtype, count=self.num_rows)
                blob = (self.path / c.blob_file).read_bytes() if c.blob_file else b""
                vals: List[Optional[str]] = []
                for idx in range(self.num_rows):
                    if mask is not None and mask[idx]:
                        vals.append(None)
                        continue
                    ln = int(raw_gs["len"][idx])
                    if ln == 0:
                        vals.append("")
                    elif ln <= 12:
                        pfx = int(raw_gs["prefix"][idx]).to_bytes(4, "big")
                        tail = int(raw_gs["tail_or_off"][idx]).to_bytes(8, "little")
                        vals.append((pfx + tail)[:ln].decode("utf-8", errors="replace"))
                    else:
                        off = int(raw_gs["tail_or_off"][idx])
                        vals.append(blob[off : off + ln].decode("utf-8", errors="replace"))
                arrays.append(pa.array(vals, type=pa.string()))
                continue
            raw = np.fromfile(self.data_path(c), dtype=c.dtype.np_dtype, count=self.num_rows)
            if c.dtype is WarpType.DICT_STRING:
                dict_arr = pa.array(list(c.dict_values), type=pa.string())
                idx_arr = pa.array(raw, mask=mask, type=pa.int32())
                arrays.append(pa.DictionaryArray.from_arrays(idx_arr, dict_arr).cast(pa.string()))
            elif c.dtype is WarpType.BOOL:
                arrays.append(pa.array(raw.astype(np.bool_), mask=mask, type=pa.bool_()))
            elif c.dtype is WarpType.DATE32:
                arrays.append(pa.array(raw, mask=mask, type=pa.int32()).cast(pa.date32()))
            else:
                arrays.append(pa.array(raw, mask=mask))
        return pa.Table.from_arrays(arrays, names=names)


def _compute_zone_maps(
    data: np.ndarray,
    valid: Optional[np.ndarray],
    row_group_size: int,
    is_float: bool,
) -> List[List[Any]]:
    n = int(data.shape[0])
    if n == 0:
        return []
    n_rg = (n + row_group_size - 1) // row_group_size
    zones: List[List[Any]] = []
    for g in range(n_rg):
        lo = g * row_group_size
        hi = min(n, lo + row_group_size)
        chunk = data[lo:hi]
        if valid is not None:
            v = valid[lo:hi]
            null_cnt = int(v.shape[0] - int(np.count_nonzero(v)))
            if null_cnt == v.shape[0]:
                zones.append([None, None, null_cnt])
                continue
            if null_cnt > 0:
                chunk = chunk[v != 0]
        else:
            null_cnt = 0
        if is_float:
            if np.isnan(chunk).any():
                zones.append([None, None, null_cnt])
                continue
            mn = float(np.min(chunk))
            mx = float(np.max(chunk))
        else:
            mn = int(np.min(chunk))
            mx = int(np.max(chunk))
        zones.append([mn, mx, null_cnt])
    return zones


def _write_aligned_array(path: Path, arr: np.ndarray) -> None:
    arr_c = np.ascontiguousarray(arr)
    with open(path, "wb") as f:
        if arr_c.nbytes > 0:
            f.write(memoryview(arr_c).cast("B"))
            rem = arr_c.nbytes & 63
            if rem:
                f.write(b"\x00" * (64 - rem))
        else:
            f.write(b"\x00" * 64)


def write_arrow_table(
    table: pa.Table,
    dest_dir: Path,
    name: str,
    *,
    row_group_size: int = ROW_GROUP_SIZE,
    string_mode: str = "auto",
) -> TableHandle:
    """Serialize a PyArrow Table into a zero-copy `.warpdb` v2 mmap columnar directory."""
    dest_dir.mkdir(parents=True, exist_ok=True)
    num_rows = int(table.num_rows)
    cols_meta_json: List[Dict[str, Any]] = []
    cols_meta: List[ColumnMeta] = []

    for idx, field in enumerate(table.schema):
        col_name = field.name
        arr = table.column(idx).combine_chunks()
        wt = arrow_type_to_warp(field.type)
        has_nulls = int(arr.null_count) > 0

        valid_np: Optional[np.ndarray] = None
        valid_file: Optional[str] = None
        if has_nulls:
            valid_np = (~arr.is_null().to_numpy(zero_copy_only=False)).astype(np.uint8)
            valid_file = f"col_{idx}.valid.bin"
            _write_aligned_array(dest_dir / valid_file, valid_np)

        dict_values: List[str] = []
        blob_file: Optional[str] = None
        data_file = f"col_{idx}.data.bin"

        if wt is WarpType.DICT_STRING:
            use_german = False
            if string_mode == "german":
                use_german = True
            elif string_mode == "auto" and not pa.types.is_dictionary(arr.type):
                # Check sample / cardinality: high-cardinality strings use Umbra 16-byte German strings
                if num_rows > DICT_CARDINALITY_LIMIT:
                    sample_n = min(num_rows, 50_000)
                    uniq_sample = len(arr.slice(0, sample_n).unique())
                    if uniq_sample > DICT_CARDINALITY_LIMIT:
                        use_german = True
            if use_german:
                wt = WarpType.GERMAN_STRING
                blob_file = f"col_{idx}.blob.bin"
                zones = write_german_col_native(arr, valid_np, dest_dir / data_file, dest_dir / blob_file, row_group_size)
            else:
                dict_arr = arr if pa.types.is_dictionary(arr.type) else arr.dictionary_encode()
                if string_mode == "auto" and len(dict_arr.dictionary) > DICT_CARDINALITY_LIMIT:
                    wt = WarpType.GERMAN_STRING
                    blob_file = f"col_{idx}.blob.bin"
                    zones = write_german_col_native(arr, valid_np, dest_dir / data_file, dest_dir / blob_file, row_group_size)
                else:
                    dict_py = dict_arr.dictionary.to_pylist()
                    dict_values = ["" if v is None else str(v) for v in dict_py]
                    indices = dict_arr.indices
                    if has_nulls:
                        indices = indices.fill_null(0)
                    data_np = indices.to_numpy(zero_copy_only=False).astype(wt.np_dtype, copy=False)
                    _write_aligned_array(dest_dir / data_file, data_np)
                    zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=False)
        elif wt is WarpType.DATE32:
            if pa.types.is_date64(arr.type):
                arr = arr.cast(pa.date32())
            raw_i32 = arr.cast(pa.int32())
            if has_nulls:
                raw_i32 = raw_i32.fill_null(0)
            data_np = raw_i32.to_numpy(zero_copy_only=False).astype(wt.np_dtype, copy=False)
            _write_aligned_array(dest_dir / data_file, data_np)
            zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=False)
        elif wt is WarpType.BOOL:
            a_fill = arr.fill_null(False) if has_nulls else arr
            data_np = a_fill.to_numpy(zero_copy_only=False).astype(np.uint8, copy=False)
            _write_aligned_array(dest_dir / data_file, data_np)
            zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=False)
        else:
            if pa.types.is_decimal(arr.type):
                arr = arr.cast(pa.float64())
            if has_nulls:
                fill_val = 0.0 if wt.is_float else 0
                arr = arr.fill_null(fill_val)
            data_np = arr.to_numpy(zero_copy_only=False).astype(wt.np_dtype, copy=False)
            _write_aligned_array(dest_dir / data_file, data_np)
            zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=wt.is_float)

        cols_meta_json.append(
            {
                "index": idx,
                "name": col_name,
                "dtype": wt.value,
                "has_nulls": has_nulls,
                "data_file": data_file,
                "valid_file": valid_file,
                "blob_file": blob_file,
                "dict_values": dict_values,
                "zone_maps": zones,
            }
        )
        cols_meta.append(
            ColumnMeta(
                index=idx,
                name=col_name,
                dtype=wt,
                has_nulls=has_nulls,
                data_file=data_file,
                valid_file=valid_file,
                blob_file=blob_file,
                dict_values=tuple(dict_values),
                zone_maps=tuple((z[0], z[1], int(z[2])) for z in zones),
            )
        )

    meta_payload = {
        "version": 2,
        "name": name,
        "num_rows": num_rows,
        "row_group_size": int(row_group_size),
        "columns": cols_meta_json,
    }
    (dest_dir / "table.meta.json").write_text(json.dumps(meta_payload), encoding="utf-8")
    return TableHandle(
        name=name,
        path=dest_dir,
        num_rows=num_rows,
        row_group_size=int(row_group_size),
        columns=cols_meta,
        _col_by_name={c.name.lower(): c for c in cols_meta},
    )


def write_numpy_columns(
    columns: Mapping[str, np.ndarray],
    dest_dir: Path,
    name: str,
    *,
    validity: Optional[Mapping[str, np.ndarray]] = None,
    dict_tables: Optional[Mapping[str, Sequence[str]]] = None,
    date_columns: Sequence[str] = (),
    row_group_size: int = ROW_GROUP_SIZE,
) -> TableHandle:
    """Fast direct NumPy-dict -> `.warpdb` writer (bypasses Arrow copies for 50M-row generators)."""
    dest_dir.mkdir(parents=True, exist_ok=True)
    col_items = list(columns.items())
    if not col_items:
        raise ValueError("Cannot write table with zero columns")
    num_rows = int(col_items[0][1].shape[0])
    date_set = {c.lower() for c in date_columns}
    validity = validity or {}
    dict_tables = dict_tables or {}

    cols_meta_json: List[Dict[str, Any]] = []
    cols_meta: List[ColumnMeta] = []

    for idx, (col_name, raw_arr) in enumerate(col_items):
        if int(raw_arr.shape[0]) != num_rows:
            raise ValueError(f"Column {col_name!r} has {raw_arr.shape[0]} rows, expected {num_rows}")
        dict_values: List[str] = []
        if col_name in dict_tables:
            wt = WarpType.DICT_STRING
            dict_values = [str(s) for s in dict_tables[col_name]]
            data_np = np.asarray(raw_arr, dtype=wt.np_dtype)
        elif col_name.lower() in date_set:
            wt = WarpType.DATE32
            data_np = np.asarray(raw_arr, dtype=wt.np_dtype)
        elif raw_arr.dtype == np.bool_:
            wt = WarpType.BOOL
            data_np = np.asarray(raw_arr, dtype=np.uint8)
        elif raw_arr.dtype == np.int32:
            wt = WarpType.INT32
            data_np = np.asarray(raw_arr, dtype=wt.np_dtype)
        elif raw_arr.dtype == np.int64:
            wt = WarpType.INT64
            data_np = np.asarray(raw_arr, dtype=wt.np_dtype)
        elif raw_arr.dtype == np.float32:
            wt = WarpType.FLOAT32
            data_np = np.asarray(raw_arr, dtype=wt.np_dtype)
        elif raw_arr.dtype == np.float64:
            wt = WarpType.FLOAT64
            data_np = np.asarray(raw_arr, dtype=wt.np_dtype)
        else:
            arr_pa = pa.array(raw_arr)
            wt = arrow_type_to_warp(arr_pa.type)
            if wt is WarpType.DICT_STRING:
                d_arr = arr_pa.dictionary_encode()
                dict_values = ["" if v is None else str(v) for v in d_arr.dictionary.to_pylist()]
                data_np = d_arr.indices.fill_null(0).to_numpy(zero_copy_only=False).astype(wt.np_dtype)
            else:
                data_np = np.asarray(raw_arr, dtype=wt.np_dtype)

        valid_np: Optional[np.ndarray] = None
        valid_file: Optional[str] = None
        has_nulls = False
        if col_name in validity and validity[col_name] is not None:
            v = np.asarray(validity[col_name], dtype=np.uint8)
            if int(np.count_nonzero(v)) < num_rows:
                has_nulls = True
                valid_np = v
                valid_file = f"col_{idx}.valid.bin"
                _write_aligned_array(dest_dir / valid_file, valid_np)

        data_file = f"col_{idx}.data.bin"
        _write_aligned_array(dest_dir / data_file, data_np)
        zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=wt.is_float)

        cols_meta_json.append(
            {
                "index": idx,
                "name": col_name,
                "dtype": wt.value,
                "has_nulls": has_nulls,
                "data_file": data_file,
                "valid_file": valid_file,
                "blob_file": None,
                "dict_values": dict_values,
                "zone_maps": zones,
            }
        )
        cols_meta.append(
            ColumnMeta(
                index=idx,
                name=col_name,
                dtype=wt,
                has_nulls=has_nulls,
                data_file=data_file,
                valid_file=valid_file,
                blob_file=None,
                dict_values=tuple(dict_values),
                zone_maps=tuple((z[0], z[1], int(z[2])) for z in zones),
            )
        )

    meta_payload = {
        "version": 2,
        "name": name,
        "num_rows": num_rows,
        "row_group_size": int(row_group_size),
        "columns": cols_meta_json,
    }
    (dest_dir / "table.meta.json").write_text(json.dumps(meta_payload), encoding="utf-8")
    return TableHandle(
        name=name,
        path=dest_dir,
        num_rows=num_rows,
        row_group_size=int(row_group_size),
        columns=cols_meta,
        _col_by_name={c.name.lower(): c for c in cols_meta},
    )


def open_table(table_dir: Union[str, Path], name: Optional[str] = None) -> TableHandle:
    p = Path(table_dir)
    meta = json.loads((p / "table.meta.json").read_text(encoding="utf-8"))
    cols_meta: List[ColumnMeta] = []
    for c in meta["columns"]:
        cols_meta.append(
            ColumnMeta(
                index=int(c["index"]),
                name=str(c["name"]),
                dtype=WarpType(c["dtype"]),
                has_nulls=bool(c["has_nulls"]),
                data_file=str(c["data_file"]),
                valid_file=c.get("valid_file"),
                blob_file=c.get("blob_file"),
                dict_values=tuple(c.get("dict_values", ())),
                zone_maps=tuple((z[0], z[1], int(z[2])) for z in c.get("zone_maps", ())),
            )
        )
    tname = name if name is not None else str(meta["name"])
    return TableHandle(
        name=tname,
        path=p,
        num_rows=int(meta["num_rows"]),
        row_group_size=int(meta.get("row_group_size", ROW_GROUP_SIZE)),
        columns=cols_meta,
        _col_by_name={c.name.lower(): c for c in cols_meta},
    )


def ingest_object(obj: Any, dest_dir: Path, name: str, *, string_mode: str = "auto") -> TableHandle:
    """Ingest Parquet path, CSV path, PyArrow Table, Polars DF, Pandas DF, or NumPy dict."""
    if isinstance(obj, TableHandle):
        return obj
    if isinstance(obj, (str, Path)):
        p = Path(obj)
        if p.is_dir() and (p / "table.meta.json").exists():
            return open_table(p, name=name)
        suf = p.suffix.lower()
        if suf in (".parquet", ".pq"):
            return write_arrow_table(pa_parquet.read_table(p), dest_dir, name, string_mode=string_mode)
        if suf in (".csv", ".tsv"):
            return write_arrow_table(pa_csv.read_csv(p), dest_dir, name, string_mode=string_mode)
        raise ValueError(f"Unsupported file format for WarpDB ingestion: {p}")
    if isinstance(obj, pa.Table):
        return write_arrow_table(obj, dest_dir, name, string_mode=string_mode)
    if isinstance(obj, Mapping):
        if all(isinstance(v, np.ndarray) for v in obj.values()):
            return write_numpy_columns(obj, dest_dir, name)
        return write_arrow_table(pa.table(dict(obj)), dest_dir, name, string_mode=string_mode)
    if hasattr(obj, "to_arrow"):
        return write_arrow_table(obj.to_arrow(), dest_dir, name, string_mode=string_mode)
    if type(obj).__name__ == "DataFrame" and hasattr(obj, "columns"):
        return write_arrow_table(pa.Table.from_pandas(obj, preserve_index=False), dest_dir, name, string_mode=string_mode)
    raise TypeError(f"Unsupported object type for WarpDB register(): {type(obj).__name__}")
