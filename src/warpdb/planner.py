"""SQL frontend (sqlglot), typed relational IR, optimizer, bloom-filter & zone-map planning."""

from __future__ import annotations

import datetime
import re
from dataclasses import dataclass, field
from typing import Any, Dict, List, Mapping, Optional, Sequence, Set, Tuple

import sqlglot
from sqlglot import exp

from .storage import TableHandle
from .types import ColumnMeta, WarpType, promote_numeric, sql_type_to_warp
from .udf import CppUdfSpec


# ============================================================================
# Typed Expression IR
# ============================================================================

@dataclass
class ExprIR:
    dtype: WarpType
    nullable: bool


@dataclass
class ColRefIR(ExprIR):
    table_alias: str  # "L" (left/probe) or "R" (right/build)
    col_name: str
    col_meta: ColumnMeta


@dataclass
class LitIR(ExprIR):
    value: Any  # int, float, bool, None, or str (dict code resolved in comparisons)
    is_null: bool = False


@dataclass
class ParamIR(ExprIR):
    index: int  # 1-based ($1, $2, ...)


@dataclass
class UnaryIR(ExprIR):
    op: str  # "NEG", "NOT", "IS_NULL", "IS_NOT_NULL", "ABS", "SQRT", "EXP", "LOG", "ROUND", "FLOOR", "CEIL"
    arg: ExprIR


@dataclass
class BinaryIR(ExprIR):
    op: str  # "+", "-", "*", "/", "%", "POW", "=", "!=", "<", "<=", ">", ">=", "AND", "OR"
    left: ExprIR
    right: ExprIR


@dataclass
class CastIR(ExprIR):
    arg: ExprIR
    target_type: WarpType


@dataclass
class CoalesceIR(ExprIR):
    args: List[ExprIR]


@dataclass
class CaseIR(ExprIR):
    whens: List[Tuple[ExprIR, ExprIR]]
    else_expr: ExprIR


@dataclass
class InListIR(ExprIR):
    arg: ExprIR
    values: List[LitIR]
    negated: bool = False


@dataclass
class LikeIR(ExprIR):
    arg: ExprIR
    pattern: str
    negated: bool = False
    case_insensitive: bool = False
    matched_codes: Tuple[int, ...] = ()


@dataclass
class UdfCallIR(ExprIR):
    udf: CppUdfSpec
    args: List[ExprIR]


@dataclass
class AggRefIR(ExprIR):
    agg_index: int  # index into QueryPlan.aggregates


@dataclass
class GroupKeyRefIR(ExprIR):
    key_index: int  # index into QueryPlan.group_keys


# ============================================================================
# Aggregate, Join, Order, and Query Plan IR
# ============================================================================

@dataclass
class AggSpec:
    func: str  # "COUNT_STAR", "COUNT", "SUM", "AVG", "MIN", "MAX", "COUNT_DISTINCT"
    arg: Optional[ExprIR]
    dtype: WarpType
    nullable: bool


@dataclass
class JoinPlan:
    join_type: str  # "INNER", "LEFT", "SEMI", "ANTI"
    build_table: TableHandle
    build_alias: str
    probe_alias: str
    probe_keys: List[ExprIR]
    build_keys: List[ExprIR]
    key_types: List[WarpType]
    build_filter: Optional[ExprIR] = None
    swapped: bool = False  # True if INNER join swapped original left/right so smaller table builds
    use_bloom_filter: bool = True
    perfect_join_range: Optional[Tuple[int, int]] = None


@dataclass
class OutputCol:
    name: str
    expr: ExprIR
    dict_values: Tuple[str, ...] = ()


@dataclass
class OrderItem:
    col_index: int
    desc: bool = False
    nulls_first: bool = False


@dataclass
class ZoneMapStats:
    total_row_groups: int
    active_row_groups: int
    pruned_row_groups: int
    active_rg_indices: Tuple[int, ...] = ()


@dataclass
class CteStep:
    name: str
    sql: str


@dataclass
class QueryPlan:
    raw_sql: str
    ctes: List[CteStep]
    probe_table: TableHandle
    probe_alias: str
    join: Optional[JoinPlan]
    probe_filter: Optional[ExprIR]
    post_join_filter: Optional[ExprIR]
    group_keys: List[Tuple[str, ExprIR, Tuple[str, ...]]]
    aggregates: List[AggSpec]
    is_aggregate: bool
    outputs: List[OutputCol]
    having: Optional[ExprIR]
    distinct: bool
    order_by: List[OrderItem]
    limit: Optional[int]
    offset: int
    params: Dict[int, WarpType]
    udfs_used: List[CppUdfSpec]
    probe_cols_used: List[ColumnMeta]
    build_cols_used: List[ColumnMeta]
    zone_maps: ZoneMapStats
    use_radix_agg: bool = False
    dense_agg_range: Optional[Tuple[int, int]] = None
    est_groups: int = 0
    param_bindings: Dict[int, Any] = field(default_factory=dict)


# ============================================================================
# Helpers: Date Parsing, Dictionary Code Matching, Zone-Map Pruning
# ============================================================================

_EPOCH = datetime.date(1970, 1, 1)


def parse_date_literal(text: str) -> int:
    s = text.strip().strip("'\"")
    d = datetime.date.fromisoformat(s[:10])
    return (d - _EPOCH).days


def _like_to_regex(pattern: str, ci: bool) -> re.Pattern[str]:
    parts: List[str] = ["^"]
    for ch in pattern:
        if ch == "%":
            parts.append(".*")
        elif ch == "_":
            parts.append(".")
        else:
            parts.append(re.escape(ch))
    parts.append("$")
    flags = re.DOTALL | (re.IGNORECASE if ci else 0)
    return re.compile("".join(parts), flags)


def _split_conjuncts(expr_ir: Optional[ExprIR]) -> List[ExprIR]:
    if expr_ir is None:
        return []
    if isinstance(expr_ir, BinaryIR) and expr_ir.op == "AND":
        return _split_conjuncts(expr_ir.left) + _split_conjuncts(expr_ir.right)
    return [expr_ir]


def _combine_conjuncts(items: Sequence[ExprIR]) -> Optional[ExprIR]:
    if not items:
        return None
    cur = items[0]
    for nxt in items[1:]:
        cur = BinaryIR(WarpType.BOOL, cur.nullable or nxt.nullable, "AND", cur, nxt)
    return cur


