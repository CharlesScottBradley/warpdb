#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "warpdb/codegen.hpp"
#include "warpdb/german_string.hpp"

namespace warpdb::codegen_detail {

inline std::string cpp_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20 || c == 0x7F) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\%03o", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

inline std::string cpp_double_lit(double d) {
    if (!std::isfinite(d)) return "0.0";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.17g", d);
    std::string s(buf);
    if (!s.contains('.') && !s.contains('e') && !s.contains('E')) {
        s += ".0";
    }
    return "double(" + s + ")";
}

inline std::string cpp_lit(const ExprIR& e) {
    if (e.is_null) {
        if (e.dtype == WarpType::GERMAN_STRING) return "GSView{}";
        return std::string(cpp_type_name(e.dtype)) + "(0)";
    }
    switch (e.dtype) {
        case WarpType::BOOL: return e.bval ? "uint8_t(1)" : "uint8_t(0)";
        case WarpType::INT32:
        case WarpType::DATE32:
        case WarpType::DICT_STRING:
            return "int32_t(" + std::to_string(e.ival) + ")";
        case WarpType::INT64:
        case WarpType::TIMESTAMP:
        case WarpType::TIMESTAMPTZ:
        case WarpType::TIME:
        case WarpType::DECIMAL64:
            return "int64_t(" + std::to_string(e.ival) + "LL)";
        case WarpType::DECIMAL128: {
            __int128 v = e.i128val;
            if (v >= INT64_MIN && v <= INT64_MAX) {
                return "static_cast<__int128>(" + std::to_string(static_cast<int64_t>(v)) + "LL)";
            }
            int64_t hi = static_cast<int64_t>(v >> 64);
            uint64_t lo = static_cast<uint64_t>(v);
            return "((static_cast<__int128>(" + std::to_string(hi) + "LL) << 64) | static_cast<__int128>(" + std::to_string(lo) + "ULL))";
        }
        case WarpType::FLOAT32:
            return "static_cast<float>(" + cpp_double_lit(e.dval) + ")";
        case WarpType::FLOAT64:
            return cpp_double_lit(e.dval);
        case WarpType::GERMAN_STRING:
            return "gs_lit(\"" + cpp_escape(e.sval) + "\", " + std::to_string(e.sval.size()) + "U)";
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP:
            return "WarpNested{}";
    }
    return "0";
}

inline std::string init_min_val(WarpType dt) {
    switch (dt) {
        case WarpType::INT32:
        case WarpType::DATE32:
        case WarpType::DICT_STRING: return "INT32_MAX";
        case WarpType::INT64:
        case WarpType::TIMESTAMP:
        case WarpType::TIMESTAMPTZ:
        case WarpType::TIME:
        case WarpType::DECIMAL64: return "INT64_MAX";
        case WarpType::DECIMAL128: return "((static_cast<__int128>(0x7FFFFFFFFFFFFFFFLL) << 64) | static_cast<__int128>(0xFFFFFFFFFFFFFFFFULL))";
        case WarpType::FLOAT32: return "std::numeric_limits<float>::infinity()";
        case WarpType::FLOAT64: return "std::numeric_limits<double>::infinity()";
        case WarpType::BOOL: return "uint8_t(1)";
        case WarpType::GERMAN_STRING: return "GSView{}";
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP: return "WarpNested{}";
    }
    return "0";
}

inline std::string init_max_val(WarpType dt) {
    switch (dt) {
        case WarpType::INT32:
        case WarpType::DATE32:
        case WarpType::DICT_STRING: return "INT32_MIN";
        case WarpType::INT64:
        case WarpType::TIMESTAMP:
        case WarpType::TIMESTAMPTZ:
        case WarpType::TIME:
        case WarpType::DECIMAL64: return "INT64_MIN";
        case WarpType::DECIMAL128: return "(-((static_cast<__int128>(0x7FFFFFFFFFFFFFFFLL) << 64) | static_cast<__int128>(0xFFFFFFFFFFFFFFFFULL)) - 1)";
        case WarpType::FLOAT32: return "-std::numeric_limits<float>::infinity()";
        case WarpType::FLOAT64: return "-std::numeric_limits<double>::infinity()";
        case WarpType::BOOL: return "uint8_t(0)";
        case WarpType::GERMAN_STRING: return "GSView{}";
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP: return "WarpNested{}";
    }
    return "0";
}

inline bool col_meta_uses_gs_recursive(const ColumnMeta& cm) {
    if (cm.dtype == WarpType::GERMAN_STRING) return true;
    for (const auto& ch : cm.children) if (col_meta_uses_gs_recursive(ch)) return true;
    return false;
}

