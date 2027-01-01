"""Zero-copy mmap-backed `.warpdb` v3 columnar table storage with direct-on-compressed encodings, zone maps, and Umbra 16-byte German strings."""

from __future__ import annotations

import json
import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple, Union

import numpy as np
import pyarrow as pa
import pyarrow.csv as pa_csv
import pyarrow.parquet as pa_parquet

from .native import (
    read_alp_col_native,
    read_str_fsst_col_native,
    read_str_lz4_col_native,
    write_alp_col_native,
    write_german_col_native,
    write_str_fsst_col_native,
    write_str_lz4_col_native,
)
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
    format_version: int = 2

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
                arrays.append(pa.array([], type=warp_to_arrow(c.dtype, c.decimal_precision, c.decimal_scale)))
                continue
            valid: Optional[np.ndarray] = None
            mask: Optional[np.ndarray] = None
            if c.has_nulls and c.valid_file is not None:
                valid = np.fromfile(self.path / c.valid_file, dtype=np.uint8, count=self.num_rows)
                mask = valid == 0

            enc = c.phys_encoding
            if c.dtype is WarpType.GERMAN_STRING:
                if enc == "STR_FSST":
                    arrays.append(read_str_fsst_col_native(self.data_path(c), self.num_rows, self.row_group_size, valid))
                    continue
                if enc == "STR_LZ4":
                    arrays.append(read_str_lz4_col_native(self.data_path(c), self.num_rows, self.row_group_size, valid))
                    continue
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

            if c.dtype is WarpType.BYTEA:
                raw_gs = np.fromfile(self.data_path(c), dtype=c.dtype.np_dtype, count=self.num_rows)
                blob = (self.path / c.blob_file).read_bytes() if c.blob_file else b""
                bvals: List[Optional[bytes]] = []
                for idx in range(self.num_rows):
                    if mask is not None and mask[idx]:
                        bvals.append(None)
                        continue
                    ln = int(raw_gs["len"][idx])
                    if ln == 0:
                        bvals.append(b"")
                    elif ln <= 12:
                        pfx = int(raw_gs["prefix"][idx]).to_bytes(4, "big")
                        tail = int(raw_gs["tail_or_off"][idx]).to_bytes(8, "little")
                        bvals.append((pfx + tail)[:ln])
                    else:
                        off = int(raw_gs["tail_or_off"][idx])
                        bvals.append(blob[off : off + ln])
                arrays.append(pa.array(bvals, type=pa.binary()))
                continue

            if enc == "CONSTANT":
                if c.dtype.is_float:
                    raw = np.full(self.num_rows, c.phys_base_d, dtype=c.dtype.np_dtype)
                else:
                    raw = np.full(self.num_rows, c.phys_base, dtype=c.dtype.np_dtype)
            elif enc == "DICT_U8":
                raw = np.fromfile(self.data_path(c), dtype=np.uint8, count=self.num_rows).astype(np.int32)
            elif enc == "DICT_U16":
                raw = np.fromfile(self.data_path(c), dtype=np.uint16, count=self.num_rows).astype(np.int32)
            elif enc == "FOR_U8":
                raw = (np.fromfile(self.data_path(c), dtype=np.uint8, count=self.num_rows).astype(np.int64) + c.phys_base).astype(c.dtype.np_dtype)
            elif enc == "FOR_U16":
                raw = (np.fromfile(self.data_path(c), dtype=np.uint16, count=self.num_rows).astype(np.int64) + c.phys_base).astype(c.dtype.np_dtype)
            elif enc == "FOR_U32":
                raw = (np.fromfile(self.data_path(c), dtype=np.uint32, count=self.num_rows).astype(np.int64) + c.phys_base).astype(c.dtype.np_dtype)
            elif enc == "SCALED_U8":
                raw = np.fromfile(self.data_path(c), dtype=np.uint8, count=self.num_rows).astype(np.float64) / (10.0 ** c.phys_scale)
            elif enc == "SCALED_I16":
                raw = np.fromfile(self.data_path(c), dtype=np.int16, count=self.num_rows).astype(np.float64) / (10.0 ** c.phys_scale)
            elif enc == "SCALED_I32":
                raw = np.fromfile(self.data_path(c), dtype=np.int32, count=self.num_rows).astype(np.float64) / (10.0 ** c.phys_scale)
            elif enc == "ALP_F64":
                raw = read_alp_col_native(self.data_path(c), self.num_rows, is_f64=True)
            elif enc == "ALP_F32":
                raw = read_alp_col_native(self.data_path(c), self.num_rows, is_f64=False)
            else:
                raw = np.fromfile(self.data_path(c), dtype=c.dtype.np_dtype, count=self.num_rows)

            if c.dtype is WarpType.DICT_STRING:
                dict_arr = pa.array(list(c.dict_values), type=pa.string())
                idx_arr = pa.array(raw, mask=mask, type=pa.int32())
                arrays.append(pa.DictionaryArray.from_arrays(idx_arr, dict_arr).cast(pa.string()))
            elif c.dtype is WarpType.BOOL:
                arrays.append(pa.array(raw.astype(np.bool_), mask=mask, type=pa.bool_()))
            elif c.dtype is WarpType.DATE32:
                arrays.append(pa.array(raw, mask=mask, type=pa.int32()).cast(pa.date32()))
            elif c.dtype is WarpType.TIMESTAMP:
                arrays.append(pa.array(raw, mask=mask, type=pa.int64()).cast(pa.timestamp("us")))
            elif c.dtype is WarpType.TIMESTAMPTZ:
                arrays.append(pa.array(raw, mask=mask, type=pa.int64()).cast(pa.timestamp("us", tz="UTC")))
            elif c.dtype is WarpType.TIME:
                arrays.append(pa.array(raw, mask=mask, type=pa.int64()).cast(pa.time64("us")))
            elif c.dtype is WarpType.DECIMAL64:
                raw_i64 = np.asarray(raw, dtype=np.dtype("<i8"))
                out16 = np.empty((self.num_rows, 2), dtype=np.dtype("<i8"))
                out16[:, 0] = raw_i64
                out16[:, 1] = raw_i64 >> 63
                null_buf = None
                null_cnt = 0
                if valid is not None:
                    null_cnt = int(self.num_rows - int(np.count_nonzero(valid)))
                    if null_cnt > 0:
                        null_buf = pa.py_buffer(np.packbits(valid.astype(np.uint8), bitorder="little").tobytes())
                arrays.append(
                    pa.Array.from_buffers(
                        pa.decimal128(c.decimal_precision or 18, c.decimal_scale),
                        self.num_rows,
                        [null_buf, pa.py_buffer(out16.tobytes())],
                        null_count=null_cnt,
                    )
                )
            elif c.dtype is WarpType.DECIMAL128:
                raw_b = np.fromfile(self.data_path(c), dtype=np.uint8, count=self.num_rows * 16)
                null_buf = None
                null_cnt = 0
                if valid is not None:
                    null_cnt = int(self.num_rows - int(np.count_nonzero(valid)))
                    if null_cnt > 0:
                        null_buf = pa.py_buffer(np.packbits(valid.astype(np.uint8), bitorder="little").tobytes())
                arrays.append(
                    pa.Array.from_buffers(
                        pa.decimal128(c.decimal_precision or 38, c.decimal_scale),
                        self.num_rows,
                        [null_buf, pa.py_buffer(raw_b.tobytes())],
                        null_count=null_cnt,
                    )
                )
            elif c.dtype is WarpType.UUID:
                raw_b = np.fromfile(self.data_path(c), dtype=np.uint8, count=self.num_rows * 16)
                null_buf = None
                null_cnt = 0
                if valid is not None:
                    null_cnt = int(self.num_rows - int(np.count_nonzero(valid)))
                    if null_cnt > 0:
                        null_buf = pa.py_buffer(np.packbits(valid.astype(np.uint8), bitorder="little").tobytes())
                arrays.append(
                    pa.Array.from_buffers(
                        pa.binary(16),
                        self.num_rows,
                        [null_buf, pa.py_buffer(raw_b.tobytes())],
                        null_count=null_cnt,
                    )
                )
            elif c.dtype is WarpType.INET:
                raw_b = np.fromfile(self.data_path(c), dtype=np.uint8, count=self.num_rows * 24)
                null_buf = None
                null_cnt = 0
                if valid is not None:
                    null_cnt = int(self.num_rows - int(np.count_nonzero(valid)))
                    if null_cnt > 0:
                        null_buf = pa.py_buffer(np.packbits(valid.astype(np.uint8), bitorder="little").tobytes())
                arrays.append(
                    pa.Array.from_buffers(
                        pa.binary(24),
                        self.num_rows,
                        [null_buf, pa.py_buffer(raw_b.tobytes())],
                        null_count=null_cnt,
                    )
                )
            elif c.dtype is WarpType.INTERVAL:
                raw_b = np.fromfile(self.data_path(c), dtype=np.uint8, count=self.num_rows * 16)
                dt = np.dtype([("months", "<i4"), ("days", "<i4"), ("micros", "<i8")])
                recs = np.frombuffer(raw_b, dtype=dt, count=self.num_rows)
                i64_min = -(1 << 63)
                i64_max = (1 << 63) - 1
                vals = []
                for ri in range(self.num_rows):
                    if valid is not None and valid[ri] == 0:
                        vals.append(None)
                    else:
                        ns = int(recs[ri]["micros"]) * 1000
                        if ns < i64_min or ns > i64_max:
                            raise OverflowError("INTERVAL microseconds overflow Arrow MonthDayNano int64 nanoseconds")
                        vals.append(pa.MonthDayNano([int(recs[ri]["months"]), int(recs[ri]["days"]), ns]))
                arrays.append(pa.array(vals, type=pa.month_day_nano_interval()))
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