def _refs_alias(e: ExprIR) -> Set[str]:
    if isinstance(e, ColRefIR):
        return {e.table_alias}
    if isinstance(e, UnaryIR):
        return _refs_alias(e.arg)
    if isinstance(e, BinaryIR):
        return _refs_alias(e.left) | _refs_alias(e.right)
    if isinstance(e, CastIR):
        return _refs_alias(e.arg)
    if isinstance(e, CoalesceIR):
        out: Set[str] = set()
        for a in e.args:
            out |= _refs_alias(a)
        return out
    if isinstance(e, CaseIR):
        out = _refs_alias(e.else_expr)
        for w, t in e.whens:
            out |= _refs_alias(w) | _refs_alias(t)
        return out
    if isinstance(e, InListIR):
        return _refs_alias(e.arg)
    if isinstance(e, LikeIR):
        return _refs_alias(e.arg)
    if isinstance(e, UdfCallIR):
        out = set()
        for a in e.args:
            out |= _refs_alias(a)
        return out
    return set()


def _collect_cols(e: Optional[ExprIR], out_l: Dict[str, ColumnMeta], out_r: Dict[str, ColumnMeta]) -> None:
    if e is None:
        return
    if isinstance(e, ColRefIR):
        if e.table_alias == "L":
            out_l[e.col_meta.name] = e.col_meta
        else:
            out_r[e.col_meta.name] = e.col_meta
    elif isinstance(e, UnaryIR):
        _collect_cols(e.arg, out_l, out_r)
    elif isinstance(e, BinaryIR):
        _collect_cols(e.left, out_l, out_r)
        _collect_cols(e.right, out_l, out_r)
    elif isinstance(e, CastIR):
        _collect_cols(e.arg, out_l, out_r)
    elif isinstance(e, CoalesceIR):
        for a in e.args:
            _collect_cols(a, out_l, out_r)
    elif isinstance(e, CaseIR):
        for w, t in e.whens:
            _collect_cols(w, out_l, out_r)
            _collect_cols(t, out_l, out_r)
        _collect_cols(e.else_expr, out_l, out_r)
    elif isinstance(e, InListIR):
        _collect_cols(e.arg, out_l, out_r)
    elif isinstance(e, LikeIR):
        _collect_cols(e.arg, out_l, out_r)
    elif isinstance(e, UdfCallIR):
        for a in e.args:
            _collect_cols(a, out_l, out_r)


def _collect_udfs(e: Optional[ExprIR], out: Dict[str, CppUdfSpec]) -> None:
    if e is None:
        return
    if isinstance(e, UdfCallIR):
        out[e.udf.name.lower()] = e.udf
        for a in e.args:
            _collect_udfs(a, out)
    elif isinstance(e, UnaryIR):
        _collect_udfs(e.arg, out)
    elif isinstance(e, BinaryIR):
        _collect_udfs(e.left, out)
        _collect_udfs(e.right, out)
    elif isinstance(e, CastIR):
        _collect_udfs(e.arg, out)
    elif isinstance(e, CoalesceIR):
        for a in e.args:
            _collect_udfs(a, out)
    elif isinstance(e, CaseIR):
        for w, t in e.whens:
            _collect_udfs(w, out)
            _collect_udfs(t, out)
        _collect_udfs(e.else_expr, out)
    elif isinstance(e, InListIR):
        _collect_udfs(e.arg, out)
    elif isinstance(e, LikeIR):
        _collect_udfs(e.arg, out)


def evaluate_zone_maps(
    table: TableHandle,
    probe_filter: Optional[ExprIR],
    param_bindings: Mapping[int, Any],
) -> ZoneMapStats:
    """Prune 65,536-row groups using per-column `[min, max, null_count]` zone maps."""
    n_rg = table.num_row_groups
    if n_rg == 0:
        return ZoneMapStats(0, 0, 0, ())
    if probe_filter is None:
        return ZoneMapStats(n_rg, n_rg, 0, tuple(range(n_rg)))

    conjuncts = _split_conjuncts(probe_filter)
    # Extract simple single-column range/equality/not-null predicates
    checks: List[Tuple[ColumnMeta, str, Any]] = []

    def _resolve_const(node: ExprIR, col_dtype: WarpType) -> Tuple[bool, Any]:
        if isinstance(node, LitIR) and not node.is_null:
            return True, node.value
        if isinstance(node, ParamIR) and node.index in param_bindings:
            v = param_bindings[node.index]
            if v is None:
                return False, None
            if col_dtype is WarpType.DATE32 and isinstance(v, str):
                return True, parse_date_literal(v)
            return True, v
        return False, None

    flip = {"<": ">", "<=": ">=", ">": "<", ">=": "<=", "=": "="}
    for c in conjuncts:
        if isinstance(c, UnaryIR) and c.op == "IS_NOT_NULL" and isinstance(c.arg, ColRefIR) and c.arg.table_alias == "L":
            checks.append((c.arg.col_meta, "IS_NOT_NULL", None))
        elif isinstance(c, UnaryIR) and c.op == "IS_NULL" and isinstance(c.arg, ColRefIR) and c.arg.table_alias == "L":
            checks.append((c.arg.col_meta, "IS_NULL", None))
        elif isinstance(c, BinaryIR) and c.op in ("=", "<", "<=", ">", ">="):
            if isinstance(c.left, ColRefIR) and c.left.table_alias == "L":
                ok, val = _resolve_const(c.right, c.left.col_meta.dtype)
                if ok and not c.left.col_meta.dtype.is_string:
                    checks.append((c.left.col_meta, c.op, val))
                elif ok and c.left.col_meta.dtype.is_string and c.op == "=":
                    checks.append((c.left.col_meta, "=", val))
            elif isinstance(c.right, ColRefIR) and c.right.table_alias == "L":
                ok, val = _resolve_const(c.left, c.right.col_meta.dtype)
                if ok and not c.right.col_meta.dtype.is_string:
                    checks.append((c.right.col_meta, flip[c.op], val))
                elif ok and c.right.col_meta.dtype.is_string and c.op == "=":
                    checks.append((c.right.col_meta, "=", val))

    if not checks:
        return ZoneMapStats(n_rg, n_rg, 0, tuple(range(n_rg)))

    active: List[int] = []
    for rg in range(n_rg):
        rg_rows = min(table.row_group_size, table.num_rows - rg * table.row_group_size)
        possible = True
        for cm, op, val in checks:
            if rg >= len(cm.zone_maps):
                continue
            mn, mx, n_null = cm.zone_maps[rg]
            if op == "IS_NULL":
                if n_null == 0:
                    possible = False
                    break
                continue
            if op == "IS_NOT_NULL":
                if n_null == rg_rows:
                    possible = False
                    break
                continue
            if mn is None or mx is None:
                if n_null == rg_rows:
                    possible = False
                    break
                continue
            if op == "=" and (val < mn or val > mx):
                possible = False
                break
            if op == "<" and mn >= val:
                possible = False
                break
            if op == "<=" and mn > val:
                possible = False
                break
            if op == ">" and mx <= val:
                possible = False
                break
            if op == ">=" and mx < val:
                possible = False
                break
        if possible:
            active.append(rg)

    return ZoneMapStats(
        total_row_groups=n_rg,
        active_row_groups=len(active),
        pruned_row_groups=n_rg - len(active),
        active_rg_indices=tuple(active),
    )