inline bool expr_uses_nested(const ExprIRPtr& e) {
    if (!e) return false;
    if (is_nested(e->dtype) || e->kind == ExprIR::Kind::NestedFunc ||
        e->kind == ExprIR::Kind::UnnestElemRef || e->kind == ExprIR::Kind::LambdaParamRef) return true;
    if (expr_uses_nested(e->left) || expr_uses_nested(e->right)) return true;
    for (const auto& a : e->args) if (expr_uses_nested(a)) return true;
    for (const auto& w : e->whens) if (expr_uses_nested(w.first) || expr_uses_nested(w.second)) return true;
    return false;
}

inline bool plan_uses_nested_types(const QueryPlan& p) {
    if (p.has_unnest || expr_uses_nested(p.unnest_expr)) return true;
    for (const auto& sc : p.cols_used_per_slot) {
        for (const auto& cm : sc) if (is_nested(cm.dtype)) return true;
    }
    if (expr_uses_nested(p.probe_filter) || expr_uses_nested(p.post_join_filter) || expr_uses_nested(p.having)) return true;
    for (const auto& j : p.joins) {
        for (WarpType kt : j.key_types) if (is_nested(kt)) return true;
        for (const auto& k : j.probe_keys) if (expr_uses_nested(k)) return true;
        for (const auto& k : j.build_keys) if (expr_uses_nested(k)) return true;
        if (expr_uses_nested(j.build_filter) || expr_uses_nested(j.post_filter)) return true;
    }
    for (const auto& gk : p.group_keys) if (expr_uses_nested(std::get<1>(gk))) return true;
    for (const auto& ag : p.aggregates) {
        if (ag.func == "ARRAY_AGG" || is_nested(ag.dtype) || expr_uses_nested(ag.arg) ||
            expr_uses_nested(ag.arg2) || expr_uses_nested(ag.filter)) return true;
    }
    for (const auto& ws : p.windows) {
        if (expr_uses_nested(ws.arg) || expr_uses_nested(ws.default_expr)) return true;
        for (const auto& pe : ws.partition_by) if (expr_uses_nested(pe)) return true;
        for (const auto& oe : ws.order_by) if (expr_uses_nested(oe.expr)) return true;
    }
    for (const auto& oc : p.outputs) if (expr_uses_nested(oc.expr)) return true;
    return false;
}

inline bool expr_uses_german_or_strfunc(const ExprIRPtr& e) {
    if (!e) return false;
    if (e->dtype == WarpType::GERMAN_STRING || e->kind == ExprIR::Kind::StringFunc) return true;
    if (e->kind == ExprIR::Kind::Cast && e->left && is_string(e->left->dtype)) return true;
    if (e->kind == ExprIR::Kind::Binary && e->left && e->right &&
        e->left->dtype == WarpType::DICT_STRING && e->right->dtype == WarpType::DICT_STRING &&
        !e->left->dict_values.empty() && !e->right->dict_values.empty() &&
        e->left->dict_values != e->right->dict_values) return true;
    if (e->kind == ExprIR::Kind::Like && e->left && e->left->dtype == WarpType::GERMAN_STRING) return true;
    if (expr_uses_german_or_strfunc(e->left) || expr_uses_german_or_strfunc(e->right)) return true;
    for (const auto& a : e->args) if (expr_uses_german_or_strfunc(a)) return true;
    for (const auto& w : e->whens) if (expr_uses_german_or_strfunc(w.first) || expr_uses_german_or_strfunc(w.second)) return true;
    return false;
}

inline bool plan_uses_german_strings(const QueryPlan& p) {
    if (plan_uses_nested_types(p)) return true;
    for (const auto& sc : p.cols_used_per_slot) {
        for (const auto& cm : sc) if (col_meta_uses_gs_recursive(cm)) return true;
    }
    if (expr_uses_german_or_strfunc(p.probe_filter) || expr_uses_german_or_strfunc(p.post_join_filter) || expr_uses_german_or_strfunc(p.having)) return true;
    for (const auto& j : p.joins) {
        for (WarpType kt : j.key_types) if (kt == WarpType::GERMAN_STRING) return true;
        for (const auto& k : j.probe_keys) if (expr_uses_german_or_strfunc(k)) return true;
        for (const auto& k : j.build_keys) if (expr_uses_german_or_strfunc(k)) return true;
        if (expr_uses_german_or_strfunc(j.build_filter) || expr_uses_german_or_strfunc(j.post_filter)) return true;
    }
    for (const auto& gk : p.group_keys) if (expr_uses_german_or_strfunc(std::get<1>(gk))) return true;
    for (const auto& ag : p.aggregates) {
        if (ag.func == "STRING_AGG" || expr_uses_german_or_strfunc(ag.arg) ||
            expr_uses_german_or_strfunc(ag.arg2) || expr_uses_german_or_strfunc(ag.filter)) return true;
        if (ag.func == "CPP_UDAF") {
            if (ag.dtype == WarpType::GERMAN_STRING) return true;
            for (const auto& ua : ag.udaf_args) if (expr_uses_german_or_strfunc(ua)) return true;
        }
    }
    for (const auto& ws : p.windows) {
        if (expr_uses_german_or_strfunc(ws.arg) || expr_uses_german_or_strfunc(ws.default_expr)) return true;
        for (const auto& pe : ws.partition_by) if (expr_uses_german_or_strfunc(pe)) return true;
        for (const auto& oe : ws.order_by) if (expr_uses_german_or_strfunc(oe.expr)) return true;
    }
    for (const auto& u : p.udfs_used) {
        if (!u) continue;
        if (u->ret_type == WarpType::GERMAN_STRING) return true;
        for (const auto& a : u->args) if (a.second == WarpType::GERMAN_STRING) return true;
    }
    for (const auto& oc : p.outputs) if (expr_uses_german_or_strfunc(oc.expr)) return true;
    return false;
}

