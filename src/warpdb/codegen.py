"""Zero-STL-bloat Neumann-fused C++23 code generator for WarpDB.

Emits standalone zero-copy mmap() executables compatible with FTLC (`-std=c++23 -O3`),
Clang (`-std=c++20 -O3`), and GCC (`-std=c++20 -O3`), featuring:
  - Morsel-driven multi-threaded execution (65,536-row morsels via std::atomic)
  - 4-way unrolled branchless accumulators on tight numeric global aggregates
  - Thread-local flat open-addressed hash tables + 2-pass radix-partitioned aggregation
  - Hash joins (INNER/LEFT/SEMI/ANTI) with split-block Bloom filter pushdown
  - Top-N binary heap for ORDER BY ... LIMIT
  - Exact SQL 3-valued NULL logic with zero overhead on non-null columns
  - Zero-FFI inline C++23 UDFs fused directly into CPU registers
"""

from __future__ import annotations

import json
import math
from typing import Dict, List, Optional, Sequence, Tuple

from .planner import (
    AggRefIR,
    AggSpec,
    BinaryIR,
    CaseIR,
    CastIR,
    CoalesceIR,
    ColRefIR,
    ExprIR,
    GroupKeyRefIR,
    InListIR,
    JoinPlan,
    LikeIR,
    LitIR,
    OrderItem,
    OutputCol,
    ParamIR,
    QueryPlan,
    UdfCallIR,
    UnaryIR,
)
from .types import ColumnMeta, WarpType


def _cpp_escape_str(s: str) -> str:
    return (
        s.replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("\r", "\\r")
        .replace("\t", "\\t")
    )


def _cpp_lit(val: object, dtype: WarpType) -> str:
    if val is None:
        return "0"
    if dtype is WarpType.BOOL:
        return "uint8_t(1)" if val else "uint8_t(0)"
    if dtype is WarpType.INT32 or dtype is WarpType.DATE32 or dtype is WarpType.DICT_STRING:
        return f"int32_t({int(val)})"
    if dtype is WarpType.INT64:
        return f"int64_t({int(val)}LL)"
    if dtype is WarpType.FLOAT32:
        f = float(val)
        if math.isfinite(f):
            return f"float({f!r})"
        return "0.0f"
    if dtype is WarpType.FLOAT64:
        f = float(val)
        if math.isfinite(f):
            return f"double({f!r})"
        return "0.0"
    return str(val)


def _init_min_val(dt: WarpType) -> str:
    if dt is WarpType.INT32 or dt is WarpType.DATE32 or dt is WarpType.DICT_STRING:
        return "INT32_MAX"
    if dt is WarpType.INT64:
        return "INT64_MAX"
    if dt is WarpType.FLOAT32:
        return "std::numeric_limits<float>::infinity()"
    if dt is WarpType.FLOAT64:
        return "std::numeric_limits<double>::infinity()"
    return "uint8_t(1)"


def _init_max_val(dt: WarpType) -> str:
    if dt is WarpType.INT32 or dt is WarpType.DATE32 or dt is WarpType.DICT_STRING:
        return "INT32_MIN"
    if dt is WarpType.INT64:
        return "INT64_MIN"
    if dt is WarpType.FLOAT32:
        return "-std::numeric_limits<float>::infinity()"
    if dt is WarpType.FLOAT64:
        return "-std::numeric_limits<double>::infinity()"
    return "uint8_t(0)"