def _check_is_sorted_unique(data: np.ndarray, has_nulls: bool, is_float: bool) -> Tuple[bool, bool]:
    n = int(data.shape[0])
    if n == 0 or has_nulls:
        return False, False
    if n == 1:
        ok = not (is_float and bool(np.isnan(data[0])))
        return ok, (ok and not is_float)
    if is_float and bool(np.isnan(data).any()):
        return False, False
    is_sorted = bool(np.all(data[:-1] <= data[1:]))
    is_unique = bool(is_sorted and (not is_float) and np.all(data[:-1] < data[1:]))
    return is_sorted, is_unique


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


def _write_compressed_numeric(
    data_np: np.ndarray,
    valid_np: Optional[np.ndarray],
    wt: WarpType,
    dict_values: Sequence[str],
    zones: List[List[Any]],
    has_nulls: bool,
    path: Path,
    compress: bool,
) -> Tuple[str, int, float, int]:
    """Encode numeric/date/bool/dict_string column with lossless .warpdb v3 physical encoding."""
    n = int(data_np.shape[0])
    if not compress or n == 0:
        _write_aligned_array(path, data_np)
        return "RAW", 0, 0.0, 0

    bounds = [(z[0], z[1]) for z in zones if z[0] is not None and z[1] is not None]
    if not bounds:
        _write_aligned_array(path, data_np)
        return "RAW", 0, 0.0, 0
    # If any non-null NaN/Inf RG invalidated bounds on a float column, SCALED_*/CONSTANT
    # cannot be used, but lossless bit-exact ALP_F64/ALP_F32 still compresses cleanly!
    if wt.is_float:
        if any(z[0] is None and z[2] < ROW_GROUP_SIZE for z in zones[:-1]) or (
            zones and zones[-1][0] is None and zones[-1][2] < (n - (len(zones) - 1) * ROW_GROUP_SIZE)
        ):
            if n >= 1024:
                is_f64 = (wt is WarpType.FLOAT64)
                if write_alp_col_native(data_np, valid_np, path, is_f64=is_f64, min_ratio=1.25, baseline_bytes=n * (8 if is_f64 else 4)):
                    return ("ALP_F64" if is_f64 else "ALP_F32"), 0, 0.0, 0
            _write_aligned_array(path, data_np)
            return "RAW", 0, 0.0, 0

    if wt is WarpType.DICT_STRING:
        gmin = int(min(b[0] for b in bounds))
        gmax = int(max(b[1] for b in bounds))
        if not has_nulls and gmin == gmax:
            _write_aligned_array(path, np.empty(0, dtype=np.uint8))
            return "CONSTANT", gmin, 0.0, 0
        if len(dict_values) <= 255:
            _write_aligned_array(path, data_np.astype(np.uint8))
            return "DICT_U8", 0, 0.0, 0
        if len(dict_values) <= 65_535:
            _write_aligned_array(path, data_np.astype(np.uint16))
            return "DICT_U16", 0, 0.0, 0
        _write_aligned_array(path, data_np)
        return "RAW", 0, 0.0, 0

    if wt is WarpType.BOOL:
        gmin = int(min(b[0] for b in bounds))
        gmax = int(max(b[1] for b in bounds))
        if not has_nulls and gmin == gmax:
            _write_aligned_array(path, np.empty(0, dtype=np.uint8))
            return "CONSTANT", gmin, 0.0, 0
        _write_aligned_array(path, data_np)
        return "RAW", 0, 0.0, 0

    if wt in (WarpType.INT32, WarpType.INT64, WarpType.DATE32, WarpType.TIMESTAMP, WarpType.TIMESTAMPTZ, WarpType.TIME, WarpType.DECIMAL64):
        gmin = int(min(b[0] for b in bounds))
        gmax = int(max(b[1] for b in bounds))
        if not has_nulls and gmin == gmax:
            _write_aligned_array(path, np.empty(0, dtype=np.uint8))
            return "CONSTANT", gmin, 0.0, 0
        span = gmax - gmin
        orig_w = wt.itemsize
        if span <= 255 and orig_w > 1:
            shifted = (data_np.astype(np.int64) - gmin)
            if valid_np is not None:
                shifted = np.where(valid_np != 0, shifted, 0)
            _write_aligned_array(path, shifted.astype(np.uint8))
            return "FOR_U8", gmin, 0.0, 0
        if span <= 65_535 and orig_w > 2:
            shifted = (data_np.astype(np.int64) - gmin)
            if valid_np is not None:
                shifted = np.where(valid_np != 0, shifted, 0)
            _write_aligned_array(path, shifted.astype(np.uint16))
            return "FOR_U16", gmin, 0.0, 0
        if span <= 4_294_967_295 and orig_w > 4:
            shifted = (data_np.astype(np.int64) - gmin)
            if valid_np is not None:
                shifted = np.where(valid_np != 0, shifted, 0)
            _write_aligned_array(path, shifted.astype(np.uint32))
            return "FOR_U32", gmin, 0.0, 0
        _write_aligned_array(path, data_np)
        return "RAW", 0, 0.0, 0

    if wt is WarpType.FLOAT32:
        gmin_d = float(min(b[0] for b in bounds)) if bounds else math.nan
        gmax_d = float(max(b[1] for b in bounds)) if bounds else math.nan
        if not has_nulls and math.isfinite(gmin_d) and gmin_d == gmax_d:
            if gmin_d != 0.0 or bool(np.all(data_np.view(np.uint32) == data_np[0:1].view(np.uint32))):
                _write_aligned_array(path, np.empty(0, dtype=np.uint8))
                return "CONSTANT", 0, gmin_d, 0
        if n >= 1024 and write_alp_col_native(data_np, valid_np, path, is_f64=False, min_ratio=1.25, baseline_bytes=n * 4):
            return "ALP_F32", 0, 0.0, 0
        _write_aligned_array(path, data_np)
        return "RAW", 0, 0.0, 0

    if wt is WarpType.FLOAT64:
        gmin_d = float(min(b[0] for b in bounds)) if bounds else math.nan
        gmax_d = float(max(b[1] for b in bounds)) if bounds else math.nan
        if not math.isfinite(gmin_d) or not math.isfinite(gmax_d):
            if n >= 1024 and write_alp_col_native(data_np, valid_np, path, is_f64=True, min_ratio=1.25, baseline_bytes=n * 8):
                return "ALP_F64", 0, 0.0, 0
            _write_aligned_array(path, data_np)
            return "RAW", 0, 0.0, 0
        if not has_nulls and gmin_d == gmax_d:
            if gmin_d != 0.0 or bool(np.all(data_np.view(np.uint64) == data_np[0:1].view(np.uint64))):
                _write_aligned_array(path, np.empty(0, dtype=np.uint8))
                return "CONSTANT", 0, gmin_d, 0
        # Test exact fixed-point scaling for scale in 0..4 (chunked to keep peak RAM tiny on 60M rows)
        stride = max(1, n // 4096)
        samp = data_np[::stride]
        if valid_np is not None:
            samp = samp[valid_np[::stride] != 0]
        for scale in (0, 1, 2, 3, 4):
            p10 = float(10 ** scale)
            if gmin_d * p10 < -2_147_483_647.0 or gmax_d * p10 > 2_147_483_646.0:
                continue
            if samp.size > 0:
                if not bool(np.all(np.isfinite(samp))):
                    break
                sr = np.rint(samp * p10)
                if not bool(np.all(np.abs(sr / p10 - samp) <= 1e-12 * np.maximum(1.0, np.abs(samp)))):
                    continue
            # Full exact verification in 1M-row chunks
            ok = True
            rmin = 2_147_483_647
            rmax = -2_147_483_648
            chunk_sz = 1_048_576
            for lo in range(0, n, chunk_sz):
                hi = min(n, lo + chunk_sz)
                ch = data_np[lo:hi]
                if valid_np is not None:
                    v = valid_np[lo:hi]
                    ch = ch[v != 0]
                    if ch.size == 0:
                        continue
                if not bool(np.all(np.isfinite(ch))):
                    ok = False
                    break
                sr = np.rint(ch * p10)
                if not bool(np.all(np.abs(sr / p10 - ch) <= 1e-12 * np.maximum(1.0, np.abs(ch)))):
                    ok = False
                    break
                cmn = int(np.min(sr))
                cmx = int(np.max(sr))
                if cmn < -2_147_483_648 or cmx > 2_147_483_647:
                    ok = False
                    break
                if cmn < rmin:
                    rmin = cmn
                if cmx > rmax:
                    rmax = cmx
            if not ok:
                continue
            if rmin >= 0 and rmax <= 255:
                out_dtype = np.uint8
                enc_name = "SCALED_U8"
            elif rmin >= -32_768 and rmax <= 32_767:
                out_dtype = np.int16
                enc_name = "SCALED_I16"
            else:
                out_dtype = np.int32
                enc_name = "SCALED_I32"
            with open(path, "wb") as f:
                written = 0
                for lo in range(0, n, chunk_sz):
                    hi = min(n, lo + chunk_sz)
                    ch = data_np[lo:hi]
                    sr = np.rint(ch * p10)
                    if valid_np is not None:
                        sr = np.where(valid_np[lo:hi] != 0, sr, 0.0)
                    arr_c = np.ascontiguousarray(sr.astype(out_dtype))
                    f.write(memoryview(arr_c).cast("B"))
                    written += arr_c.nbytes
                rem = written & 63
                if rem:
                    f.write(b"\x00" * (64 - rem))
            return enc_name, 0, 0.0, scale
        if n >= 1024 and write_alp_col_native(data_np, valid_np, path, is_f64=True, min_ratio=1.25, baseline_bytes=n * 8):
            return "ALP_F64", 0, 0.0, 0

    _write_aligned_array(path, data_np)
    return "RAW", 0, 0.0, 0


def _arrow_str_avg_len(arr: pa.Array) -> float:
    n = len(arr)
    if n == 0:
        return 0.0
    if pa.types.is_string(arr.type) or pa.types.is_large_string(arr.type):
        bufs = arr.buffers()
        if len(bufs) >= 3 and bufs[2] is not None:
            return float(bufs[2].size) / float(n)
    return 0.0


def write_arrow_table(
    table: pa.Table,
    dest_dir: Path,
    name: str,
    *,
    row_group_size: int = ROW_GROUP_SIZE,
    string_mode: str = "auto",
    compress: bool = True,
) -> TableHandle:
    """Serialize a PyArrow Table into a zero-copy `.warpdb` v3 mmap columnar directory."""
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
        phys_encoding = "RAW"
        phys_base = 0
        phys_base_d = 0.0
        phys_scale = 0
        decimal_precision = 0
        decimal_scale = 0
        is_sorted = False
        is_unique = False

        if wt is WarpType.DICT_STRING:
            use_german = False
            force_lz4 = (string_mode == "lz4")
            if string_mode in ("german", "lz4"):
                use_german = True
            elif string_mode == "auto" and not pa.types.is_dictionary(arr.type):
                if num_rows > DICT_CARDINALITY_LIMIT:
                    sample_n = min(num_rows, 50_000)
                    uniq_sample = len(arr.slice(0, sample_n).unique())
                    if uniq_sample > DICT_CARDINALITY_LIMIT:
                        use_german = True
            if use_german:
                wt = WarpType.GERMAN_STRING
                avg_len = _arrow_str_avg_len(arr)
                wrote_str = False
                if force_lz4:
                    phys_encoding = "STR_LZ4"
                    zones = write_str_lz4_col_native(arr, valid_np, dest_dir / data_file, row_group_size)
                    wrote_str = True
                elif compress and string_mode != "german" and num_rows >= 4096 and avg_len >= 8.0:
                    raw_est = int(num_rows * (16.0 + max(0.0, avg_len - 4.0)))
                    fsst_z = write_str_fsst_col_native(arr, valid_np, dest_dir / data_file, row_group_size, max_allowed_bytes=int(raw_est / 1.30))
                    if fsst_z is not None:
                        phys_encoding = "STR_FSST"
                        zones = fsst_z
                        wrote_str = True
                    elif num_rows >= ROW_GROUP_SIZE and avg_len >= 14.5:
                        phys_encoding = "STR_LZ4"
                        zones = write_str_lz4_col_native(arr, valid_np, dest_dir / data_file, row_group_size)
                        wrote_str = True
                if not wrote_str:
                    blob_file = f"col_{idx}.blob.bin"
                    zones = write_german_col_native(arr, valid_np, dest_dir / data_file, dest_dir / blob_file, row_group_size)
            else:
                dict_arr = arr if pa.types.is_dictionary(arr.type) else arr.dictionary_encode()
                if string_mode == "auto" and len(dict_arr.dictionary) > DICT_CARDINALITY_LIMIT:
                    wt = WarpType.GERMAN_STRING
                    avg_len = _arrow_str_avg_len(arr)
                    wrote_str = False
                    if compress and num_rows >= 4096 and avg_len >= 8.0:
                        raw_est = int(num_rows * (16.0 + max(0.0, avg_len - 4.0)))
                        fsst_z = write_str_fsst_col_native(arr, valid_np, dest_dir / data_file, row_group_size, max_allowed_bytes=int(raw_est / 1.30))
                        if fsst_z is not None:
                            phys_encoding = "STR_FSST"
                            zones = fsst_z
                            wrote_str = True
                        elif num_rows >= ROW_GROUP_SIZE and avg_len >= 14.5:
                            phys_encoding = "STR_LZ4"
                            zones = write_str_lz4_col_native(arr, valid_np, dest_dir / data_file, row_group_size)
                            wrote_str = True
                    if not wrote_str:
                        blob_file = f"col_{idx}.blob.bin"
                        zones = write_german_col_native(arr, valid_np, dest_dir / data_file, dest_dir / blob_file, row_group_size)
                else:
                    dict_py = dict_arr.dictionary.to_pylist()
                    dict_values = ["" if v is None else str(v) for v in dict_py]
                    indices = dict_arr.indices
                    if has_nulls:
                        indices = indices.fill_null(0)
                    data_np = indices.to_numpy(zero_copy_only=False).astype(wt.np_dtype, copy=False)
                    zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=False)
                    is_sorted, is_unique = _check_is_sorted_unique(data_np, has_nulls, is_float=False)
                    phys_encoding, phys_base, phys_base_d, phys_scale = _write_compressed_numeric(
                        data_np, valid_np, wt, dict_values, zones, has_nulls, dest_dir / data_file, compress
                    )
        elif wt is WarpType.DATE32:
            if pa.types.is_date64(arr.type):
                arr = arr.cast(pa.date32())
            raw_i32 = arr.cast(pa.int32())
            if has_nulls:
                raw_i32 = raw_i32.fill_null(0)
            data_np = raw_i32.to_numpy(zero_copy_only=False).astype(wt.np_dtype, copy=False)
            zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=False)
            is_sorted, is_unique = _check_is_sorted_unique(data_np, has_nulls, is_float=False)
            phys_encoding, phys_base, phys_base_d, phys_scale = _write_compressed_numeric(
                data_np, valid_np, wt, dict_values, zones, has_nulls, dest_dir / data_file, compress
            )
        elif wt is WarpType.BOOL:
            a_fill = arr.fill_null(False) if has_nulls else arr
            data_np = a_fill.to_numpy(zero_copy_only=False).astype(np.uint8, copy=False)
            zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=False)
            is_sorted, is_unique = _check_is_sorted_unique(data_np, has_nulls, is_float=False)
            phys_encoding, phys_base, phys_base_d, phys_scale = _write_compressed_numeric(
                data_np, valid_np, wt, dict_values, zones, has_nulls, dest_dir / data_file, compress
            )
        elif wt in (WarpType.TIMESTAMP, WarpType.TIMESTAMPTZ):
            target_pa = pa.timestamp("us", tz="UTC") if wt is WarpType.TIMESTAMPTZ else pa.timestamp("us")
            if arr.type != target_pa:
                arr = arr.cast(target_pa)
            raw_i64 = arr.cast(pa.int64())
            if has_nulls:
                raw_i64 = raw_i64.fill_null(0)
            data_np = raw_i64.to_numpy(zero_copy_only=False).astype(wt.np_dtype, copy=False)
            zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=False)
            is_sorted, is_unique = _check_is_sorted_unique(data_np, has_nulls, is_float=False)
            phys_encoding, phys_base, phys_base_d, phys_scale = _write_compressed_numeric(
                data_np, valid_np, wt, dict_values, zones, has_nulls, dest_dir / data_file, compress
            )
        elif wt is WarpType.TIME:
            if arr.type != pa.time64("us"):
                arr = arr.cast(pa.time64("us"))
            raw_i64 = arr.cast(pa.int64())
            if has_nulls:
                raw_i64 = raw_i64.fill_null(0)
            data_np = raw_i64.to_numpy(zero_copy_only=False).astype(wt.np_dtype, copy=False)
            zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=False)
            is_sorted, is_unique = _check_is_sorted_unique(data_np, has_nulls, is_float=False)
            phys_encoding, phys_base, phys_base_d, phys_scale = _write_compressed_numeric(
                data_np, valid_np, wt, dict_values, zones, has_nulls, dest_dir / data_file, compress
            )
        elif wt is WarpType.DECIMAL64:
            decimal_precision = int(field.type.precision)
            decimal_scale = int(field.type.scale)
            if not pa.types.is_decimal128(arr.type):
                arr = arr.cast(pa.decimal128(decimal_precision, decimal_scale))
            if num_rows == 0:
                data_np = np.empty(0, dtype=np.dtype("<i8"))
            else:
                buf = arr.buffers()[1]
                raw_pair = np.frombuffer(buf, dtype=np.dtype("<i8"), offset=arr.offset * 16, count=num_rows * 2).reshape(num_rows, 2)
                data_np = np.ascontiguousarray(raw_pair[:, 0])
                if valid_np is not None:
                    data_np = np.where(valid_np != 0, data_np, 0)
            zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=False)
            is_sorted, is_unique = _check_is_sorted_unique(data_np, has_nulls, is_float=False)
            phys_encoding, phys_base, phys_base_d, phys_scale = _write_compressed_numeric(
                data_np, valid_np, wt, dict_values, zones, has_nulls, dest_dir / data_file, compress
            )
        elif wt is WarpType.DECIMAL128:
            decimal_precision = int(field.type.precision)
            decimal_scale = int(field.type.scale)
            if not pa.types.is_decimal128(arr.type):
                arr = arr.cast(pa.decimal128(decimal_precision, decimal_scale))
            if num_rows == 0:
                raw_b = np.empty(0, dtype=np.uint8)
            else:
                buf = arr.buffers()[1]
                raw_b = np.frombuffer(buf, dtype=np.uint8, offset=arr.offset * 16, count=num_rows * 16)
            _write_aligned_array(dest_dir / data_file, raw_b)
            n_rg = (num_rows + row_group_size - 1) // row_group_size if num_rows > 0 else 0
            zones = []
            for g in range(n_rg):
                lo = g * row_group_size
                hi = min(num_rows, lo + row_group_size)
                nc = int((hi - lo) - int(np.count_nonzero(valid_np[lo:hi]))) if valid_np is not None else 0
                zones.append([None, None, nc])
        elif wt is WarpType.BYTEA:
            blob_file = f"col_{idx}.blob"
            gs_arr = np.zeros(num_rows, dtype=wt.np_dtype)
            blob_parts: List[bytes] = []
            blob_off = 0
            py_vals = arr.to_pylist()
            for ri, item in enumerate(py_vals):
                if item is None:
                    continue
                b = bytes(item)
                ln = len(b)
                gs_arr["len"][ri] = ln
                if ln == 0:
                    continue
                pfx_b = (b[:4] + b"\x00\x00\x00\x00")[:4]
                gs_arr["prefix"][ri] = int.from_bytes(pfx_b, "big")
                if ln <= 12:
                    tail_b = (b[4:12] + b"\x00" * 8)[:8]
                    gs_arr["tail_or_off"][ri] = int.from_bytes(tail_b, "little")
                else:
                    gs_arr["tail_or_off"][ri] = blob_off
                    blob_parts.append(b)
                    blob_off += ln
            _write_aligned_array(dest_dir / data_file, gs_arr)
            (dest_dir / blob_file).write_bytes(b"".join(blob_parts))
            n_rg = (num_rows + row_group_size - 1) // row_group_size if num_rows > 0 else 0
            for g in range(n_rg):
                lo = g * row_group_size
                hi = min(num_rows, lo + row_group_size)
                nc = int((hi - lo) - int(np.count_nonzero(valid_np[lo:hi]))) if valid_np is not None else 0
                zones.append([None, None, nc])
        elif wt is WarpType.INET:
            if not (pa.types.is_fixed_size_binary(arr.type) and arr.type.byte_width == 24):
                arr = arr.cast(pa.binary(24))
            if num_rows == 0:
                raw_b = np.empty(0, dtype=np.uint8)
                zones = []
            else:
                buf = arr.buffers()[1]
                raw_b = np.frombuffer(buf, dtype=np.uint8, offset=arr.offset * 24, count=num_rows * 24)
                if valid_np is not None:
                    raw_2d = np.array(raw_b.reshape(num_rows, 24), copy=True)
                    raw_2d[valid_np == 0] = 0
                    raw_b = raw_2d.reshape(-1)
                n_rg = (num_rows + row_group_size - 1) // row_group_size
                for g in range(n_rg):
                    lo = g * row_group_size
                    hi = min(num_rows, lo + row_group_size)
                    nc = int((hi - lo) - int(np.count_nonzero(valid_np[lo:hi]))) if valid_np is not None else 0
                    zones.append([None, None, nc])
            _write_aligned_array(dest_dir / data_file, raw_b)
        elif wt is WarpType.UUID:
            if not (pa.types.is_fixed_size_binary(arr.type) and arr.type.byte_width == 16):
                arr = arr.cast(pa.binary(16))
            if num_rows == 0:
                raw_b = np.empty(0, dtype=np.uint8)
                zones = []
            else:
                buf = arr.buffers()[1]
                raw_b = np.frombuffer(buf, dtype=np.uint8, offset=arr.offset * 16, count=num_rows * 16)
                if valid_np is not None:
                    raw_2d = np.array(raw_b.reshape(num_rows, 16), copy=True)
                    raw_2d[valid_np == 0] = 0
                    raw_b = raw_2d.reshape(-1)
                # Monotonic signed-mapped top 64 big-endian bits (matches C++ uuid_zone_key)
                hi_be = np.frombuffer(raw_b, dtype=">u8").reshape(num_rows, 2)[:, 0]
                zkeys = (hi_be ^ np.uint64(1 << 63)).view(np.int64)
                zones = _compute_zone_maps(zkeys, valid_np, row_group_size, is_float=False)
                if not has_nulls and num_rows > 0:
                    if num_rows == 1:
                        is_sorted, is_unique = True, True
                    else:
                        pairs = np.frombuffer(raw_b, dtype=">u8").reshape(num_rows, 2)
                        lt = (pairs[:-1, 0] < pairs[1:, 0]) | ((pairs[:-1, 0] == pairs[1:, 0]) & (pairs[:-1, 1] < pairs[1:, 1]))
                        eq = (pairs[:-1, 0] == pairs[1:, 0]) & (pairs[:-1, 1] == pairs[1:, 1])
                        is_sorted = bool(np.all(lt | eq))
                        is_unique = bool(np.all(lt))
            _write_aligned_array(dest_dir / data_file, raw_b)
        elif wt is WarpType.INTERVAL:
            if arr.type != pa.month_day_nano_interval():
                arr = arr.cast(pa.month_day_nano_interval())
            dt = np.dtype([("months", "<i4"), ("days", "<i4"), ("micros", "<i8")])
            recs = np.zeros(num_rows, dtype=dt)
            zkeys = np.zeros(num_rows, dtype=np.int64)
            py_vals = arr.to_pylist()
            i64_min = -(1 << 63)
            i64_max = (1 << 63) - 1
            for ri, item in enumerate(py_vals):
                if item is None:
                    continue
                m = int(item.months)
                d = int(item.days)
                ns = int(item.nanoseconds)
                # Truncate toward zero (matching C++ ns / 1000LL) rather than Python floor division
                u = -((-ns) // 1000) if ns < 0 else (ns // 1000)
                if m < -(1 << 31) or m > (1 << 31) - 1 or d < -(1 << 31) or d > (1 << 31) - 1:
                    raise OverflowError("INTERVAL months/days out of int32 range")
                if u < i64_min or u > i64_max:
                    raise OverflowError("INTERVAL microseconds out of int64 range")
                recs[ri]["months"] = m
                recs[ri]["days"] = d
                recs[ri]["micros"] = u
                zk = m * (30 * 86400_000_000) + d * 86400_000_000 + u
                zkeys[ri] = i64_max if zk > i64_max else (i64_min if zk < i64_min else zk)
            raw_b = recs.view(np.uint8)
            zones = _compute_zone_maps(zkeys, valid_np, row_group_size, is_float=False)
            _write_aligned_array(dest_dir / data_file, raw_b)
        else:
            if has_nulls:
                fill_val = 0.0 if wt.is_float else 0
                arr = arr.fill_null(fill_val)
            data_np = arr.to_numpy(zero_copy_only=False).astype(wt.np_dtype, copy=False)
            zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=wt.is_float)
            is_sorted, is_unique = _check_is_sorted_unique(data_np, has_nulls, is_float=wt.is_float)
            phys_encoding, phys_base, phys_base_d, phys_scale = _write_compressed_numeric(
                data_np, valid_np, wt, dict_values, zones, has_nulls, dest_dir / data_file, compress
            )

        cols_meta_json.append(
            {
                "index": idx,
                "name": col_name,
                "dtype": wt.value,
                "has_nulls": has_nulls,
                "phys_encoding": phys_encoding,
                "phys_base": phys_base,
                "phys_base_d": phys_base_d,
                "phys_scale": phys_scale,
                "decimal_precision": decimal_precision,
                "decimal_scale": decimal_scale,
                "is_sorted": is_sorted,
                "is_unique": is_unique,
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
                phys_encoding=phys_encoding,
                phys_base=phys_base,
                phys_base_d=phys_base_d,
                phys_scale=phys_scale,
                decimal_precision=decimal_precision,
                decimal_scale=decimal_scale,
                is_sorted=is_sorted,
                is_unique=is_unique,
            )
        )

    fmt_ver = 3 if compress else 2
    meta_payload = {
        "version": fmt_ver,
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
        format_version=fmt_ver,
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
    compress: bool = True,
) -> TableHandle:
    """Fast direct NumPy-dict -> `.warpdb` v3 writer (bypasses Arrow copies for 50M-row generators)."""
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
        zones = _compute_zone_maps(data_np, valid_np, row_group_size, is_float=wt.is_float)
        is_sorted, is_unique = _check_is_sorted_unique(data_np, has_nulls, is_float=wt.is_float)
        phys_encoding, phys_base, phys_base_d, phys_scale = _write_compressed_numeric(
            data_np, valid_np, wt, dict_values, zones, has_nulls, dest_dir / data_file, compress
        )

        cols_meta_json.append(
            {
                "index": idx,
                "name": col_name,
                "dtype": wt.value,
                "has_nulls": has_nulls,
                "phys_encoding": phys_encoding,
                "phys_base": phys_base,
                "phys_base_d": phys_base_d,
                "phys_scale": phys_scale,
                "is_sorted": is_sorted,
                "is_unique": is_unique,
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
                phys_encoding=phys_encoding,
                phys_base=phys_base,
                phys_base_d=phys_base_d,
                phys_scale=phys_scale,
                is_sorted=is_sorted,
                is_unique=is_unique,
            )
        )

    fmt_ver = 3 if compress else 2
    meta_payload = {
        "version": fmt_ver,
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
        format_version=fmt_ver,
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
                phys_encoding=str(c.get("phys_encoding", "RAW")),
                phys_base=int(c.get("phys_base", 0) or 0),
                phys_base_d=float(c.get("phys_base_d", 0.0) or 0.0),
                phys_scale=int(c.get("phys_scale", 0) or 0),
                decimal_precision=int(c.get("decimal_precision", 0) or 0),
                decimal_scale=int(c.get("decimal_scale", 0) or 0),
                is_sorted=bool(c.get("is_sorted", False)),
                is_unique=bool(c.get("is_unique", False)),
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
        format_version=int(meta.get("version", 2)),
    )