inline bool expr_uses_date_func(const ExprIRPtr& e) {
    if (!e) return false;
    if (e->kind == ExprIR::Kind::DateFunc || is_temporal(e->dtype) ||
        (e->kind == ExprIR::Kind::StringFunc && (e->op == "STRFTIME" || e->op == "STRPTIME"))) return true;
    if (expr_uses_date_func(e->left) || expr_uses_date_func(e->right)) return true;
    for (const auto& a : e->args) if (expr_uses_date_func(a)) return true;
    for (const auto& w : e->whens) if (expr_uses_date_func(w.first) || expr_uses_date_func(w.second)) return true;
    return false;
}

inline bool plan_uses_date_funcs(const QueryPlan& p) {
    if (expr_uses_date_func(p.probe_filter) || expr_uses_date_func(p.post_join_filter) || expr_uses_date_func(p.having)) return true;
    for (const auto& j : p.joins) {
        if (expr_uses_date_func(j.build_filter) || expr_uses_date_func(j.post_filter)) return true;
    }
    for (const auto& gk : p.group_keys) if (expr_uses_date_func(std::get<1>(gk))) return true;
    for (const auto& ag : p.aggregates) {
        if (expr_uses_date_func(ag.arg) || expr_uses_date_func(ag.arg2) || expr_uses_date_func(ag.filter)) return true;
    }
    for (const auto& oc : p.outputs) if (expr_uses_date_func(oc.expr)) return true;
    return false;
}

inline bool plan_uses_str_lz4(const QueryPlan& p) {
    for (const auto& sc : p.cols_used_per_slot) {
        for (const auto& cm : sc) if (cm.phys_encoding == PhysEncoding::STR_LZ4) return true;
    }
    return false;
}

inline bool expr_uses_op_prefix(const ExprIRPtr& e, std::string_view pfx) {
    if (!e) return false;
    if (e->kind == ExprIR::Kind::StringFunc && e->op.rfind(pfx, 0) == 0) return true;
    if (expr_uses_op_prefix(e->left, pfx) || expr_uses_op_prefix(e->right, pfx)) return true;
    for (const auto& a : e->args) if (expr_uses_op_prefix(a, pfx)) return true;
    for (const auto& w : e->whens) if (expr_uses_op_prefix(w.first, pfx) || expr_uses_op_prefix(w.second, pfx)) return true;
    return false;
}

inline bool plan_uses_op_prefix(const QueryPlan& p, std::string_view pfx) {
    if (expr_uses_op_prefix(p.probe_filter, pfx) || expr_uses_op_prefix(p.post_join_filter, pfx) || expr_uses_op_prefix(p.having, pfx)) return true;
    for (const auto& j : p.joins) {
        if (expr_uses_op_prefix(j.build_filter, pfx) || expr_uses_op_prefix(j.post_filter, pfx)) return true;
        for (const auto& k : j.probe_keys) if (expr_uses_op_prefix(k, pfx)) return true;
        for (const auto& k : j.build_keys) if (expr_uses_op_prefix(k, pfx)) return true;
    }
    for (const auto& gk : p.group_keys) if (expr_uses_op_prefix(std::get<1>(gk), pfx)) return true;
    for (const auto& ag : p.aggregates) {
        if (expr_uses_op_prefix(ag.arg, pfx) || expr_uses_op_prefix(ag.arg2, pfx) || expr_uses_op_prefix(ag.filter, pfx)) return true;
    }
    for (const auto& ws : p.windows) {
        if (expr_uses_op_prefix(ws.arg, pfx) || expr_uses_op_prefix(ws.default_expr, pfx)) return true;
        for (const auto& pe : ws.partition_by) if (expr_uses_op_prefix(pe, pfx)) return true;
        for (const auto& oe : ws.order_by) if (expr_uses_op_prefix(oe.expr, pfx)) return true;
    }
    for (const auto& oc : p.outputs) if (expr_uses_op_prefix(oc.expr, pfx)) return true;
    return false;
}