class CppCodegen:
    def __init__(self, plan: QueryPlan, *, bake_table_paths: bool = False) -> None:
        self.plan = plan
        self.bake_table_paths = bake_table_paths
        self._tmp_id = 0

    def _fresh(self, prefix: str = "t") -> str:
        self._tmp_id += 1
        return f"_{prefix}{self._tmp_id}"

    def _expr_cse_key(self, e: ExprIR) -> Optional[str]:
        if isinstance(e, ColRefIR):
            return f"C:{e.table_alias}.{e.col_meta.index}"
        if isinstance(e, LitIR):
            return f"L:{e.dtype.value}:{e.is_null}:{e.value!r}"
        if isinstance(e, ParamIR):
            return f"P:{e.index}"
        if isinstance(e, CastIR):
            ak = self._expr_cse_key(e.arg)
            return f"Cast:{e.target_type.value}({ak})" if ak else None
        if isinstance(e, UnaryIR):
            ak = self._expr_cse_key(e.arg)
            return f"U:{e.op}({ak})" if ak else None
        if isinstance(e, BinaryIR):
            lk = self._expr_cse_key(e.left)
            rk = self._expr_cse_key(e.right)
            return f"B:{e.op}({lk},{rk})" if (lk and rk) else None
        if isinstance(e, UdfCallIR):
            aks = [self._expr_cse_key(a) for a in e.args]
            if all(aks):
                return f"UDF:{e.udf.cpp_fn_name}({','.join(aks)})"
        return None

    def _is_branchless_safe(self, e: Optional[ExprIR]) -> bool:
        """True iff `e` is non-null, pure, and free of trapping ops/UDFs so eager bitwise `&`/`|` is safe."""
        if e is None or e.nullable:
            return False
        if isinstance(e, (LitIR, ParamIR, ColRefIR, GroupKeyRefIR, AggRefIR)):
            return True
        if isinstance(e, CastIR):
            return self._is_branchless_safe(e.arg)
        if isinstance(e, UnaryIR):
            if e.op in ("IS_NULL", "IS_NOT_NULL", "NOT", "NEG", "ABS", "FLOOR", "CEIL", "ROUND"):
                return self._is_branchless_safe(e.arg)
            return False
        if isinstance(e, BinaryIR):
            if e.op in ("AND", "OR", "=", "!=", "<", "<=", ">", ">=", "+", "-", "*"):
                return self._is_branchless_safe(e.left) and self._is_branchless_safe(e.right)
            return False
        if isinstance(e, (InListIR, LikeIR)):
            return self._is_branchless_safe(e.arg)
        return False

    def _emit_expr(
        self,
        e: ExprIR,
        stmts: List[str],
        *,
        l_idx: str = "i",
        r_idx: str = "r_row",
        in_agg_post: bool = False,
        agg_var: str = "st",
        key_var: str = "gk",
        cse_cache: Optional[Dict[str, Tuple[str, str]]] = None,
        branchless: bool = False,
    ) -> Tuple[str, str]:
        """Emit C++ statements computing `e`, returning `(val_expr, valid_expr)`."""
        if isinstance(e, LitIR):
            if e.is_null:
                return _cpp_lit(0, e.dtype), "false"
            return _cpp_lit(e.value, e.dtype), "true"

        if isinstance(e, ParamIR):
            return f"param_{e.index}", "true"

        if isinstance(e, ColRefIR):
            side = e.table_alias
            cname = f"{side.lower()}_c{e.col_meta.index}"
            idx = l_idx if side == "L" else r_idx
            if side == "R" and self.plan.join is not None and self.plan.join.join_type == "LEFT":
                # R row may be -1 (unmatched LEFT JOIN row)
                v_var = self._fresh("v")
                ok_var = self._fresh("ok")
                if e.col_meta.has_nulls:
                    stmts.append(f"bool {ok_var} = ({idx} >= 0) && ({cname}_v[{idx}] != 0);")
                else:
                    stmts.append(f"bool {ok_var} = ({idx} >= 0);")
                stmts.append(f"{e.dtype.cpp_type} {v_var} = {ok_var} ? {cname}[{idx}] : {e.dtype.cpp_type}(0);")
                return v_var, ok_var
            val_expr = f"{cname}[{idx}]"
            if e.col_meta.has_nulls:
                return val_expr, f"({cname}_v[{idx}] != 0)"
            return val_expr, "true"

        if isinstance(e, GroupKeyRefIR):
            ki = e.key_index
            val = f"{key_var}.k{ki}"
            if e.nullable:
                return val, f"({key_var}.kv{ki} != 0)"
            return val, "true"

        if isinstance(e, AggRefIR):
            ai = e.agg_index
            spec = self.plan.aggregates[ai]
            if spec.func == "COUNT_STAR" or spec.func == "COUNT" or spec.func == "COUNT_DISTINCT":
                return f"{agg_var}.a{ai}", "true"
            if spec.func == "AVG":
                ok = f"({agg_var}.a{ai}_cnt > 0)"
                val = f"({ok} ? ({agg_var}.a{ai}_sum / double({agg_var}.a{ai}_cnt)) : 0.0)"
                return val, ok
            # SUM / MIN / MAX
            return f"{agg_var}.a{ai}", f"({agg_var}.a{ai}_has != 0)"

        if isinstance(e, CastIR):
            av, aok = self._emit_expr(e.arg, stmts, l_idx=l_idx, r_idx=r_idx, in_agg_post=in_agg_post, agg_var=agg_var, key_var=key_var, cse_cache=cse_cache, branchless=branchless)
            if e.target_type is WarpType.BOOL:
                return f"uint8_t(({av}) != 0)", aok
            return f"static_cast<{e.target_type.cpp_type}>({av})", aok

        if isinstance(e, UnaryIR):
            av, aok = self._emit_expr(e.arg, stmts, l_idx=l_idx, r_idx=r_idx, in_agg_post=in_agg_post, agg_var=agg_var, key_var=key_var, cse_cache=cse_cache, branchless=branchless)
            if e.op == "IS_NULL":
                if aok == "true":
                    return "uint8_t(0)", "true"
                if aok == "false":
                    return "uint8_t(1)", "true"
                return f"uint8_t(!({aok}))", "true"
            if e.op == "IS_NOT_NULL":
                if aok == "true":
                    return "uint8_t(1)", "true"
                if aok == "false":
                    return "uint8_t(0)", "true"
                return f"uint8_t({aok})", "true"
            if e.op == "NOT":
                return f"uint8_t(!({av}))", aok
            if e.op == "NEG":
                return f"(-({av}))", aok
            if e.op == "ABS":
                if e.dtype.is_float:
                    return f"std::fabs(double({av}))", aok
                return f"({av} < 0 ? -({av}) : ({av}))", aok
            if e.op == "SQRT":
                return f"std::sqrt(double({av}))", aok
            if e.op == "EXP":
                return f"std::exp(double({av}))", aok
            if e.op == "LOG":
                return f"std::log(double({av}))", aok
            if e.op == "ROUND":
                return f"std::round(double({av}))", aok
            if e.op == "FLOOR":
                return f"std::floor(double({av}))", aok
            if e.op == "CEIL":
                return f"std::ceil(double({av}))", aok
            if e.op == "ERF":
                return f"std::erf(double({av}))", aok
            raise ValueError(f"Unsupported unary op: {e.op}")

        if isinstance(e, BinaryIR):
            lv, lok = self._emit_expr(e.left, stmts, l_idx=l_idx, r_idx=r_idx, in_agg_post=in_agg_post, agg_var=agg_var, key_var=key_var, cse_cache=cse_cache, branchless=branchless)
            rv, rok = self._emit_expr(e.right, stmts, l_idx=l_idx, r_idx=r_idx, in_agg_post=in_agg_post, agg_var=agg_var, key_var=key_var, cse_cache=cse_cache, branchless=branchless)
            if e.op == "AND":
                if lok == "true" and rok == "true":
                    if branchless and self._is_branchless_safe(e.left) and self._is_branchless_safe(e.right):
                        return f"uint8_t(int(({lv}) != 0) & int(({rv}) != 0))", "true"
                    return f"uint8_t((({lv}) != 0) && (({rv}) != 0))", "true"
                v_var = self._fresh("andv")
                ok_var = self._fresh("andok")
                stmts.append(f"bool {v_var}_lf = ({lok}) && (({lv}) == 0);")
                stmts.append(f"bool {v_var}_rf = ({rok}) && (({rv}) == 0);")
                stmts.append(f"bool {ok_var} = ({v_var}_lf || {v_var}_rf || (({lok}) && ({rok})));")
                stmts.append(f"uint8_t {v_var} = uint8_t((({lok}) && (({lv}) != 0)) && (({rok}) && (({rv}) != 0)));")
                return v_var, ok_var
            if e.op == "OR":
                if lok == "true" and rok == "true":
                    if branchless and self._is_branchless_safe(e.left) and self._is_branchless_safe(e.right):
                        return f"uint8_t(int(({lv}) != 0) | int(({rv}) != 0))", "true"
                    return f"uint8_t((({lv}) != 0) || (({rv}) != 0))", "true"
                v_var = self._fresh("orv")
                ok_var = self._fresh("orok")
                stmts.append(f"bool {v_var}_lt = ({lok}) && (({lv}) != 0);")
                stmts.append(f"bool {v_var}_rt = ({rok}) && (({rv}) != 0);")
                stmts.append(f"bool {ok_var} = ({v_var}_lt || {v_var}_rt || (({lok}) && ({rok})));")
                stmts.append(f"uint8_t {v_var} = uint8_t({v_var}_lt || {v_var}_rt);")
                return v_var, ok_var

            both_ok = "true" if (lok == "true" and rok == "true") else (
                "false" if (lok == "false" or rok == "false") else f"(({lok}) && ({rok}))"
            )
            if e.op in ("=", "!=", "<", "<=", ">", ">="):
                cpp_op = "==" if e.op == "=" else e.op
                if e.left.dtype.is_float or e.right.dtype.is_float:
                    return f"uint8_t(double({lv}) {cpp_op} double({rv}))", both_ok
                if e.left.dtype is WarpType.INT64 or e.right.dtype is WarpType.INT64:
                    return f"uint8_t(int64_t({lv}) {cpp_op} int64_t({rv}))", both_ok
                return f"uint8_t(({lv}) {cpp_op} ({rv}))", both_ok
            if e.op == "/":
                # SQL division in DuckDB returns double; division by zero yields NULL or inf -> handle cleanly
                return f"(double({lv}) / double({rv}))", both_ok
            if e.op == "POW":
                return f"std::pow(double({lv}), double({rv}))", both_ok
            if e.op == "%":
                return f"(int64_t({lv}) % int64_t({rv}))", both_ok
            # +, -, *
            ct = e.dtype.cpp_type
            return f"({ct}({lv}) {e.op} {ct}({rv}))", both_ok

        if isinstance(e, InListIR):
            av, aok = self._emit_expr(e.arg, stmts, l_idx=l_idx, r_idx=r_idx, in_agg_post=in_agg_post, agg_var=agg_var, key_var=key_var)
            if not e.values:
                return ("uint8_t(1)" if e.negated else "uint8_t(0)"), "true"
            v_var = self._fresh("inv")
            stmts.append(f"auto {v_var} = ({av});")
            checks = [f"({v_var} == {_cpp_lit(lit.value, e.arg.dtype)})" for lit in e.values if not lit.is_null]
            has_null_in = any(lit.is_null for lit in e.values)
            cond = " || ".join(checks) if checks else "false"
            if not e.negated:
                if has_null_in:
                    ok_var = self._fresh("inok")
                    res_var = self._fresh("inres")
                    stmts.append(f"bool {res_var} = ({aok}) && ({cond});")
                    stmts.append(f"bool {ok_var} = {res_var};")
                    return f"uint8_t({res_var})", ok_var
                return f"uint8_t({cond})", aok
            else:
                if has_null_in:
                    ok_var = self._fresh("ninok")
                    res_var = self._fresh("ninres")
                    stmts.append(f"bool {res_var}_m = ({aok}) && ({cond});")
                    stmts.append(f"bool {ok_var} = {res_var}_m;")
                    return "uint8_t(0)", ok_var
                return f"uint8_t(!({cond}))", aok

        if isinstance(e, LikeIR):
            av, aok = self._emit_expr(e.arg, stmts, l_idx=l_idx, r_idx=r_idx, in_agg_post=in_agg_post, agg_var=agg_var, key_var=key_var)
            if not e.matched_codes:
                return ("uint8_t(1)" if e.negated else "uint8_t(0)"), aok
            v_var = self._fresh("lkv")
            stmts.append(f"int32_t {v_var} = int32_t({av});")
            checks = " || ".join(f"({v_var} == {c})" for c in e.matched_codes)
            if e.negated:
                return f"uint8_t(!({checks}))", aok
            return f"uint8_t({checks})", aok

        if isinstance(e, CoalesceIR):
            res_v = self._fresh("coalv")
            res_ok = self._fresh("coalok")
            ct = e.dtype.cpp_type
            stmts.append(f"{ct} {res_v} = {ct}(0);")
            stmts.append(f"bool {res_ok} = false;")
            for a in e.args:
                sub: List[str] = []
                av, aok = self._emit_expr(a, sub, l_idx=l_idx, r_idx=r_idx, in_agg_post=in_agg_post, agg_var=agg_var, key_var=key_var)
                block = "\n".join("        " + s for s in sub)
                stmts.append(f"if (!{res_ok}) {{\n{block}\n        if ({aok}) {{ {res_v} = static_cast<{ct}>({av}); {res_ok} = true; }}\n    }}")
            return res_v, res_ok

        if isinstance(e, CaseIR):
            res_v = self._fresh("casev")
            res_ok = self._fresh("caseok")
            done_v = self._fresh("casedone")
            ct = e.dtype.cpp_type
            stmts.append(f"{ct} {res_v} = {ct}(0);")
            stmts.append(f"bool {res_ok} = false;")
            stmts.append(f"bool {done_v} = false;")
            for w_ir, t_ir in e.whens:
                w_sub: List[str] = []
                wv, wok = self._emit_expr(w_ir, w_sub, l_idx=l_idx, r_idx=r_idx, in_agg_post=in_agg_post, agg_var=agg_var, key_var=key_var)
                t_sub: List[str] = []
                tv, tok = self._emit_expr(t_ir, t_sub, l_idx=l_idx, r_idx=r_idx, in_agg_post=in_agg_post, agg_var=agg_var, key_var=key_var)
                wb = "\n".join("        " + s for s in w_sub)
                tb = "\n".join("            " + s for s in t_sub)
                stmts.append(
                    f"if (!{done_v}) {{\n{wb}\n        if (({wok}) && (({wv}) != 0)) {{\n{tb}\n"
                    f"            {res_v} = static_cast<{ct}>({tv}); {res_ok} = ({tok}); {done_v} = true;\n        }}\n    }}"
                )
            e_sub: List[str] = []
            ev, eok = self._emit_expr(e.else_expr, e_sub, l_idx=l_idx, r_idx=r_idx, in_agg_post=in_agg_post, agg_var=agg_var, key_var=key_var)
            eb = "\n".join("        " + s for s in e_sub)
            stmts.append(
                f"if (!{done_v}) {{\n{eb}\n        {res_v} = static_cast<{ct}>({ev}); {res_ok} = ({eok});\n    }}"
            )
            return res_v, res_ok

        if isinstance(e, UdfCallIR):
            ckey = self._expr_cse_key(e) if cse_cache is not None else None
            if ckey is not None and ckey in cse_cache:
                return cse_cache[ckey]
            arg_vals: List[str] = []
            arg_oks: List[str] = []
            for a, expected_t in zip(e.args, e.udf.arg_types):
                av, aok = self._emit_expr(a, stmts, l_idx=l_idx, r_idx=r_idx, in_agg_post=in_agg_post, agg_var=agg_var, key_var=key_var, cse_cache=cse_cache)
                arg_vals.append(f"static_cast<{expected_t.cpp_type}>({av})")
                if aok != "true":
                    arg_oks.append(f"({aok})")
            all_ok = " && ".join(arg_oks) if arg_oks else "true"
            call_str = f"{e.udf.cpp_fn_name}({', '.join(arg_vals)})"
            res_v = self._fresh("udfv")
            if all_ok == "true":
                stmts.append(f"{e.dtype.cpp_type} {res_v} = {call_str};")
                out_pair = (res_v, "true")
            else:
                ok_v = self._fresh("udfok")
                stmts.append(f"bool {ok_v} = ({all_ok});")
                stmts.append(f"{e.dtype.cpp_type} {res_v} = {ok_v} ? {call_str} : {e.dtype.cpp_type}(0);")
                out_pair = (res_v, ok_v)
            if ckey is not None and cse_cache is not None:
                cse_cache[ckey] = out_pair
            return out_pair

        raise ValueError(f"Unsupported ExprIR node in codegen: {type(e).__name__}")

    def _can_use_fast_4way_global_agg(self) -> bool:
        p = self.plan
        if not p.is_aggregate or p.group_keys or p.join is not None:
            return False
        if not p.aggregates:
            return False
        for a in p.aggregates:
            if a.func not in ("COUNT_STAR", "COUNT", "SUM", "AVG"):
                return False
            if a.arg is not None and a.arg.nullable:
                return False
        if p.probe_filter is not None and p.probe_filter.nullable:
            return False
        # Avoid fast 4-way unroll if UDF calls or complex CASE/COALESCE appear inside filter/agg
        def _is_simple(e: Optional[ExprIR]) -> bool:
            if e is None:
                return True
            if isinstance(e, (CaseIR, CoalesceIR)):
                return False
            if isinstance(e, UnaryIR):
                return _is_simple(e.arg)
            if isinstance(e, BinaryIR):
                return _is_simple(e.left) and _is_simple(e.right)
            if isinstance(e, CastIR):
                return _is_simple(e.arg)
            if isinstance(e, (InListIR, LikeIR)):
                return _is_simple(e.arg)
            if isinstance(e, UdfCallIR):
                return all(_is_simple(a) for a in e.args)
            return True

        if not _is_simple(p.probe_filter):
            return False
        if not all(_is_simple(a.arg) for a in p.aggregates):
            return False
        return True

    def generate(self) -> str:
        p = self.plan
        lines: List[str] = []

        # Minimal headers for ~15-35 ms FTLC compilation
        lines.append("#include <algorithm>")
        lines.append("#include <atomic>")
        lines.append("#include <chrono>")
        lines.append("#include <climits>")
        lines.append("#include <cmath>")
        lines.append("#include <cstdint>")
        lines.append("#include <cstdio>")
        lines.append("#include <cstdlib>")
        lines.append("#include <cstring>")
        lines.append("#include <fcntl.h>")
        lines.append("#include <limits>")
        lines.append("#include <sys/mman.h>")
        lines.append("#include <sys/stat.h>")
        lines.append("#include <thread>")
        lines.append("#include <unistd.h>")
        lines.append("#include <vector>")
        lines.append("")

        # Compact mmap helper + hash mixer + file writer
        lines.append(
            """struct MmapBuf {
    void* ptr = nullptr;
    size_t bytes = 0;
    void open_ro(const char* path) {
        int fd = ::open(path, O_RDONLY);
        if (fd < 0) { std::fprintf(stderr, "warpdb: failed to open %s\\n", path); std::exit(2); }
        struct stat st{};
        if (::fstat(fd, &st) != 0) { ::close(fd); std::exit(2); }
        bytes = static_cast<size_t>(st.st_size);
        if (bytes > 0) {
            ptr = ::mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
            if (ptr == MAP_FAILED) { ::close(fd); std::fprintf(stderr, "warpdb: mmap failed %s\\n", path); std::exit(2); }
#if defined(__linux__) && defined(MADV_SEQUENTIAL)
            ::madvise(ptr, bytes, MADV_SEQUENTIAL);
#endif
        }
        ::close(fd);
    }
};

static inline uint64_t warp_mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static void write_bin_file(const char* dir, const char* fname, const void* data, size_t nbytes) {
    char path[1024];
    std::snprintf(path, sizeof(path), "%s/%s", dir, fname);
    FILE* f = std::fopen(path, "wb");
    if (!f) { std::fprintf(stderr, "warpdb: failed to write %s\\n", path); std::exit(3); }
    if (nbytes > 0) std::fwrite(data, 1, nbytes, f);
    std::fclose(f);
}
"""
        )

        # Inline C++23 UDFs (zero FFI)
        for udf in p.udfs_used:
            lines.append(udf.emit_cpp())
            lines.append("")

        # Precomputed lexicographic rank tables for dict_string ORDER BY columns
        visible_outputs = [o for o in p.outputs if not o.name.startswith("__ord_")]
        for oi, out_col in enumerate(p.outputs):
            if out_col.expr.dtype is WarpType.DICT_STRING and out_col.dict_values:
                order = sorted(range(len(out_col.dict_values)), key=lambda idx: out_col.dict_values[idx])
                ranks = [0] * len(order)
                for rnk, code in enumerate(order):
                    ranks[code] = rnk
                rank_str = ",".join(str(r) for r in ranks)
                lines.append(f"static const int32_t kDictRank_{oi}[] = {{{rank_str}}};")
                dict_lits = ",".join(f'"{_cpp_escape_str(s)}"' for s in out_col.dict_values)
                lines.append(f"static const char* const kDictStr_{oi}[] = {{{dict_lits}}};")
                lines.append(f"static constexpr int32_t kDictLen_{oi} = {len(out_col.dict_values)};")
        lines.append("")

        # Emit GroupKey + AggState structs if aggregate
        if p.is_aggregate:
            self._emit_agg_structs(lines)

        # Emit JoinKey + BuildHashTable if join
        if p.join is not None:
            self._emit_join_structs(lines)

        # Emit OutputRow struct (for final ordering / distinct / materialization)
        self._emit_output_row_struct(lines)

        # Emit main()
        self._emit_main(lines, visible_outputs)

        return "\n".join(lines) + "\n"

    def _emit_agg_structs(self, lines: List[str]) -> None:
        p = self.plan
        if p.group_keys:
            lines.append("struct GroupKey {")
            for ki, (_, g_ir, _) in enumerate(p.group_keys):
                lines.append(f"    {g_ir.dtype.cpp_type} k{ki} = 0;")
                if g_ir.nullable:
                    lines.append(f"    uint8_t kv{ki} = 0;")
            lines.append("    bool operator==(const GroupKey& o) const {")
            eqs = []
            for ki, (_, g_ir, _) in enumerate(p.group_keys):
                if g_ir.nullable:
                    eqs.append(f"(kv{ki} == o.kv{ki} && (!kv{ki} || k{ki} == o.k{ki}))")
                else:
                    eqs.append(f"(k{ki} == o.k{ki})")
            lines.append(f"        return {' && '.join(eqs)};")
            lines.append("    }")
            lines.append("};")
            lines.append("static inline uint64_t hash_group_key(const GroupKey& g) {")
            lines.append("    uint64_t h = 0x517cc1b727220a95ULL;")
            for ki, (_, g_ir, _) in enumerate(p.group_keys):
                if g_ir.dtype.is_float:
                    lines.append(f"    uint64_t b{ki} = 0; double d{ki} = double(g.k{ki}); std::memcpy(&b{ki}, &d{ki}, 8);")
                    lines.append(f"    h = warp_mix64(h ^ b{ki});")
                else:
                    lines.append(f"    h = warp_mix64(h ^ static_cast<uint64_t>(g.k{ki}));")
                if g_ir.nullable:
                    lines.append(f"    h = warp_mix64(h ^ uint64_t(g.kv{ki}));")
            lines.append("    return h ? h : 1ULL;")
            lines.append("}")
            lines.append("")

        has_cd = any(a.func == "COUNT_DISTINCT" for a in p.aggregates)
        lines.append("struct AggState {")
        for ai, a in enumerate(p.aggregates):
            if a.func in ("COUNT_STAR", "COUNT"):
                lines.append(f"    int64_t a{ai} = 0;")
            elif a.func == "SUM":
                lines.append(f"    {a.dtype.cpp_type} a{ai} = 0;")
                lines.append(f"    uint8_t a{ai}_has = 0;")
            elif a.func == "AVG":
                lines.append(f"    double a{ai}_sum = 0.0;")
                lines.append(f"    int64_t a{ai}_cnt = 0;")
            elif a.func == "MIN":
                lines.append(f"    {a.dtype.cpp_type} a{ai} = {_init_min_val(a.dtype)};")
                lines.append(f"    uint8_t a{ai}_has = 0;")
            elif a.func == "MAX":
                lines.append(f"    {a.dtype.cpp_type} a{ai} = {_init_max_val(a.dtype)};")
                lines.append(f"    uint8_t a{ai}_has = 0;")
            elif a.func == "COUNT_DISTINCT":
                assert a.arg is not None
                lines.append(f"    std::vector<{a.arg.dtype.cpp_type}> a{ai}_vals;")
                lines.append(f"    int64_t a{ai} = 0;")
        lines.append("    void merge(const AggState& o) {")
        for ai, a in enumerate(p.aggregates):
            if a.func in ("COUNT_STAR", "COUNT"):
                lines.append(f"        a{ai} += o.a{ai};")
            elif a.func == "SUM":
                lines.append(f"        if (o.a{ai}_has) {{ a{ai} += o.a{ai}; a{ai}_has = 1; }}")
            elif a.func == "AVG":
                lines.append(f"        a{ai}_sum += o.a{ai}_sum; a{ai}_cnt += o.a{ai}_cnt;")
            elif a.func == "MIN":
                lines.append(f"        if (o.a{ai}_has) {{ if (!a{ai}_has || o.a{ai} < a{ai}) a{ai} = o.a{ai}; a{ai}_has = 1; }}")
            elif a.func == "MAX":
                lines.append(f"        if (o.a{ai}_has) {{ if (!a{ai}_has || o.a{ai} > a{ai}) a{ai} = o.a{ai}; a{ai}_has = 1; }}")
            elif a.func == "COUNT_DISTINCT":
                lines.append(f"        a{ai}_vals.insert(a{ai}_vals.end(), o.a{ai}_vals.begin(), o.a{ai}_vals.end());")
        lines.append("    }")
        if has_cd:
            lines.append("    void finalize() {")
            for ai, a in enumerate(p.aggregates):
                if a.func == "COUNT_DISTINCT":
                    lines.append(f"        auto& v{ai} = a{ai}_vals;")
                    lines.append(f"        std::sort(v{ai}.begin(), v{ai}.end());")
                    lines.append(f"        a{ai} = static_cast<int64_t>(std::unique(v{ai}.begin(), v{ai}.end()) - v{ai}.begin());")
            lines.append("    }")
        lines.append("};")
        lines.append("")

        if p.group_keys:
            lines.append(
                """struct FlatGroupMap {
    struct Entry { uint64_t hash = 0; GroupKey key{}; AggState val{}; };
    std::vector<Entry> slots;
    size_t count = 0;
    size_t mask = 0;

    explicit FlatGroupMap(size_t init_cap = 256) {
        size_t cap = 16;
        while (cap < init_cap) cap <<= 1;
        slots.resize(cap);
        mask = cap - 1;
    }
    void grow() {
        size_t ncap = slots.size() * 2;
        std::vector<Entry> ns(ncap);
        size_t nmask = ncap - 1;
        for (auto& e : slots) {
            if (!e.hash) continue;
            size_t idx = e.hash & nmask;
            while (ns[idx].hash) idx = (idx + 1) & nmask;
            ns[idx] = std::move(e);
        }
        slots.swap(ns);
        mask = nmask;
    }
    inline AggState& get_or_insert(const GroupKey& k, uint64_t h) {
        if ((count + 1) * 10 >= slots.size() * 7) grow();
        size_t idx = h & mask;
        while (true) {
            if (!slots[idx].hash) {
                slots[idx].hash = h;
                slots[idx].key = k;
                ++count;
                return slots[idx].val;
            }
            if (slots[idx].hash == h && slots[idx].key == k) return slots[idx].val;
            idx = (idx + 1) & mask;
        }
    }
};
"""
            )
            if p.use_radix_agg:
                # Compact scatter item for 2-pass radix-partitioned parallel aggregation
                lines.append("struct RadixItem {")
                lines.append("    uint64_t hash;")
                lines.append("    GroupKey key;")
                for ai, a in enumerate(p.aggregates):
                    if a.arg is not None:
                        lines.append(f"    {a.arg.dtype.cpp_type} v{ai};")
                        if a.arg.nullable:
                            lines.append(f"    uint8_t vv{ai};")
                lines.append("};")
                lines.append("")

    def _emit_join_structs(self, lines: List[str]) -> None:
        jp = self.plan.join
        assert jp is not None
        if jp.perfect_join_range is not None:
            j_lo, j_hi = jp.perfect_join_range
            j_span = j_hi - j_lo + 1
            lines.append(f"static constexpr int64_t kJoinLo = {j_lo}LL;")
            lines.append(f"static constexpr uint64_t kJoinSpan = {j_span}ULL;")
            lines.append(
                """struct PerfectJoinTable {
    std::vector<uint64_t> bits;
    std::vector<int32_t> head;
    std::vector<int32_t> row_ids;
    std::vector<int32_t> next_node;

    void init(size_t est_rows) {
        bits.assign((kJoinSpan + 63ULL) / 64ULL, 0ULL);
        head.assign(kJoinSpan, -1);
        row_ids.reserve(est_rows);
        next_node.reserve(est_rows);
    }
    inline void insert(int64_t key, int32_t row_id) {
        uint64_t u = static_cast<uint64_t>(key - kJoinLo);
        if (u >= kJoinSpan) return;
        bits[u >> 6] |= (1ULL << (u & 63));
        int32_t node = static_cast<int32_t>(row_ids.size());
        row_ids.push_back(row_id);
        next_node.push_back(head[u]);
        head[u] = node;
    }
    inline int bit_contains(uint64_t u) const {
        uint64_t us = (u < kJoinSpan) ? u : 0ULL;
        return int(u < kJoinSpan) & int((bits[us >> 6] >> (us & 63)) & 1ULL);
    }
    inline int32_t find_head_key(int64_t key) const {
        uint64_t u = static_cast<uint64_t>(key - kJoinLo);
        return bit_contains(u) ? head[u] : -1;
    }
};
"""
            )
            return
        lines.append("struct JoinKey {")
        for ki, kt in enumerate(jp.key_types):
            lines.append(f"    {kt.cpp_type} k{ki} = 0;")
        lines.append("    bool operator==(const JoinKey& o) const {")
        eqs = " && ".join(f"(k{ki} == o.k{ki})" for ki in range(len(jp.key_types)))
        lines.append(f"        return {eqs};")
        lines.append("    }")
        lines.append("};")
        lines.append("static inline uint64_t hash_join_key(const JoinKey& g) {")
        lines.append("    uint64_t h = 0x9e3779b97f4a7c15ULL;")
        for ki, kt in enumerate(jp.key_types):
            if kt.is_float:
                lines.append(f"    uint64_t b{ki} = 0; double d{ki} = double(g.k{ki}); std::memcpy(&b{ki}, &d{ki}, 8);")
                lines.append(f"    h = warp_mix64(h ^ b{ki});")
            else:
                lines.append(f"    h = warp_mix64(h ^ static_cast<uint64_t>(g.k{ki}));")
        lines.append("    return h ? h : 1ULL;")
        lines.append("}")
        lines.append(
            """struct JoinBuildTable {
    struct Bucket { uint64_t hash = 0; JoinKey key{}; int32_t head = -1; };
    std::vector<Bucket> buckets;
    std::vector<int32_t> row_ids;
    std::vector<int32_t> next_node;
    std::vector<uint64_t> bloom;
    size_t mask = 0;
    size_t bloom_mask = 0;
    bool use_bloom = false;

    void init(size_t est_rows, bool enable_bloom) {
        size_t cap = 64;
        while (cap < est_rows * 2 + 64) cap <<= 1;
        buckets.resize(cap);
        mask = cap - 1;
        row_ids.reserve(est_rows);
        next_node.reserve(est_rows);
        use_bloom = enable_bloom;
        if (enable_bloom) {
            size_t bwords = 64;
            while (bwords * 64 < est_rows * 12 + 1024) bwords <<= 1;
            bloom.assign(bwords, 0ULL);
            bloom_mask = bwords - 1;
        }
    }
    inline void insert(const JoinKey& k, uint64_t h, int32_t row_id) {
        int32_t node = static_cast<int32_t>(row_ids.size());
        row_ids.push_back(row_id);
        if (use_bloom) {
            uint64_t w = (h >> 16) & bloom_mask;
            uint64_t m = (1ULL << (h & 63)) | (1ULL << ((h >> 6) & 63));
            bloom[w] |= m;
        }
        size_t idx = h & mask;
        while (true) {
            if (!buckets[idx].hash) {
                buckets[idx].hash = h;
                buckets[idx].key = k;
                buckets[idx].head = node;
                next_node.push_back(-1);
                return;
            }
            if (buckets[idx].hash == h && buckets[idx].key == k) {
                next_node.push_back(buckets[idx].head);
                buckets[idx].head = node;
                return;
            }
            idx = (idx + 1) & mask;
        }
    }
    inline int bloom_may_contain(uint64_t h) const {
        if (!use_bloom) return 1;
        uint64_t w = (h >> 16) & bloom_mask;
        uint64_t m = (1ULL << (h & 63)) | (1ULL << ((h >> 6) & 63));
        return ((bloom[w] & m) == m) ? 1 : 0;
    }
    inline int32_t find_head_no_bloom(const JoinKey& k, uint64_t h) const {
        size_t idx = h & mask;
        while (buckets[idx].hash) {
            if (buckets[idx].hash == h && buckets[idx].key == k) return buckets[idx].head;
            idx = (idx + 1) & mask;
        }
        return -1;
    }
    inline int32_t find_head(const JoinKey& k, uint64_t h) const {
        if (!bloom_may_contain(h)) return -1;
        return find_head_no_bloom(k, h);
    }
};
"""
        )

    def _emit_output_row_struct(self, lines: List[str]) -> None:
        p = self.plan
        lines.append("struct OutputRow {")
        for oi, out_col in enumerate(p.outputs):
            lines.append(f"    {out_col.expr.dtype.cpp_type} c{oi} = 0;")
            if out_col.expr.nullable:
                lines.append(f"    uint8_t v{oi} = 1;")
        lines.append("};")
        if p.distinct:
            lines.append("static inline bool out_row_eq(const OutputRow& a, const OutputRow& b) {")
            eqs = []
            for oi, out_col in enumerate(p.outputs):
                if out_col.name.startswith("__ord_"):
                    continue
                if out_col.expr.nullable:
                    eqs.append(f"(a.v{oi} == b.v{oi} && (!a.v{oi} || a.c{oi} == b.c{oi}))")
                else:
                    eqs.append(f"(a.c{oi} == b.c{oi})")
            lines.append(f"    return {' && '.join(eqs) if eqs else 'true'};")
            lines.append("}")
            lines.append("static inline uint64_t out_row_hash(const OutputRow& r) {")
            lines.append("    uint64_t h = 0x2545f4914f6cdd1dULL;")
            for oi, out_col in enumerate(p.outputs):
                if out_col.name.startswith("__ord_"):
                    continue
                if out_col.expr.dtype.is_float:
                    lines.append(f"    uint64_t b{oi} = 0; double d{oi} = double(r.c{oi}); std::memcpy(&b{oi}, &d{oi}, 8);")
                    lines.append(f"    h = warp_mix64(h ^ b{oi});")
                else:
                    lines.append(f"    h = warp_mix64(h ^ static_cast<uint64_t>(r.c{oi}));")
                if out_col.expr.nullable:
                    lines.append(f"    h = warp_mix64(h ^ uint64_t(r.v{oi}));")
            lines.append("    return h ? h : 1ULL;")
            lines.append("}")
        if p.order_by:
            lines.append("struct OutputRowLess {")
            lines.append("    bool operator()(const OutputRow& a, const OutputRow& b) const {")
            for o in p.order_by:
                ci = o.col_index
                col = p.outputs[ci]
                if col.expr.nullable:
                    lines.append(f"        if (a.v{ci} != b.v{ci}) return {'a.v' + str(ci) + ' == 0' if o.nulls_first else 'a.v' + str(ci) + ' != 0'};")
                    lines.append(f"        if (a.v{ci}) {{")
                    ind = "            "
                else:
                    ind = "        "
                if col.expr.dtype is WarpType.DICT_STRING and col.dict_values:
                    lines.append(f"{ind}int32_t ra = (a.c{ci} >= 0 && a.c{ci} < kDictLen_{ci}) ? kDictRank_{ci}[a.c{ci}] : a.c{ci};")
                    lines.append(f"{ind}int32_t rb = (b.c{ci} >= 0 && b.c{ci} < kDictLen_{ci}) ? kDictRank_{ci}[b.c{ci}] : b.c{ci};")
                    cmp_op = ">" if o.desc else "<"
                    lines.append(f"{ind}if (ra != rb) return ra {cmp_op} rb;")
                else:
                    cmp_op = ">" if o.desc else "<"
                    lines.append(f"{ind}if (a.c{ci} != b.c{ci}) return a.c{ci} {cmp_op} b.c{ci};")
                if col.expr.nullable:
                    lines.append("        }")
            lines.append("        return false;")
            lines.append("    }")
            lines.append("};")
        lines.append("")

    def _emit_agg_update_lines(self, stmts: List[str], target_var: str, indent: str, l_idx: str = "i", r_idx: str = "r_row") -> None:
        for ai, a in enumerate(self.plan.aggregates):
            if a.func == "COUNT_STAR":
                stmts.append(f"{indent}{target_var}.a{ai} += 1;")
                continue
            assert a.arg is not None
            sub: List[str] = []
            av, aok = self._emit_expr(a.arg, sub, l_idx=l_idx, r_idx=r_idx)
            for s in sub:
                stmts.append(f"{indent}{s}")
            if aok != "true":
                stmts.append(f"{indent}if ({aok}) {{")
                in2 = indent + "    "
            else:
                in2 = indent
            if a.func == "COUNT":
                stmts.append(f"{in2}{target_var}.a{ai} += 1;")
            elif a.func == "SUM":
                stmts.append(f"{in2}{target_var}.a{ai} += static_cast<{a.dtype.cpp_type}>({av});")
                stmts.append(f"{in2}{target_var}.a{ai}_has = 1;")
            elif a.func == "AVG":
                stmts.append(f"{in2}{target_var}.a{ai}_sum += double({av});")
                stmts.append(f"{in2}{target_var}.a{ai}_cnt += 1;")
            elif a.func == "MIN":
                v = self._fresh("mn")
                stmts.append(f"{in2}{a.dtype.cpp_type} {v} = static_cast<{a.dtype.cpp_type}>({av});")
                stmts.append(f"{in2}if (!{target_var}.a{ai}_has || {v} < {target_var}.a{ai}) {{ {target_var}.a{ai} = {v}; {target_var}.a{ai}_has = 1; }}")
            elif a.func == "MAX":
                v = self._fresh("mx")
                stmts.append(f"{in2}{a.dtype.cpp_type} {v} = static_cast<{a.dtype.cpp_type}>({av});")
                stmts.append(f"{in2}if (!{target_var}.a{ai}_has || {v} > {target_var}.a{ai}) {{ {target_var}.a{ai} = {v}; {target_var}.a{ai}_has = 1; }}")
            elif a.func == "COUNT_DISTINCT":
                stmts.append(f"{in2}{target_var}.a{ai}_vals.push_back(static_cast<{a.arg.dtype.cpp_type}>({av}));")
            if aok != "true":
                stmts.append(f"{indent}}}")

    def _emit_main(self, lines: List[str], visible_outputs: List[OutputCol]) -> None:
        p = self.plan
        lines.append("int main(int argc, char** argv) {")
        # Default paths if standalone binary export
        l_def = f'"{_cpp_escape_str(str(p.probe_table.path))}"' if self.bake_table_paths else "nullptr"
        r_def = (
            f'"{_cpp_escape_str(str(p.join.build_table.path))}"'
            if (self.bake_table_paths and p.join is not None)
            else "nullptr"
        )
        lines.append(f"    const char* l_dir = {l_def};")
        if p.join is not None:
            lines.append(f"    const char* r_dir = {r_def};")
        lines.append("    const char* out_dir = nullptr;")
        lines.append("    const char* rg_file = nullptr;")
        lines.append(f"    int64_t l_rows = {p.probe_table.num_rows}LL;")
        if p.join is not None:
            lines.append(f"    int64_t r_rows = {p.join.build_table.num_rows}LL;")
        lines.append(f"    int64_t rg_size = {p.probe_table.row_group_size}LL;")
        lines.append("    unsigned nthreads = std::thread::hardware_concurrency();")
        lines.append("    if (nthreads == 0) nthreads = 8;")
        lines.append("    bool quiet = false;")
        lines.append("    bool serve_mode = false;")
        for pidx, ptype in sorted(p.params.items()):
            lines.append(f"    {ptype.cpp_type} param_{pidx} = 0;")

        # CLI argument parser
        lines.append("    for (int a = 1; a < argc; ++a) {")
        lines.append('        if (std::strcmp(argv[a], "--left") == 0 && a + 1 < argc) l_dir = argv[++a];')
        if p.join is not None:
            lines.append('        else if (std::strcmp(argv[a], "--right") == 0 && a + 1 < argc) r_dir = argv[++a];')
        lines.append('        else if (std::strcmp(argv[a], "--out-dir") == 0 && a + 1 < argc) out_dir = argv[++a];')
        lines.append('        else if (std::strcmp(argv[a], "--rg-file") == 0 && a + 1 < argc) rg_file = argv[++a];')
        lines.append('        else if (std::strcmp(argv[a], "--left-rows") == 0 && a + 1 < argc) l_rows = std::strtoll(argv[++a], nullptr, 10);')
        if p.join is not None:
            lines.append('        else if (std::strcmp(argv[a], "--right-rows") == 0 && a + 1 < argc) r_rows = std::strtoll(argv[++a], nullptr, 10);')
        lines.append('        else if (std::strcmp(argv[a], "--threads") == 0 && a + 1 < argc) nthreads = static_cast<unsigned>(std::strtoul(argv[++a], nullptr, 10));')
        lines.append('        else if (std::strcmp(argv[a], "--quiet") == 0) quiet = true;')
        lines.append('        else if (std::strcmp(argv[a], "--serve") == 0) serve_mode = true;')
        for pidx, ptype in sorted(p.params.items()):
            if ptype.is_float:
                lines.append(f'        else if (std::strcmp(argv[a], "--p{pidx}") == 0 && a + 1 < argc) param_{pidx} = static_cast<{ptype.cpp_type}>(std::strtod(argv[++a], nullptr));')
            else:
                lines.append(f'        else if (std::strcmp(argv[a], "--p{pidx}") == 0 && a + 1 < argc) param_{pidx} = static_cast<{ptype.cpp_type}>(std::strtoll(argv[++a], nullptr, 10));')
        lines.append("    }")
        lines.append("    unsigned default_nthreads = nthreads;")
        lines.append('    if (!l_dir) { std::fprintf(stderr, "warpdb: missing --left <dir>\\n"); return 2; }')
        if p.join is not None:
            lines.append('    if (!r_dir) { std::fprintf(stderr, "warpdb: missing --right <dir>\\n"); return 2; }')

        # mmap ONLY pruned columns (projection pruning!)
        lines.append("    char fpath[1024];")
        for cm in p.probe_cols_used:
            ci = cm.index
            lines.append(f"    MmapBuf l_mb{ci}; std::snprintf(fpath, sizeof(fpath), \"%s/{cm.data_file}\", l_dir); l_mb{ci}.open_ro(fpath);")
            lines.append(f"    const {cm.dtype.cpp_type}* __restrict l_c{ci} = static_cast<const {cm.dtype.cpp_type}*>(l_mb{ci}.ptr);")
            if cm.has_nulls and cm.valid_file:
                lines.append(f"    MmapBuf l_mv{ci}; std::snprintf(fpath, sizeof(fpath), \"%s/{cm.valid_file}\", l_dir); l_mv{ci}.open_ro(fpath);")
                lines.append(f"    const uint8_t* __restrict l_c{ci}_v = static_cast<const uint8_t*>(l_mv{ci}.ptr);")
        if p.join is not None:
            for cm in p.build_cols_used:
                ci = cm.index
                lines.append(f"    MmapBuf r_mb{ci}; std::snprintf(fpath, sizeof(fpath), \"%s/{cm.data_file}\", r_dir); r_mb{ci}.open_ro(fpath);")
                lines.append(f"    const {cm.dtype.cpp_type}* __restrict r_c{ci} = static_cast<const {cm.dtype.cpp_type}*>(r_mb{ci}.ptr);")
                if cm.has_nulls and cm.valid_file:
                    lines.append(f"    MmapBuf r_mv{ci}; std::snprintf(fpath, sizeof(fpath), \"%s/{cm.valid_file}\", r_dir); r_mv{ci}.open_ro(fpath);")
                    lines.append(f"    const uint8_t* __restrict r_c{ci}_v = static_cast<const uint8_t*>(r_mv{ci}.ptr);")

        # Wrap query execution in `run_once` so both one-shot CLI and persistent `--serve` reuse hot mmap PTEs
        lines.append("    auto run_once = [&]() {")
        lines.append("    std::vector<int32_t> active_rgs;")
        lines.append("    if (rg_file) {")
        lines.append("        MmapBuf rg_mb; rg_mb.open_ro(rg_file);")
        lines.append("        size_t nrg_in = rg_mb.bytes / sizeof(int32_t);")
        lines.append("        const int32_t* p_rg = static_cast<const int32_t*>(rg_mb.ptr);")
        lines.append("        active_rgs.assign(p_rg, p_rg + nrg_in);")
        lines.append("        if (rg_mb.ptr && rg_mb.bytes > 0) ::munmap(rg_mb.ptr, rg_mb.bytes);")
        lines.append("    } else {")
        lines.append("        int32_t total_rgs = l_rows > 0 ? static_cast<int32_t>((l_rows + rg_size - 1) / rg_size) : 0;")
        lines.append("        active_rgs.resize(total_rgs);")
        lines.append("        for (int32_t g = 0; g < total_rgs; ++g) active_rgs[g] = g;")
        lines.append("    }")
        lines.append("    if (active_rgs.size() < nthreads && !active_rgs.empty()) nthreads = static_cast<unsigned>(active_rgs.size());")
        lines.append("    if (nthreads == 0) nthreads = 1;")
        lines.append("")
        lines.append("    auto t_exec_start = std::chrono::steady_clock::now();")

        # Stage 1: Hash Join Build Phase (if JOIN present)
        if p.join is not None:
            self._emit_join_build(lines)

        # Stage 2: Probe / Scan + Pipeline Consumer (Global Agg / Group Agg / Projection)
        if p.is_aggregate and not p.group_keys:
            if self._can_use_fast_4way_global_agg():
                self._emit_fast_4way_global_agg(lines)
            else:
                self._emit_general_global_agg(lines)
        elif p.is_aggregate and p.group_keys:
            if p.dense_agg_range is not None:
                self._emit_dense_array_group_agg(lines)
            elif p.use_radix_agg:
                self._emit_radix_group_agg(lines)
            else:
                self._emit_thread_local_group_agg(lines)
        else:
            self._emit_unaggregated_scan(lines)

        # Stage 3: DISTINCT, ORDER BY + LIMIT (Top-N heap when LIMIT <= 4096), OFFSET
        self._emit_post_sort_limit(lines)

        lines.append("    auto t_exec_end = std::chrono::steady_clock::now();")
        lines.append("    double exec_ms = std::chrono::duration<double, std::milli>(t_exec_end - t_exec_start).count();")

        # Stage 4: Write zero-copy result files or standalone stdout table
        self._emit_output_writer(lines, visible_outputs)
        lines.append("    };")
        lines.append("    if (!serve_mode) {")
        lines.append("        run_once();")
        lines.append("        std::fflush(nullptr);")
        lines.append("        _exit(0);")
        lines.append("    }")
        lines.append("    char req_line[8192];")
        lines.append("    while (std::fgets(req_line, sizeof(req_line), stdin)) {")
        lines.append("        size_t rlen = std::strlen(req_line);")
        lines.append("        while (rlen > 0 && (req_line[rlen - 1] == '\\n' || req_line[rlen - 1] == '\\r')) req_line[--rlen] = '\\0';")
        lines.append('        if (rlen == 0 || std::strcmp(req_line, "QUIT") == 0) break;')
        lines.append("        char* fields[64]; int nf = 0;")
        lines.append("        char* cur_p = req_line;")
        lines.append("        while (nf < 64) {")
        lines.append("            fields[nf++] = cur_p;")
        lines.append("            char* tab = std::strchr(cur_p, '\\t');")
        lines.append("            if (!tab) break;")
        lines.append("            *tab = '\\0'; cur_p = tab + 1;")
        lines.append("        }")
        lines.append("        if (nf < 3) break;")
        lines.append("        out_dir = fields[0];")
        lines.append('        rg_file = (std::strcmp(fields[1], "-") == 0) ? nullptr : fields[1];')
        lines.append("        unsigned req_t = static_cast<unsigned>(std::strtoul(fields[2], nullptr, 10));")
        lines.append("        nthreads = (req_t > 0) ? req_t : default_nthreads;")
        for p_ord, (pidx, ptype) in enumerate(sorted(p.params.items())):
            fidx = 3 + p_ord
            if ptype.is_float:
                lines.append(f"        if (nf > {fidx}) param_{pidx} = static_cast<{ptype.cpp_type}>(std::strtod(fields[{fidx}], nullptr));")
            else:
                lines.append(f"        if (nf > {fidx}) param_{pidx} = static_cast<{ptype.cpp_type}>(std::strtoll(fields[{fidx}], nullptr, 10));")
        lines.append("        run_once();")
        lines.append('        std::fputs("OK\\n", stdout);')
        lines.append("        std::fflush(stdout);")
        lines.append("    }")
        lines.append("    std::fflush(nullptr);")
        lines.append("    _exit(0);")
        lines.append("}")

    def _emit_join_build(self, lines: List[str]) -> None:
        jp = self.plan.join
        assert jp is not None
        if jp.perfect_join_range is not None:
            lines.append("    PerfectJoinTable jht;")
            lines.append("    jht.init(static_cast<size_t>(r_rows > 1024 ? r_rows / 4 : r_rows));")
            lines.append("    for (int64_t r_row = 0; r_row < r_rows; ++r_row) {")
            if jp.build_filter is not None:
                bf_stmts: List[str] = []
                bv, bok = self._emit_expr(jp.build_filter, bf_stmts, l_idx="0", r_idx="r_row")
                for s in bf_stmts:
                    lines.append(f"        {s}")
                lines.append(f"        if (!(({bok}) && (({bv}) != 0))) continue;")
            k_stmts: List[str] = []
            kv, kok = self._emit_expr(jp.build_keys[0], k_stmts, l_idx="0", r_idx="r_row")
            for s in k_stmts:
                lines.append(f"        {s}")
            if kok != "true":
                lines.append(f"        if (!({kok})) continue;")
            lines.append(f"        jht.insert(static_cast<int64_t>({kv}), static_cast<int32_t>(r_row));")
            lines.append("    }")
            return

        lines.append("    JoinBuildTable jht;")
        if jp.build_filter is not None:
            # Two-step filtered build: size hash table & L1/L2 Bloom filter to exact surviving rows
            lines.append("    struct BuildRowTmp { JoinKey k; uint64_t h; int32_t row_id; };")
            lines.append("    std::vector<BuildRowTmp> b_surv;")
            lines.append("    b_surv.reserve(static_cast<size_t>(r_rows > 1024 ? r_rows / 4 : r_rows));")
            lines.append("    for (int64_t r_row = 0; r_row < r_rows; ++r_row) {")
            bf_stmts: List[str] = []
            bv, bok = self._emit_expr(jp.build_filter, bf_stmts, l_idx="0", r_idx="r_row")
            for s in bf_stmts:
                lines.append(f"        {s}")
            lines.append(f"        if (!(({bok}) && (({bv}) != 0))) continue;")
            lines.append("        JoinKey jk{};")
            k_stmts: List[str] = []
            k_null_guards: List[str] = []
            for ki, (bk, kt) in enumerate(zip(jp.build_keys, jp.key_types)):
                kv, kok = self._emit_expr(bk, k_stmts, l_idx="0", r_idx="r_row")
                if kok != "true":
                    k_null_guards.append(f"({kok})")
                k_stmts.append(f"jk.k{ki} = static_cast<{kt.cpp_type}>({kv});")
            for s in k_stmts:
                lines.append(f"        {s}")
            if k_null_guards:
                lines.append(f"        if (!({' && '.join(k_null_guards)})) continue;")
            lines.append("        b_surv.push_back({jk, hash_join_key(jk), static_cast<int32_t>(r_row)});")
            lines.append("    }")
            lines.append(f"    jht.init(b_surv.size(), {'true' if jp.use_bloom_filter else 'false'});")
            lines.append("    for (const auto& br : b_surv) jht.insert(br.k, br.h, br.row_id);")
        else:
            lines.append(f"    jht.init(static_cast<size_t>(r_rows), {'true' if jp.use_bloom_filter else 'false'});")
            lines.append("    for (int64_t r_row = 0; r_row < r_rows; ++r_row) {")
            lines.append("        JoinKey jk{};")
            k_stmts = []
            k_null_guards = []
            for ki, (bk, kt) in enumerate(zip(jp.build_keys, jp.key_types)):
                kv, kok = self._emit_expr(bk, k_stmts, l_idx="0", r_idx="r_row")
                if kok != "true":
                    k_null_guards.append(f"({kok})")
                k_stmts.append(f"jk.k{ki} = static_cast<{kt.cpp_type}>({kv});")
            for s in k_stmts:
                lines.append(f"        {s}")
            if k_null_guards:
                lines.append(f"        if (!({' && '.join(k_null_guards)})) continue;")
            lines.append("        jht.insert(jk, hash_join_key(jk), static_cast<int32_t>(r_row));")
            lines.append("    }")

    def _emit_probe_loop_wrapper(self, lines: List[str], body_lines: List[str], indent: str = "                ") -> None:
        """Emit probe-filter + optional join lookup wrapping `body_lines` (which see `i` and `r_row`)."""
        p = self.plan
        if p.join is not None and p.join.perfect_join_range is not None:
            jp = p.join
            pk_ir = jp.probe_keys[0]
            fuse_perfect_inner = (
                jp.join_type == "INNER"
                and p.probe_filter is not None
                and self._is_branchless_safe(p.probe_filter)
                and self._is_branchless_safe(pk_ir)
            )
            if fuse_perfect_inner:
                assert p.probe_filter is not None
                pf_stmts: List[str] = []
                pv, _ = self._emit_expr(p.probe_filter, pf_stmts, l_idx="i", r_idx="-1", branchless=True)
                for s in pf_stmts:
                    lines.append(f"{indent}{s}")
                pk_stmts: List[str] = []
                kv, _ = self._emit_expr(pk_ir, pk_stmts, l_idx="i", r_idx="-1", branchless=True)
                for s in pk_stmts:
                    lines.append(f"{indent}{s}")
                lines.append(f"{indent}uint64_t _pu = static_cast<uint64_t>(static_cast<int64_t>({kv}) - kJoinLo);")
                lines.append(f"{indent}if (!(int(({pv}) != 0) & jht.bit_contains(_pu))) continue;")
                lines.append(f"{indent}int32_t _jn = jht.head[_pu];")
            else:
                if p.probe_filter is not None:
                    pf_stmts = []
                    use_bl = self._is_branchless_safe(p.probe_filter)
                    pv, pok = self._emit_expr(p.probe_filter, pf_stmts, l_idx="i", r_idx="-1", branchless=use_bl)
                    for s in pf_stmts:
                        lines.append(f"{indent}{s}")
                    lines.append(f"{indent}if (!(({pok}) && (({pv}) != 0))) continue;")
                pk_stmts = []
                kv, kok = self._emit_expr(pk_ir, pk_stmts, l_idx="i", r_idx="-1")
                for s in pk_stmts:
                    lines.append(f"{indent}{s}")
                if kok != "true":
                    lines.append(f"{indent}int32_t _jn = ({kok}) ? jht.find_head_key(static_cast<int64_t>({kv})) : -1;")
                else:
                    lines.append(f"{indent}int32_t _jn = jht.find_head_key(static_cast<int64_t>({kv}));")

            if jp.join_type == "INNER":
                lines.append(f"{indent}for (int32_t _cur = _jn; _cur >= 0; _cur = jht.next_node[_cur]) {{")
                lines.append(f"{indent}    int64_t r_row = jht.row_ids[_cur];")
                if p.post_join_filter is not None:
                    pj_stmts: List[str] = []
                    pjv, pjok = self._emit_expr(p.post_join_filter, pj_stmts, l_idx="i", r_idx="r_row")
                    for s in pj_stmts:
                        lines.append(f"{indent}    {s}")
                    lines.append(f"{indent}    if (!(({pjok}) && (({pjv}) != 0))) continue;")
                for b in body_lines:
                    lines.append("    " + b)
                lines.append(f"{indent}}}")
            elif jp.join_type == "LEFT":
                lines.append(f"{indent}bool _matched = false;")
                lines.append(f"{indent}for (int32_t _cur = _jn; _cur >= 0; _cur = jht.next_node[_cur]) {{")
                lines.append(f"{indent}    int64_t r_row = jht.row_ids[_cur];")
                if p.post_join_filter is not None:
                    pj_stmts = []
                    pjv, pjok = self._emit_expr(p.post_join_filter, pj_stmts, l_idx="i", r_idx="r_row")
                    for s in pj_stmts:
                        lines.append(f"{indent}    {s}")
                    lines.append(f"{indent}    if (!(({pjok}) && (({pjv}) != 0))) continue;")
                lines.append(f"{indent}    _matched = true;")
                for b in body_lines:
                    lines.append("    " + b)
                lines.append(f"{indent}}}")
                lines.append(f"{indent}if (!_matched) {{")
                lines.append(f"{indent}    int64_t r_row = -1;")
                for b in body_lines:
                    lines.append("    " + b)
                lines.append(f"{indent}}}")
            elif jp.join_type == "SEMI":
                lines.append(f"{indent}bool _matched = false;")
                lines.append(f"{indent}for (int32_t _cur = _jn; _cur >= 0; _cur = jht.next_node[_cur]) {{")
                lines.append(f"{indent}    int64_t r_row = jht.row_ids[_cur];")
                if p.post_join_filter is not None:
                    pj_stmts = []
                    pjv, pjok = self._emit_expr(p.post_join_filter, pj_stmts, l_idx="i", r_idx="r_row")
                    for s in pj_stmts:
                        lines.append(f"{indent}    {s}")
                    lines.append(f"{indent}    if (!(({pjok}) && (({pjv}) != 0))) continue;")
                lines.append(f"{indent}    _matched = true; break;")
                lines.append(f"{indent}}}")
                lines.append(f"{indent}if (_matched) {{")
                lines.append(f"{indent}    int64_t r_row = -1;")
                for b in body_lines:
                    lines.append("    " + b)
                lines.append(f"{indent}}}")
            elif jp.join_type == "ANTI":
                lines.append(f"{indent}bool _matched = false;")
                lines.append(f"{indent}for (int32_t _cur = _jn; _cur >= 0; _cur = jht.next_node[_cur]) {{")
                lines.append(f"{indent}    int64_t r_row = jht.row_ids[_cur];")
                if p.post_join_filter is not None:
                    pj_stmts = []
                    pjv, pjok = self._emit_expr(p.post_join_filter, pj_stmts, l_idx="i", r_idx="r_row")
                    for s in pj_stmts:
                        lines.append(f"{indent}    {s}")
                    lines.append(f"{indent}    if (!(({pjok}) && (({pjv}) != 0))) continue;")
                lines.append(f"{indent}    _matched = true; break;")
                lines.append(f"{indent}}}")
                lines.append(f"{indent}if (!_matched) {{")
                lines.append(f"{indent}    int64_t r_row = -1;")
                for b in body_lines:
                    lines.append("    " + b)
                lines.append(f"{indent}}}")
            return

        fuse_bloom_filter = (
            p.join is not None
            and p.join.join_type == "INNER"
            and p.join.use_bloom_filter
            and p.probe_filter is not None
            and self._is_branchless_safe(p.probe_filter)
            and all(self._is_branchless_safe(pk) for pk in p.join.probe_keys)
        )
        if fuse_bloom_filter:
            assert p.join is not None and p.probe_filter is not None
            jp = p.join
            pf_stmts: List[str] = []
            pv, _ = self._emit_expr(p.probe_filter, pf_stmts, l_idx="i", r_idx="-1", branchless=True)
            for s in pf_stmts:
                lines.append(f"{indent}{s}")
            lines.append(f"{indent}int32_t _pf_ok = (({pv}) != 0) ? 1 : 0;")
            lines.append(f"{indent}JoinKey pjk{{}};")
            pk_stmts: List[str] = []
            for ki, (pk, kt) in enumerate(zip(jp.probe_keys, jp.key_types)):
                kv, _ = self._emit_expr(pk, pk_stmts, l_idx="i", r_idx="-1", branchless=True)
                pk_stmts.append(f"pjk.k{ki} = static_cast<{kt.cpp_type}>({kv});")
            for s in pk_stmts:
                lines.append(f"{indent}{s}")
            lines.append(f"{indent}uint64_t _pjh = hash_join_key(pjk);")
            lines.append(f"{indent}if (!(_pf_ok & jht.bloom_may_contain(_pjh))) continue;")
            lines.append(f"{indent}int32_t _jn = jht.find_head_no_bloom(pjk, _pjh);")
            lines.append(f"{indent}for (int32_t _cur = _jn; _cur >= 0; _cur = jht.next_node[_cur]) {{")
            lines.append(f"{indent}    int64_t r_row = jht.row_ids[_cur];")
            if p.post_join_filter is not None:
                pj_stmts: List[str] = []
                pjv, pjok = self._emit_expr(p.post_join_filter, pj_stmts, l_idx="i", r_idx="r_row")
                for s in pj_stmts:
                    lines.append(f"{indent}    {s}")
                lines.append(f"{indent}    if (!(({pjok}) && (({pjv}) != 0))) continue;")
            for b in body_lines:
                lines.append("    " + b)
            lines.append(f"{indent}}}")
            return

        if p.probe_filter is not None:
            pf_stmts = []
            use_bl = self._is_branchless_safe(p.probe_filter)
            pv, pok = self._emit_expr(p.probe_filter, pf_stmts, l_idx="i", r_idx="-1", branchless=use_bl)
            for s in pf_stmts:
                lines.append(f"{indent}{s}")
            lines.append(f"{indent}if (!(({pok}) && (({pv}) != 0))) continue;")

        if p.join is None:
            for b in body_lines:
                lines.append(b)
            return

        jp = p.join
        lines.append(f"{indent}JoinKey pjk{{}};")
        pk_stmts: List[str] = []
        pk_guards: List[str] = []
        for ki, (pk, kt) in enumerate(zip(jp.probe_keys, jp.key_types)):
            kv, kok = self._emit_expr(pk, pk_stmts, l_idx="i", r_idx="-1")
            if kok != "true":
                pk_guards.append(f"({kok})")
            pk_stmts.append(f"pjk.k{ki} = static_cast<{kt.cpp_type}>({kv});")
        for s in pk_stmts:
            lines.append(f"{indent}{s}")

        guard_expr = " && ".join(pk_guards) if pk_guards else "true"
        lines.append(f"{indent}int32_t _jn = ({guard_expr}) ? jht.find_head(pjk, hash_join_key(pjk)) : -1;")

        if jp.join_type == "INNER":
            lines.append(f"{indent}for (int32_t _cur = _jn; _cur >= 0; _cur = jht.next_node[_cur]) {{")
            lines.append(f"{indent}    int64_t r_row = jht.row_ids[_cur];")
            if p.post_join_filter is not None:
                pj_stmts: List[str] = []
                pjv, pjok = self._emit_expr(p.post_join_filter, pj_stmts, l_idx="i", r_idx="r_row")
                for s in pj_stmts:
                    lines.append(f"{indent}    {s}")
                lines.append(f"{indent}    if (!(({pjok}) && (({pjv}) != 0))) continue;")
            for b in body_lines:
                lines.append("    " + b)
            lines.append(f"{indent}}}")
        elif jp.join_type == "LEFT":
            lines.append(f"{indent}bool _matched = false;")
            lines.append(f"{indent}for (int32_t _cur = _jn; _cur >= 0; _cur = jht.next_node[_cur]) {{")
            lines.append(f"{indent}    int64_t r_row = jht.row_ids[_cur];")
            if p.post_join_filter is not None:
                pj_stmts = []
                pjv, pjok = self._emit_expr(p.post_join_filter, pj_stmts, l_idx="i", r_idx="r_row")
                for s in pj_stmts:
                    lines.append(f"{indent}    {s}")
                lines.append(f"{indent}    if (!(({pjok}) && (({pjv}) != 0))) continue;")
            lines.append(f"{indent}    _matched = true;")
            for b in body_lines:
                lines.append("    " + b)
            lines.append(f"{indent}}}")
            lines.append(f"{indent}if (!_matched) {{")
            lines.append(f"{indent}    int64_t r_row = -1;")
            for b in body_lines:
                lines.append("    " + b)
            lines.append(f"{indent}}}")
        elif jp.join_type == "SEMI":
            lines.append(f"{indent}bool _matched = false;")
            lines.append(f"{indent}for (int32_t _cur = _jn; _cur >= 0; _cur = jht.next_node[_cur]) {{")
            lines.append(f"{indent}    int64_t r_row = jht.row_ids[_cur];")
            if p.post_join_filter is not None:
                pj_stmts = []
                pjv, pjok = self._emit_expr(p.post_join_filter, pj_stmts, l_idx="i", r_idx="r_row")
                for s in pj_stmts:
                    lines.append(f"{indent}    {s}")
                lines.append(f"{indent}    if (!(({pjok}) && (({pjv}) != 0))) continue;")
            lines.append(f"{indent}    _matched = true; break;")
            lines.append(f"{indent}}}")
            lines.append(f"{indent}if (_matched) {{")
            lines.append(f"{indent}    int64_t r_row = -1;")
            for b in body_lines:
                lines.append("    " + b)
            lines.append(f"{indent}}}")
        elif jp.join_type == "ANTI":
            lines.append(f"{indent}bool _matched = false;")
            lines.append(f"{indent}for (int32_t _cur = _jn; _cur >= 0; _cur = jht.next_node[_cur]) {{")
            lines.append(f"{indent}    int64_t r_row = jht.row_ids[_cur];")
            if p.post_join_filter is not None:
                pj_stmts = []
                pjv, pjok = self._emit_expr(p.post_join_filter, pj_stmts, l_idx="i", r_idx="r_row")
                for s in pj_stmts:
                    lines.append(f"{indent}    {s}")
                lines.append(f"{indent}    if (!(({pjok}) && (({pjv}) != 0))) continue;")
            lines.append(f"{indent}    _matched = true; break;")
            lines.append(f"{indent}}}")
            lines.append(f"{indent}if (!_matched) {{")
            lines.append(f"{indent}    int64_t r_row = -1;")
            for b in body_lines:
                lines.append("    " + b)
            lines.append(f"{indent}}}")

    def _emit_fast_4way_global_agg(self, lines: List[str]) -> None:
        """4-way unrolled branchless global aggregate saturating DRAM bandwidth under FTLC."""
        p = self.plan
        lines.append("    struct alignas(64) PadAgg { AggState st; };")
        lines.append("    std::vector<PadAgg> locals(nthreads);")
        lines.append("    std::atomic<size_t> next_rg{0};")
        lines.append("    auto worker = [&](unsigned tid) {")
        lines.append("        AggState st{};")
        for ai, a in enumerate(p.aggregates):
            if a.func in ("COUNT_STAR", "COUNT"):
                lines.append(f"        int64_t c{ai}_0 = 0, c{ai}_1 = 0, c{ai}_2 = 0, c{ai}_3 = 0;")
            elif a.func == "SUM":
                ct = a.dtype.cpp_type
                lines.append(f"        {ct} s{ai}_0 = 0, s{ai}_1 = 0, s{ai}_2 = 0, s{ai}_3 = 0;")
                lines.append(f"        int64_t h{ai}_0 = 0, h{ai}_1 = 0, h{ai}_2 = 0, h{ai}_3 = 0;")
            elif a.func == "AVG":
                lines.append(f"        double s{ai}_0 = 0.0, s{ai}_1 = 0.0, s{ai}_2 = 0.0, s{ai}_3 = 0.0;")
                lines.append(f"        int64_t c{ai}_0 = 0, c{ai}_1 = 0, c{ai}_2 = 0, c{ai}_3 = 0;")
        lines.append("        for (;;) {")
        lines.append("            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);")
        lines.append("            if (pos >= active_rgs.size()) break;")
        lines.append("            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;")
        lines.append("            int64_t hi = std::min(l_rows, lo + rg_size);")
        lines.append("            int64_t i = lo;")
        lines.append("            for (; i + 4 <= hi; i += 4) {")
        for lane in range(4):
            idx = f"(i + {lane})"
            lane_stmts: List[str] = []
            lane_cse: Dict[str, Tuple[str, str]] = {}
            if p.probe_filter is not None:
                fv, _ = self._emit_expr(p.probe_filter, lane_stmts, l_idx=idx, cse_cache=lane_cse, branchless=True)
                cond_var = f"_ok_{lane}"
                lane_stmts.append(f"int32_t {cond_var} = (({fv}) != 0) ? 1 : 0;")
            else:
                cond_var = "1"
            for ai, a in enumerate(p.aggregates):
                if a.func in ("COUNT_STAR", "COUNT"):
                    lane_stmts.append(f"c{ai}_{lane} += {cond_var};")
                elif a.func == "SUM":
                    assert a.arg is not None
                    av, _ = self._emit_expr(a.arg, lane_stmts, l_idx=idx, cse_cache=lane_cse, branchless=True)
                    ct = a.dtype.cpp_type
                    if p.probe_filter is not None:
                        lane_stmts.append(f"s{ai}_{lane} += {cond_var} ? static_cast<{ct}>({av}) : {ct}(0);")
                        lane_stmts.append(f"h{ai}_{lane} += {cond_var};")
                    else:
                        lane_stmts.append(f"s{ai}_{lane} += static_cast<{ct}>({av});")
                        lane_stmts.append(f"h{ai}_{lane} += 1;")
                elif a.func == "AVG":
                    assert a.arg is not None
                    av, _ = self._emit_expr(a.arg, lane_stmts, l_idx=idx, cse_cache=lane_cse, branchless=True)
                    if p.probe_filter is not None:
                        lane_stmts.append(f"s{ai}_{lane} += {cond_var} ? double({av}) : 0.0;")
                        lane_stmts.append(f"c{ai}_{lane} += {cond_var};")
                    else:
                        lane_stmts.append(f"s{ai}_{lane} += double({av});")
                        lane_stmts.append(f"c{ai}_{lane} += 1;")
            for s in lane_stmts:
                lines.append(f"                {s}")
        lines.append("            }")
        lines.append("            for (; i < hi; ++i) {")
        tail_stmts: List[str] = []
        tail_cse: Dict[str, Tuple[str, str]] = {}
        if p.probe_filter is not None:
            fv, _ = self._emit_expr(p.probe_filter, tail_stmts, l_idx="i", cse_cache=tail_cse, branchless=True)
            tail_stmts.append(f"if (({fv}) == 0) continue;")
        for ai, a in enumerate(p.aggregates):
            if a.func in ("COUNT_STAR", "COUNT"):
                tail_stmts.append(f"c{ai}_0 += 1;")
            elif a.func == "SUM":
                assert a.arg is not None
                av, _ = self._emit_expr(a.arg, tail_stmts, l_idx="i", cse_cache=tail_cse, branchless=True)
                tail_stmts.append(f"s{ai}_0 += static_cast<{a.dtype.cpp_type}>({av}); h{ai}_0 += 1;")
            elif a.func == "AVG":
                assert a.arg is not None
                av, _ = self._emit_expr(a.arg, tail_stmts, l_idx="i", cse_cache=tail_cse, branchless=True)
                tail_stmts.append(f"s{ai}_0 += double({av}); c{ai}_0 += 1;")
        for s in tail_stmts:
            lines.append(f"                {s}")
        lines.append("            }")
        lines.append("        }")
        for ai, a in enumerate(p.aggregates):
            if a.func in ("COUNT_STAR", "COUNT"):
                lines.append(f"        st.a{ai} = c{ai}_0 + c{ai}_1 + c{ai}_2 + c{ai}_3;")
            elif a.func == "SUM":
                lines.append(f"        st.a{ai} = (s{ai}_0 + s{ai}_1) + (s{ai}_2 + s{ai}_3);")
                lines.append(f"        st.a{ai}_has = ((h{ai}_0 | h{ai}_1 | h{ai}_2 | h{ai}_3) != 0) ? 1 : 0;")
            elif a.func == "AVG":
                lines.append(f"        st.a{ai}_sum = (s{ai}_0 + s{ai}_1) + (s{ai}_2 + s{ai}_3);")
                lines.append(f"        st.a{ai}_cnt = c{ai}_0 + c{ai}_1 + c{ai}_2 + c{ai}_3;")
        lines.append("        locals[tid].st = std::move(st);")
        lines.append("    };")
        self._emit_thread_launch(lines)
        lines.append("    AggState final_st{};")
        lines.append("    for (unsigned tid = 0; tid < nthreads; ++tid) final_st.merge(locals[tid].st);")
        self._emit_global_agg_to_rows(lines)

    def _emit_general_global_agg(self, lines: List[str]) -> None:
        p = self.plan
        has_cd = any(a.func == "COUNT_DISTINCT" for a in p.aggregates)
        lines.append("    struct alignas(64) PadAgg { AggState st; };")
        lines.append("    std::vector<PadAgg> locals(nthreads);")
        lines.append("    std::atomic<size_t> next_rg{0};")
        lines.append("    auto worker = [&](unsigned tid) {")
        lines.append("        AggState st{};")
        lines.append("        for (;;) {")
        lines.append("            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);")
        lines.append("            if (pos >= active_rgs.size()) break;")
        lines.append("            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;")
        lines.append("            int64_t hi = std::min(l_rows, lo + rg_size);")
        lines.append("            for (int64_t i = lo; i < hi; ++i) {")
        body: List[str] = []
        self._emit_agg_update_lines(body, "st", "                ")
        self._emit_probe_loop_wrapper(lines, body, "                ")
        lines.append("            }")
        lines.append("        }")
        lines.append("        locals[tid].st = std::move(st);")
        lines.append("    };")
        self._emit_thread_launch(lines)
        lines.append("    AggState final_st{};")
        lines.append("    for (unsigned tid = 0; tid < nthreads; ++tid) final_st.merge(locals[tid].st);")
        if has_cd:
            lines.append("    final_st.finalize();")
        self._emit_global_agg_to_rows(lines)

    def _emit_global_agg_to_rows(self, lines: List[str]) -> None:
        p = self.plan
        lines.append("    std::vector<OutputRow> rows;")
        if p.having is not None:
            h_stmts: List[str] = []
            hv, hok = self._emit_expr(p.having, h_stmts, in_agg_post=True, agg_var="final_st")
            for s in h_stmts:
                lines.append(f"    {s}")
            lines.append(f"    if (({hok}) && (({hv}) != 0)) {{")
            ind = "        "
        else:
            ind = "    "
        lines.append(f"{ind}OutputRow row{{}};")
        for oi, out_col in enumerate(p.outputs):
            o_stmts: List[str] = []
            ov, ook = self._emit_expr(out_col.expr, o_stmts, in_agg_post=True, agg_var="final_st")
            for s in o_stmts:
                lines.append(f"{ind}{s}")
            lines.append(f"{ind}row.c{oi} = static_cast<{out_col.expr.dtype.cpp_type}>({ov});")
            if out_col.expr.nullable:
                lines.append(f"{ind}row.v{oi} = ({ook}) ? 1 : 0;")
        lines.append(f"{ind}rows.push_back(row);")
        if p.having is not None:
            lines.append("    }")

    def _emit_group_key_extract(self, stmts: List[str], indent: str) -> None:
        stmts.append(f"{indent}GroupKey gk{{}};")
        for ki, (_, g_ir, _) in enumerate(self.plan.group_keys):
            kv, kok = self._emit_expr(g_ir, stmts, l_idx="i", r_idx="r_row")
            if g_ir.nullable:
                stmts.append(f"{indent}gk.kv{ki} = ({kok}) ? 1 : 0;")
                stmts.append(f"{indent}gk.k{ki} = gk.kv{ki} ? static_cast<{g_ir.dtype.cpp_type}>({kv}) : {g_ir.dtype.cpp_type}(0);")
            else:
                stmts.append(f"{indent}gk.k{ki} = static_cast<{g_ir.dtype.cpp_type}>({kv});")

    def _emit_dense_array_group_agg(self, lines: List[str]) -> None:
        """Zero-hashing direct-indexed parallel aggregation for bounded integer GROUP BY keys."""
        p = self.plan
        assert p.dense_agg_range is not None
        k_lo, k_hi = p.dense_agg_range
        span = k_hi - k_lo + 1
        g_ir = p.group_keys[0][1]
        use_branchless_sink = (
            p.join is None
            and p.probe_filter is not None
            and self._is_branchless_safe(p.probe_filter)
            and self._is_branchless_safe(g_ir)
            and span <= 8192
            and not any(a.func == "COUNT_DISTINCT" for a in p.aggregates)
            and all((a.arg is None or self._is_branchless_safe(a.arg)) for a in p.aggregates)
        )
        alloc_span = span + 1 if use_branchless_sink else span
        lines.append(f"    constexpr int64_t kDenseLo = {k_lo}LL;")
        lines.append(f"    constexpr size_t kDenseSpan = {span}ULL;")
        lines.append("    std::vector<std::vector<AggState>> d_aggs(nthreads);")
        lines.append("    std::vector<std::vector<uint8_t>> d_seen(nthreads);")
        lines.append(f"    for (unsigned t = 0; t < nthreads; ++t) {{ d_aggs[t].resize({alloc_span}ULL); d_seen[t].assign({alloc_span}ULL, 0); }}")
        lines.append("    std::atomic<size_t> next_rg{0};")
        lines.append("    auto worker = [&](unsigned tid) {")
        lines.append("        AggState* __restrict my_a = d_aggs[tid].data();")
        lines.append("        uint8_t* __restrict my_s = d_seen[tid].data();")
        lines.append("        for (;;) {")
        lines.append("            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);")
        lines.append("            if (pos >= active_rgs.size()) break;")
        lines.append("            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;")
        lines.append("            int64_t hi = std::min(l_rows, lo + rg_size);")
        lines.append("            for (int64_t i = lo; i < hi; ++i) {")
        if use_branchless_sink:
            assert p.probe_filter is not None
            pf_stmts: List[str] = []
            pv, _ = self._emit_expr(p.probe_filter, pf_stmts, l_idx="i", r_idx="-1", branchless=True)
            for s in pf_stmts:
                lines.append(f"                {s}")
            k_sub: List[str] = []
            kv, _ = self._emit_expr(g_ir, k_sub, l_idx="i", r_idx="-1", branchless=True)
            for s in k_sub:
                lines.append(f"                {s}")
            lines.append(f"                size_t _raw_slot = static_cast<size_t>(static_cast<int64_t>({kv}) - kDenseLo);")
            lines.append(f"                size_t _slot = (({pv}) != 0) ? _raw_slot : kDenseSpan;")
            lines.append("                my_s[_slot] = 1;")
            lines.append("                AggState& st = my_a[_slot];")
            agg_body: List[str] = []
            self._emit_agg_update_lines(agg_body, "st", "                ")
            lines.extend(agg_body)
        else:
            body: List[str] = []
            k_sub = []
            kv, _ = self._emit_expr(g_ir, k_sub, l_idx="i", r_idx="r_row")
            for s in k_sub:
                body.append(f"                {s}")
            body.append(f"                size_t _slot = static_cast<size_t>(static_cast<int64_t>({kv}) - kDenseLo);")
            body.append("                my_s[_slot] = 1;")
            body.append("                AggState& st = my_a[_slot];")
            self._emit_agg_update_lines(body, "st", "                ")
            self._emit_probe_loop_wrapper(lines, body, "                ")
        lines.append("            }")
        lines.append("        }")
        lines.append("    };")
        self._emit_thread_launch(lines)

        # Parallel merge across dense slots when span >= 4096, else quick single-thread merge
        if span >= 4096:
            lines.append("    std::vector<std::vector<OutputRow>> m_rows(nthreads);")
            lines.append("    auto m_worker = [&](unsigned tid) {")
            lines.append("        size_t slo = (kDenseSpan * tid) / nthreads;")
            lines.append("        size_t shi = (kDenseSpan * (tid + 1)) / nthreads;")
            lines.append("        auto& rows = m_rows[tid];")
            lines.append("        for (size_t s = slo; s < shi; ++s) {")
            lines.append("            uint8_t any = 0; AggState st{};")
            lines.append("            for (unsigned t = 0; t < nthreads; ++t) {")
            lines.append("                if (d_seen[t][s]) { st.merge(d_aggs[t][s]); any = 1; }")
            lines.append("            }")
            lines.append("            if (!any) continue;")
            lines.append(f"            GroupKey gk{{}}; gk.k0 = static_cast<{g_ir.dtype.cpp_type}>(kDenseLo + static_cast<int64_t>(s));")
            self._emit_group_entry_to_row(lines, "            ")
            lines.append("        }")
            lines.append("    };")
            lines.append("    { std::vector<std::thread> ts; for (unsigned t = 0; t < nthreads; ++t) ts.emplace_back(m_worker, t); for (auto& th : ts) th.join(); }")
            lines.append("    size_t total_out = 0; for (auto& v : m_rows) total_out += v.size();")
            lines.append("    std::vector<OutputRow> rows; rows.reserve(total_out);")
            lines.append("    for (auto& v : m_rows) rows.insert(rows.end(), v.begin(), v.end());")
        else:
            lines.append("    std::vector<OutputRow> rows; rows.reserve(kDenseSpan);")
            lines.append("    for (size_t s = 0; s < kDenseSpan; ++s) {")
            lines.append("        uint8_t any = 0; AggState st{};")
            lines.append("        for (unsigned t = 0; t < nthreads; ++t) {")
            lines.append("            if (d_seen[t][s]) { st.merge(d_aggs[t][s]); any = 1; }")
            lines.append("        }")
            lines.append("        if (!any) continue;")
            lines.append(f"        GroupKey gk{{}}; gk.k0 = static_cast<{g_ir.dtype.cpp_type}>(kDenseLo + static_cast<int64_t>(s));")
            self._emit_group_entry_to_row(lines, "        ")
            lines.append("    }")

    def _emit_thread_local_group_agg(self, lines: List[str]) -> None:
        p = self.plan
        has_cd = any(a.func == "COUNT_DISTINCT" for a in p.aggregates)
        init_cap = max(256, min(32768, p.est_groups * 2))
        lines.append(f"    std::vector<FlatGroupMap> maps;")
        lines.append("    maps.reserve(nthreads);")
        lines.append(f"    for (unsigned t = 0; t < nthreads; ++t) maps.emplace_back({init_cap});")
        lines.append("    std::atomic<size_t> next_rg{0};")
        lines.append("    auto worker = [&](unsigned tid) {")
        lines.append("        FlatGroupMap& gm = maps[tid];")
        lines.append("        for (;;) {")
        lines.append("            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);")
        lines.append("            if (pos >= active_rgs.size()) break;")
        lines.append("            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;")
        lines.append("            int64_t hi = std::min(l_rows, lo + rg_size);")
        lines.append("            for (int64_t i = lo; i < hi; ++i) {")
        body: List[str] = []
        self._emit_group_key_extract(body, "                ")
        body.append("                uint64_t gh = hash_group_key(gk);")
        body.append("                AggState& st = gm.get_or_insert(gk, gh);")
        self._emit_agg_update_lines(body, "st", "                ")
        self._emit_probe_loop_wrapper(lines, body, "                ")
        lines.append("            }")
        lines.append("        }")
        lines.append("    };")
        self._emit_thread_launch(lines)

        # Merge thread-local maps into maps[0]
        lines.append("    FlatGroupMap& merged = maps[0];")
        lines.append("    for (unsigned tid = 1; tid < nthreads; ++tid) {")
        lines.append("        for (auto& e : maps[tid].slots) {")
        lines.append("            if (!e.hash) continue;")
        lines.append("            merged.get_or_insert(e.key, e.hash).merge(e.val);")
        lines.append("        }")
        lines.append("    }")
        lines.append("    std::vector<OutputRow> rows;")
        lines.append("    rows.reserve(merged.count);")
        lines.append("    for (auto& e : merged.slots) {")
        lines.append("        if (!e.hash) continue;")
        lines.append("        const GroupKey& gk = e.key;")
        lines.append("        AggState& st = e.val;")
        if has_cd:
            lines.append("        st.finalize();")
        self._emit_group_entry_to_row(lines, "        ")
        lines.append("    }")

    def _emit_radix_group_agg(self, lines: List[str]) -> None:
        """2-pass radix-partitioned parallel hash aggregation for high-cardinality GROUP BY (100K+ groups)."""
        p = self.plan
        lines.append("    constexpr size_t kParts = 64;")
        lines.append("    std::vector<std::vector<std::vector<RadixItem>>> t_parts(nthreads);")
        lines.append("    for (unsigned t = 0; t < nthreads; ++t) t_parts[t].resize(kParts);")
        lines.append("    std::atomic<size_t> next_rg{0};")
        lines.append("    auto worker = [&](unsigned tid) {")
        lines.append("        auto& my_p = t_parts[tid];")
        lines.append("        for (;;) {")
        lines.append("            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);")
        lines.append("            if (pos >= active_rgs.size()) break;")
        lines.append("            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;")
        lines.append("            int64_t hi = std::min(l_rows, lo + rg_size);")
        lines.append("            for (int64_t i = lo; i < hi; ++i) {")
        body: List[str] = []
        self._emit_group_key_extract(body, "                ")
        body.append("                uint64_t gh = hash_group_key(gk);")
        body.append("                RadixItem ri{}; ri.hash = gh; ri.key = gk;")
        for ai, a in enumerate(p.aggregates):
            if a.arg is not None:
                sub: List[str] = []
                av, aok = self._emit_expr(a.arg, sub, l_idx="i", r_idx="r_row")
                for s in sub:
                    body.append(f"                {s}")
                if a.arg.nullable:
                    body.append(f"                ri.vv{ai} = ({aok}) ? 1 : 0;")
                    body.append(f"                ri.v{ai} = ri.vv{ai} ? static_cast<{a.arg.dtype.cpp_type}>({av}) : {a.arg.dtype.cpp_type}(0);")
                else:
                    body.append(f"                ri.v{ai} = static_cast<{a.arg.dtype.cpp_type}>({av});")
        body.append("                my_p[gh >> 58].push_back(ri);")
        self._emit_probe_loop_wrapper(lines, body, "                ")
        lines.append("            }")
        lines.append("        }")
        lines.append("    };")
        self._emit_thread_launch(lines)

        # Pass 2: Parallel aggregation of each L2-resident partition (zero locks, zero final merge!)
        est_per_part = max(256, (p.est_groups // 64) * 2 + 256)
        lines.append("    std::vector<std::vector<OutputRow>> part_rows(kParts);")
        lines.append("    std::atomic<size_t> next_p{0};")
        lines.append("    auto p_worker = [&]() {")
        lines.append("        for (;;) {")
        lines.append("            size_t pid = next_p.fetch_add(1, std::memory_order_relaxed);")
        lines.append("            if (pid >= kParts) break;")
        lines.append(f"            FlatGroupMap gm({est_per_part});")
        lines.append("            for (unsigned t = 0; t < nthreads; ++t) {")
        lines.append("                for (const auto& ri : t_parts[t][pid]) {")
        lines.append("                    AggState& st = gm.get_or_insert(ri.key, ri.hash);")
        for ai, a in enumerate(p.aggregates):
            if a.func == "COUNT_STAR":
                lines.append(f"                    st.a{ai} += 1;")
                continue
            assert a.arg is not None
            if a.arg.nullable:
                lines.append(f"                    if (ri.vv{ai}) {{")
                in2 = "                        "
            else:
                in2 = "                    "
            if a.func == "COUNT":
                lines.append(f"{in2}st.a{ai} += 1;")
            elif a.func == "SUM":
                lines.append(f"{in2}st.a{ai} += static_cast<{a.dtype.cpp_type}>(ri.v{ai}); st.a{ai}_has = 1;")
            elif a.func == "AVG":
                lines.append(f"{in2}st.a{ai}_sum += double(ri.v{ai}); st.a{ai}_cnt += 1;")
            elif a.func == "MIN":
                lines.append(f"{in2}if (!st.a{ai}_has || ri.v{ai} < st.a{ai}) {{ st.a{ai} = ri.v{ai}; st.a{ai}_has = 1; }}")
            elif a.func == "MAX":
                lines.append(f"{in2}if (!st.a{ai}_has || ri.v{ai} > st.a{ai}) {{ st.a{ai} = ri.v{ai}; st.a{ai}_has = 1; }}")
            if a.arg.nullable:
                lines.append("                    }")
        lines.append("                }")
        lines.append("                std::vector<RadixItem>().swap(t_parts[t][pid]);")
        lines.append("            }")
        lines.append("            auto& rows = part_rows[pid];")
        lines.append("            rows.reserve(gm.count);")
        lines.append("            for (auto& e : gm.slots) {")
        lines.append("                if (!e.hash) continue;")
        lines.append("                const GroupKey& gk = e.key;")
        lines.append("                AggState& st = e.val;")
        self._emit_group_entry_to_row(lines, "                ")
        lines.append("            }")
        lines.append("        }")
        lines.append("    };")
        lines.append("    { std::vector<std::thread> ts; for (unsigned t = 0; t < nthreads; ++t) ts.emplace_back(p_worker); for (auto& th : ts) th.join(); }")
        lines.append("    size_t total_out = 0; for (auto& pr : part_rows) total_out += pr.size();")
        lines.append("    std::vector<OutputRow> rows; rows.reserve(total_out);")
        lines.append("    for (auto& pr : part_rows) rows.insert(rows.end(), pr.begin(), pr.end());")

    def _emit_group_entry_to_row(self, lines: List[str], indent: str) -> None:
        p = self.plan
        if p.having is not None:
            h_stmts: List[str] = []
            hv, hok = self._emit_expr(p.having, h_stmts, in_agg_post=True, agg_var="st", key_var="gk")
            for s in h_stmts:
                lines.append(f"{indent}{s}")
            lines.append(f"{indent}if (!(({hok}) && (({hv}) != 0))) continue;")
        lines.append(f"{indent}OutputRow row{{}};")
        for oi, out_col in enumerate(p.outputs):
            o_stmts: List[str] = []
            ov, ook = self._emit_expr(out_col.expr, o_stmts, in_agg_post=True, agg_var="st", key_var="gk")
            for s in o_stmts:
                lines.append(f"{indent}{s}")
            lines.append(f"{indent}row.c{oi} = static_cast<{out_col.expr.dtype.cpp_type}>({ov});")
            if out_col.expr.nullable:
                lines.append(f"{indent}row.v{oi} = ({ook}) ? 1 : 0;")
        lines.append(f"{indent}rows.push_back(row);")

    def _emit_unaggregated_scan(self, lines: List[str]) -> None:
        p = self.plan
        lines.append("    std::vector<std::vector<OutputRow>> rg_rows(active_rgs.size());")
        lines.append("    std::atomic<size_t> next_rg{0};")
        lines.append("    auto worker = [&](unsigned) {")
        lines.append("        for (;;) {")
        lines.append("            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);")
        lines.append("            if (pos >= active_rgs.size()) break;")
        lines.append("            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;")
        lines.append("            int64_t hi = std::min(l_rows, lo + rg_size);")
        lines.append("            auto& out_vec = rg_rows[pos];")
        lines.append("            for (int64_t i = lo; i < hi; ++i) {")
        body: List[str] = ["                OutputRow row{};"]
        for oi, out_col in enumerate(p.outputs):
            o_stmts: List[str] = []
            ov, ook = self._emit_expr(out_col.expr, o_stmts, l_idx="i", r_idx="r_row")
            for s in o_stmts:
                body.append(f"                {s}")
            body.append(f"                row.c{oi} = static_cast<{out_col.expr.dtype.cpp_type}>({ov});")
            if out_col.expr.nullable:
                body.append(f"                row.v{oi} = ({ook}) ? 1 : 0;")
        body.append("                out_vec.push_back(row);")
        self._emit_probe_loop_wrapper(lines, body, "                ")
        lines.append("            }")
        lines.append("        }")
        lines.append("    };")
        self._emit_thread_launch(lines)
        lines.append("    size_t total_out = 0; for (auto& v : rg_rows) total_out += v.size();")
        lines.append("    std::vector<OutputRow> rows; rows.reserve(total_out);")
        lines.append("    for (auto& v : rg_rows) rows.insert(rows.end(), v.begin(), v.end());")

    def _emit_thread_launch(self, lines: List[str]) -> None:
        lines.append("    if (nthreads <= 1) {")
        lines.append("        worker(0);")
        lines.append("    } else {")
        lines.append("        std::vector<std::thread> ts;")
        lines.append("        ts.reserve(nthreads);")
        lines.append("        for (unsigned tid = 0; tid < nthreads; ++tid) ts.emplace_back(worker, tid);")
        lines.append("        for (auto& th : ts) th.join();")
        lines.append("    }")

    def _emit_post_sort_limit(self, lines: List[str]) -> None:
        p = self.plan
        if p.distinct:
            lines.append(
                """    {
        size_t cap = 64;
        while (cap < rows.size() * 2 + 64) cap <<= 1;
        std::vector<uint64_t> hs(cap, 0);
        std::vector<size_t> idxs(cap, 0);
        size_t mask = cap - 1;
        std::vector<OutputRow> dedup;
        dedup.reserve(rows.size());
        for (const auto& r : rows) {
            uint64_t h = out_row_hash(r);
            size_t slot = h & mask;
            bool found = false;
            while (hs[slot]) {
                if (hs[slot] == h && out_row_eq(dedup[idxs[slot]], r)) { found = true; break; }
                slot = (slot + 1) & mask;
            }
            if (!found) {
                hs[slot] = h;
                idxs[slot] = dedup.size();
                dedup.push_back(r);
            }
        }
        rows.swap(dedup);
    }"""
            )

        if p.order_by:
            if p.limit is not None and (p.limit + p.offset) <= 4096:
                k = p.limit + p.offset
                lines.append(f"    if (rows.size() > {k}ULL) {{")
                lines.append("        OutputRowLess cmp{};")
                lines.append(f"        std::vector<OutputRow> heap(rows.begin(), rows.begin() + {k});")
                lines.append("        std::make_heap(heap.begin(), heap.end(), cmp);")
                lines.append(f"        for (size_t i = {k}; i < rows.size(); ++i) {{")
                lines.append("            if (cmp(rows[i], heap.front())) {")
                lines.append("                std::pop_heap(heap.begin(), heap.end(), cmp);")
                lines.append("                heap.back() = rows[i];")
                lines.append("                std::push_heap(heap.begin(), heap.end(), cmp);")
                lines.append("            }")
                lines.append("        }")
                lines.append("        std::sort(heap.begin(), heap.end(), cmp);")
                lines.append("        rows.swap(heap);")
                lines.append("    } else {")
                lines.append("        std::sort(rows.begin(), rows.end(), OutputRowLess{});")
                lines.append("    }")
            else:
                lines.append("    std::sort(rows.begin(), rows.end(), OutputRowLess{});")

        if p.offset > 0:
            lines.append(f"    if (rows.size() > {p.offset}ULL) rows.erase(rows.begin(), rows.begin() + {p.offset}); else rows.clear();")
        if p.limit is not None:
            lines.append(f"    if (rows.size() > {p.limit}ULL) rows.resize({p.limit}ULL);")

    def _emit_output_writer(self, lines: List[str], visible_outputs: List[OutputCol]) -> None:
        lines.append("    if (out_dir) {")
        lines.append("        const size_t n_out = rows.size();")
        for vis_i, out_col in enumerate(visible_outputs):
            oi = self.plan.outputs.index(out_col)
            ct = out_col.expr.dtype.cpp_type
            lines.append(f"        {{ std::vector<{ct}> buf(n_out); for (size_t i = 0; i < n_out; ++i) buf[i] = rows[i].c{oi}; write_bin_file(out_dir, \"out_{vis_i}.data.bin\", buf.data(), n_out * sizeof({ct})); }}")
            if out_col.expr.nullable:
                lines.append(f"        {{ std::vector<uint8_t> vb(n_out); for (size_t i = 0; i < n_out; ++i) vb[i] = rows[i].v{oi}; write_bin_file(out_dir, \"out_{vis_i}.valid.bin\", vb.data(), n_out); }}")
        lines.append("        char mpath[1024]; std::snprintf(mpath, sizeof(mpath), \"%s/result.meta.json\", out_dir);")
        lines.append("        FILE* mf = std::fopen(mpath, \"wb\");")
        lines.append('        if (mf) { std::fprintf(mf, "{\\"num_rows\\": %zu, \\"exec_ms\\": %.4f}\\n", n_out, exec_ms); std::fclose(mf); }')
        lines.append("    } else {")
        # Standalone human-readable CSV output
        hdr = ",".join(o.name for o in visible_outputs)
        lines.append(f'        std::printf("{_cpp_escape_str(hdr)}\\n");')
        lines.append("        for (size_t i = 0; i < rows.size(); ++i) {")
        for vis_i, out_col in enumerate(visible_outputs):
            oi = self.plan.outputs.index(out_col)
            if vis_i > 0:
                lines.append('            std::putchar(\',\');')
            if out_col.expr.nullable:
                lines.append(f'            if (!rows[i].v{oi}) {{ std::printf("NULL"); }} else {{')
                ind = "                "
            else:
                ind = "            "
            dt = out_col.expr.dtype
            if dt is WarpType.DICT_STRING and out_col.dict_values:
                lines.append(f'{ind}int32_t code = rows[i].c{oi}; std::printf("%s", (code >= 0 && code < kDictLen_{oi}) ? kDictStr_{oi}[code] : "");')
            elif dt is WarpType.INT64:
                lines.append(f'{ind}std::printf("%lld", (long long)rows[i].c{oi});')
            elif dt is WarpType.INT32 or dt is WarpType.DATE32:
                lines.append(f'{ind}std::printf("%d", (int)rows[i].c{oi});')
            elif dt is WarpType.BOOL:
                lines.append(f'{ind}std::printf("%s", rows[i].c{oi} ? "true" : "false");')
            else:
                lines.append(f'{ind}std::printf("%.6f", double(rows[i].c{oi}));')
            if out_col.expr.nullable:
                lines.append("            }")
        lines.append("            std::putchar('\\n');")
        lines.append("        }")
        lines.append('        if (!quiet) std::fprintf(stderr, "warpdb: rows=%zu exec_ms=%.3f\\n", rows.size(), exec_ms);')
        lines.append("    }")


def generate_query_cpp(plan: QueryPlan, *, bake_table_paths: bool = False) -> str:
    return CppCodegen(plan, bake_table_paths=bake_table_paths).generate()