# ============================================================================
# Main SQL Planner
# ============================================================================

class SQLPlanner:
    def __init__(
        self,
        tables: Mapping[str, TableHandle],
        udfs: Mapping[str, CppUdfSpec],
    ) -> None:
        self.tables = {k.lower(): v for k, v in tables.items()}
        self.udfs = {k.lower(): v for k, v in udfs.items()}

    def plan(self, sql: str, params: Optional[Mapping[int, Any]] = None) -> QueryPlan:
        param_bindings = dict(params or {})
        parsed = sqlglot.parse_one(sql, read="duckdb")
        if not isinstance(parsed, exp.Select):
            raise ValueError(f"WarpDB planner expects a SELECT statement, got {type(parsed).__name__}")

        # Extract CTEs (handled recursively by Connection before planning final SELECT)
        ctes: List[CteStep] = []
        with_clause = parsed.args.get("with_")
        if with_clause is not None:
            for cte in with_clause.expressions:
                ctes.append(CteStep(name=cte.alias_or_name, sql=cte.this.sql(dialect="duckdb")))

        # FROM & JOIN resolution
        from_clause = parsed.args.get("from_")
        if from_clause is None:
            raise ValueError("SELECT without FROM is not supported yet")
        left_expr = from_clause.this
        left_tbl, left_alias = self._resolve_table(left_expr)

        joins = list(parsed.args.get("joins") or [])
        if len(joins) > 1:
            raise ValueError("WarpDB v0.1 supports at most one JOIN per SELECT block (use CTEs for multi-way joins)")

        # Map SQL table alias -> internal ("L" or "R")
        alias_map: Dict[str, Tuple[str, TableHandle]] = {
            left_alias.lower(): ("L", left_tbl),
            left_tbl.name.lower(): ("L", left_tbl),
        }

        right_tbl: Optional[TableHandle] = None
        right_alias = ""
        join_type = ""
        join_on_ast: Optional[exp.Expression] = None

        if joins:
            j = joins[0]
            right_tbl, right_alias = self._resolve_table(j.this)
            side = (j.args.get("side") or "").upper()
            kind = (j.args.get("kind") or "").upper()
            if kind == "SEMI":
                join_type = "SEMI"
            elif kind == "ANTI":
                join_type = "ANTI"
            elif side == "LEFT":
                join_type = "LEFT"
            elif side in ("", "INNER") and kind in ("", "INNER"):
                join_type = "INNER"
            else:
                raise ValueError(f"Unsupported JOIN type: side={side!r}, kind={kind!r}")
            join_on_ast = j.args.get("on")
            if join_on_ast is None:
                using = j.args.get("using")
                if using:
                    eqs = [
                        exp.EQ(
                            this=exp.Column(this=exp.to_identifier(u.name), table=exp.to_identifier(left_alias)),
                            expression=exp.Column(this=exp.to_identifier(u.name), table=exp.to_identifier(right_alias)),
                        )
                        for u in using
                    ]
                    join_on_ast = eqs[0]
                    for e2 in eqs[1:]:
                        join_on_ast = exp.And(this=join_on_ast, expression=e2)
                else:
                    raise ValueError("JOIN requires ON or USING equi-join condition")

            alias_map[right_alias.lower()] = ("R", right_tbl)
            alias_map[right_tbl.name.lower()] = ("R", right_tbl)

        # Small-side build selection for INNER JOIN (swap L and R if left is much smaller than right)
        swapped = False
        if right_tbl is not None and join_type == "INNER" and left_tbl.num_rows < right_tbl.num_rows:
            swapped = True
            probe_tbl, probe_alias = right_tbl, right_alias
            build_tbl, build_alias = left_tbl, left_alias
            alias_map = {
                probe_alias.lower(): ("L", probe_tbl),
                probe_tbl.name.lower(): ("L", probe_tbl),
                build_alias.lower(): ("R", build_tbl),
                build_tbl.name.lower(): ("R", build_tbl),
            }
        else:
            probe_tbl, probe_alias = left_tbl, left_alias
            build_tbl, build_alias = right_tbl, right_alias

        param_types: Dict[int, WarpType] = {}

        # Translate WHERE
        where_ast = parsed.args.get("where")
        where_ir = (
            self._bind_expr(where_ast.this, alias_map, param_types, aggs=None, group_keys=None)
            if where_ast is not None
            else None
        )

        # Split WHERE conjuncts for predicate pushdown (probe vs build vs post-join)
        probe_conj: List[ExprIR] = []
        build_conj: List[ExprIR] = []
        post_conj: List[ExprIR] = []

        if build_tbl is None:
            probe_conj = _split_conjuncts(where_ir)
        else:
            for c in _split_conjuncts(where_ir):
                refs = _refs_alias(c)
                if refs <= {"L"}:
                    probe_conj.append(c)
                elif refs <= {"R"} and join_type in ("INNER", "SEMI"):
                    # Safe to push right-only WHERE predicate into build side for INNER / SEMI
                    build_conj.append(c)
                else:
                    post_conj.append(c)

        # Parse JOIN ON equi-keys (plus any non-equi conditions pushed to build/post)
        join_plan: Optional[JoinPlan] = None
        if build_tbl is not None and join_on_ast is not None:
            on_ir = self._bind_expr(join_on_ast, alias_map, param_types, aggs=None, group_keys=None)
            p_keys: List[ExprIR] = []
            b_keys: List[ExprIR] = []
            k_types: List[WarpType] = []
            for c in _split_conjuncts(on_ir):
                if isinstance(c, BinaryIR) and c.op == "=":
                    rl = _refs_alias(c.left)
                    rr = _refs_alias(c.right)
                    if rl == {"L"} and rr == {"R"}:
                        kt = promote_numeric(c.left.dtype, c.right.dtype) if not (c.left.dtype.is_string or c.right.dtype.is_string) else WarpType.DICT_STRING
                        p_keys.append(c.left)
                        b_keys.append(c.right)
                        k_types.append(kt)
                        continue
                    if rl == {"R"} and rr == {"L"}:
                        kt = promote_numeric(c.left.dtype, c.right.dtype) if not (c.left.dtype.is_string or c.right.dtype.is_string) else WarpType.DICT_STRING
                        p_keys.append(c.right)
                        b_keys.append(c.left)
                        k_types.append(kt)
                        continue
                # Non-equi ON predicate
                refs = _refs_alias(c)
                if refs <= {"R"}:
                    build_conj.append(c)
                else:
                    post_conj.append(c)
            if not p_keys:
                raise ValueError("JOIN ON must contain at least one equality predicate between left and right tables")
            # Detect textbook Perfect Hash Join eligibility (bounded single integer build key <= 2M span)
            perfect_range: Optional[Tuple[int, int]] = None
            if (
                len(b_keys) == 1
                and k_types[0] in (WarpType.INT32, WarpType.INT64, WarpType.DATE32)
                and isinstance(b_keys[0], ColRefIR)
                and b_keys[0].col_meta.zone_maps
            ):
                mins = [z[0] for z in b_keys[0].col_meta.zone_maps if z[0] is not None]
                maxs = [z[1] for z in b_keys[0].col_meta.zone_maps if z[1] is not None]
                if mins and maxs:
                    j_lo = int(min(mins))
                    j_hi = int(max(maxs))
                    if 0 < (j_hi - j_lo + 1) <= 2_097_152:
                        perfect_range = (j_lo, j_hi)

            # For LEFT JOIN, any right-side table column becomes nullable after join
            join_plan = JoinPlan(
                join_type=join_type,
                build_table=build_tbl,
                build_alias=build_alias,
                probe_alias=probe_alias,
                probe_keys=p_keys,
                build_keys=b_keys,
                key_types=k_types,
                build_filter=_combine_conjuncts(build_conj),
                swapped=swapped,
                use_bloom_filter=(join_type in ("INNER", "SEMI", "ANTI")),
                perfect_join_range=perfect_range,
            )

        probe_filter = _combine_conjuncts(probe_conj)
        post_join_filter = _combine_conjuncts(post_conj)

        # Detect if query is aggregate (GROUP BY or aggregate functions in SELECT / HAVING)
        group_ast = parsed.args.get("group")
        having_ast = parsed.args.get("having")
        select_exprs = list(parsed.expressions)

        # Expand SELECT *
        expanded_select: List[exp.Expression] = []
        for se in select_exprs:
            if isinstance(se, exp.Star):
                for cm in probe_tbl.columns:
                    expanded_select.append(
                        exp.Alias(
                            this=exp.Column(this=exp.to_identifier(cm.name), table=exp.to_identifier(probe_alias)),
                            alias=exp.to_identifier(cm.name),
                        )
                    )
                if build_tbl is not None and join_type in ("INNER", "LEFT"):
                    for cm in build_tbl.columns:
                        out_nm = cm.name if not probe_tbl.has_col(cm.name) else f"{build_alias}_{cm.name}"
                        expanded_select.append(
                            exp.Alias(
                                this=exp.Column(this=exp.to_identifier(cm.name), table=exp.to_identifier(build_alias)),
                                alias=exp.to_identifier(out_nm),
                            )
                        )
            else:
                expanded_select.append(se)

        has_agg_fn = any(self._contains_agg(e) for e in expanded_select) or (
            having_ast is not None and self._contains_agg(having_ast.this)
        )
        is_aggregate = (group_ast is not None) or has_agg_fn

        # Resolve SELECT aliases so GROUP BY / ORDER BY can reference output aliases
        select_alias_map: Dict[str, exp.Expression] = {}
        for se in expanded_select:
            if isinstance(se, exp.Alias):
                select_alias_map[se.alias.lower()] = se.this

        # Bind GROUP BY keys
        group_keys: List[Tuple[str, ExprIR, Tuple[str, ...]]] = []
        group_key_asts: List[exp.Expression] = []
        if group_ast is not None:
            for g in group_ast.expressions:
                if isinstance(g, exp.Literal) and g.is_int:
                    idx1 = int(g.this) - 1
                    g_expr = expanded_select[idx1].this if isinstance(expanded_select[idx1], exp.Alias) else expanded_select[idx1]
                elif isinstance(g, exp.Column) and not g.table and g.name.lower() in select_alias_map:
                    g_expr = select_alias_map[g.name.lower()]
                else:
                    g_expr = g
                g_ir = self._bind_expr(
                    g_expr, alias_map, param_types, aggs=None, group_keys=None,
                    left_join_nullable=(join_type == "LEFT"),
                )
                g_dict = self._extract_dict_values(g_ir)
                group_keys.append((g_expr.sql(dialect="duckdb").lower(), g_ir, g_dict))
                group_key_asts.append(g_expr)

        # Bind SELECT outputs (collecting aggregates along the way)
        aggs: List[AggSpec] = []
        outputs: List[OutputCol] = []
        for idx, se in enumerate(expanded_select):
            if isinstance(se, exp.Alias):
                out_name = se.alias
                body = se.this
            elif isinstance(se, exp.Column):
                out_name = se.name
                body = se
            else:
                out_name = f"col_{idx}"
                body = se

            expr_ir = self._bind_expr(
                body,
                alias_map,
                param_types,
                aggs=aggs if is_aggregate else None,
                group_keys=group_keys if is_aggregate else None,
                left_join_nullable=(join_type == "LEFT"),
            )
            dict_vals = self._extract_dict_values(expr_ir, group_keys=group_keys)
            outputs.append(OutputCol(name=out_name, expr=expr_ir, dict_values=dict_vals))

        # Bind HAVING
        having_ir = (
            self._bind_expr(
                having_ast.this,
                alias_map,
                param_types,
                aggs=aggs,
                group_keys=group_keys,
                left_join_nullable=(join_type == "LEFT"),
            )
            if having_ast is not None
            else None
        )

        # Bind ORDER BY (mapping to output column indices, adding hidden output cols if needed)
        order_items: List[OrderItem] = []
        order_ast = parsed.args.get("order")
        if order_ast is not None:
            out_name_to_idx = {o.name.lower(): i for i, o in enumerate(outputs)}
            for o in order_ast.expressions:
                oe = o.this
                desc = bool(o.args.get("desc"))
                nulls_first = bool(o.args.get("nulls_first")) if o.args.get("nulls_first") is not None else False
                if isinstance(oe, exp.Literal) and oe.is_int:
                    col_idx = int(oe.this) - 1
                elif isinstance(oe, exp.Column) and not oe.table and oe.name.lower() in out_name_to_idx:
                    col_idx = out_name_to_idx[oe.name.lower()]
                else:
                    # Match by expression sql or bind as extra order expression
                    o_sql = oe.sql(dialect="duckdb").lower()
                    matched = None
                    for i, se in enumerate(expanded_select):
                        se_body = se.this if isinstance(se, exp.Alias) else se
                        if se_body.sql(dialect="duckdb").lower() == o_sql:
                            matched = i
                            break
                    if matched is not None:
                        col_idx = matched
                    else:
                        # Bind ORDER BY expression (can reference output aliases or aggs)
                        extra_ir = self._bind_expr(
                            oe,
                            alias_map,
                            param_types,
                            aggs=aggs if is_aggregate else None,
                            group_keys=group_keys if is_aggregate else None,
                            left_join_nullable=(join_type == "LEFT"),
                        )
                        col_idx = len(outputs)
                        outputs.append(
                            OutputCol(
                                name=f"__ord_{col_idx}",
                                expr=extra_ir,
                                dict_values=self._extract_dict_values(extra_ir, group_keys=group_keys),
                            )
                        )
                order_items.append(OrderItem(col_index=col_idx, desc=desc, nulls_first=nulls_first))

        # LIMIT / OFFSET
        limit_val: Optional[int] = None
        limit_ast = parsed.args.get("limit")
        if limit_ast is not None:
            limit_val = int(limit_ast.expression.this)
        offset_val = 0
        offset_ast = parsed.args.get("offset")
        if offset_ast is not None:
            offset_val = int(offset_ast.expression.this)

        distinct = bool(parsed.args.get("distinct"))

        # Collect pruned column sets and used UDFs
        used_l: Dict[str, ColumnMeta] = {}
        used_r: Dict[str, ColumnMeta] = {}
        used_udfs: Dict[str, CppUdfSpec] = {}

        for e in (probe_filter, post_join_filter, having_ir):
            _collect_cols(e, used_l, used_r)
            _collect_udfs(e, used_udfs)
        if join_plan is not None:
            _collect_cols(join_plan.build_filter, used_l, used_r)
            _collect_udfs(join_plan.build_filter, used_udfs)
            for k in join_plan.probe_keys:
                _collect_cols(k, used_l, used_r)
                _collect_udfs(k, used_udfs)
            for k in join_plan.build_keys:
                _collect_cols(k, used_l, used_r)
                _collect_udfs(k, used_udfs)
        for _, g_ir, _ in group_keys:
            _collect_cols(g_ir, used_l, used_r)
            _collect_udfs(g_ir, used_udfs)
        for a in aggs:
            _collect_cols(a.arg, used_l, used_r)
            _collect_udfs(a.arg, used_udfs)
        for o in outputs:
            _collect_cols(o.expr, used_l, used_r)
            _collect_udfs(o.expr, used_udfs)

        # Zone-map evaluation on probe table
        zm = evaluate_zone_maps(probe_tbl, probe_filter, param_bindings)

        # Estimate group cardinality and check for dense single-integer direct-indexed aggregation
        est_groups = 1
        dense_agg_range: Optional[Tuple[int, int]] = None
        if group_keys:
            est_groups = self._estimate_group_cardinality(probe_tbl, group_keys)
            if (
                len(group_keys) == 1
                and not group_keys[0][1].nullable
                and group_keys[0][1].dtype.is_integer
                and isinstance(group_keys[0][1], ColRefIR)
                and not any(a.func == "COUNT_DISTINCT" for a in aggs)
            ):
                cm = group_keys[0][1].col_meta
                mns = [z[0] for z in cm.zone_maps if z[0] is not None]
                mxs = [z[1] for z in cm.zone_maps if z[1] is not None]
                if mns and mxs:
                    k_lo, k_hi = int(min(mns)), int(max(mxs))
                    span = k_hi - k_lo + 1
                    if 1 <= span <= 262_144:
                        dense_agg_range = (k_lo, k_hi)
        use_radix = (
            bool(group_keys)
            and (dense_agg_range is None)
            and (est_groups > 16_384)
            and not any(a.func == "COUNT_DISTINCT" for a in aggs)
        )

        return QueryPlan(
            raw_sql=sql,
            ctes=ctes,
            probe_table=probe_tbl,
            probe_alias=probe_alias,
            join=join_plan,
            probe_filter=probe_filter,
            post_join_filter=post_join_filter,
            group_keys=group_keys,
            aggregates=aggs,
            is_aggregate=is_aggregate,
            outputs=outputs,
            having=having_ir,
            distinct=distinct,
            order_by=order_items,
            limit=limit_val,
            offset=offset_val,
            params=param_types,
            udfs_used=list(used_udfs.values()),
            probe_cols_used=sorted(used_l.values(), key=lambda c: c.index),
            build_cols_used=sorted(used_r.values(), key=lambda c: c.index),
            zone_maps=zm,
            use_radix_agg=use_radix,
            dense_agg_range=dense_agg_range,
            est_groups=est_groups,
            param_bindings=param_bindings,
        )

    def _resolve_table(self, tbl_ast: exp.Expression) -> Tuple[TableHandle, str]:
        if isinstance(tbl_ast, exp.Table):
            tname = tbl_ast.name.lower()
            alias = tbl_ast.alias or tbl_ast.name
            if tname not in self.tables:
                raise KeyError(f"Unknown table {tbl_ast.name!r} (registered: {list(self.tables.keys())})")
            return self.tables[tname], alias
        raise ValueError(f"Unsupported FROM source: {tbl_ast.sql()}")

    def _contains_agg(self, node: exp.Expression) -> bool:
        return any(
            isinstance(n, (exp.Count, exp.Sum, exp.Avg, exp.Min, exp.Max))
            for n in node.walk()
        )

    def _estimate_group_cardinality(
        self,
        probe_tbl: TableHandle,
        group_keys: List[Tuple[str, ExprIR, Tuple[str, ...]]],
    ) -> int:
        if probe_tbl.num_rows == 0:
            return 1
        est = 1
        for _, g_ir, g_dict in group_keys:
            if g_dict:
                est *= max(1, len(g_dict))
            elif isinstance(g_ir, ColRefIR) and g_ir.col_meta.zone_maps and g_ir.col_meta.dtype.is_integer:
                mns = [z[0] for z in g_ir.col_meta.zone_maps if z[0] is not None]
                mxs = [z[1] for z in g_ir.col_meta.zone_maps if z[1] is not None]
                if mns and mxs:
                    span = int(max(mxs) - min(mns)) + 1
                    est *= max(1, min(span, probe_tbl.num_rows))
                else:
                    est *= min(65536, probe_tbl.num_rows)
            else:
                est *= min(65536, probe_tbl.num_rows)
            if est > probe_tbl.num_rows:
                est = probe_tbl.num_rows
                break
        return int(est)

    def _extract_dict_values(
        self,
        e: ExprIR,
        *,
        group_keys: Optional[List[Tuple[str, ExprIR, Tuple[str, ...]]]] = None,
    ) -> Tuple[str, ...]:
        if isinstance(e, ColRefIR) and e.col_meta.dtype is WarpType.DICT_STRING:
            return e.col_meta.dict_values
        if isinstance(e, GroupKeyRefIR) and group_keys is not None:
            return group_keys[e.key_index][2]
        return ()

    def _bind_expr(
        self,
        node: exp.Expression,
        alias_map: Dict[str, Tuple[str, TableHandle]],
        param_types: Dict[int, WarpType],
        *,
        aggs: Optional[List[AggSpec]],
        group_keys: Optional[List[Tuple[str, ExprIR, Tuple[str, ...]]]],
        left_join_nullable: bool = False,
    ) -> ExprIR:
        # Unwrap parentheses
        while isinstance(node, exp.Paren):
            node = node.this

        # Check if node matches a GROUP BY key expression
        if group_keys is not None:
            nsql = node.sql(dialect="duckdb").lower()
            for ki, (ksql, kir, _) in enumerate(group_keys):
                if nsql == ksql:
                    return GroupKeyRefIR(kir.dtype, kir.nullable, ki)

        # Aggregate functions
        if isinstance(node, (exp.Count, exp.Sum, exp.Avg, exp.Min, exp.Max)):
            if aggs is None:
                raise ValueError(f"Aggregate function {node.sql()} used outside aggregate context")
            return self._bind_agg(node, alias_map, param_types, aggs, left_join_nullable=left_join_nullable)

        # Column reference
        if isinstance(node, exp.Column):
            cname = node.name
            tqual = node.table.lower() if node.table else ""
            if tqual:
                if tqual not in alias_map:
                    raise KeyError(f"Unknown table qualifier {node.table!r} in {node.sql()}")
                side, tbl = alias_map[tqual]
                cm = tbl.col(cname)
            else:
                matches: List[Tuple[str, TableHandle, ColumnMeta]] = []
                seen_sides: Set[str] = set()
                for side, tbl in alias_map.values():
                    if side in seen_sides:
                        continue
                    seen_sides.add(side)
                    if tbl.has_col(cname):
                        matches.append((side, tbl, tbl.col(cname)))
                if not matches:
                    raise KeyError(f"Column {cname!r} not found in any table")
                if len(matches) > 1:
                    raise ValueError(f"Ambiguous column {cname!r}; qualify with table alias")
                side, _, cm = matches[0]
            nullable = cm.has_nulls or (left_join_nullable and side == "R")
            return ColRefIR(cm.dtype, nullable, side, cm.name, cm)

        # NULL literal
        if isinstance(node, exp.Null):
            return LitIR(WarpType.INT64, True, None, is_null=True)

        # Boolean literal
        if isinstance(node, exp.Boolean):
            return LitIR(WarpType.BOOL, False, bool(node.this))

        # Parameter ($1, $2, ... or :1, :2, ...)
        if isinstance(node, (exp.Parameter, exp.Placeholder)):
            if isinstance(node.this, exp.Identifier):
                p_raw = node.this.name
            elif hasattr(node.this, "this"):
                p_raw = str(node.this.this)
            else:
                p_raw = str(node.this)
            pidx = int(p_raw)
            ptype = param_types.get(pidx, WarpType.FLOAT64)
            param_types.setdefault(pidx, ptype)
            return ParamIR(ptype, False, pidx)

        # Literal (int, float, string)
        if isinstance(node, exp.Literal):
            if node.is_string:
                return LitIR(WarpType.DICT_STRING, False, str(node.this))
            if node.is_int:
                val = int(node.this)
                wt = WarpType.INT32 if -2147483648 <= val <= 2147483647 else WarpType.INT64
                return LitIR(wt, False, val)
            return LitIR(WarpType.FLOAT64, False, float(node.this))

        # Negation
        if isinstance(node, exp.Neg):
            arg = self._bind_expr(node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
            if isinstance(arg, LitIR) and not arg.is_null:
                v = -arg.value
                wt = WarpType.INT32 if isinstance(v, int) and -2147483648 <= v <= 2147483647 else (WarpType.INT64 if isinstance(v, int) else arg.dtype)
                return LitIR(wt, False, v)
            return UnaryIR(arg.dtype, arg.nullable, "NEG", arg)

        # NOT
        if isinstance(node, exp.Not):
            if isinstance(node.this, exp.Is) and isinstance(node.this.expression, exp.Null):
                arg = self._bind_expr(node.this.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                return UnaryIR(WarpType.BOOL, False, "IS_NOT_NULL", arg)
            if isinstance(node.this, exp.In):
                in_ir = self._bind_expr(node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                assert isinstance(in_ir, InListIR)
                return InListIR(WarpType.BOOL, in_ir.nullable, in_ir.arg, in_ir.values, negated=not in_ir.negated)
            if isinstance(node.this, (exp.Like, exp.ILike)):
                lk = self._bind_expr(node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                assert isinstance(lk, LikeIR)
                return LikeIR(WarpType.BOOL, lk.nullable, lk.arg, lk.pattern, negated=not lk.negated, case_insensitive=lk.case_insensitive, matched_codes=lk.matched_codes)
            arg = self._bind_expr(node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
            return UnaryIR(WarpType.BOOL, arg.nullable, "NOT", arg)

        # IS NULL / IS NOT NULL
        if isinstance(node, exp.Is):
            if isinstance(node.expression, exp.Null):
                arg = self._bind_expr(node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                return UnaryIR(WarpType.BOOL, False, "IS_NULL", arg)
            raise ValueError(f"Unsupported IS expression: {node.sql()}")

        # CAST
        if isinstance(node, (exp.Cast, exp.TryCast)):
            target = sql_type_to_warp(node.to.sql(dialect="duckdb"))
            if isinstance(node.this, exp.Literal) and node.this.is_string and target is WarpType.DATE32:
                return LitIR(WarpType.DATE32, False, parse_date_literal(node.this.this))
            arg = self._bind_expr(node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
            return CastIR(target, arg.nullable, arg, target)

        # BETWEEN
        if isinstance(node, exp.Between):
            x = self._bind_expr(node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
            lo = self._bind_expr(node.args["low"], alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
            hi = self._bind_expr(node.args["high"], alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
            lo = self._coerce_literal_for(lo, x, param_types)
            hi = self._coerce_literal_for(hi, x, param_types)
            c1 = BinaryIR(WarpType.BOOL, x.nullable or lo.nullable, ">=", x, lo)
            c2 = BinaryIR(WarpType.BOOL, x.nullable or hi.nullable, "<=", x, hi)
            return BinaryIR(WarpType.BOOL, c1.nullable or c2.nullable, "AND", c1, c2)

        # IN (...)
        if isinstance(node, exp.In):
            arg = self._bind_expr(node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
            vals: List[LitIR] = []
            for v in node.expressions:
                vir = self._bind_expr(v, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                vir = self._coerce_literal_for(vir, arg, param_types)
                if not isinstance(vir, LitIR):
                    raise ValueError(f"IN list only supports literal values in v0.1: {v.sql()}")
                vals.append(vir)
            return InListIR(WarpType.BOOL, arg.nullable, arg, vals, negated=False)

        # LIKE / ILIKE on dictionary-encoded string columns
        if isinstance(node, (exp.Like, exp.ILike)):
            arg = self._bind_expr(node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
            pat_node = node.expression
            if not isinstance(pat_node, exp.Literal) or not pat_node.is_string:
                raise ValueError("LIKE pattern must be a string literal")
            pat = str(pat_node.this)
            ci = isinstance(node, exp.ILike)
            neg = bool(node.args.get("negate"))
            dict_vals = self._extract_dict_values(arg, group_keys=group_keys)
            rx = _like_to_regex(pat, ci)
            matched = tuple(i for i, s in enumerate(dict_vals) if rx.match(s))
            return LikeIR(WarpType.BOOL, arg.nullable, arg, pat, negated=neg, case_insensitive=ci, matched_codes=matched)

        # Binary logical & comparison & arithmetic ops
        bin_map = {
            exp.And: "AND",
            exp.Or: "OR",
            exp.EQ: "=",
            exp.NEQ: "!=",
            exp.LT: "<",
            exp.LTE: "<=",
            exp.GT: ">",
            exp.GTE: ">=",
            exp.Add: "+",
            exp.Sub: "-",
            exp.Mul: "*",
            exp.Div: "/",
            exp.Mod: "%",
            exp.Pow: "POW",
        }
        for cls, op_sym in bin_map.items():
            if isinstance(node, cls):
                left = self._bind_expr(node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                right = self._bind_expr(node.expression, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                left = self._coerce_literal_for(left, right, param_types)
                right = self._coerce_literal_for(right, left, param_types)
                if op_sym in ("AND", "OR", "=", "!=", "<", "<=", ">", ">="):
                    return BinaryIR(WarpType.BOOL, left.nullable or right.nullable, op_sym, left, right)
                if op_sym in ("/", "POW"):
                    return BinaryIR(WarpType.FLOAT64, left.nullable or right.nullable, op_sym, left, right)
                dt = promote_numeric(left.dtype, right.dtype)
                return BinaryIR(dt, left.nullable or right.nullable, op_sym, left, right)

        # COALESCE
        if isinstance(node, exp.Coalesce):
            args = [
                self._bind_expr(a, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                for a in [node.this] + list(node.expressions)
                if a is not None
            ]
            dt = args[0].dtype
            for a in args[1:]:
                if not isinstance(a, LitIR) or not a.is_null:
                    dt = promote_numeric(dt, a.dtype) if not (dt.is_string or a.dtype.is_string) else WarpType.DICT_STRING
            nullable = all(a.nullable for a in args)
            return CoalesceIR(dt, nullable, args)

        # CASE WHEN ... THEN ... ELSE ... END
        if isinstance(node, exp.Case):
            base = (
                self._bind_expr(node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                if node.this is not None
                else None
            )
            whens: List[Tuple[ExprIR, ExprIR]] = []
            res_types: List[WarpType] = []
            any_null = False
            for if_node in node.args.get("ifs") or []:
                cond = self._bind_expr(if_node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                if base is not None:
                    cond = self._coerce_literal_for(cond, base, param_types)
                    cond = BinaryIR(WarpType.BOOL, base.nullable or cond.nullable, "=", base, cond)
                then_ir = self._bind_expr(if_node.args["true"], alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                whens.append((cond, then_ir))
                if not (isinstance(then_ir, LitIR) and then_ir.is_null):
                    res_types.append(then_ir.dtype)
                if then_ir.nullable:
                    any_null = True
            default_ast = node.args.get("default")
            if default_ast is not None:
                else_ir = self._bind_expr(default_ast, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                if not (isinstance(else_ir, LitIR) and else_ir.is_null):
                    res_types.append(else_ir.dtype)
                if else_ir.nullable:
                    any_null = True
            else:
                else_ir = LitIR(res_types[0] if res_types else WarpType.INT64, True, None, is_null=True)
                any_null = True
            dt = res_types[0] if res_types else WarpType.INT64
            for t2 in res_types[1:]:
                if not (dt.is_string or t2.is_string):
                    dt = promote_numeric(dt, t2)
            # Re-type NULL literals inside CASE branches
            if isinstance(else_ir, LitIR) and else_ir.is_null:
                else_ir = LitIR(dt, True, None, is_null=True)
            fixed_whens: List[Tuple[ExprIR, ExprIR]] = []
            for w, t in whens:
                if isinstance(t, LitIR) and t.is_null:
                    t = LitIR(dt, True, None, is_null=True)
                fixed_whens.append((w, t))
            return CaseIR(dt, any_null, fixed_whens, else_ir)

        # Built-in math functions
        math_unary = {
            exp.Abs: ("ABS", None),
            exp.Sqrt: ("SQRT", WarpType.FLOAT64),
            exp.Exp: ("EXP", WarpType.FLOAT64),
            exp.Ln: ("LOG", WarpType.FLOAT64),
            exp.Log: ("LOG", WarpType.FLOAT64),
            exp.Round: ("ROUND", WarpType.FLOAT64),
            exp.Floor: ("FLOOR", WarpType.FLOAT64),
            exp.Ceil: ("CEIL", WarpType.FLOAT64),
        }
        for cls, (op_name, forced_t) in math_unary.items():
            if isinstance(node, cls):
                arg = self._bind_expr(node.this, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                dt = forced_t if forced_t is not None else arg.dtype
                return UnaryIR(dt, arg.nullable, op_name, arg)

        # Anonymous function (custom inline C++23 UDF or extra math alias like POW/LOG)
        if isinstance(node, exp.Anonymous):
            fname = node.name.lower()
            if fname in self.udfs:
                udf = self.udfs[fname]
                bound_args = [
                    self._bind_expr(a, alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                    for a in node.expressions
                ]
                if len(bound_args) != len(udf.arg_types):
                    raise ValueError(f"UDF {udf.name!r} expects {len(udf.arg_types)} args, got {len(bound_args)}")
                nullable = any(a.nullable for a in bound_args)
                return UdfCallIR(udf.ret_type, nullable, udf, bound_args)
            if fname in ("ln", "log"):
                arg = self._bind_expr(node.expressions[0], alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                return UnaryIR(WarpType.FLOAT64, arg.nullable, "LOG", arg)
            if fname == "pow" or fname == "power":
                l = self._bind_expr(node.expressions[0], alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                r = self._bind_expr(node.expressions[1], alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                return BinaryIR(WarpType.FLOAT64, l.nullable or r.nullable, "POW", l, r)
            if fname == "erf":
                arg = self._bind_expr(node.expressions[0], alias_map, param_types, aggs=aggs, group_keys=group_keys, left_join_nullable=left_join_nullable)
                return UnaryIR(WarpType.FLOAT64, arg.nullable, "ERF", arg)
            raise ValueError(f"Unknown function or unregistered C++ UDF: {node.name!r}")

        raise ValueError(f"Unsupported SQL expression ({type(node).__name__}): {node.sql()}")

    def _bind_agg(
        self,
        node: exp.Expression,
        alias_map: Dict[str, Tuple[str, TableHandle]],
        param_types: Dict[int, WarpType],
        aggs: List[AggSpec],
        *,
        left_join_nullable: bool,
    ) -> AggRefIR:
        if isinstance(node, exp.Count):
            if isinstance(node.this, exp.Star) or node.this is None:
                spec = AggSpec("COUNT_STAR", None, WarpType.INT64, False)
            elif isinstance(node.this, exp.Distinct):
                inner = node.this.expressions[0]
                arg = self._bind_expr(inner, alias_map, param_types, aggs=None, group_keys=None, left_join_nullable=left_join_nullable)
                spec = AggSpec("COUNT_DISTINCT", arg, WarpType.INT64, False)
            else:
                arg = self._bind_expr(node.this, alias_map, param_types, aggs=None, group_keys=None, left_join_nullable=left_join_nullable)
                spec = AggSpec("COUNT", arg, WarpType.INT64, False)
        elif isinstance(node, exp.Sum):
            arg = self._bind_expr(node.this, alias_map, param_types, aggs=None, group_keys=None, left_join_nullable=left_join_nullable)
            dt = WarpType.FLOAT64 if arg.dtype.is_float else WarpType.INT64
            spec = AggSpec("SUM", arg, dt, True)
        elif isinstance(node, exp.Avg):
            arg = self._bind_expr(node.this, alias_map, param_types, aggs=None, group_keys=None, left_join_nullable=left_join_nullable)
            spec = AggSpec("AVG", arg, WarpType.FLOAT64, True)
        elif isinstance(node, exp.Min):
            arg = self._bind_expr(node.this, alias_map, param_types, aggs=None, group_keys=None, left_join_nullable=left_join_nullable)
            spec = AggSpec("MIN", arg, arg.dtype, True)
        elif isinstance(node, exp.Max):
            arg = self._bind_expr(node.this, alias_map, param_types, aggs=None, group_keys=None, left_join_nullable=left_join_nullable)
            spec = AggSpec("MAX", arg, arg.dtype, True)
        else:
            raise ValueError(f"Unsupported aggregate: {node.sql()}")

        idx = len(aggs)
        aggs.append(spec)
        return AggRefIR(spec.dtype, spec.nullable, idx)

    def _coerce_literal_for(self, cand: ExprIR, peer: ExprIR, param_types: Dict[int, WarpType]) -> ExprIR:
        # Resolve string literal against dict_string column or date literal against date32 column
        if isinstance(cand, LitIR) and not cand.is_null:
            if peer.dtype is WarpType.DATE32 and isinstance(cand.value, str):
                return LitIR(WarpType.DATE32, False, parse_date_literal(cand.value))
            if peer.dtype is WarpType.DICT_STRING and isinstance(cand.value, str):
                dict_vals = self._extract_dict_values(peer)
                try:
                    code = dict_vals.index(cand.value)
                except ValueError:
                    code = -1  # never matches any valid non-negative dict code
                return LitIR(WarpType.DICT_STRING, False, code)
        if isinstance(cand, ParamIR):
            if peer.dtype is WarpType.DATE32:
                param_types[cand.index] = WarpType.DATE32
                return ParamIR(WarpType.DATE32, False, cand.index)
            if peer.dtype is WarpType.INT64:
                param_types[cand.index] = WarpType.INT64
                return ParamIR(WarpType.INT64, False, cand.index)
            if peer.dtype is WarpType.INT32:
                param_types[cand.index] = WarpType.INT32
                return ParamIR(WarpType.INT32, False, cand.index)
            if peer.dtype is WarpType.FLOAT64 or peer.dtype is WarpType.FLOAT32:
                param_types[cand.index] = WarpType.FLOAT64
                return ParamIR(WarpType.FLOAT64, False, cand.index)
            if peer.dtype is WarpType.DICT_STRING:
                param_types[cand.index] = WarpType.DICT_STRING
                return ParamIR(WarpType.DICT_STRING, False, cand.index)
        return cand