inline bool plan_uses_json_funcs(const QueryPlan& p) { return plan_uses_op_prefix(p, "JSON_"); }
inline bool plan_uses_regex_funcs(const QueryPlan& p) { return plan_uses_op_prefix(p, "REGEXP_"); }

inline bool re_plugin_pattern_compatible(std::string_view pat) {
    if (pat.empty() || pat.size() > 512) return false;
    if (pat.front() == '`' || pat.back() == '`') return false;
    for (size_t i = 0; i < pat.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(pat[i]);
        if (c == 0 || c == '\r' || c == '\n') return false;
        if (c == '\\' && i + 1 < pat.size()) {
            char nxt = pat[i + 1];
            // FTLC re plugin does not support backreferences (\1..\9) or word boundaries (\b, \B).
            if ((nxt >= '1' && nxt <= '9') || nxt == 'b' || nxt == 'B') return false;
            ++i;
            continue;
        }
        if (c == '(' && i + 1 < pat.size() && pat[i + 1] == '?') {
            // Allow only leading (?i) or non-capturing (?:
            if (i == 0 && pat.size() >= 4 && pat.substr(0, 4) == "(?i)") { i += 3; continue; }
            if (i + 2 < pat.size() && pat[i + 2] == ':') { i += 2; continue; }
            return false;
        }
    }
    return true;
}

inline std::string re_plugin_literal_expr(std::string_view pat) {
    size_t max_bt = 1;
    size_t cur_bt = 0;
    size_t max_dol = 0;
    size_t cur_dol = 0;
    for (size_t i = 0; i < pat.size(); ++i) {
        if (pat[i] == '`') {
            ++cur_bt;
            if (cur_bt > max_bt) max_bt = cur_bt;
            cur_dol = 0;
        } else if (pat[i] == '$') {
            ++cur_dol;
            cur_bt = 0;
        } else {
            if (pat[i] == '{' && cur_dol > max_dol) max_dol = cur_dol;
            cur_bt = 0;
            cur_dol = 0;
        }
    }
    // Use fence >= 2 so FTLC raw lexer never unescapes \$ or \{ inside regex patterns,
    // and strictly larger than any backtick run or $...{ run.
    size_t fence_len = std::max<size_t>(2, std::max(max_bt + 1, max_dol + 1));
    std::string fence(fence_len, '`');
    return "re" + fence + std::string(pat) + fence;
}

inline bool expr_can_use_re_plugin(const ExprIRPtr& e, bool use_re_plugin) {
    if (!use_re_plugin || !e || e->kind != ExprIR::Kind::StringFunc) return false;
    if (e->args.size() < 2) return false;
    const auto& pat = e->args[1];
    if (!pat || pat->kind != ExprIR::Kind::Lit || pat->is_null || pat->dtype != WarpType::GERMAN_STRING) return false;
    if (!re_plugin_pattern_compatible(pat->sval)) return false;
    if (e->op == "REGEXP_MATCHES" || e->op == "REGEXP_COUNT") return true;
    if (e->op == "REGEXP_EXTRACT") {
        if (e->args.size() == 2) return true;
        const auto& g = e->args[2];
        if (!g || g->kind != ExprIR::Kind::Lit || g->is_null) return false;
        return g->ival >= 0 && g->ival <= 16;
    }
    if (e->op == "REGEXP_REPLACE") {
        if (e->args.size() < 3) return false;
        // Literal replacement without $ / \ capture group backrefs uses re`...`.find_all() directly.
        const auto& rep = e->args[2];
        if (!rep || rep->kind != ExprIR::Kind::Lit || rep->is_null || rep->dtype != WarpType::GERMAN_STRING) return false;
        if (rep->sval.contains('$') || rep->sval.contains('\\')) return false;
        return true;
    }
    return false;
}

inline bool expr_needs_std_regex(const ExprIRPtr& e, bool use_re_plugin) {
    if (!e) return false;
    if (e->kind == ExprIR::Kind::StringFunc && e->op.starts_with("REGEXP_")) {
        if (!expr_can_use_re_plugin(e, use_re_plugin)) return true;
    }
    if (expr_needs_std_regex(e->left, use_re_plugin) || expr_needs_std_regex(e->right, use_re_plugin)) return true;
    for (const auto& a : e->args) if (expr_needs_std_regex(a, use_re_plugin)) return true;
    for (const auto& w : e->whens) {
        if (expr_needs_std_regex(w.first, use_re_plugin) || expr_needs_std_regex(w.second, use_re_plugin)) return true;
    }
    return false;
}