def ingest_object(obj: Any, dest_dir: Path, name: str, *, string_mode: str = "auto", compress: bool = True) -> TableHandle:
    """Ingest Parquet path, CSV path, PyArrow Table, Polars DF, Pandas DF, or NumPy dict."""
    if isinstance(obj, TableHandle):
        return obj
    if isinstance(obj, (str, Path)):
        p = Path(obj)
        if p.is_dir() and (p / "table.meta.json").exists():
            return open_table(p, name=name)
        suf = p.suffix.lower()
        if suf in (".parquet", ".pq"):
            return write_arrow_table(pa_parquet.read_table(p), dest_dir, name, string_mode=string_mode, compress=compress)
        if suf in (".csv", ".tsv"):
            return write_arrow_table(pa_csv.read_csv(p), dest_dir, name, string_mode=string_mode, compress=compress)
        raise ValueError(f"Unsupported file format for WarpDB ingestion: {p}")
    if isinstance(obj, pa.Table):
        return write_arrow_table(obj, dest_dir, name, string_mode=string_mode, compress=compress)
    if isinstance(obj, Mapping):
        if all(isinstance(v, np.ndarray) for v in obj.values()):
            return write_numpy_columns(obj, dest_dir, name, compress=compress)
        return write_arrow_table(pa.table(dict(obj)), dest_dir, name, string_mode=string_mode, compress=compress)
    if hasattr(obj, "to_arrow"):
        return write_arrow_table(obj.to_arrow(), dest_dir, name, string_mode=string_mode, compress=compress)
    try:
        import pandas as pd  # type: ignore

        if isinstance(obj, pd.DataFrame):
            return write_arrow_table(pa.Table.from_pandas(obj, preserve_index=False), dest_dir, name, string_mode=string_mode, compress=compress)
    except ImportError:
        pass
    raise TypeError(f"Unsupported object type for WarpDB registration: {type(obj)!r}")