inline bool plan_needs_std_regex(const QueryPlan& p, bool use_re_plugin) {
    if (expr_needs_std_regex(p.probe_filter, use_re_plugin) || expr_needs_std_regex(p.post_join_filter, use_re_plugin) || expr_needs_std_regex(p.having, use_re_plugin)) return true;
    for (const auto& js : p.joins) {
        if (expr_needs_std_regex(js.build_filter, use_re_plugin) || expr_needs_std_regex(js.post_filter, use_re_plugin)) return true;
        for (const auto& pk : js.probe_keys) if (expr_needs_std_regex(pk, use_re_plugin)) return true;
        for (const auto& bk : js.build_keys) if (expr_needs_std_regex(bk, use_re_plugin)) return true;
    }
    for (const auto& gk : p.group_keys) if (expr_needs_std_regex(std::get<1>(gk), use_re_plugin)) return true;
    for (const auto& ag : p.aggregates) {
        if (expr_needs_std_regex(ag.arg, use_re_plugin) || expr_needs_std_regex(ag.arg2, use_re_plugin) || expr_needs_std_regex(ag.filter, use_re_plugin)) return true;
    }
    for (const auto& ws : p.windows) {
        if (expr_needs_std_regex(ws.arg, use_re_plugin) || expr_needs_std_regex(ws.default_expr, use_re_plugin)) return true;
        for (const auto& pe : ws.partition_by) if (expr_needs_std_regex(pe, use_re_plugin)) return true;
        for (const auto& oe : ws.order_by) if (expr_needs_std_regex(oe.expr, use_re_plugin)) return true;
    }
    for (const auto& oc : p.outputs) if (expr_needs_std_regex(oc.expr, use_re_plugin)) return true;
    return false;
}

inline std::string cpp_pow10_i128_lit(int32_t s) {
    if (s <= 0) return "static_cast<__int128>(1)";
    if (s <= 18) return "static_cast<__int128>(" + std::to_string(pow10_i64(s)) + "LL)";
    __int128 v = pow10_i128(s);
    int64_t hi = static_cast<int64_t>(v >> 64);
    uint64_t lo = static_cast<uint64_t>(v);
    return "((static_cast<__int128>(" + std::to_string(hi) + "LL) << 64) | static_cast<__int128>(" + std::to_string(lo) + "ULL))";
}

class Codegen {
public:
    Codegen(const QueryPlan& plan, bool bake_paths, bool bake_static_rgs = true, CodegenOptions cg_opts = {})
        : p_(plan),
          opts_(cg_opts),
          bake_paths_(bake_paths),
          bake_static_rgs_(bake_static_rgs),
          uses_gs_(plan_uses_german_strings(plan)),
          uses_date_(plan_uses_date_funcs(plan)),
          uses_str_lz4_(plan_uses_str_lz4(plan)),
          uses_json_(plan_uses_json_funcs(plan)),
          uses_regex_(plan_needs_std_regex(plan, cg_opts.use_re_plugin)),
          uses_spill_(plan.memory_limit_bytes > 0),
          uses_nested_(plan_uses_nested_types(plan)) {
        for (size_t i = 0; i < p_.outputs.size(); ++i) {
            if (!p_.outputs[i].hidden_order_col) visible_out_indices_.push_back(i);
        }
        init_streaming_lz4_cols();
        init_scaled_i128_aggs();
        init_agg_cse();
    }
    std::string generate();
    std::string generate_preamble_only(bool u_gs, bool u_date, bool u_lz4, bool u_json = false, bool u_regex = false, bool u_spill = false, bool u_nested = false);
    static void collect_stage_scalar_ids(const ExprIRPtr& e, std::set<int32_t>& ids) {
        if (!e) return;
        if (e->kind == ExprIR::Kind::StageScalarRef) { ids.insert(e->ref_index); return; }
        collect_stage_scalar_ids(e->left, ids);
        collect_stage_scalar_ids(e->right, ids);
        for (const auto& a : e->args) collect_stage_scalar_ids(a, ids);
        for (const auto& w : e->whens) { collect_stage_scalar_ids(w.first, ids); collect_stage_scalar_ids(w.second, ids); }
    }
    static std::string phys_cpp_type(const ColumnMeta& cm) {
        if (cm.phys_encoding == PhysEncoding::DICT_U8 || cm.phys_encoding == PhysEncoding::FOR_U8 || cm.phys_encoding == PhysEncoding::SCALED_U8) return "uint8_t";
        if (cm.phys_encoding == PhysEncoding::DICT_U16 || cm.phys_encoding == PhysEncoding::FOR_U16) return "uint16_t";
        if (cm.phys_encoding == PhysEncoding::FOR_U32) return "uint32_t";
        if (cm.phys_encoding == PhysEncoding::SCALED_I16) return "int16_t";
        if (cm.phys_encoding == PhysEncoding::SCALED_I32) return "int32_t";
        return cpp_type_name(cm.dtype);
    }
    std::string generate_stage_namespace(const StageSpec& st, const MultiStagePlan& msp, bool is_final, bool global_gs);
    const ColumnMeta* col_meta_for(int32_t slot, int32_t col_index) const {
        if (slot >= 0 && static_cast<size_t>(slot) < p_.cols_used_per_slot.size()) {
            for (const auto& cm : p_.cols_used_per_slot[static_cast<size_t>(slot)]) {
                if (cm.index == col_index) return &cm;
            }
        }
        const auto& tbl = (slot == 0) ? p_.probe_table : p_.joins[static_cast<size_t>(slot - 1)].build_table;
        if (!tbl || col_index < 0 || static_cast<size_t>(col_index) >= tbl->columns.size()) return nullptr;
        return &tbl->columns[static_cast<size_t>(col_index)];
    }
    static bool expr_refs_col(const ExprIRPtr& e, int32_t slot, int32_t col_index) {
        if (!e) return false;
        if (e->kind == ExprIR::Kind::ColRef && e->table_slot == slot && e->col_index == col_index) return true;
        if (expr_refs_col(e->left, slot, col_index) || expr_refs_col(e->right, slot, col_index)) return true;
        for (const auto& a : e->args) if (expr_refs_col(a, slot, col_index)) return true;
        for (const auto& w : e->whens) if (expr_refs_col(w.first, slot, col_index) || expr_refs_col(w.second, slot, col_index)) return true;
        return false;
    }
    bool is_probe_stream_lz4(int32_t slot, int32_t col_index) const {
        if (slot != 0) return false;
        for (int32_t ci : probe_stream_lz4_cols_) if (ci == col_index) return true;
        return false;
    }
    bool is_build_stream_lz4(int32_t slot, int32_t col_index) const {
        if (slot <= 0) return false;
        auto it = build_stream_lz4_cols_.find(slot);
        if (it == build_stream_lz4_cols_.end()) return false;
        for (int32_t ci : it->second) if (ci == col_index) return true;
        return false;
    }
    bool is_lazy_out_lz4(int32_t slot, int32_t col_index) const {
        return lazy_out_lz4_cols_.contains({slot, col_index});
    }
    bool is_streaming_or_lazy_lz4(int32_t slot, int32_t col_index) const {
        return is_probe_stream_lz4(slot, col_index) || is_build_stream_lz4(slot, col_index) || is_lazy_out_lz4(slot, col_index);
    }
    void init_streaming_lz4_cols();
    void init_scaled_i128_aggs();
    void init_agg_cse();
    bool analyze_scaled_i128(const ExprIRPtr& e, int32_t& out_scale, double& out_max_abs, bool& out_uses_scaled) const;
    std::string scaled_expr_key(const ExprIRPtr& e) const;
    std::string emit_scaled_i128_expr(
        const ExprIRPtr& e,
        int32_t target_scale,
        std::vector<std::string>& stmts,
        const std::string& row_var_0 = "i",
        bool use_i128_arith = false,
        std::unordered_map<std::string, std::string>* sc_cse = nullptr);
    bool is_scaled_i128_agg(size_t ai) const {
        return ai < scaled_agg_scale_.size() && scaled_agg_scale_[ai] >= 0;
    }
    bool is_scaled_morsel_i64_agg(size_t ai) const {
        return ai < scaled_agg_morsel_i64_.size() && scaled_agg_morsel_i64_[ai] != 0;
    }
    bool agg_has_own_sum(size_t ai) const {
        return ai >= agg_sum_alias_.size() || agg_sum_alias_[ai] < 0;
    }
    bool agg_has_own_cnt(size_t ai) const {
        return ai >= agg_cnt_alias_.size() || agg_cnt_alias_[ai] < 0;
    }
    bool agg_elides_has(size_t ai) const {
        return ai < agg_has_elided_cnt_.size() && agg_has_elided_cnt_[ai] >= 0;
    }
    std::string agg_cnt_field(size_t ai, const std::string& agg_var) const;
    bool is_bool_01_expr(const ExprIRPtr& e) const;
    void emit_hoist_worker_ptrs(const std::string& ind, bool include_active_rgs = true, int32_t only_slot = -1);
    bool has_late_build_inverted() const {
        return !p_.joins.empty() && p_.joins.back().late_build_inverted;
    }
    std::string emit_col_load_expr(int32_t slot, int32_t col_index, const std::string& idx) const;
    bool try_emit_compressed_cmp(
        const ExprIRPtr& lhs,
        const ExprIRPtr& rhs,
        const std::string& orig_op,
        const std::string& row_var_0,
        int32_t build_override_slot,
        const std::string& build_override_idx,
        std::string& out_val,
        std::string& out_ok) const;
    std::string fresh(const char* pfx = "t") {
        ++tmp_id_;
        return std::string("_") + pfx + std::to_string(tmp_id_);
    }
    bool slot_is_outer_nullable(int32_t slot) const;
    bool is_branchless_safe(const ExprIRPtr& e) const;
    std::string cse_key(const ExprIRPtr& e) const;
    std::pair<std::string, std::string> emit_expr(
        const ExprIRPtr& e,
        std::vector<std::string>& stmts,
        const std::string& row_var_0 = "i",
        const std::string& agg_var = "st",
        const std::string& key_var = "gk",
        const std::string& win_var = "wr",
        std::unordered_map<std::string, std::pair<std::string, std::string>>* cse = nullptr,
        bool branchless = false,
        int32_t build_override_slot = -1,
        const std::string& build_override_idx = "r_row");
    bool can_use_fast_4way_global_agg() const;
    void emit_headers_and_runtime();
    void emit_udfs_and_dicts(bool emit_udfs = true);
    static std::string eq_expr(const std::string& a, const std::string& b, WarpType dt) {
        if (dt == WarpType::GERMAN_STRING) return "gs_eq(" + a + ", " + b + ")";
        if (is_nested(dt)) return "wn_eq(" + a + ", " + b + ")";
        return "(" + a + " == " + b + ")";
    }
    static std::string lt_expr(const std::string& a, const std::string& b, WarpType dt) {
        if (dt == WarpType::GERMAN_STRING) return "(gs_cmp(" + a + ", " + b + ") < 0)";
        if (is_nested(dt)) return "wn_lt(" + a + ", " + b + ")";
        return "(" + a + " < " + b + ")";
    }
    static std::string gt_expr(const std::string& a, const std::string& b, WarpType dt) {
        if (dt == WarpType::GERMAN_STRING) return "(gs_cmp(" + a + ", " + b + ") > 0)";
        if (is_nested(dt)) return "wn_lt(" + b + ", " + a + ")";
        return "(" + a + " > " + b + ")";
    }
    static void emit_hash_field(std::ostringstream& os, const std::string& expr, WarpType dt, const std::string& tag) {
        if (dt == WarpType::GERMAN_STRING) {
            os << "    h = warp_mix64(h ^ gs_hash(" << expr << "));\n";
        } else if (is_nested(dt)) {
            os << "    h = warp_mix64(h ^ wn_hash(" << expr << "));\n";
        } else if (dt == WarpType::DECIMAL128) {
            os << "    { unsigned __int128 u" << tag << " = static_cast<unsigned __int128>(" << expr << "); h = warp_mix64(h ^ static_cast<uint64_t>(u" << tag << ")); h = warp_mix64(h ^ static_cast<uint64_t>(u" << tag << " >> 64)); }\n";
        } else if (is_float(dt)) {
            os << "    uint64_t b" << tag << " = 0; double d" << tag << " = double(" << expr << "); std::memcpy(&b" << tag << ", &d" << tag << ", 8);\n";
            os << "    h = warp_mix64(h ^ b" << tag << ");\n";
        } else {
            os << "    h = warp_mix64(h ^ static_cast<uint64_t>(" << expr << "));\n";
        }
    }
    void emit_agg_structs();
    static bool is_dense_asof(const JoinStep& js, int64_t& alo, int64_t& ahi);
    bool use_radix_rle() const;
    bool use_grace_spill_join() const;
    bool can_spill_radix() const;
    bool can_spill_external_sort() const;
    bool is_inverted_semi() const;
    bool is_parallel_join_build(const JoinStep& js) const;
    bool is_single_int_join(const JoinStep& js) const;
    bool witness_ci_is_unique(size_t ci) const;
    bool witness_check_is_sorted(size_t w) const;
    bool witness_val_fits_i32(size_t w) const;
    bool agg_is_all_zero_init() const;
    struct RgLikeSpec {
        int32_t slot = 0;
        int32_t col_index = 0;
        std::string s1;
        std::string s2;
        std::string var_name;
    };
    std::vector<RgLikeSpec> collect_rg_like_masks(const ExprIRPtr& filt, int32_t slot, const std::vector<int32_t>& stream_cols) const;
    void collect_outer_hoists(
        int32_t outer_slot,
        std::vector<std::string>& stmts_out,
        std::unordered_map<std::string, std::pair<std::string, std::string>>& map_out);
    bool join_handled_by_witness(size_t j) const;
    std::vector<int32_t> witness_active_inners() const;
    std::vector<int32_t> late_payload_slots() const;
    int32_t prefetch_target_join() const;
    bool can_use_prefetch_batch_probe() const;
    bool unique_pj_uses_bits(const JoinStep& js) const;
    bool is_semi_anti_dedup(const JoinStep& js) const;
    bool is_bitset_only_pj(const JoinStep& js) const;
    bool is_unique_pj(const JoinStep& js) const;
    bool is_identity_pj(const JoinStep& js) const;
    bool is_unfiltered_identity_pj(const JoinStep& js) const;
    void emit_hoist_join_views(const std::string& ind);
    void emit_witness_structs();
    void emit_late_build_structs();
    void emit_join_structs();
    void emit_window_structs();
    void emit_output_row_struct();
    void emit_agg_update_lines(std::vector<std::string>& stmts, const std::string& target_var, const std::string& ind);
    void emit_build_semi_checks(const JoinStep& js, int32_t slot, const std::string& ind);
    void emit_join_builds();
    void emit_witness_pipeline_build();
    void emit_late_build_probe_collect();
    void emit_probe_pipeline(const std::vector<std::string>& leaf_body, const std::string& ind);
    void emit_join_level(size_t j, const std::vector<std::string>& leaf_body, const std::string& ind, bool fused_j0);
    void emit_thread_launch();
    void emit_fast_4way_global_agg();
    void emit_probe_lz4_decls(const std::string& ind);
    void emit_probe_lz4_decode(const std::string& ind);
    bool try_emit_swar_rg_loop(const std::vector<std::string>& body, const std::string& ind);
    void emit_prefetch_batch_rg_loop(const std::vector<std::string>& body, const std::string& ind);
    void emit_morsel_scan(
        const std::vector<std::string>& body,
        bool bind_rg_out_vec = false,
        const std::vector<std::string>& morsel_init = {},
        const std::vector<std::string>& morsel_flush = {},
        const std::vector<std::string>& outer_hoist = {});
    void emit_general_global_agg();
    void emit_global_agg_to_rows();
    void emit_group_entry_to_row(const std::string& ind, int64_t topk_push = 0);
    void emit_dense_array_group_agg();
    void emit_group_key_extract(std::vector<std::string>& stmts);
    void emit_thread_local_group_agg();
    void emit_sorted_streaming_agg();
    void emit_radix_group_agg();
    void emit_window_pipeline();
    void emit_unaggregated_scan();
    void emit_post_sort_limit();
    void emit_output_writer_fn(bool emit_writer = true);
    void emit_nested_col_mmap(const ColumnMeta& cm, size_t slot, const std::string& pfx);
    void emit_nested_col_loader(const ColumnMeta& cm, const std::string& pfx, const std::string& fn_name);
    std::string emit_wrap_to_wn(const std::string& val, const std::string& ok, WarpType dt, const std::string& dict_ref = "") const;
    std::string emit_unwrap_from_wn(const std::string& wvar, WarpType dt) const;
    void emit_main();

private:
    const QueryPlan& p_;
    CodegenOptions opts_{};
    std::ostringstream out_;
    std::vector<size_t> visible_out_indices_;
    std::unordered_map<std::string, int32_t> col_dict_table_id_;
    std::vector<int32_t> probe_stream_lz4_cols_;
    std::map<int32_t, std::vector<int32_t>> build_stream_lz4_cols_;
    std::set<std::pair<int32_t, int32_t>> lazy_out_lz4_cols_;
    std::map<size_t, std::pair<int32_t, int32_t>> lazy_out_col_;
    std::vector<int32_t> scaled_agg_scale_;
    std::vector<uint8_t> scaled_agg_wide_;
    std::vector<uint8_t> scaled_agg_fits_i64_;
    std::vector<uint8_t> scaled_agg_morsel_i64_;
    std::vector<int32_t> agg_sum_alias_;
    std::vector<int32_t> agg_cnt_alias_;
    std::vector<int32_t> agg_has_elided_cnt_;
    std::unordered_map<std::string, std::pair<std::string, std::string>> hoisted_exprs_;
    std::unordered_map<std::string, std::string> rg_like_masks_;
    int tmp_id_ = 0;
    bool bake_paths_;
    bool bake_static_rgs_;
    bool uses_gs_;
    bool uses_date_;
    bool uses_str_lz4_;
    bool uses_json_;
    bool uses_regex_;
    bool uses_spill_;
    bool uses_nested_;
    bool witness_collecting_ = false;
    bool late_collecting_ = false;
    bool hoisted_jviews_ = false;
};

}  // namespace warpdb::codegen_detail
