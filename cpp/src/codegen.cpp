#include "warpdb/codegen.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

#include "warpdb/german_string.hpp"

namespace warpdb {

namespace {

std::string cpp_escape(std::string_view s) {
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
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\x%02x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string cpp_double_lit(double d) {
    if (!std::isfinite(d)) return "0.0";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.17g", d);
    std::string s(buf);
    if (!s.contains('.') && !s.contains('e') && !s.contains('E')) {
        s += ".0";
    }
    return "double(" + s + ")";
}

std::string cpp_lit(const ExprIR& e) {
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
            return "int64_t(" + std::to_string(e.ival) + "LL)";
        case WarpType::FLOAT32:
            return "static_cast<float>(" + cpp_double_lit(e.dval) + ")";
        case WarpType::FLOAT64:
            return cpp_double_lit(e.dval);
        case WarpType::GERMAN_STRING:
            return "gs_lit(\"" + cpp_escape(e.sval) + "\", " + std::to_string(e.sval.size()) + "U)";
    }
    return "0";
}

std::string init_min_val(WarpType dt) {
    switch (dt) {
        case WarpType::INT32:
        case WarpType::DATE32:
        case WarpType::DICT_STRING: return "INT32_MAX";
        case WarpType::INT64: return "INT64_MAX";
        case WarpType::FLOAT32: return "std::numeric_limits<float>::infinity()";
        case WarpType::FLOAT64: return "std::numeric_limits<double>::infinity()";
        case WarpType::BOOL: return "uint8_t(1)";
        case WarpType::GERMAN_STRING: return "GSView{}";
    }
    return "0";
}

std::string init_max_val(WarpType dt) {
    switch (dt) {
        case WarpType::INT32:
        case WarpType::DATE32:
        case WarpType::DICT_STRING: return "INT32_MIN";
        case WarpType::INT64: return "INT64_MIN";
        case WarpType::FLOAT32: return "-std::numeric_limits<float>::infinity()";
        case WarpType::FLOAT64: return "-std::numeric_limits<double>::infinity()";
        case WarpType::BOOL: return "uint8_t(0)";
        case WarpType::GERMAN_STRING: return "GSView{}";
    }
    return "0";
}

bool expr_uses_german_or_strfunc(const ExprIRPtr& e) {
    if (!e) return false;
    if (e->dtype == WarpType::GERMAN_STRING || e->kind == ExprIR::Kind::StringFunc) return true;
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

bool plan_uses_german_strings(const QueryPlan& p) {
    for (const auto& sc : p.cols_used_per_slot) {
        for (const auto& cm : sc) if (cm.dtype == WarpType::GERMAN_STRING) return true;
    }
    if (expr_uses_german_or_strfunc(p.probe_filter) || expr_uses_german_or_strfunc(p.post_join_filter) || expr_uses_german_or_strfunc(p.having)) return true;
    for (const auto& j : p.joins) {
        for (const auto& k : j.probe_keys) if (expr_uses_german_or_strfunc(k)) return true;
        for (const auto& k : j.build_keys) if (expr_uses_german_or_strfunc(k)) return true;
        if (expr_uses_german_or_strfunc(j.build_filter) || expr_uses_german_or_strfunc(j.post_filter)) return true;
    }
    for (const auto& gk : p.group_keys) if (expr_uses_german_or_strfunc(std::get<1>(gk))) return true;
    for (const auto& ag : p.aggregates) if (expr_uses_german_or_strfunc(ag.arg)) return true;
    for (const auto& ws : p.windows) {
        if (expr_uses_german_or_strfunc(ws.arg) || expr_uses_german_or_strfunc(ws.default_expr)) return true;
        for (const auto& pe : ws.partition_by) if (expr_uses_german_or_strfunc(pe)) return true;
        for (const auto& oe : ws.order_by) if (expr_uses_german_or_strfunc(oe.expr)) return true;
    }
    for (const auto& oc : p.outputs) if (expr_uses_german_or_strfunc(oc.expr)) return true;
    return false;
}

bool expr_uses_date_func(const ExprIRPtr& e) {
    if (!e) return false;
    if (e->kind == ExprIR::Kind::DateFunc) return true;
    if (expr_uses_date_func(e->left) || expr_uses_date_func(e->right)) return true;
    for (const auto& a : e->args) if (expr_uses_date_func(a)) return true;
    for (const auto& w : e->whens) if (expr_uses_date_func(w.first) || expr_uses_date_func(w.second)) return true;
    return false;
}

bool plan_uses_date_funcs(const QueryPlan& p) {
    if (expr_uses_date_func(p.probe_filter) || expr_uses_date_func(p.post_join_filter) || expr_uses_date_func(p.having)) return true;
    for (const auto& gk : p.group_keys) if (expr_uses_date_func(std::get<1>(gk))) return true;
    for (const auto& ag : p.aggregates) if (expr_uses_date_func(ag.arg)) return true;
    for (const auto& oc : p.outputs) if (expr_uses_date_func(oc.expr)) return true;
    return false;
}

class Codegen {
public:
    Codegen(const QueryPlan& plan, bool bake_paths)
        : p_(plan), bake_paths_(bake_paths), uses_gs_(plan_uses_german_strings(plan)), uses_date_(plan_uses_date_funcs(plan)) {
        for (size_t i = 0; i < p_.outputs.size(); ++i) {
            if (!p_.outputs[i].hidden_order_col) visible_out_indices_.push_back(i);
        }
    }

    std::string generate() {
        emit_headers_and_runtime();
        emit_udfs_and_dicts();
        if (p_.is_aggregate) emit_agg_structs();
        if (!p_.joins.empty()) emit_join_structs();
        if (p_.has_windows) emit_window_structs();
        emit_output_row_struct();
        emit_output_writer_fn();
        emit_main();
        return out_.str();
    }

private:
    const QueryPlan& p_;
    bool bake_paths_;
    bool uses_gs_;
    bool uses_date_;
    int tmp_id_ = 0;
    std::ostringstream out_;
    std::vector<size_t> visible_out_indices_;
    std::unordered_map<std::string, int32_t> col_dict_table_id_;

    std::string fresh(const char* pfx = "t") {
        ++tmp_id_;
        return std::string("_") + pfx + std::to_string(tmp_id_);
    }

    bool slot_is_outer_nullable(int32_t slot) const {
        if (slot == 0) {
            for (const auto& j : p_.joins) if (j.join_type == "FULL") return true;
            return false;
        }
        const auto& jt = p_.joins[static_cast<size_t>(slot - 1)].join_type;
        return jt == "LEFT" || jt == "FULL" || jt == "LEFT_ASOF";
    }

    bool is_branchless_safe(const ExprIRPtr& e) const {
        if (!e || e->nullable || e->dtype == WarpType::GERMAN_STRING) return false;
        switch (e->kind) {
            case ExprIR::Kind::Lit:
            case ExprIR::Kind::Param:
            case ExprIR::Kind::ColRef:
            case ExprIR::Kind::GroupKeyRef:
            case ExprIR::Kind::AggRef:
            case ExprIR::Kind::WinRef:
                return true;
            case ExprIR::Kind::Cast:
                return is_branchless_safe(e->left);
            case ExprIR::Kind::Unary:
                if (e->op == "IS_NULL" || e->op == "IS_NOT_NULL" || e->op == "NOT" || e->op == "NEG" || e->op == "ABS" || e->op == "FLOOR" || e->op == "CEIL" || e->op == "ROUND") {
                    return is_branchless_safe(e->left);
                }
                return false;
            case ExprIR::Kind::Binary:
                if (e->op == "AND" || e->op == "OR" || e->op == "=" || e->op == "!=" || e->op == "<" || e->op == "<=" || e->op == ">" || e->op == ">=" || e->op == "+" || e->op == "-" || e->op == "*") {
                    return is_branchless_safe(e->left) && is_branchless_safe(e->right);
                }
                return false;
            case ExprIR::Kind::InList:
            case ExprIR::Kind::Like:
                return is_branchless_safe(e->left);
            default:
                return false;
        }
    }

    std::string cse_key(const ExprIRPtr& e) const {
        if (!e) return "";
        if (e->kind == ExprIR::Kind::ColRef) return "C:" + std::to_string(e->table_slot) + "." + std::to_string(e->col_index);
        if (e->kind == ExprIR::Kind::Lit) return "L:" + std::to_string(static_cast<int>(e->dtype)) + ":" + std::to_string(e->ival) + ":" + std::to_string(e->dval) + ":" + e->sval;
        if (e->kind == ExprIR::Kind::Param) return "P:" + std::to_string(e->param_index);
        if (e->kind == ExprIR::Kind::UdfCall && e->udf) {
            std::string s = "UDF:" + e->udf->cpp_fn_name + "(";
            for (size_t i = 0; i < e->args.size(); ++i) {
                std::string ak = cse_key(e->args[i]);
                if (ak.empty()) return "";
                if (i > 0) s += ",";
                s += ak;
            }
            return s + ")";
        }
        return "";
    }

    // Emit C++ code computing expression `e`, returning (val_expr, valid_expr)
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
        const std::string& build_override_idx = "r_row") {

        auto row_idx_for = [&](int32_t slot) -> std::string {
            if (slot == build_override_slot) return build_override_idx;
            if (slot == 0) return row_var_0;
            return "r_" + std::to_string(slot);
        };

        auto as_gs = [&](const ExprIRPtr& child, const std::string& cv) -> std::string {
            if (child->dtype == WarpType::GERMAN_STRING) return cv;
            if (child->dtype == WarpType::DICT_STRING) {
                std::string k = std::to_string(child->table_slot) + "." + std::to_string(child->col_index);
                auto it = col_dict_table_id_.find(k);
                if (it != col_dict_table_id_.end()) {
                    return "gs_from_cstr(kColDictStr_" + std::to_string(it->second) + "[" + cv + "])";
                }
            }
            return cv;
        };

        switch (e->kind) {
            case ExprIR::Kind::Lit:
                if (e->is_null) return {cpp_lit(*e), "false"};
                return {cpp_lit(*e), "true"};

            case ExprIR::Kind::Param:
                return {"param_" + std::to_string(e->param_index), "true"};

            case ExprIR::Kind::ColRef: {
                std::string cname = "s" + std::to_string(e->table_slot) + "_c" + std::to_string(e->col_index);
                std::string idx = row_idx_for(e->table_slot);
                bool outer_n = (e->table_slot != build_override_slot) && slot_is_outer_nullable(e->table_slot);
                auto load_val = [&]() -> std::string {
                    if (e->dtype == WarpType::GERMAN_STRING) {
                        return "gs_from_disk(" + cname + "[" + idx + "], " + cname + "_b)";
                    }
                    return cname + "[" + idx + "]";
                };
                if (outer_n) {
                    std::string vv = fresh("v");
                    std::string okv = fresh("ok");
                    if (e->col_has_nulls) {
                        stmts.push_back("bool " + okv + " = (" + idx + " >= 0) && (" + cname + "_v[" + idx + "] != 0);");
                    } else {
                        stmts.push_back("bool " + okv + " = (" + idx + " >= 0);");
                    }
                    std::string zero_v = (e->dtype == WarpType::GERMAN_STRING) ? "GSView{}" : (std::string(cpp_type_name(e->dtype)) + "(0)");
                    stmts.push_back(std::string(cpp_type_name(e->dtype)) + " " + vv + " = " + okv + " ? " + load_val() + " : " + zero_v + ";");
                    return {vv, okv};
                }
                if (e->col_has_nulls) {
                    return {load_val(), "(" + cname + "_v[" + idx + "] != 0)"};
                }
                return {load_val(), "true"};
            }

            case ExprIR::Kind::GroupKeyRef: {
                std::string val = key_var + ".k" + std::to_string(e->ref_index);
                if (e->nullable) return {val, "(" + key_var + ".kv" + std::to_string(e->ref_index) + " != 0)"};
                return {val, "true"};
            }

            case ExprIR::Kind::AggRef: {
                const auto& sp = p_.aggregates[static_cast<size_t>(e->ref_index)];
                std::string ai = std::to_string(e->ref_index);
                if (sp.func == "COUNT_STAR" || sp.func == "COUNT" || sp.func == "COUNT_DISTINCT") {
                    return {agg_var + ".a" + ai, "true"};
                }
                if (sp.func == "AVG") {
                    std::string ok = "(" + agg_var + ".a" + ai + "_cnt > 0)";
                    return {"(" + ok + " ? (" + agg_var + ".a" + ai + "_sum / double(" + agg_var + ".a" + ai + "_cnt)) : 0.0)", ok};
                }
                return {agg_var + ".a" + ai, "(" + agg_var + ".a" + ai + "_has != 0)"};
            }

            case ExprIR::Kind::WinRef: {
                std::string wi = std::to_string(e->ref_index);
                const auto& ws = p_.windows[static_cast<size_t>(e->ref_index)];
                if (ws.nullable) return {win_var + ".w" + wi, "(" + win_var + ".wv" + wi + " != 0)"};
                return {win_var + ".w" + wi, "true"};
            }

            case ExprIR::Kind::Cast: {
                auto [av, aok] = emit_expr(e->left, stmts, row_var_0, agg_var, key_var, win_var, cse, branchless, build_override_slot, build_override_idx);
                if (e->dtype == WarpType::BOOL) return {"uint8_t((" + av + ") != 0)", aok};
                if (e->dtype == WarpType::GERMAN_STRING) {
                    if (e->left->dtype == WarpType::GERMAN_STRING || e->left->dtype == WarpType::DICT_STRING) return {as_gs(e->left, av), aok};
                    return {"gs_from_num(double(" + av + "))", aok};
                }
                return {"static_cast<" + std::string(cpp_type_name(e->dtype)) + ">(" + av + ")", aok};
            }

            case ExprIR::Kind::DateFunc: {
                auto [av, aok] = emit_expr(e->left, stmts, row_var_0, agg_var, key_var, win_var, cse, branchless, build_override_slot, build_override_idx);
                if (e->op == "EXTRACT_YEAR") return {"warp_date_year(" + av + ")", aok};
                if (e->op == "EXTRACT_MONTH") return {"warp_date_month(" + av + ")", aok};
                if (e->op == "EXTRACT_DAY") return {"warp_date_day(" + av + ")", aok};
                if (e->op == "DATE_TRUNC_YEAR") return {"warp_date_trunc_year(" + av + ")", aok};
                if (e->op == "DATE_TRUNC_MONTH") return {"warp_date_trunc_month(" + av + ")", aok};
                if (e->op == "DATE_TRUNC_DAY") return {av, aok};
                if (e->op == "ADD_DAYS") return {"(int32_t(" + av + ") + int32_t(" + std::to_string(e->ival) + "))", aok};
                if (e->op == "ADD_MONTHS") return {"warp_add_months(" + av + ", " + std::to_string(e->ival) + ")", aok};
                if (e->op == "ADD_YEARS") return {"warp_add_months(" + av + ", " + std::to_string(e->ival * 12) + ")", aok};
                throw std::runtime_error("Unsupported DateFunc: " + e->op);
            }

            case ExprIR::Kind::StringFunc: {
                if (e->op == "LENGTH") {
                    auto [av, aok] = emit_expr(e->args[0], stmts, row_var_0, agg_var, key_var, win_var, cse, false, build_override_slot, build_override_idx);
                    return {"gs_utf8_len(" + as_gs(e->args[0], av) + ")", aok};
                }
                if (e->op == "LOWER" || e->op == "UPPER" || e->op == "TRIM") {
                    auto [av, aok] = emit_expr(e->args[0], stmts, row_var_0, agg_var, key_var, win_var, cse, false, build_override_slot, build_override_idx);
                    std::string fn = (e->op == "LOWER") ? "gs_lower" : (e->op == "UPPER" ? "gs_upper" : "gs_trim");
                    return {fn + "(" + as_gs(e->args[0], av) + ")", aok};
                }
                if (e->op == "SUBSTRING") {
                    auto [sv, sok] = emit_expr(e->args[0], stmts, row_var_0, agg_var, key_var, win_var, cse, false, build_override_slot, build_override_idx);
                    auto [pv, pok] = emit_expr(e->args[1], stmts, row_var_0, agg_var, key_var, win_var, cse, false, build_override_slot, build_override_idx);
                    std::string lv = "INT32_MAX";
                    std::string lok = "true";
                    if (e->args.size() >= 3) {
                        auto p3 = emit_expr(e->args[2], stmts, row_var_0, agg_var, key_var, win_var, cse, false, build_override_slot, build_override_idx);
                        lv = p3.first; lok = p3.second;
                    }
                    std::string ok = (sok == "true" && pok == "true" && lok == "true") ? "true" : ("((" + sok + ") && (" + pok + ") && (" + lok + "))");
                    return {"gs_substr(" + as_gs(e->args[0], sv) + ", int32_t(" + pv + "), int32_t(" + lv + "))", ok};
                }
                if (e->op == "CONCAT") {
                    std::string res = fresh("cat");
                    stmts.push_back("GSView " + res + " = GSView{};");
                    for (size_t ai = 0; ai < e->args.size(); ++ai) {
                        auto [av, aok] = emit_expr(e->args[ai], stmts, row_var_0, agg_var, key_var, win_var, cse, false, build_override_slot, build_override_idx);
                        if (aok == "true") {
                            stmts.push_back(res + " = gs_concat(" + res + ", " + as_gs(e->args[ai], av) + ");");
                        } else {
                            stmts.push_back("if (" + aok + ") " + res + " = gs_concat(" + res + ", " + as_gs(e->args[ai], av) + ");");
                        }
                    }
                    return {res, "true"};
                }
                throw std::runtime_error("Unsupported StringFunc: " + e->op);
            }

            case ExprIR::Kind::Unary: {
                auto [av, aok] = emit_expr(e->left, stmts, row_var_0, agg_var, key_var, win_var, cse, branchless, build_override_slot, build_override_idx);
                if (e->op == "IS_NULL") {
                    if (aok == "true") return {"uint8_t(0)", "true"};
                    if (aok == "false") return {"uint8_t(1)", "true"};
                    return {"uint8_t(!(" + aok + "))", "true"};
                }
                if (e->op == "IS_NOT_NULL") {
                    if (aok == "true") return {"uint8_t(1)", "true"};
                    if (aok == "false") return {"uint8_t(0)", "true"};
                    return {"uint8_t(" + aok + ")", "true"};
                }
                if (e->op == "NOT") return {"uint8_t(!(" + av + "))", aok};
                if (e->op == "NEG") return {"(-(" + av + "))", aok};
                if (e->op == "ABS") {
                    if (is_float(e->dtype)) return {"std::fabs(double(" + av + "))", aok};
                    return {"((" + av + ") < 0 ? -(" + av + ") : (" + av + "))", aok};
                }
                if (e->op == "SQRT") return {"std::sqrt(double(" + av + "))", aok};
                if (e->op == "EXP") return {"std::exp(double(" + av + "))", aok};
                if (e->op == "LOG") return {"std::log(double(" + av + "))", aok};
                if (e->op == "ROUND") return {"std::round(double(" + av + "))", aok};
                if (e->op == "FLOOR") return {"std::floor(double(" + av + "))", aok};
                if (e->op == "CEIL") return {"std::ceil(double(" + av + "))", aok};
                if (e->op == "ERF") return {"std::erf(double(" + av + "))", aok};
                throw std::runtime_error("Unsupported unary op: " + e->op);
            }

            case ExprIR::Kind::Binary: {
                auto [lv, lok] = emit_expr(e->left, stmts, row_var_0, agg_var, key_var, win_var, cse, branchless, build_override_slot, build_override_idx);
                auto [rv, rok] = emit_expr(e->right, stmts, row_var_0, agg_var, key_var, win_var, cse, branchless, build_override_slot, build_override_idx);
                if (e->op == "AND") {
                    if (lok == "true" && rok == "true") {
                        if (branchless && is_branchless_safe(e->left) && is_branchless_safe(e->right)) {
                            return {"uint8_t(int((" + lv + ") != 0) & int((" + rv + ") != 0))", "true"};
                        }
                        return {"uint8_t(((" + lv + ") != 0) && ((" + rv + ") != 0))", "true"};
                    }
                    std::string vv = fresh("andv"), okv = fresh("andok");
                    stmts.push_back("bool " + vv + "_lf = (" + lok + ") && ((" + lv + ") == 0);");
                    stmts.push_back("bool " + vv + "_rf = (" + rok + ") && ((" + rv + ") == 0);");
                    stmts.push_back("bool " + okv + " = (" + vv + "_lf || " + vv + "_rf || ((" + lok + ") && (" + rok + ")));");
                    stmts.push_back("uint8_t " + vv + " = uint8_t(((" + lok + ") && ((" + lv + ") != 0)) && ((" + rok + ") && ((" + rv + ") != 0)));");
                    return {vv, okv};
                }
                if (e->op == "OR") {
                    if (lok == "true" && rok == "true") {
                        if (branchless && is_branchless_safe(e->left) && is_branchless_safe(e->right)) {
                            return {"uint8_t(int((" + lv + ") != 0) | int((" + rv + ") != 0))", "true"};
                        }
                        return {"uint8_t(((" + lv + ") != 0) || ((" + rv + ") != 0))", "true"};
                    }
                    std::string vv = fresh("orv"), okv = fresh("orok");
                    stmts.push_back("bool " + vv + "_lt = (" + lok + ") && ((" + lv + ") != 0);");
                    stmts.push_back("bool " + vv + "_rt = (" + rok + ") && ((" + rv + ") != 0);");
                    stmts.push_back("bool " + okv + " = (" + vv + "_lt || " + vv + "_rt || ((" + lok + ") && (" + rok + ")));");
                    stmts.push_back("uint8_t " + vv + " = uint8_t(" + vv + "_lt || " + vv + "_rt);");
                    return {vv, okv};
                }
                std::string both_ok = (lok == "true" && rok == "true") ? "true" :
                                      ((lok == "false" || rok == "false") ? "false" : "((" + lok + ") && (" + rok + "))");
                if (e->op == "=" || e->op == "!=" || e->op == "<" || e->op == "<=" || e->op == ">" || e->op == ">=") {
                    if (e->left->dtype == WarpType::GERMAN_STRING || e->right->dtype == WarpType::GERMAN_STRING ||
                        (e->left->dtype == WarpType::DICT_STRING && e->right->dtype == WarpType::DICT_STRING &&
                         !e->left->dict_values.empty() && !e->right->dict_values.empty() &&
                         e->left->dict_values != e->right->dict_values)) {
                        std::string gl = as_gs(e->left, lv), gr = as_gs(e->right, rv);
                        if (e->op == "=") return {"uint8_t(gs_eq(" + gl + ", " + gr + "))", both_ok};
                        if (e->op == "!=") return {"uint8_t(!gs_eq(" + gl + ", " + gr + "))", both_ok};
                        return {"uint8_t(gs_cmp(" + gl + ", " + gr + ") " + e->op + " 0)", both_ok};
                    }
                    std::string cop = (e->op == "=") ? "==" : e->op;
                    if (is_float(e->left->dtype) || is_float(e->right->dtype)) {
                        return {"uint8_t(double(" + lv + ") " + cop + " double(" + rv + "))", both_ok};
                    }
                    if (e->left->dtype == WarpType::INT64 || e->right->dtype == WarpType::INT64) {
                        return {"uint8_t(int64_t(" + lv + ") " + cop + " int64_t(" + rv + "))", both_ok};
                    }
                    return {"uint8_t((" + lv + ") " + cop + " (" + rv + "))", both_ok};
                }
                if (e->op == "/") return {"(double(" + lv + ") / double(" + rv + "))", both_ok};
                if (e->op == "POW") return {"std::pow(double(" + lv + "), double(" + rv + "))", both_ok};
                if (e->op == "%") return {"(int64_t(" + lv + ") % int64_t(" + rv + "))", both_ok};
                std::string ct = cpp_type_name(e->dtype);
                return {"(" + ct + "(" + lv + ") " + e->op + " " + ct + "(" + rv + "))", both_ok};
            }

            case ExprIR::Kind::InList: {
                auto [av, aok] = emit_expr(e->left, stmts, row_var_0, agg_var, key_var, win_var, nullptr, false, build_override_slot, build_override_idx);
                if (e->args.empty()) return {e->negated ? "uint8_t(1)" : "uint8_t(0)", "true"};
                std::string vv = fresh("inv");
                stmts.push_back("auto " + vv + " = (" + av + ");");
                std::vector<std::string> checks;
                bool has_null_in = false;
                for (const auto& lit : e->args) {
                    if (lit->is_null) { has_null_in = true; continue; }
                    if (e->left->dtype == WarpType::GERMAN_STRING) {
                        checks.push_back("gs_eq(" + vv + ", " + cpp_lit(*lit) + ")");
                    } else {
                        checks.push_back("(" + vv + " == " + cpp_lit(*lit) + ")");
                    }
                }
                std::string cond = checks.empty() ? "false" : "";
                for (size_t ci = 0; ci < checks.size(); ++ci) {
                    if (ci > 0) cond += " || ";
                    cond += checks[ci];
                }
                if (!e->negated) {
                    if (has_null_in) {
                        std::string rv = fresh("inres"), okv = fresh("inok");
                        stmts.push_back("bool " + rv + " = (" + aok + ") && (" + cond + ");");
                        stmts.push_back("bool " + okv + " = " + rv + ";");
                        return {"uint8_t(" + rv + ")", okv};
                    }
                    return {"uint8_t(" + cond + ")", aok};
                } else {
                    if (has_null_in) {
                        std::string rv = fresh("ninres"), okv = fresh("ninok");
                        stmts.push_back("bool " + rv + " = (" + aok + ") && (" + cond + ");");
                        stmts.push_back("bool " + okv + " = " + rv + ";");
                        return {"uint8_t(0)", okv};
                    }
                    return {"uint8_t(!(" + cond + "))", aok};
                }
            }

            case ExprIR::Kind::Like: {
                // Fast zero-copy direct DiskGS prefix check when left is a German string ColRef and pattern is "prefix%"
                std::string pat = e->sval;
                bool is_simple_prefix = (!e->case_insensitive && pat.size() >= 2 && pat.back() == '%' &&
                                         pat.find('%') == pat.size() - 1 && !pat.contains('_'));
                if (e->left->kind == ExprIR::Kind::ColRef && e->left->dtype == WarpType::GERMAN_STRING && is_simple_prefix) {
                    std::string pfx = pat.substr(0, pat.size() - 1);
                    uint32_t pword = gs_pack_prefix(pfx.data(), pfx.size());
                    uint32_t pmask = (pfx.size() >= 4) ? 0xFFFFFFFFU : (0xFFFFFFFFU << ((4 - pfx.size()) * 8));
                    std::string ridx = row_idx_for(e->left->table_slot);
                    std::string cname = "s" + std::to_string(e->left->table_slot) + "_c" + std::to_string(e->left->col_index);
                    bool outer_n = (e->left->table_slot != build_override_slot) && slot_is_outer_nullable(e->left->table_slot);
                    std::string ok = "true";
                    if (e->left->col_has_nulls) {
                        ok = "(" + cname + "_v[" + ridx + "] != 0)";
                    }
                    if (outer_n) {
                        std::string guard = "(" + ridx + " >= 0)";
                        ok = (ok == "true") ? guard : (guard + " && " + ok);
                    }
                    std::string call = "gs_disk_starts_with(" + cname + "[" + ridx + "], " + cname + "_b, \"" + cpp_escape(pfx) + "\", " +
                                       std::to_string(pfx.size()) + "U, " + std::to_string(pword) + "U, " + std::to_string(pmask) + "U)";
                    if (ok != "true") {
                        call = "((" + ok + ") && " + call + ")";
                    }
                    return {e->negated ? ("uint8_t(!" + call + ")") : ("uint8_t(" + call + ")"), ok};
                }
                auto [av, aok] = emit_expr(e->left, stmts, row_var_0, agg_var, key_var, win_var, nullptr, false, build_override_slot, build_override_idx);
                if (e->left->dtype == WarpType::DICT_STRING) {
                    if (e->matched_dict_codes.empty()) return {e->negated ? "uint8_t(1)" : "uint8_t(0)", aok};
                    std::string vv = fresh("lkv");
                    stmts.push_back("int32_t " + vv + " = int32_t(" + av + ");");
                    std::string checks;
                    for (size_t ci = 0; ci < e->matched_dict_codes.size(); ++ci) {
                        if (ci > 0) checks += " || ";
                        checks += "(" + vv + " == " + std::to_string(e->matched_dict_codes[ci]) + ")";
                    }
                    return {e->negated ? ("uint8_t(!(" + checks + "))") : ("uint8_t(" + checks + ")"), aok};
                }
                if (is_simple_prefix) {
                    std::string pfx = pat.substr(0, pat.size() - 1);
                    uint32_t pword = gs_pack_prefix(pfx.data(), pfx.size());
                    uint32_t pmask = (pfx.size() >= 4) ? 0xFFFFFFFFU : (0xFFFFFFFFU << ((4 - pfx.size()) * 8));
                    std::string call = "gs_starts_with(" + av + ", \"" + cpp_escape(pfx) + "\", " + std::to_string(pfx.size()) + "U, " +
                                       std::to_string(pword) + "U, " + std::to_string(pmask) + "U)";
                    return {e->negated ? ("uint8_t(!" + call + ")") : ("uint8_t(" + call + ")"), aok};
                }
                if (!e->case_insensitive && !pat.contains('_') &&
                    pat.size() >= 3 && pat.front() == '%' && pat.back() == '%') {
                    std::vector<std::string> segs;
                    size_t sp = 0;
                    while (sp < pat.size()) {
                        while (sp < pat.size() && pat[sp] == '%') ++sp;
                        size_t st = sp;
                        while (sp < pat.size() && pat[sp] != '%') ++sp;
                        if (sp > st) segs.push_back(pat.substr(st, sp - st));
                    }
                    if (segs.size() == 1) {
                        std::string call = "gs_contains_1(" + av + ", \"" + cpp_escape(segs[0]) + "\", " + std::to_string(segs[0].size()) + "U)";
                        return {e->negated ? ("uint8_t(!" + call + ")") : ("uint8_t(" + call + ")"), aok};
                    }
                    if (segs.size() == 2) {
                        std::string call = "gs_contains_2(" + av + ", \"" + cpp_escape(segs[0]) + "\", " + std::to_string(segs[0].size()) +
                                           "U, \"" + cpp_escape(segs[1]) + "\", " + std::to_string(segs[1].size()) + "U)";
                        return {e->negated ? ("uint8_t(!" + call + ")") : ("uint8_t(" + call + ")"), aok};
                    }
                }
                std::string call = "gs_like(" + av + ", \"" + cpp_escape(pat) + "\", " + std::to_string(pat.size()) + "U, " + (e->case_insensitive ? "true" : "false") + ")";
                return {e->negated ? ("uint8_t(!" + call + ")") : ("uint8_t(" + call + ")"), aok};
            }

            case ExprIR::Kind::Coalesce: {
                std::string rv = fresh("coalv"), ro = fresh("coalok");
                std::string ct = cpp_type_name(e->dtype);
                std::string z = (e->dtype == WarpType::GERMAN_STRING) ? "GSView{}" : (ct + "(0)");
                stmts.push_back(ct + " " + rv + " = " + z + ";");
                stmts.push_back("bool " + ro + " = false;");
                for (const auto& arg : e->args) {
                    std::vector<std::string> sub;
                    auto [av, aok] = emit_expr(arg, sub, row_var_0, agg_var, key_var, win_var, nullptr, false, build_override_slot, build_override_idx);
                    std::string blk = "if (!" + ro + ") {\n";
                    for (const auto& s : sub) blk += "        " + s + "\n";
                    std::string conv = (e->dtype == WarpType::GERMAN_STRING) ? as_gs(arg, av) : ("static_cast<" + ct + ">(" + av + ")");
                    blk += "        if (" + aok + ") { " + rv + " = " + conv + "; " + ro + " = true; }\n    }";
                    stmts.push_back(blk);
                }
                return {rv, ro};
            }

            case ExprIR::Kind::Case: {
                std::string rv = fresh("casev"), ro = fresh("caseok"), dn = fresh("casedn");
                std::string ct = cpp_type_name(e->dtype);
                std::string z = (e->dtype == WarpType::GERMAN_STRING) ? "GSView{}" : (ct + "(0)");
                stmts.push_back(ct + " " + rv + " = " + z + ";");
                stmts.push_back("bool " + ro + " = false;");
                stmts.push_back("bool " + dn + " = false;");
                for (const auto& wt : e->whens) {
                    std::vector<std::string> wsub, tsub;
                    auto [wv, wok] = emit_expr(wt.first, wsub, row_var_0, agg_var, key_var, win_var, nullptr, false, build_override_slot, build_override_idx);
                    auto [tv, tok] = emit_expr(wt.second, tsub, row_var_0, agg_var, key_var, win_var, nullptr, false, build_override_slot, build_override_idx);
                    std::string conv = (e->dtype == WarpType::GERMAN_STRING) ? as_gs(wt.second, tv) : ("static_cast<" + ct + ">(" + tv + ")");
                    std::string blk = "if (!" + dn + ") {\n";
                    for (const auto& s : wsub) blk += "        " + s + "\n";
                    blk += "        if ((" + wok + ") && ((" + wv + ") != 0)) {\n";
                    for (const auto& s : tsub) blk += "            " + s + "\n";
                    blk += "            " + rv + " = " + conv + "; " + ro + " = (" + tok + "); " + dn + " = true;\n        }\n    }";
                    stmts.push_back(blk);
                }
                std::vector<std::string> esub;
                auto [ev, eok] = emit_expr(e->left, esub, row_var_0, agg_var, key_var, win_var, nullptr, false, build_override_slot, build_override_idx);
                std::string econv = (e->dtype == WarpType::GERMAN_STRING) ? as_gs(e->left, ev) : ("static_cast<" + ct + ">(" + ev + ")");
                std::string eblk = "if (!" + dn + ") {\n";
                for (const auto& s : esub) eblk += "        " + s + "\n";
                eblk += "        " + rv + " = " + econv + "; " + ro + " = (" + eok + ");\n    }";
                stmts.push_back(eblk);
                return {rv, ro};
            }

            case ExprIR::Kind::UdfCall: {
                std::string ck = cse ? cse_key(e) : "";
                if (!ck.empty()) {
                    auto it = cse->find(ck);
                    if (it != cse->end()) return it->second;
                }
                std::vector<std::string> avals, aoks;
                for (size_t ai = 0; ai < e->args.size(); ++ai) {
                    auto [av, aok] = emit_expr(e->args[ai], stmts, row_var_0, agg_var, key_var, win_var, cse, false, build_override_slot, build_override_idx);
                    avals.push_back("static_cast<" + std::string(cpp_type_name(e->udf->args[ai].second)) + ">(" + av + ")");
                    if (aok != "true") aoks.push_back("(" + aok + ")");
                }
                std::string call = e->udf->cpp_fn_name + "(";
                for (size_t ai = 0; ai < avals.size(); ++ai) { if (ai > 0) call += ", "; call += avals[ai]; }
                call += ")";
                std::string rv = fresh("udfv");
                std::pair<std::string, std::string> res;
                if (aoks.empty()) {
                    stmts.push_back(std::string(cpp_type_name(e->dtype)) + " " + rv + " = " + call + ";");
                    res = {rv, "true"};
                } else {
                    std::string okv = fresh("udfok");
                    std::string all_ok;
                    for (size_t ai = 0; ai < aoks.size(); ++ai) { if (ai > 0) all_ok += " && "; all_ok += aoks[ai]; }
                    stmts.push_back("bool " + okv + " = (" + all_ok + ");");
                    stmts.push_back(std::string(cpp_type_name(e->dtype)) + " " + rv + " = " + okv + " ? " + call + " : " + std::string(cpp_type_name(e->dtype)) + "(0);");
                    res = {rv, okv};
                }
                if (!ck.empty()) (*cse)[ck] = res;
                return res;
            }
        }
        throw std::runtime_error("Unhandled ExprIR kind");
    }

    bool can_use_fast_4way_global_agg() const {
        if (!p_.is_aggregate || !p_.group_keys.empty() || !p_.joins.empty() || p_.has_windows || p_.aggregates.empty()) return false;
        for (const auto& a : p_.aggregates) {
            if (a.func != "COUNT_STAR" && a.func != "COUNT" && a.func != "SUM" && a.func != "AVG") return false;
            if (a.arg && (a.arg->nullable || a.arg->dtype == WarpType::GERMAN_STRING)) return false;
        }
        if (p_.probe_filter && p_.probe_filter->nullable) return false;
        auto is_simple = [&](auto&& self, const ExprIRPtr& e) -> bool {
            if (!e) return true;
            if (e->kind == ExprIR::Kind::Case || e->kind == ExprIR::Kind::Coalesce) return false;
            if (!self(self, e->left) || !self(self, e->right)) return false;
            for (const auto& a : e->args) if (!self(self, a)) return false;
            return true;
        };
        if (!is_simple(is_simple, p_.probe_filter)) return false;
        for (const auto& a : p_.aggregates) if (!is_simple(is_simple, a.arg)) return false;
        return true;
    }

    void emit_headers_and_runtime() {
        out_ << R"(#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>

static inline double warp_now_ms() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) * 1e-6;
}

static inline unsigned warp_hw_threads() {
    long n = ::sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0 && n <= 256) ? static_cast<unsigned>(n) : 8U;
}

template <class Fn>
static void warp_parallel(unsigned n, Fn& fn) {
    if (n <= 1) { fn(0U); return; }
    struct Ctx { Fn* f; unsigned tid; };
    std::vector<Ctx> ctx(n);
    std::vector<pthread_t> ts(n);
    for (unsigned t = 0; t < n; ++t) ctx[t] = {&fn, t};
    auto tramp = [](void* arg) -> void* {
        auto* c = static_cast<Ctx*>(arg);
        (*c->f)(c->tid);
        return nullptr;
    };
    for (unsigned t = 1; t < n; ++t) ::pthread_create(&ts[t], nullptr, tramp, &ctx[t]);
    fn(0U);
    for (unsigned t = 1; t < n; ++t) ::pthread_join(ts[t], nullptr);
}

struct MmapBuf {
    void* ptr = nullptr;
    size_t bytes = 0;
    __attribute__((noinline)) void open_ro(const char* path) {
        int fd = ::open(path, O_RDONLY);
        if (fd < 0) { std::fprintf(stderr, "warpdb: failed to open %s\n", path); std::exit(2); }
        struct stat st{};
        if (::fstat(fd, &st) != 0) { ::close(fd); std::exit(2); }
        bytes = static_cast<size_t>(st.st_size);
        if (bytes > 0) {
            ptr = ::mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
            if (ptr == MAP_FAILED) { ::close(fd); std::fprintf(stderr, "warpdb: mmap failed %s\n", path); std::exit(2); }
#if defined(__linux__) && defined(MADV_SEQUENTIAL)
            ::madvise(ptr, bytes, MADV_SEQUENTIAL);
#endif
        }
        ::close(fd);
    }
};

static __attribute__((noinline)) std::vector<int32_t> load_active_rgs(const char* rg_file, int64_t total_rows, int64_t rg_size) {
    std::vector<int32_t> active_rgs;
    if (rg_file) {
        MmapBuf rg_mb; rg_mb.open_ro(rg_file);
        size_t nrg_in = rg_mb.bytes / sizeof(int32_t);
        const int32_t* p_rg = static_cast<const int32_t*>(rg_mb.ptr);
        active_rgs.assign(p_rg, p_rg + nrg_in);
        if (rg_mb.ptr && rg_mb.bytes > 0) ::munmap(rg_mb.ptr, rg_mb.bytes);
    } else {
        int32_t total_rgs = total_rows > 0 ? static_cast<int32_t>((total_rows + rg_size - 1) / rg_size) : 0;
        active_rgs.resize(total_rgs);
        for (int32_t g = 0; g < total_rgs; ++g) active_rgs[g] = g;
    }
    return active_rgs;
}

static inline uint64_t warp_mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static __attribute__((noinline)) void write_bin_file(const char* dir, const char* fname, const void* data, size_t nbytes) {
    char path[1024];
    std::snprintf(path, sizeof(path), "%s/%s", dir, fname);
    FILE* f = std::fopen(path, "wb");
    if (!f) { std::fprintf(stderr, "warpdb: failed to write %s\n", path); std::exit(3); }
    if (nbytes > 0) std::fwrite(data, 1, nbytes, f);
    std::fclose(f);
}
)";
        if (uses_date_) {
            out_ << R"(
static inline void warp_civil_from_days(int32_t z, int32_t& y, uint32_t& m, uint32_t& d) {
    z += 719468;
    int32_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint32_t doe = static_cast<uint32_t>(z - era * 146097);
    uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<int32_t>(yoe) + era * 400;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint32_t mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : static_cast<uint32_t>(-9));
    y += (m <= 2) ? 1 : 0;
}
static inline int32_t warp_days_from_civil(int32_t y, uint32_t m, uint32_t d) {
    y -= (m <= 2) ? 1 : 0;
    int32_t era = (y >= 0 ? y : y - 399) / 400;
    uint32_t yoe = static_cast<uint32_t>(y - era * 400);
    uint32_t doy = (153 * (m + (m > 2 ? static_cast<uint32_t>(-3) : 9)) + 2) / 5 + d - 1;
    uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int32_t>(doe) - 719468;
}
static inline int32_t warp_date_year(int32_t z) { int32_t y; uint32_t m, d; warp_civil_from_days(z, y, m, d); return y; }
static inline int32_t warp_date_month(int32_t z) { int32_t y; uint32_t m, d; warp_civil_from_days(z, y, m, d); return static_cast<int32_t>(m); }
static inline int32_t warp_date_day(int32_t z) { int32_t y; uint32_t m, d; warp_civil_from_days(z, y, m, d); return static_cast<int32_t>(d); }
static inline int32_t warp_date_trunc_year(int32_t z) { int32_t y; uint32_t m, d; warp_civil_from_days(z, y, m, d); return warp_days_from_civil(y, 1, 1); }
static inline int32_t warp_date_trunc_month(int32_t z) { int32_t y; uint32_t m, d; warp_civil_from_days(z, y, m, d); return warp_days_from_civil(y, m, 1); }
static inline int32_t warp_add_months(int32_t z, int64_t dm) {
    int32_t y; uint32_t m, d; warp_civil_from_days(z, y, m, d);
    int64_t tm = static_cast<int64_t>(y) * 12 + static_cast<int64_t>(m - 1) + dm;
    int32_t ny = static_cast<int32_t>(tm / 12);
    int32_t nm0 = static_cast<int32_t>(tm % 12);
    if (nm0 < 0) { nm0 += 12; ny -= 1; }
    uint32_t nm = static_cast<uint32_t>(nm0 + 1);
    static const uint32_t md[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    bool leap = (ny % 4 == 0 && (ny % 100 != 0 || ny % 400 == 0));
    uint32_t mx = md[nm - 1] + ((nm == 2 && leap) ? 1U : 0U);
    if (d > mx) d = mx;
    return warp_days_from_civil(ny, nm, d);
}
)";
        }
        if (uses_gs_) {
            out_ << R"(
struct DiskGS {
    uint32_t len;
    uint32_t prefix;
    union { char inline_tail[8]; uint64_t offset; };
};
struct GSView {
    uint32_t len = 0;
    uint32_t prefix = 0;
    union { char inline_tail[8]; const char* ptr; };
    GSView() : len(0), prefix(0), ptr(nullptr) {}
};
struct GSArena {
    std::vector<char*> chunks;
    size_t pos = 0;
    static constexpr size_t kChunk = 1 << 20;
    char* alloc(size_t n) {
        if (n > kChunk) { char* p = static_cast<char*>(std::malloc(n)); chunks.push_back(p); return p; }
        if (chunks.empty() || pos + n > kChunk) { chunks.push_back(static_cast<char*>(std::malloc(kChunk))); pos = 0; }
        char* p = chunks.back() + pos; pos += n; return p;
    }
};
static thread_local GSArena g_str_arena;

static inline uint32_t gs_pack4(const char* d, size_t n) {
    uint32_t p = 0;
    if (n >= 1) p |= static_cast<uint32_t>(static_cast<uint8_t>(d[0])) << 24;
    if (n >= 2) p |= static_cast<uint32_t>(static_cast<uint8_t>(d[1])) << 16;
    if (n >= 3) p |= static_cast<uint32_t>(static_cast<uint8_t>(d[2])) << 8;
    if (n >= 4) p |= static_cast<uint32_t>(static_cast<uint8_t>(d[3]));
    return p;
}
static inline GSView gs_lit(const char* s, uint32_t n) {
    GSView g; g.len = n; g.prefix = gs_pack4(s, n);
    if (n <= 12) { g.ptr = nullptr; if (n > 4) std::memcpy(g.inline_tail, s + 4, n - 4); }
    else { g.ptr = s; }
    return g;
}
static inline GSView gs_from_cstr(const char* s) { return gs_lit(s, static_cast<uint32_t>(std::strlen(s))); }
static inline GSView gs_from_disk(const DiskGS& d, const char* blob) {
    GSView g; g.len = d.len; g.prefix = d.prefix;
    if (d.len <= 12) { std::memcpy(g.inline_tail, d.inline_tail, 8); }
    else { g.ptr = blob + d.offset; }
    return g;
}
static inline const char* gs_bytes(const GSView& g, char tmp12[12]) {
    if (g.len > 12) return g.ptr;
    tmp12[0] = static_cast<char>((g.prefix >> 24) & 0xFFU);
    tmp12[1] = static_cast<char>((g.prefix >> 16) & 0xFFU);
    tmp12[2] = static_cast<char>((g.prefix >> 8) & 0xFFU);
    tmp12[3] = static_cast<char>(g.prefix & 0xFFU);
    if (g.len > 4) std::memcpy(tmp12 + 4, g.inline_tail, g.len - 4);
    return tmp12;
}
static inline bool gs_eq(const GSView& a, const GSView& b) {
    if (a.len != b.len || a.prefix != b.prefix) return false;
    if (a.len <= 4) return true;
    if (a.len <= 12) {
        uint64_t ta = 0, tb = 0;
        std::memcpy(&ta, a.inline_tail, 8); std::memcpy(&tb, b.inline_tail, 8);
        return ta == tb;
    }
    if (a.ptr == b.ptr) return true;
    const char* pa = a.ptr + 4;
    const char* pb = b.ptr + 4;
    uint32_t rem = a.len - 4;
    if (rem <= 32) {
        while (rem >= 8) {
            uint64_t wa = 0, wb = 0;
            std::memcpy(&wa, pa, 8); std::memcpy(&wb, pb, 8);
            if (wa != wb) return false;
            pa += 8; pb += 8; rem -= 8;
        }
        if (rem >= 4) {
            uint32_t wa = 0, wb = 0;
            std::memcpy(&wa, pa, 4); std::memcpy(&wb, pb, 4);
            if (wa != wb) return false;
            pa += 4; pb += 4; rem -= 4;
        }
        while (rem > 0) { if (*pa++ != *pb++) return false; --rem; }
        return true;
    }
    return std::memcmp(pa, pb, rem) == 0;
}
static inline int gs_cmp(const GSView& a, const GSView& b) {
    if (a.prefix != b.prefix) return (a.prefix < b.prefix) ? -1 : 1;
    uint32_t mlen = a.len < b.len ? a.len : b.len;
    if (mlen > 4) {
        if (a.len <= 12 && b.len <= 12) {
            int c = std::memcmp(a.inline_tail, b.inline_tail, mlen - 4);
            if (c != 0) return c;
        } else {
            char ta[12], tb[12];
            const char* pa = gs_bytes(a, ta);
            const char* pb = gs_bytes(b, tb);
            int c = std::memcmp(pa + 4, pb + 4, mlen - 4);
            if (c != 0) return c;
        }
    }
    return (a.len < b.len) ? -1 : (a.len > b.len ? 1 : 0);
}
static inline uint64_t gs_hash(const GSView& g) {
    uint64_t h = warp_mix64((static_cast<uint64_t>(g.len) << 32) | static_cast<uint64_t>(g.prefix));
    if (g.len <= 4) return h ? h : 1ULL;
    if (g.len <= 12) {
        uint64_t t = 0; std::memcpy(&t, g.inline_tail, 8);
        h = warp_mix64(h ^ t);
        return h ? h : 1ULL;
    }
    // Fast unrolled head+tail hash over long German string bytes (handles 13..32B strings in 2-3 ops)
    const uint8_t* p = reinterpret_cast<const uint8_t*>(g.ptr + 4);
    size_t rem = g.len - 4;
    if (rem <= 16) {
        uint64_t w0 = 0, w1 = 0;
        if (rem >= 8) { std::memcpy(&w0, p, 8); std::memcpy(&w1, p + rem - 8, 8); }
        else { std::memcpy(&w0, p, rem); }
        h = warp_mix64(h ^ w0 ^ (w1 * 0x9e3779b97f4a7c15ULL));
        return h ? h : 1ULL;
    }
    while (rem >= 8) {
        uint64_t w = 0; std::memcpy(&w, p, 8);
        h = warp_mix64(h ^ w);
        p += 8; rem -= 8;
    }
    if (rem > 0) {
        uint64_t w = 0; std::memcpy(&w, p, rem);
        h = warp_mix64(h ^ w);
    }
    return h ? h : 1ULL;
}
static inline bool gs_starts_with(const GSView& g, const char* pfx, uint32_t plen, uint32_t pword, uint32_t pmask) {
    if (g.len < plen || ((g.prefix & pmask) != pword)) return false;
    if (plen <= 4) return true;
    if (g.len <= 12) return std::memcmp(g.inline_tail, pfx + 4, plen - 4) == 0;
    return std::memcmp(g.ptr + 4, pfx + 4, plen - 4) == 0;
}
static inline bool gs_disk_starts_with(const DiskGS& d, const char* blob, const char* pfx, uint32_t plen, uint32_t pword, uint32_t pmask) {
    if (d.len < plen || ((d.prefix & pmask) != pword)) return false;
    if (plen <= 4) return true;
    const char* tail = (d.len <= 12) ? d.inline_tail : (blob + d.offset + 4);
    uint32_t rem = plen - 4;
    if (rem == 1) return tail[0] == pfx[4];
    if (rem <= 8) {
        for (uint32_t i = 0; i < rem; ++i) if (tail[i] != pfx[4 + i]) return false;
        return true;
    }
    return std::memcmp(tail, pfx + 4, rem) == 0;
}
static inline const char* warp_memmem(const char* h, size_t hl, const char* n, size_t nl) {
    if (nl == 0) return h;
    if (hl < nl) return nullptr;
    const char* cur = h;
    const char* end = h + (hl - nl + 1);
    char c0 = n[0];
    while (cur < end) {
        const char* p = static_cast<const char*>(std::memchr(cur, static_cast<unsigned char>(c0), static_cast<size_t>(end - cur)));
        if (!p) return nullptr;
        if (nl == 1 || std::memcmp(p + 1, n + 1, nl - 1) == 0) return p;
        cur = p + 1;
    }
    return nullptr;
}
static inline bool gs_contains_1(const GSView& g, const char* s1, uint32_t l1) {
    if (g.len < l1) return false;
    char tbuf[12];
    const char* s = gs_bytes(g, tbuf);
    return warp_memmem(s, g.len, s1, l1) != nullptr;
}
static inline bool gs_contains_2(const GSView& g, const char* s1, uint32_t l1, const char* s2, uint32_t l2) {
    if (g.len < l1 + l2) return false;
    char tbuf[12];
    const char* s = gs_bytes(g, tbuf);
    const char* p1 = warp_memmem(s, g.len - l2, s1, l1);
    if (!p1) return false;
    const char* rem = p1 + l1;
    return warp_memmem(rem, static_cast<size_t>((s + g.len) - rem), s2, l2) != nullptr;
}
static inline bool gs_like(const GSView& g, const char* pat, uint32_t plen, bool ci) {
    char tbuf[12];
    const char* s = gs_bytes(g, tbuf);
    uint32_t slen = g.len;
    uint32_t si = 0, pi = 0, star_pi = UINT32_MAX, star_si = 0;
    while (si < slen) {
        if (pi < plen && pat[pi] == '%') { star_pi = pi++; star_si = si; }
        else if (pi < plen && (pat[pi] == '_' || (ci ? std::tolower(static_cast<unsigned char>(pat[pi])) == std::tolower(static_cast<unsigned char>(s[si])) : pat[pi] == s[si]))) { ++si; ++pi; }
        else if (star_pi != UINT32_MAX) { pi = star_pi + 1; si = ++star_si; }
        else return false;
    }
    while (pi < plen && pat[pi] == '%') ++pi;
    return pi == plen;
}
static inline GSView gs_make_owned(const char* src, uint32_t n) {
    GSView g; g.len = n; g.prefix = gs_pack4(src, n);
    if (n <= 12) { g.ptr = nullptr; if (n > 4) std::memcpy(g.inline_tail, src + 4, n - 4); }
    else { char* p = g_str_arena.alloc(n); std::memcpy(p, src, n); g.ptr = p; }
    return g;
}
static inline GSView gs_lower(const GSView& g) {
    char tbuf[12]; const char* s = gs_bytes(g, tbuf);
    char* p = (g.len <= 12) ? nullptr : g_str_arena.alloc(g.len);
    char loc[12]; char* dst = p ? p : loc;
    for (uint32_t i = 0; i < g.len; ++i) dst[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    return gs_lit(dst, g.len);
}
static inline GSView gs_upper(const GSView& g) {
    char tbuf[12]; const char* s = gs_bytes(g, tbuf);
    char* p = (g.len <= 12) ? nullptr : g_str_arena.alloc(g.len);
    char loc[12]; char* dst = p ? p : loc;
    for (uint32_t i = 0; i < g.len; ++i) dst[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[i])));
    return gs_lit(dst, g.len);
}
static inline GSView gs_trim(const GSView& g) {
    char tbuf[12]; const char* s = gs_bytes(g, tbuf);
    uint32_t lo = 0, hi = g.len;
    while (lo < hi && std::isspace(static_cast<unsigned char>(s[lo]))) ++lo;
    while (hi > lo && std::isspace(static_cast<unsigned char>(s[hi - 1]))) --hi;
    return gs_make_owned(s + lo, hi - lo);
}
static inline GSView gs_substr(const GSView& g, int32_t start1, int32_t cnt) {
    if (cnt <= 0) return GSView{};
    char tbuf[12]; const char* s = gs_bytes(g, tbuf);
    int64_t s0 = static_cast<int64_t>(start1) - 1;
    int64_t e0 = s0 + cnt;
    if (s0 < 0) s0 = 0;
    if (e0 > static_cast<int64_t>(g.len)) e0 = g.len;
    if (s0 >= e0) return GSView{};
    return gs_make_owned(s + s0, static_cast<uint32_t>(e0 - s0));
}
static inline GSView gs_concat(const GSView& a, const GSView& b) {
    if (a.len == 0) return b;
    if (b.len == 0) return a;
    uint32_t n = a.len + b.len;
    char ta[12], tb[12];
    const char* pa = gs_bytes(a, ta);
    const char* pb = gs_bytes(b, tb);
    char loc[12];
    char* dst = (n <= 12) ? loc : g_str_arena.alloc(n);
    std::memcpy(dst, pa, a.len);
    std::memcpy(dst + a.len, pb, b.len);
    return gs_lit(dst, n);
}
static inline GSView gs_from_num(double v) {
    char buf[64]; int n = std::snprintf(buf, sizeof(buf), "%.12g", v);
    return gs_make_owned(buf, n > 0 ? static_cast<uint32_t>(n) : 0U);
}
static inline int32_t gs_utf8_len(const GSView& g) {
    char tbuf[12]; const char* s = gs_bytes(g, tbuf);
    int32_t cnt = 0;
    for (uint32_t i = 0; i < g.len; ++i) {
        if ((static_cast<uint8_t>(s[i]) & 0xC0U) != 0x80U) ++cnt;
    }
    return cnt;
}
)";
        }
    }

    void emit_udfs_and_dicts() {
        for (const auto& u : p_.udfs_used) {
            out_ << u->emit_cpp() << "\n\n";
        }
        // Output column dictionary ranks & strings
        for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
            const auto& oc = p_.outputs[oi];
            if (oc.expr->dtype == WarpType::DICT_STRING && !oc.dict_values.empty()) {
                std::vector<int32_t> ord(oc.dict_values.size());
                std::iota(ord.begin(), ord.end(), 0);
                std::sort(ord.begin(), ord.end(), [&](int32_t a, int32_t b) {
                    return oc.dict_values[static_cast<size_t>(a)] < oc.dict_values[static_cast<size_t>(b)];
                });
                std::vector<int32_t> ranks(ord.size(), 0);
                for (size_t r = 0; r < ord.size(); ++r) ranks[static_cast<size_t>(ord[r])] = static_cast<int32_t>(r);
                out_ << "static const int32_t kDictRank_" << oi << "[] = {";
                for (size_t r = 0; r < ranks.size(); ++r) { if (r) out_ << ","; out_ << ranks[r]; }
                out_ << "};\nstatic const char* const kDictStr_" << oi << "[] = {";
                for (size_t r = 0; r < oc.dict_values.size(); ++r) { if (r) out_ << ","; out_ << "\"" << cpp_escape(oc.dict_values[r]) << "\""; }
                out_ << "};\nstatic constexpr int32_t kDictLen_" << oi << " = " << oc.dict_values.size() << ";\n";
            }
        }
        // Source dict_string tables when German strings are also used (for promoting dict_string -> GSView)
        if (uses_gs_) {
            int32_t did = 0;
            for (size_t s = 0; s < p_.cols_used_per_slot.size(); ++s) {
                for (const auto& cm : p_.cols_used_per_slot[s]) {
                    if (cm.dtype == WarpType::DICT_STRING && !cm.dict_values.empty()) {
                        std::string k = std::to_string(s) + "." + std::to_string(cm.index);
                        col_dict_table_id_[k] = did;
                        out_ << "static const char* const kColDictStr_" << did << "[] = {";
                        for (size_t r = 0; r < cm.dict_values.size(); ++r) {
                            if (r) out_ << ",";
                            out_ << "\"" << cpp_escape(cm.dict_values[r]) << "\"";
                        }
                        out_ << "};\n";
                        ++did;
                    }
                }
            }
        }
        out_ << "\n";
    }

    static std::string eq_expr(const std::string& a, const std::string& b, WarpType dt) {
        if (dt == WarpType::GERMAN_STRING) return "gs_eq(" + a + ", " + b + ")";
        return "(" + a + " == " + b + ")";
    }

    static std::string lt_expr(const std::string& a, const std::string& b, WarpType dt) {
        if (dt == WarpType::GERMAN_STRING) return "(gs_cmp(" + a + ", " + b + ") < 0)";
        return "(" + a + " < " + b + ")";
    }

    static std::string gt_expr(const std::string& a, const std::string& b, WarpType dt) {
        if (dt == WarpType::GERMAN_STRING) return "(gs_cmp(" + a + ", " + b + ") > 0)";
        return "(" + a + " > " + b + ")";
    }

    static void emit_hash_field(std::ostringstream& os, const std::string& expr, WarpType dt, const std::string& tag) {
        if (dt == WarpType::GERMAN_STRING) {
            os << "    h = warp_mix64(h ^ gs_hash(" << expr << "));\n";
        } else if (is_float(dt)) {
            os << "    uint64_t b" << tag << " = 0; double d" << tag << " = double(" << expr << "); std::memcpy(&b" << tag << ", &d" << tag << ", 8);\n";
            os << "    h = warp_mix64(h ^ b" << tag << ");\n";
        } else {
            os << "    h = warp_mix64(h ^ static_cast<uint64_t>(" << expr << "));\n";
        }
    }

    void emit_agg_structs() {
        if (!p_.group_keys.empty()) {
            out_ << "struct GroupKey {\n";
            for (size_t ki = 0; ki < p_.group_keys.size(); ++ki) {
                const auto& g = std::get<1>(p_.group_keys[ki]);
                out_ << "    " << cpp_type_name(g->dtype) << " k" << ki << "{};\n";
                if (g->nullable) out_ << "    uint8_t kv" << ki << " = 0;\n";
            }
            out_ << "    bool operator==(const GroupKey& o) const {\n        return ";
            for (size_t ki = 0; ki < p_.group_keys.size(); ++ki) {
                if (ki > 0) out_ << " && ";
                const auto& g = std::get<1>(p_.group_keys[ki]);
                std::string eq = eq_expr("k" + std::to_string(ki), "o.k" + std::to_string(ki), g->dtype);
                if (g->nullable) out_ << "(kv" << ki << " == o.kv" << ki << " && (!kv" << ki << " || " << eq << "))";
                else out_ << eq;
            }
            out_ << ";\n    }\n};\n";
            out_ << "static inline uint64_t hash_group_key(const GroupKey& g) {\n    uint64_t h = 0x517cc1b727220a95ULL;\n";
            for (size_t ki = 0; ki < p_.group_keys.size(); ++ki) {
                const auto& g = std::get<1>(p_.group_keys[ki]);
                emit_hash_field(out_, "g.k" + std::to_string(ki), g->dtype, std::to_string(ki));
                if (g->nullable) out_ << "    h = warp_mix64(h ^ uint64_t(g.kv" << ki << "));\n";
            }
            out_ << "    return h ? h : 1ULL;\n}\n\n";
        }

        bool has_cd = false;
        for (const auto& a : p_.aggregates) if (a.func == "COUNT_DISTINCT") has_cd = true;

        out_ << "struct AggState {\n";
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            if (a.func == "COUNT_STAR" || a.func == "COUNT") {
                out_ << "    int64_t a" << ai << " = 0;\n";
            } else if (a.func == "SUM") {
                out_ << "    " << cpp_type_name(a.dtype) << " a" << ai << " = 0;\n    uint8_t a" << ai << "_has = 0;\n";
            } else if (a.func == "AVG") {
                out_ << "    double a" << ai << "_sum = 0.0;\n    int64_t a" << ai << "_cnt = 0;\n";
            } else if (a.func == "MIN") {
                out_ << "    " << cpp_type_name(a.dtype) << " a" << ai << " = " << init_min_val(a.dtype) << ";\n    uint8_t a" << ai << "_has = 0;\n";
            } else if (a.func == "MAX") {
                out_ << "    " << cpp_type_name(a.dtype) << " a" << ai << " = " << init_max_val(a.dtype) << ";\n    uint8_t a" << ai << "_has = 0;\n";
            } else if (a.func == "COUNT_DISTINCT") {
                out_ << "    std::vector<" << cpp_type_name(a.arg->dtype) << "> a" << ai << "_vals;\n    int64_t a" << ai << " = 0;\n";
            }
        }
        out_ << "    void merge(const AggState& o) {\n";
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            std::string id = std::to_string(ai);
            if (a.func == "COUNT_STAR" || a.func == "COUNT") {
                out_ << "        a" << id << " += o.a" << id << ";\n";
            } else if (a.func == "SUM") {
                out_ << "        if (o.a" << id << "_has) { a" << id << " += o.a" << id << "; a" << id << "_has = 1; }\n";
            } else if (a.func == "AVG") {
                out_ << "        a" << id << "_sum += o.a" << id << "_sum; a" << id << "_cnt += o.a" << id << "_cnt;\n";
            } else if (a.func == "MIN") {
                out_ << "        if (o.a" << id << "_has) { if (!a" << id << "_has || " << lt_expr("o.a" + id, "a" + id, a.dtype) << ") a" << id << " = o.a" << id << "; a" << id << "_has = 1; }\n";
            } else if (a.func == "MAX") {
                out_ << "        if (o.a" << id << "_has) { if (!a" << id << "_has || " << gt_expr("o.a" + id, "a" + id, a.dtype) << ") a" << id << " = o.a" << id << "; a" << id << "_has = 1; }\n";
            } else if (a.func == "COUNT_DISTINCT") {
                out_ << "        a" << id << "_vals.insert(a" << id << "_vals.end(), o.a" << id << "_vals.begin(), o.a" << id << "_vals.end());\n";
            }
        }
        out_ << "    }\n";
        if (has_cd) {
            out_ << "    void finalize() {\n";
            for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
                const auto& a = p_.aggregates[ai];
                if (a.func == "COUNT_DISTINCT") {
                    out_ << "        auto& v" << ai << " = a" << ai << "_vals;\n";
                    if (a.arg->dtype == WarpType::GERMAN_STRING) {
                        out_ << "        std::sort(v" << ai << ".begin(), v" << ai << ".end(), [](const GSView& x, const GSView& y){ return gs_cmp(x,y) < 0; });\n";
                        out_ << "        a" << ai << " = static_cast<int64_t>(std::unique(v" << ai << ".begin(), v" << ai << ".end(), [](const GSView& x, const GSView& y){ return gs_eq(x,y); }) - v" << ai << ".begin());\n";
                    } else {
                        out_ << "        std::sort(v" << ai << ".begin(), v" << ai << ".end());\n";
                        out_ << "        a" << ai << " = static_cast<int64_t>(std::unique(v" << ai << ".begin(), v" << ai << ".end()) - v" << ai << ".begin());\n";
                    }
                }
            }
            out_ << "    }\n";
        }
        out_ << "};\n\n";

        if (!p_.group_keys.empty()) {
            out_ << R"(struct FlatGroupMap {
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
    __attribute__((noinline)) void grow() {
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
)";
            if (p_.use_radix_agg) {
                if (use_radix_rle()) {
                    out_ << "struct RadixItem {\n    uint64_t hash;\n    GroupKey key;\n    AggState val;\n};\n\n";
                } else {
                    out_ << "struct RadixItem {\n    uint64_t hash;\n    GroupKey key;\n";
                    for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
                        const auto& a = p_.aggregates[ai];
                        if (a.arg) {
                            out_ << "    " << cpp_type_name(a.arg->dtype) << " v" << ai << "{};\n";
                            if (a.arg->nullable) out_ << "    uint8_t vv" << ai << " = 0;\n";
                        }
                    }
                    out_ << "};\n\n";
                }
            }
        }
    }

    static bool is_dense_asof(const JoinStep& js, int64_t& alo, int64_t& ahi) {
        if (js.build_keys.size() != 1 || !is_integer(js.key_types[0]) || js.build_keys[0]->kind != ExprIR::Kind::ColRef) return false;
        const auto& bcm = js.build_table->columns[static_cast<size_t>(js.build_keys[0]->col_index)];
        bool any = false;
        for (const auto& z : bcm.zone_maps) {
            if (z.has_bounds && !z.is_float) {
                if (!any) { alo = z.min_i; ahi = z.max_i; any = true; }
                else { if (z.min_i < alo) alo = z.min_i; if (z.max_i > ahi) ahi = z.max_i; }
            }
        }
        return any && ahi >= alo && (ahi - alo + 1) <= 262144;
    }

    bool use_radix_rle() const {
        return p_.group_keys.size() == 1 && is_integer(std::get<1>(p_.group_keys[0])->dtype);
    }

    bool is_inverted_semi() const {
        if (p_.joins.size() != 1 || p_.has_windows || p_.post_join_filter || !p_.probe_filter) return false;
        const auto& j0 = p_.joins[0];
        return j0.join_type == "SEMI" && !j0.post_filter && !j0.perfect_join_range.has_value()
            && j0.build_table && p_.probe_table
            && p_.probe_table->num_rows >= 65536
            && j0.build_table->num_rows > p_.probe_table->num_rows * 2;
    }

    bool is_parallel_join_build(const JoinStep& js) const {
        return !js.perfect_join_range.has_value()
            && js.join_type != "CROSS"
            && js.join_type != "ASOF"
            && js.join_type != "LEFT_ASOF"
            && js.build_table
            && js.build_table->num_rows >= 65536;
    }

    bool is_semi_anti_dedup(const JoinStep& js) const {
        if (is_inverted_semi()) return false;
        return (js.join_type == "SEMI" || js.join_type == "ANTI") && !js.post_filter;
    }

    void emit_join_structs() {
        for (size_t j = 0; j < p_.joins.size(); ++j) {
            const auto& js = p_.joins[j];
            std::string jid = std::to_string(j);
            if (js.join_type == "CROSS") continue;

            if (js.join_type == "ASOF" || js.join_type == "LEFT_ASOF") {
                std::string asof_ct = cpp_type_name(js.asof_type);
                out_ << "struct AsofEntry_" << jid << " { " << asof_ct << " ts; int32_t row_id; };\n";
                int64_t alo = 0, ahi = 0;
                bool dense_asof = is_dense_asof(js, alo, ahi);
                if (!js.key_types.empty() && !dense_asof) {
                    out_ << "struct JoinKey_" << jid << " {\n";
                    for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
                        out_ << "    " << cpp_type_name(js.key_types[ki]) << " k" << ki << "{};\n";
                    }
                    out_ << "    bool operator==(const JoinKey_" << jid << "& o) const { return ";
                    for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
                        if (ki) out_ << " && ";
                        out_ << eq_expr("k" + std::to_string(ki), "o.k" + std::to_string(ki), js.key_types[ki]);
                    }
                    out_ << "; }\n};\n";
                    out_ << "static inline uint64_t hash_join_key_" << jid << "(const JoinKey_" << jid << "& g) {\n    uint64_t h = 0x9e3779b97f4a7c15ULL;\n";
                    for (size_t ki = 0; ki < js.key_types.size(); ++ki) emit_hash_field(out_, "g.k" + std::to_string(ki), js.key_types[ki], jid + "_" + std::to_string(ki));
                    out_ << "    return h ? h : 1ULL;\n}\n";
                }
                if (dense_asof) {
                    out_ << "static constexpr int64_t kAsofLo_" << jid << " = " << alo << "LL;\n";
                    out_ << "static constexpr uint64_t kAsofSpan_" << jid << " = " << (ahi - alo + 1) << "ULL;\n";
                    out_ << "struct AsofTable_" << jid << " {\n"
                         << "    static constexpr bool kDense = true;\n"
                         << "    std::vector<uint32_t> offsets;\n"
                         << "    std::vector<AsofEntry_" << jid << "> entries;\n"
                         << "    void finalize(unsigned nthreads) {\n"
                         << "        std::atomic<size_t> next_b{0};\n"
                         << "        auto sw = [&](unsigned) {\n"
                         << "            for (;;) {\n"
                         << "                size_t b = next_b.fetch_add(1, std::memory_order_relaxed);\n"
                         << "                if (b >= kAsofSpan_" << jid << ") break;\n"
                         << "                uint32_t lo = offsets[b], hi = offsets[b + 1];\n"
                         << "                if (hi - lo > 1) {\n"
                         << "                    auto* p0 = entries.data() + lo;\n"
                         << "                    auto* p1 = entries.data() + hi;\n"
                         << "                    auto cmp = [](const AsofEntry_" << jid << "& a, const AsofEntry_" << jid << "& b){ return a.ts < b.ts; };\n"
                         << "                    if (!std::is_sorted(p0, p1, cmp)) std::sort(p0, p1, cmp);\n"
                         << "                }\n"
                         << "            }\n"
                         << "        };\n"
                         << "        warp_parallel(nthreads, sw);\n"
                         << "    }\n"
                         << "    inline int32_t find_match(int64_t key, " << asof_ct << " pts) const {\n"
                         << "        uint64_t u = static_cast<uint64_t>(key - kAsofLo_" << jid << ");\n"
                         << "        if (u >= kAsofSpan_" << jid << ") return -1;\n"
                         << "        uint32_t lo = offsets[u], hi = offsets[u + 1];\n"
                         << "        if (lo == hi) return -1;\n"
                         << "        return bsearch_slice(entries.data() + lo, hi - lo, pts);\n"
                         << "    }\n";
                } else if (js.key_types.empty()) {
                    out_ << "struct AsofTable_" << jid << " {\n"
                         << "    static constexpr bool kDense = false;\n"
                         << "    static constexpr bool kNoKey = true;\n"
                         << "    std::vector<AsofEntry_" << jid << "> all;\n"
                         << "    void init(size_t est) { all.reserve(est); }\n"
                         << "    inline void insert(" << asof_ct << " ts, int32_t row_id) { all.push_back({ts, row_id}); }\n"
                         << "    void finalize(unsigned) {\n"
                         << "        auto cmp = [](const AsofEntry_" << jid << "& a, const AsofEntry_" << jid << "& b){ return a.ts < b.ts; };\n"
                         << "        if (!std::is_sorted(all.begin(), all.end(), cmp)) std::sort(all.begin(), all.end(), cmp);\n"
                         << "    }\n"
                         << "    inline int32_t find_match(" << asof_ct << " pts) const {\n"
                         << "        if (all.empty()) return -1;\n"
                         << "        return bsearch_slice(all.data(), all.size(), pts);\n"
                         << "    }\n";
                } else {
                    out_ << "struct AsofTable_" << jid << " {\n"
                         << "    static constexpr bool kDense = false;\n"
                         << "    struct Slot { uint64_t hash = 0; JoinKey_" << jid << " key{}; int32_t bid = -1; };\n"
                         << "    std::vector<Slot> slots;\n"
                         << "    std::vector<std::vector<AsofEntry_" << jid << ">> buckets;\n"
                         << "    size_t mask = 0, count = 0;\n"
                         << "    void init(size_t est) { size_t c = 64; while (c < est + 64) c <<= 1; slots.resize(c); mask = c - 1; }\n"
                         << "    __attribute__((noinline)) void grow() {\n"
                         << "        size_t nc = slots.size() * 2; std::vector<Slot> ns(nc); size_t nm = nc - 1;\n"
                         << "        for (auto& s : slots) { if (!s.hash) continue; size_t i = s.hash & nm; while (ns[i].hash) i = (i + 1) & nm; ns[i] = s; }\n"
                         << "        slots.swap(ns); mask = nm;\n"
                         << "    }\n"
                         << "    inline void insert(const JoinKey_" << jid << "& k, uint64_t h, " << asof_ct << " ts, int32_t row_id) {\n"
                         << "        if ((count + 1) * 10 >= slots.size() * 7) grow();\n"
                         << "        size_t idx = h & mask;\n"
                         << "        while (true) {\n"
                         << "            if (!slots[idx].hash) {\n"
                         << "                slots[idx].hash = h; slots[idx].key = k; slots[idx].bid = static_cast<int32_t>(buckets.size()); ++count;\n"
                         << "                buckets.emplace_back(); buckets.back().push_back({ts, row_id}); return;\n"
                         << "            }\n"
                         << "            if (slots[idx].hash == h && slots[idx].key == k) { buckets[slots[idx].bid].push_back({ts, row_id}); return; }\n"
                         << "            idx = (idx + 1) & mask;\n"
                         << "        }\n"
                         << "    }\n"
                         << "    void finalize(unsigned nthreads) {\n"
                         << "        std::atomic<size_t> next_b{0};\n"
                         << "        auto sw = [&](unsigned) {\n"
                         << "            for (;;) {\n"
                         << "                size_t b = next_b.fetch_add(1, std::memory_order_relaxed);\n"
                         << "                if (b >= buckets.size()) break;\n"
                         << "                auto& v = buckets[b];\n"
                         << "                if (v.size() > 1) {\n"
                         << "                    auto cmp = [](const AsofEntry_" << jid << "& a, const AsofEntry_" << jid << "& b){ return a.ts < b.ts; };\n"
                         << "                    if (!std::is_sorted(v.begin(), v.end(), cmp)) std::sort(v.begin(), v.end(), cmp);\n"
                         << "                }\n"
                         << "            }\n"
                         << "        };\n"
                         << "        warp_parallel(nthreads, sw);\n"
                         << "    }\n"
                         << "    inline int32_t find_match(const JoinKey_" << jid << "& k, uint64_t h, " << asof_ct << " pts) const {\n"
                         << "        size_t idx = h & mask;\n"
                         << "        while (slots[idx].hash) {\n"
                         << "            if (slots[idx].hash == h && slots[idx].key == k) { const auto& v = buckets[slots[idx].bid]; return bsearch_slice(v.data(), v.size(), pts); }\n"
                         << "            idx = (idx + 1) & mask;\n"
                         << "        }\n"
                         << "        return -1;\n"
                         << "    }\n";
                }
                // Shared binary search helper matching DuckDB ASOF semantics:
                //   >= : largest build_ts <= probe_ts  (upper_bound - 1)
                //   >  : largest build_ts <  probe_ts  (lower_bound - 1)
                //   <= : smallest build_ts >= probe_ts (lower_bound)
                //   <  : smallest build_ts >  probe_ts (upper_bound)
                out_ << "    static inline int32_t bsearch_slice(const AsofEntry_" << jid << "* v, size_t n, " << asof_ct << " pts) {\n"
                     << "        size_t lo = 0, hi = n;\n";
                if (js.asof_op == ">=" || js.asof_op == "<") {
                    // upper_bound: first index with v[m].ts > pts
                    out_ << "        while (lo < hi) { size_t m = lo + ((hi - lo) >> 1); if (v[m].ts <= pts) lo = m + 1; else hi = m; }\n";
                    if (js.asof_op == ">=") out_ << "        return (lo == 0) ? -1 : v[lo - 1].row_id;\n";
                    else out_ << "        return (lo >= n) ? -1 : v[lo].row_id;\n";
                } else {
                    // lower_bound: first index with v[m].ts >= pts
                    out_ << "        while (lo < hi) { size_t m = lo + ((hi - lo) >> 1); if (v[m].ts < pts) lo = m + 1; else hi = m; }\n";
                    if (js.asof_op == ">") out_ << "        return (lo == 0) ? -1 : v[lo - 1].row_id;\n";
                    else out_ << "        return (lo >= n) ? -1 : v[lo].row_id;\n";
                }
                out_ << "    }\n};\n\n";
                continue;
            }

            if (js.perfect_join_range.has_value()) {
                int64_t jlo = js.perfect_join_range->first;
                uint64_t jspan = static_cast<uint64_t>(js.perfect_join_range->second - jlo + 1);
                out_ << "static constexpr int64_t kJoinLo_" << jid << " = " << jlo << "LL;\n";
                out_ << "static constexpr uint64_t kJoinSpan_" << jid << " = " << jspan << "ULL;\n";
                out_ << "struct PerfectJoinTable_" << jid << " {\n"
                     << "    std::vector<uint64_t> bits;\n"
                     << "    std::vector<uint32_t> offsets;\n"
                     << "    std::vector<int32_t> row_ids;\n"
                     << "    inline int bit_contains(uint64_t u) const {\n"
                     << "        uint64_t us = (u < kJoinSpan_" << jid << ") ? u : 0ULL;\n"
                     << "        return int(u < kJoinSpan_" << jid << ") & int((bits[us >> 6] >> (us & 63)) & 1ULL);\n"
                     << "    }\n"
                     << "    inline bool contains_key(int64_t key) const {\n"
                     << "        return bit_contains(static_cast<uint64_t>(key - kJoinLo_" << jid << ")) != 0;\n"
                     << "    }\n"
                     << "};\n\n";
                continue;
            }

            // General Hash Join table with Bloom filter (64-partition parallel build for >= 64K build tables)
            out_ << "struct JoinKey_" << jid << " {\n";
            for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
                out_ << "    " << cpp_type_name(js.key_types[ki]) << " k" << ki << "{};\n";
            }
            out_ << "    bool operator==(const JoinKey_" << jid << "& o) const { return ";
            for (size_t ki = 0; ki < js.key_types.size(); ++ki) {
                if (ki) out_ << " && ";
                out_ << eq_expr("k" + std::to_string(ki), "o.k" + std::to_string(ki), js.key_types[ki]);
            }
            out_ << "; }\n};\n";
            out_ << "static inline uint64_t hash_join_key_" << jid << "(const JoinKey_" << jid << "& g) {\n    uint64_t h = 0x9e3779b97f4a7c15ULL;\n";
            for (size_t ki = 0; ki < js.key_types.size(); ++ki) emit_hash_field(out_, "g.k" + std::to_string(ki), js.key_types[ki], jid + "_" + std::to_string(ki));
            out_ << "    return h ? h : 1ULL;\n}\n";
            bool dedup = is_semi_anti_dedup(js);
            bool inv_s = (j == 0 && is_inverted_semi());
            if (is_parallel_join_build(js) || inv_s) {
                out_ << "struct JoinBuildTable_" << jid << " {\n"
                     << "    static constexpr size_t kJParts = 64;\n"
                     << "    struct Bucket { uint64_t hash = 0; JoinKey_" << jid << " key{}; int32_t head = -1; };\n"
                     << "    struct Part {\n"
                     << "        std::vector<Bucket> buckets; std::vector<int32_t> row_ids; std::vector<int32_t> next_node; std::vector<uint64_t> bloom;\n";
                if (inv_s) out_ << "        std::atomic<uint8_t>* matched = nullptr;\n        ~Part() { delete[] matched; }\n";
                out_ << "        size_t mask = 0, bloom_mask = 0; uint64_t use_bloom = 0;\n"
                     << "        void init(size_t est_rows, bool enable_bloom) {\n"
                     << "            use_bloom = enable_bloom ? 1ULL : 0ULL;\n";
                if (inv_s) out_ << "            delete[] matched; matched = est_rows ? new std::atomic<uint8_t>[est_rows]() : nullptr;\n";
                out_ << "            if (est_rows == 0) { buckets.resize(1); mask = 0; if (enable_bloom) { bloom.assign(1, 0ULL); bloom_mask = 0; } return; }\n"
                     << "            size_t cap = 64; while (cap < est_rows + (est_rows >> 1) + 64) cap <<= 1;\n"
                     << "            buckets.resize(cap); mask = cap - 1; row_ids.reserve(est_rows); next_node.reserve(est_rows);\n"
                     << "            if (enable_bloom) { size_t bw = 64; while (bw * 64 < est_rows * 12 + 1024) bw <<= 1; bloom.assign(bw, 0ULL); bloom_mask = bw - 1; }\n"
                     << "        }\n"
                     << "        inline void insert(const JoinKey_" << jid << "& k, uint64_t h, int32_t row_id) {\n"
                     << "            if (use_bloom) { uint64_t w = (h >> 16) & bloom_mask; uint64_t m = (1ULL << (h & 63)) | (1ULL << ((h >> 6) & 63)); bloom[w] |= m; }\n"
                     << "            size_t idx = h & mask;\n"
                     << "            while (true) {\n"
                     << "                if (!buckets[idx].hash) {\n"
                     << "                    int32_t node = static_cast<int32_t>(row_ids.size()); row_ids.push_back(row_id); next_node.push_back(-1);\n"
                     << "                    buckets[idx].hash = h; buckets[idx].key = k; buckets[idx].head = node; return;\n"
                     << "                }\n"
                     << "                if (buckets[idx].hash == h && buckets[idx].key == k) {\n"
                     << (dedup ? "                    return;\n"
                               : "                    int32_t node = static_cast<int32_t>(row_ids.size()); row_ids.push_back(row_id); next_node.push_back(buckets[idx].head); buckets[idx].head = node; return;\n")
                     << "                }\n"
                     << "                idx = (idx + 1) & mask;\n"
                     << "            }\n"
                     << "        }\n"
                     << "        inline int bloom_may_contain(uint64_t h) const {\n"
                     << "            if (!use_bloom) return 1;\n"
                     << "            uint64_t w = (h >> 16) & bloom_mask; uint64_t m = (1ULL << (h & 63)) | (1ULL << ((h >> 6) & 63));\n"
                     << "            return ((bloom[w] & m) == m) ? 1 : 0;\n"
                     << "        }\n"
                     << "        inline int32_t find_head_no_bloom(const JoinKey_" << jid << "& k, uint64_t h) const {\n"
                     << "            size_t idx = h & mask;\n"
                     << "            while (buckets[idx].hash) { if (buckets[idx].hash == h && buckets[idx].key == k) return buckets[idx].head; idx = (idx + 1) & mask; }\n"
                     << "            return -1;\n"
                     << "        }\n"
                     << "        inline int32_t find_head(const JoinKey_" << jid << "& k, uint64_t h) const {\n"
                     << "            if (!bloom_may_contain(h)) return -1;\n"
                     << "            return find_head_no_bloom(k, h);\n"
                     << "        }\n";
                if (inv_s) {
                    out_ << "        inline void mark_all(const JoinKey_" << jid << "& k, uint64_t h) const {\n"
                         << "            if (!bloom_may_contain(h)) return;\n"
                         << "            int32_t c = find_head_no_bloom(k, h);\n"
                         << "            while (c >= 0) {\n"
                         << "                if (!matched[static_cast<size_t>(c)].load(std::memory_order_relaxed)) matched[static_cast<size_t>(c)].store(1, std::memory_order_relaxed);\n"
                         << "                c = next_node[static_cast<size_t>(c)];\n"
                         << "            }\n"
                         << "        }\n";
                }
                out_ << "    };\n"
                     << "    Part parts[kJParts];\n"
                     << "};\n\n";
            } else {
                out_ << "struct JoinBuildTable_" << jid << " {\n"
                     << "    struct Bucket { uint64_t hash = 0; JoinKey_" << jid << " key{}; int32_t head = -1; };\n"
                     << "    std::vector<Bucket> buckets; std::vector<int32_t> row_ids; std::vector<int32_t> next_node; std::vector<uint64_t> bloom;\n"
                     << "    size_t mask = 0, bloom_mask = 0; uint64_t use_bloom = 0;\n"
                     << "    void init(size_t est_rows, bool enable_bloom) {\n"
                     << "        size_t cap = 64; while (cap < est_rows * 2 + 64) cap <<= 1;\n"
                     << "        buckets.resize(cap); mask = cap - 1; row_ids.reserve(est_rows); next_node.reserve(est_rows); use_bloom = enable_bloom ? 1ULL : 0ULL;\n"
                     << "        if (enable_bloom) { size_t bw = 64; while (bw * 64 < est_rows * 12 + 1024) bw <<= 1; bloom.assign(bw, 0ULL); bloom_mask = bw - 1; }\n"
                     << "    }\n"
                     << "    inline void insert(const JoinKey_" << jid << "& k, uint64_t h, int32_t row_id) {\n"
                     << "        if (use_bloom) { uint64_t w = (h >> 16) & bloom_mask; uint64_t m = (1ULL << (h & 63)) | (1ULL << ((h >> 6) & 63)); bloom[w] |= m; }\n"
                     << "        size_t idx = h & mask;\n"
                     << "        while (true) {\n"
                     << "            if (!buckets[idx].hash) { int32_t node = static_cast<int32_t>(row_ids.size()); row_ids.push_back(row_id); next_node.push_back(-1); buckets[idx].hash = h; buckets[idx].key = k; buckets[idx].head = node; return; }\n"
                     << "            if (buckets[idx].hash == h && buckets[idx].key == k) {\n"
                     << (dedup ? "                return;\n"
                               : "                int32_t node = static_cast<int32_t>(row_ids.size()); row_ids.push_back(row_id); next_node.push_back(buckets[idx].head); buckets[idx].head = node; return;\n")
                     << "            }\n"
                     << "            idx = (idx + 1) & mask;\n"
                     << "        }\n"
                     << "    }\n"
                     << "    inline int bloom_may_contain(uint64_t h) const {\n"
                     << "        if (!use_bloom) return 1;\n"
                     << "        uint64_t w = (h >> 16) & bloom_mask; uint64_t m = (1ULL << (h & 63)) | (1ULL << ((h >> 6) & 63));\n"
                     << "        return ((bloom[w] & m) == m) ? 1 : 0;\n"
                     << "    }\n"
                     << "    inline int32_t find_head_no_bloom(const JoinKey_" << jid << "& k, uint64_t h) const {\n"
                     << "        size_t idx = h & mask;\n"
                     << "        while (buckets[idx].hash) { if (buckets[idx].hash == h && buckets[idx].key == k) return buckets[idx].head; idx = (idx + 1) & mask; }\n"
                     << "        return -1;\n"
                     << "    }\n"
                     << "    inline int32_t find_head(const JoinKey_" << jid << "& k, uint64_t h) const {\n"
                     << "        if (!bloom_may_contain(h)) return -1;\n"
                     << "        return find_head_no_bloom(k, h);\n"
                     << "    }\n"
                     << "};\n\n";
            }
        }
    }

    void emit_window_structs() {
        // WinRow stores base row indices (per table slot) + evaluated window inputs/results
        out_ << "struct WinRow {\n";
        out_ << "    int64_t r0 = 0;\n";
        for (size_t j = 0; j < p_.joins.size(); ++j) {
            out_ << "    int64_t r" << (j + 1) << " = -1;\n";
        }
        for (size_t wi = 0; wi < p_.windows.size(); ++wi) {
            const auto& ws = p_.windows[wi];
            out_ << "    " << cpp_type_name(ws.dtype) << " w" << wi << "{};\n";
            if (ws.nullable) out_ << "    uint8_t wv" << wi << " = 0;\n";
            // Store pre-evaluated partition keys, order keys, and arg for fast sorting & zero re-eval
            for (size_t pi = 0; pi < ws.partition_by.size(); ++pi) {
                out_ << "    " << cpp_type_name(ws.partition_by[pi]->dtype) << " wp" << wi << "_" << pi << "{};\n";
                if (ws.partition_by[pi]->nullable) out_ << "    uint8_t wpv" << wi << "_" << pi << " = 0;\n";
            }
            for (size_t oi = 0; oi < ws.order_by.size(); ++oi) {
                out_ << "    " << cpp_type_name(ws.order_by[oi].expr->dtype) << " wo" << wi << "_" << oi << "{};\n";
                if (ws.order_by[oi].expr->nullable) out_ << "    uint8_t wov" << wi << "_" << oi << " = 0;\n";
            }
            if (ws.arg) {
                out_ << "    " << cpp_type_name(ws.arg->dtype) << " wa" << wi << "{};\n";
                if (ws.arg->nullable) out_ << "    uint8_t wav" << wi << " = 0;\n";
            }
            if (ws.default_expr) {
                out_ << "    " << cpp_type_name(ws.default_expr->dtype) << " wd" << wi << "{};\n";
                if (ws.default_expr->nullable) out_ << "    uint8_t wdv" << wi << " = 0;\n";
            }
        }
        out_ << "};\n\n";
    }

    void emit_output_row_struct() {
        out_ << "struct OutputRow {\n";
        for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
            out_ << "    " << cpp_type_name(p_.outputs[oi].expr->dtype) << " c" << oi << "{};\n";
            if (p_.outputs[oi].expr->nullable) out_ << "    uint8_t v" << oi << " = 1;\n";
        }
        out_ << "};\n";

        if (p_.distinct) {
            out_ << "static inline bool out_row_eq(const OutputRow& a, const OutputRow& b) {\n    return ";
            bool first = true;
            for (size_t oi : visible_out_indices_) {
                if (!first) out_ << " && ";
                first = false;
                const auto& oc = p_.outputs[oi];
                std::string eq = eq_expr("a.c" + std::to_string(oi), "b.c" + std::to_string(oi), oc.expr->dtype);
                if (oc.expr->nullable) out_ << "(a.v" << oi << " == b.v" << oi << " && (!a.v" << oi << " || " << eq << "))";
                else out_ << eq;
            }
            if (first) out_ << "true";
            out_ << ";\n}\nstatic inline uint64_t out_row_hash(const OutputRow& r) {\n    uint64_t h = 0x2545f4914f6cdd1dULL;\n";
            for (size_t oi : visible_out_indices_) {
                const auto& oc = p_.outputs[oi];
                emit_hash_field(out_, "r.c" + std::to_string(oi), oc.expr->dtype, "o" + std::to_string(oi));
                if (oc.expr->nullable) out_ << "    h = warp_mix64(h ^ uint64_t(r.v" << oi << "));\n";
            }
            out_ << "    return h ? h : 1ULL;\n}\n";
        }

        if (!p_.order_by.empty()) {
            out_ << "struct OutputRowLess {\n    inline bool operator()(const OutputRow& a, const OutputRow& b) const {\n";
            for (const auto& o : p_.order_by) {
                int32_t ci = o.col_index;
                const auto& col = p_.outputs[static_cast<size_t>(ci)];
                std::string ind = "        ";
                if (col.expr->nullable) {
                    out_ << "        if (a.v" << ci << " != b.v" << ci << ") return " << (o.nulls_first ? ("a.v" + std::to_string(ci) + " == 0") : ("a.v" + std::to_string(ci) + " != 0")) << ";\n";
                    out_ << "        if (a.v" << ci << ") {\n";
                    ind = "            ";
                }
                if (col.expr->dtype == WarpType::DICT_STRING && !col.dict_values.empty()) {
                    out_ << ind << "int32_t ra_" << ci << " = (a.c" << ci << " >= 0 && a.c" << ci << " < kDictLen_" << ci << ") ? kDictRank_" << ci << "[a.c" << ci << "] : a.c" << ci << ";\n";
                    out_ << ind << "int32_t rb_" << ci << " = (b.c" << ci << " >= 0 && b.c" << ci << " < kDictLen_" << ci << ") ? kDictRank_" << ci << "[b.c" << ci << "] : b.c" << ci << ";\n";
                    out_ << ind << "if (ra_" << ci << " != rb_" << ci << ") return ra_" << ci << " " << (o.desc ? ">" : "<") << " rb_" << ci << ";\n";
                } else if (col.expr->dtype == WarpType::GERMAN_STRING) {
                    out_ << ind << "int cmp_" << ci << " = gs_cmp(a.c" << ci << ", b.c" << ci << ");\n";
                    out_ << ind << "if (cmp_" << ci << " != 0) return cmp_" << ci << " " << (o.desc ? "> 0" : "< 0") << ";\n";
                } else {
                    out_ << ind << "if (a.c" << ci << " != b.c" << ci << ") return a.c" << ci << " " << (o.desc ? ">" : "<") << " b.c" << ci << ";\n";
                }
                if (col.expr->nullable) out_ << "        }\n";
            }
            out_ << "        return false;\n    }\n};\n";
        }
        out_ << "\n";
    }

    void emit_agg_update_lines(std::vector<std::string>& stmts, const std::string& target_var, const std::string& ind) {
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            std::string aid = std::to_string(ai);
            if (a.func == "COUNT_STAR") { stmts.push_back(ind + target_var + ".a" + aid + " += 1;"); continue; }
            std::vector<std::string> sub;
            auto [av, aok] = emit_expr(a.arg, sub);
            for (const auto& s : sub) stmts.push_back(ind + s);
            std::string in2 = ind;
            if (aok != "true") { stmts.push_back(ind + "if (" + aok + ") {"); in2 = ind + "    "; }
            if (a.func == "COUNT") {
                stmts.push_back(in2 + target_var + ".a" + aid + " += 1;");
            } else if (a.func == "SUM") {
                stmts.push_back(in2 + target_var + ".a" + aid + " += static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ");");
                stmts.push_back(in2 + target_var + ".a" + aid + "_has = 1;");
            } else if (a.func == "AVG") {
                stmts.push_back(in2 + target_var + ".a" + aid + "_sum += double(" + av + ");");
                stmts.push_back(in2 + target_var + ".a" + aid + "_cnt += 1;");
            } else if (a.func == "MIN") {
                std::string v = fresh("mn");
                std::string cv = (a.dtype == WarpType::GERMAN_STRING) ? av : ("static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ")");
                stmts.push_back(in2 + std::string(cpp_type_name(a.dtype)) + " " + v + " = " + cv + ";");
                stmts.push_back(in2 + "if (!" + target_var + ".a" + aid + "_has || " + lt_expr(v, target_var + ".a" + aid, a.dtype) + ") { " + target_var + ".a" + aid + " = " + v + "; " + target_var + ".a" + aid + "_has = 1; }");
            } else if (a.func == "MAX") {
                std::string v = fresh("mx");
                std::string cv = (a.dtype == WarpType::GERMAN_STRING) ? av : ("static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + ")");
                stmts.push_back(in2 + std::string(cpp_type_name(a.dtype)) + " " + v + " = " + cv + ";");
                stmts.push_back(in2 + "if (!" + target_var + ".a" + aid + "_has || " + gt_expr(v, target_var + ".a" + aid, a.dtype) + ") { " + target_var + ".a" + aid + " = " + v + "; " + target_var + ".a" + aid + "_has = 1; }");
            } else if (a.func == "COUNT_DISTINCT") {
                std::string cv = (a.arg->dtype == WarpType::GERMAN_STRING) ? av : ("static_cast<" + std::string(cpp_type_name(a.arg->dtype)) + ">(" + av + ")");
                stmts.push_back(in2 + target_var + ".a" + aid + "_vals.push_back(" + cv + ");");
            }
            if (aok != "true") stmts.push_back(ind + "}");
        }
    }

    void emit_build_semi_checks(const JoinStep& js, int32_t slot, const std::string& ind) {
        for (size_t bi = 0; bi < js.build_semi_checks.size(); ++bi) {
            const auto& bsc = js.build_semi_checks[bi];
            int32_t tj = bsc.target_join_idx;
            const auto& tjs = p_.joins[static_cast<size_t>(tj)];
            std::string tjid = std::to_string(tj);
            if (tjs.perfect_join_range.has_value()) {
                std::vector<std::string> ks;
                auto [kv, kok] = emit_expr(bsc.keys[0], ks, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                for (const auto& s : ks) out_ << ind << s << "\n";
                if (kok != "true") out_ << ind << "if (!(" << kok << ")) continue;\n";
                out_ << ind << "if (!jht_" << tjid << ".contains_key(static_cast<int64_t>(" << kv << "))) continue;\n";
            } else {
                std::string bkv = "_bsk_" + std::to_string(slot) + "_" + std::to_string(bi);
                out_ << ind << "JoinKey_" << tjid << " " << bkv << "{};\n";
                std::vector<std::string> ks, kgs;
                for (size_t ki = 0; ki < bsc.keys.size(); ++ki) {
                    auto [kv, kok] = emit_expr(bsc.keys[ki], ks, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    if (kok != "true") kgs.push_back("(" + kok + ")");
                    std::string cv = (tjs.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(tjs.key_types[ki])) + ">(" + kv + ")");
                    ks.push_back(bkv + ".k" + std::to_string(ki) + " = " + cv + ";");
                }
                for (const auto& s : ks) out_ << ind << s << "\n";
                if (!kgs.empty()) {
                    out_ << ind << "if (!(";
                    for (size_t gi = 0; gi < kgs.size(); ++gi) { if (gi) out_ << " && "; out_ << kgs[gi]; }
                    out_ << ")) continue;\n";
                }
                std::string bhv = "_bsh_" + std::to_string(slot) + "_" + std::to_string(bi);
                out_ << ind << "uint64_t " << bhv << " = hash_join_key_" << tjid << "(" << bkv << ");\n";
                if (is_parallel_join_build(tjs)) {
                    out_ << ind << "if (jht_" << tjid << ".parts[" << bhv << " >> 58].find_head(" << bkv << ", " << bhv << ") < 0) continue;\n";
                } else {
                    out_ << ind << "if (jht_" << tjid << ".find_head(" << bkv << ", " << bhv << ") < 0) continue;\n";
                }
            }
        }
    }

    void emit_join_builds() {
        if (is_inverted_semi()) {
            const auto& js = p_.joins[0];
            out_ << "    std::vector<int32_t> semi_matched_rows;\n"
                 << "    {\n"
                 << "        JoinBuildTable_0 jht_0;\n"
                 << "        struct SemiTmp { uint64_t h; JoinKey_0 k; int32_t row_id; };\n"
                 << "        unsigned bt = (nthreads > 1) ? nthreads : 1U;\n"
                 << "        std::vector<std::vector<SemiTmp>> t_parts(static_cast<size_t>(bt) * 64ULL);\n"
                 << "        auto p1 = [&](unsigned tid) {\n"
                 << "            int64_t rlo = (t_rows[0] * tid) / bt;\n"
                 << "            int64_t rhi = (t_rows[0] * (tid + 1)) / bt;\n"
                 << "            auto* lp = t_parts.data() + static_cast<size_t>(tid) * 64ULL;\n"
                 << "            size_t est = std::min<size_t>(2048ULL, static_cast<size_t>((rhi - rlo) / 128 + 16));\n"
                 << "            for (size_t p = 0; p < 64ULL; ++p) lp[p].reserve(est);\n"
                 << "            for (int64_t i = rlo; i < rhi; ++i) {\n";
            {
                std::vector<std::string> pf;
                auto [pv, pok] = emit_expr(p_.probe_filter, pf, "i", "st", "gk", "wr", nullptr, is_branchless_safe(p_.probe_filter));
                for (const auto& s : pf) out_ << "                " << s << "\n";
                out_ << "                if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
            }
            out_ << "                JoinKey_0 jk{};\n";
            {
                std::vector<std::string> ks, kgs;
                for (size_t ki = 0; ki < js.probe_keys.size(); ++ki) {
                    auto [kv, kok] = emit_expr(js.probe_keys[ki], ks, "i");
                    if (kok != "true") kgs.push_back("(" + kok + ")");
                    std::string cv = (js.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(js.key_types[ki])) + ">(" + kv + ")");
                    ks.push_back("jk.k" + std::to_string(ki) + " = " + cv + ";");
                }
                for (const auto& s : ks) out_ << "                " << s << "\n";
                if (!kgs.empty()) {
                    out_ << "                if (!(";
                    for (size_t gi = 0; gi < kgs.size(); ++gi) { if (gi) out_ << " && "; out_ << kgs[gi]; }
                    out_ << ")) continue;\n";
                }
            }
            out_ << "                uint64_t h = hash_join_key_0(jk);\n"
                 << "                lp[h >> 58].push_back({h, jk, static_cast<int32_t>(i)});\n"
                 << "            }\n        };\n"
                 << "        warp_parallel(bt, p1);\n"
                 << "        std::atomic<size_t> next_p{0};\n"
                 << "        auto p2 = [&](unsigned) {\n"
                 << "            for (;;) {\n"
                 << "                size_t pid = next_p.fetch_add(1, std::memory_order_relaxed);\n"
                 << "                if (pid >= 64ULL) break;\n"
                 << "                size_t cnt = 0;\n"
                 << "                for (unsigned t = 0; t < bt; ++t) cnt += t_parts[static_cast<size_t>(t) * 64ULL + pid].size();\n"
                 << "                auto& pt = jht_0.parts[pid];\n"
                 << "                pt.init(cnt, true);\n"
                 << "                for (unsigned t = 0; t < bt; ++t) {\n"
                 << "                    auto& vec = t_parts[static_cast<size_t>(t) * 64ULL + pid];\n"
                 << "                    for (const auto& br : vec) pt.insert(br.k, br.h, br.row_id);\n"
                 << "                    std::vector<SemiTmp>().swap(vec);\n"
                 << "                }\n"
                 << "            }\n        };\n"
                 << "        warp_parallel(bt, p2);\n"
                 << "        auto p3 = [&](unsigned tid) {\n"
                 << "            int64_t rlo = (t_rows[1] * tid) / bt;\n"
                 << "            int64_t rhi = (t_rows[1] * (tid + 1)) / bt;\n"
                 << "            for (int64_t r_row = rlo; r_row < rhi; ++r_row) {\n";
            if (js.build_filter) {
                std::vector<std::string> bs;
                auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, 1, "r_row");
                for (const auto& s : bs) out_ << "                " << s << "\n";
                out_ << "                if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
            }
            out_ << "                JoinKey_0 bk{};\n";
            {
                std::vector<std::string> ks, kgs;
                for (size_t ki = 0; ki < js.build_keys.size(); ++ki) {
                    auto [kv, kok] = emit_expr(js.build_keys[ki], ks, "0", "st", "gk", "wr", nullptr, false, 1, "r_row");
                    if (kok != "true") kgs.push_back("(" + kok + ")");
                    std::string cv = (js.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(js.key_types[ki])) + ">(" + kv + ")");
                    ks.push_back("bk.k" + std::to_string(ki) + " = " + cv + ";");
                }
                for (const auto& s : ks) out_ << "                " << s << "\n";
                if (!kgs.empty()) {
                    out_ << "                if (!(";
                    for (size_t gi = 0; gi < kgs.size(); ++gi) { if (gi) out_ << " && "; out_ << kgs[gi]; }
                    out_ << ")) continue;\n";
                }
            }
            out_ << "                uint64_t h = hash_join_key_0(bk);\n"
                 << "                jht_0.parts[h >> 58].mark_all(bk, h);\n"
                 << "            }\n        };\n"
                 << "        warp_parallel(bt, p3);\n"
                 << "        size_t total_m = 0;\n"
                 << "        for (size_t pid = 0; pid < 64ULL; ++pid) {\n"
                 << "            const auto& pt = jht_0.parts[pid];\n"
                 << "            for (size_t c = 0; c < pt.row_ids.size(); ++c) if (pt.matched[c].load(std::memory_order_relaxed)) ++total_m;\n"
                 << "        }\n"
                 << "        semi_matched_rows.reserve(total_m);\n"
                 << "        for (size_t pid = 0; pid < 64ULL; ++pid) {\n"
                 << "            const auto& pt = jht_0.parts[pid];\n"
                 << "            for (size_t c = 0; c < pt.row_ids.size(); ++c) if (pt.matched[c].load(std::memory_order_relaxed)) semi_matched_rows.push_back(pt.row_ids[c]);\n"
                 << "        }\n"
                 << "    }\n";
            return;
        }

        // Build joins in reverse order (K-1 down to 0) so Yannakakis build_semi_checks can probe already-built child joins!
        for (int j_idx = static_cast<int>(p_.joins.size()) - 1; j_idx >= 0; --j_idx) {
            size_t j = static_cast<size_t>(j_idx);
            const auto& js = p_.joins[j];
            std::string jid = std::to_string(j);
            int32_t slot = js.table_slot;
            std::string rc_var = "t_rows[" + std::to_string(slot) + "]";
            if (js.join_type == "CROSS") continue;

            if (js.join_type == "ASOF" || js.join_type == "LEFT_ASOF") {
                out_ << "    AsofTable_" << jid << " jht_" << jid << ";\n";
                int64_t alo = 0, ahi = 0;
                bool dense_asof = !js.key_types.empty() && is_dense_asof(js, alo, ahi);
                if (dense_asof) {
                    // Parallel 2-pass CSR build for dense integer ASOF keys (preserves per-bucket ts order!)
                    std::vector<std::string> filt_s, ts_s, ks_s;
                    std::string b_cond;
                    if (js.build_filter) {
                        auto [bv, bok] = emit_expr(js.build_filter, filt_s, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                        b_cond = "((" + bok + ") && ((" + bv + ") != 0))";
                    }
                    auto [tv, tok] = emit_expr(js.asof_build_expr, ts_s, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    auto [kv0, kok0] = emit_expr(js.build_keys[0], ks_s, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    uint64_t span = static_cast<uint64_t>(ahi - alo + 1);
                    out_ << "    {\n"
                         << "        unsigned bt = (" << rc_var << " >= 65536 && kAsofSpan_" << jid << " <= 16384ULL) ? nthreads : 1U;\n"
                         << "        std::vector<std::vector<uint32_t>> t_cnt(bt, std::vector<uint32_t>(kAsofSpan_" << jid << ", 0U));\n"
                         << "        auto cnt_fn = [&](unsigned tid) {\n"
                         << "            int64_t rlo = (" << rc_var << " * tid) / bt;\n"
                         << "            int64_t rhi = (" << rc_var << " * (tid + 1)) / bt;\n"
                         << "            uint32_t* __restrict c = t_cnt[tid].data();\n"
                         << "            for (int64_t r_row = rlo; r_row < rhi; ++r_row) {\n";
                    for (const auto& s : filt_s) out_ << "                " << s << "\n";
                    if (!b_cond.empty()) out_ << "                if (!" << b_cond << ") continue;\n";
                    for (const auto& s : ts_s) out_ << "                " << s << "\n";
                    if (tok != "true") out_ << "                if (!(" << tok << ")) continue;\n";
                    for (const auto& s : ks_s) out_ << "                " << s << "\n";
                    if (kok0 != "true") out_ << "                if (!(" << kok0 << ")) continue;\n";
                    out_ << "                uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << kv0 << ") - kAsofLo_" << jid << ");\n"
                         << "                if (u < kAsofSpan_" << jid << ") ++c[u];\n"
                         << "            }\n        };\n"
                         << "        warp_parallel(bt, cnt_fn);\n"
                         << "        jht_" << jid << ".offsets.resize(kAsofSpan_" << jid << " + 1ULL);\n"
                         << "        uint32_t running = 0;\n"
                         << "        for (size_t b = 0; b < kAsofSpan_" << jid << "; ++b) {\n"
                         << "            jht_" << jid << ".offsets[b] = running;\n"
                         << "            for (unsigned t = 0; t < bt; ++t) { uint32_t cnt = t_cnt[t][b]; t_cnt[t][b] = running; running += cnt; }\n"
                         << "        }\n"
                         << "        jht_" << jid << ".offsets[kAsofSpan_" << jid << "] = running;\n"
                         << "        jht_" << jid << ".entries.resize(running);\n"
                         << "        auto scat_fn = [&](unsigned tid) {\n"
                         << "            int64_t rlo = (" << rc_var << " * tid) / bt;\n"
                         << "            int64_t rhi = (" << rc_var << " * (tid + 1)) / bt;\n"
                         << "            uint32_t* __restrict pos = t_cnt[tid].data();\n"
                         << "            AsofEntry_" << jid << "* __restrict dst = jht_" << jid << ".entries.data();\n"
                         << "            for (int64_t r_row = rlo; r_row < rhi; ++r_row) {\n";
                    (void)span;
                    for (const auto& s : filt_s) out_ << "                " << s << "\n";
                    if (!b_cond.empty()) out_ << "                if (!" << b_cond << ") continue;\n";
                    for (const auto& s : ts_s) out_ << "                " << s << "\n";
                    if (tok != "true") out_ << "                if (!(" << tok << ")) continue;\n";
                    for (const auto& s : ks_s) out_ << "                " << s << "\n";
                    if (kok0 != "true") out_ << "                if (!(" << kok0 << ")) continue;\n";
                    out_ << "                uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << kv0 << ") - kAsofLo_" << jid << ");\n"
                         << "                if (u < kAsofSpan_" << jid << ") dst[pos[u]++] = {static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "), static_cast<int32_t>(r_row)};\n"
                         << "            }\n        };\n"
                         << "        warp_parallel(bt, scat_fn);\n"
                         << "    }\n";
                    out_ << "    jht_" << jid << ".finalize(nthreads);\n";
                    continue;
                }
                out_ << "    jht_" << jid << ".init(static_cast<size_t>(" << rc_var << "));\n";
                out_ << "    for (int64_t r_row = 0; r_row < " << rc_var << "; ++r_row) {\n";
                if (js.build_filter) {
                    std::vector<std::string> bs;
                    auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    for (const auto& s : bs) out_ << "        " << s << "\n";
                    out_ << "        if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
                }
                std::vector<std::string> ts_s;
                auto [tv, tok] = emit_expr(js.asof_build_expr, ts_s, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                for (const auto& s : ts_s) out_ << "        " << s << "\n";
                if (tok != "true") out_ << "        if (!(" << tok << ")) continue;\n";
                if (js.key_types.empty()) {
                    out_ << "        jht_" << jid << ".insert(static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "), static_cast<int32_t>(r_row));\n";
                } else {
                    out_ << "        JoinKey_" << jid << " jk{};\n";
                    std::vector<std::string> ks2, kgs;
                    for (size_t ki = 0; ki < js.build_keys.size(); ++ki) {
                        auto [kv, kok] = emit_expr(js.build_keys[ki], ks2, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                        if (kok != "true") kgs.push_back("(" + kok + ")");
                        std::string cv = (js.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(js.key_types[ki])) + ">(" + kv + ")");
                        ks2.push_back("jk.k" + std::to_string(ki) + " = " + cv + ";");
                    }
                    for (const auto& s : ks2) out_ << "        " << s << "\n";
                    if (!kgs.empty()) {
                        out_ << "        if (!(";
                        for (size_t gi = 0; gi < kgs.size(); ++gi) { if (gi) out_ << " && "; out_ << kgs[gi]; }
                        out_ << ")) continue;\n";
                    }
                    out_ << "        jht_" << jid << ".insert(jk, hash_join_key_" << jid << "(jk), static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "), static_cast<int32_t>(r_row));\n";
                }
                out_ << "    }\n";
                out_ << "    jht_" << jid << ".finalize(nthreads);\n";
                continue;
            }

            if (js.perfect_join_range.has_value()) {
                out_ << "    PerfectJoinTable_" << jid << " jht_" << jid << ";\n"
                     << "    {\n"
                     << "        struct PjTmp_" << jid << " { uint32_t u; int32_t row_id; };\n"
                     << "        constexpr uint64_t kSliceSz = (((kJoinSpan_" << jid << " + 63ULL) / 64ULL) + 63ULL) & ~63ULL;\n"
                     << "        constexpr size_t kNSlices = static_cast<size_t>((kJoinSpan_" << jid << " + kSliceSz - 1ULL) / kSliceSz);\n"
                     << "        unsigned bt = (" << rc_var << " >= 65536 && nthreads > 1) ? nthreads : 1U;\n"
                     << "        std::vector<std::vector<PjTmp_" << jid << ">> t_parts(static_cast<size_t>(bt) * kNSlices);\n"
                     << "        auto p1 = [&](unsigned tid) {\n"
                     << "            int64_t rlo = (" << rc_var << " * tid) / bt;\n"
                     << "            int64_t rhi = (" << rc_var << " * (tid + 1)) / bt;\n"
                     << "            auto* lp = t_parts.data() + static_cast<size_t>(tid) * kNSlices;\n"
                     << "            for (int64_t r_row = rlo; r_row < rhi; ++r_row) {\n";
                if (js.build_filter) {
                    std::vector<std::string> bs;
                    auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    for (const auto& s : bs) out_ << "                " << s << "\n";
                    out_ << "                if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
                }
                emit_build_semi_checks(js, slot, "                ");
                {
                    std::vector<std::string> ks;
                    auto [kv, kok] = emit_expr(js.build_keys[0], ks, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    for (const auto& s : ks) out_ << "                " << s << "\n";
                    if (kok != "true") out_ << "                if (!(" << kok << ")) continue;\n";
                    out_ << "                uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ") - kJoinLo_" << jid << ");\n"
                         << "                if (u < kJoinSpan_" << jid << ") lp[u / kSliceSz].push_back({static_cast<uint32_t>(u), static_cast<int32_t>(r_row)});\n";
                }
                out_ << "            }\n        };\n"
                     << "        warp_parallel(bt, p1);\n"
                     << "        std::vector<uint32_t> slice_base(kNSlices + 1ULL, 0U);\n"
                     << "        uint32_t total_surv = 0;\n"
                     << "        for (size_t s = 0; s < kNSlices; ++s) {\n"
                     << "            slice_base[s] = total_surv;\n"
                     << "            for (unsigned t = 0; t < bt; ++t) total_surv += static_cast<uint32_t>(t_parts[static_cast<size_t>(t) * kNSlices + s].size());\n"
                     << "        }\n"
                     << "        slice_base[kNSlices] = total_surv;\n"
                     << "        jht_" << jid << ".bits.assign((kJoinSpan_" << jid << " + 63ULL) / 64ULL, 0ULL);\n"
                     << "        jht_" << jid << ".offsets.assign(kJoinSpan_" << jid << " + 1ULL, 0U);\n"
                     << "        jht_" << jid << ".row_ids.resize(total_surv);\n"
                     << "        std::atomic<size_t> next_s{0};\n"
                     << "        auto p2 = [&](unsigned) {\n"
                     << "            for (;;) {\n"
                     << "                size_t sid = next_s.fetch_add(1, std::memory_order_relaxed);\n"
                     << "                if (sid >= kNSlices) break;\n"
                     << "                uint64_t u_lo = static_cast<uint64_t>(sid) * kSliceSz;\n"
                     << "                uint64_t u_hi = std::min<uint64_t>(kJoinSpan_" << jid << ", u_lo + kSliceSz);\n"
                     << "                size_t slen = static_cast<size_t>(u_hi - u_lo);\n"
                     << "                std::vector<uint32_t> cnt(slen, 0U);\n"
                     << "                uint64_t* __restrict bp = jht_" << jid << ".bits.data();\n"
                     << "                for (unsigned t = 0; t < bt; ++t) {\n"
                     << "                    for (const auto& br : t_parts[static_cast<size_t>(t) * kNSlices + sid]) {\n"
                     << "                        ++cnt[br.u - u_lo];\n"
                     << "                        bp[br.u >> 6] |= (1ULL << (br.u & 63));\n"
                     << "                    }\n"
                     << "                }\n"
                     << "                uint32_t running = slice_base[sid];\n"
                     << "                uint32_t* __restrict offp = jht_" << jid << ".offsets.data();\n"
                     << "                for (size_t d = 0; d < slen; ++d) { offp[u_lo + d] = running; uint32_t c = cnt[d]; cnt[d] = running; running += c; }\n"
                     << "                int32_t* __restrict rp = jht_" << jid << ".row_ids.data();\n"
                     << "                for (unsigned t = 0; t < bt; ++t) {\n"
                     << "                    auto& vec = t_parts[static_cast<size_t>(t) * kNSlices + sid];\n"
                     << "                    for (const auto& br : vec) rp[cnt[br.u - u_lo]++] = br.row_id;\n"
                     << "                    std::vector<PjTmp_" << jid << ">().swap(vec);\n"
                     << "                }\n"
                     << "            }\n        };\n"
                     << "        warp_parallel(kNSlices <= 1 ? 1U : bt, p2);\n"
                     << "        jht_" << jid << ".offsets[kJoinSpan_" << jid << "] = total_surv;\n"
                     << "    }\n";
                continue;
            }

            out_ << "    JoinBuildTable_" << jid << " jht_" << jid << ";\n";
            if (is_parallel_join_build(js)) {
                out_ << "    {\n"
                     << "        struct BuildTmp_" << jid << " { uint64_t h; JoinKey_" << jid << " k; int32_t row_id; };\n"
                     << "        unsigned bt = (nthreads > 1) ? nthreads : 1U;\n"
                     << "        std::vector<std::vector<BuildTmp_" << jid << ">> t_parts(static_cast<size_t>(bt) * 64ULL);\n"
                     << "        auto p1 = [&](unsigned tid) {\n"
                     << "            int64_t rlo = (" << rc_var << " * tid) / bt;\n"
                     << "            int64_t rhi = (" << rc_var << " * (tid + 1)) / bt;\n"
                     << "            auto* lp = t_parts.data() + static_cast<size_t>(tid) * 64ULL;\n";
                if (js.build_filter) {
                    out_ << "            size_t est = std::min<size_t>(2048ULL, static_cast<size_t>((rhi - rlo) / 128 + 16));\n";
                } else {
                    out_ << "            size_t est = static_cast<size_t>((rhi - rlo) / 64 + 64);\n";
                }
                out_ << "            for (size_t p = 0; p < 64ULL; ++p) lp[p].reserve(est);\n"
                     << "            for (int64_t r_row = rlo; r_row < rhi; ++r_row) {\n";
                if (js.build_filter) {
                    std::vector<std::string> bs;
                    auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    for (const auto& s : bs) out_ << "                " << s << "\n";
                    out_ << "                if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
                }
                emit_build_semi_checks(js, slot, "                ");
                out_ << "                JoinKey_" << jid << " jk{};\n";
                std::vector<std::string> ks, kgs;
                for (size_t ki = 0; ki < js.build_keys.size(); ++ki) {
                    auto [kv, kok] = emit_expr(js.build_keys[ki], ks, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    if (kok != "true") kgs.push_back("(" + kok + ")");
                    std::string cv = (js.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(js.key_types[ki])) + ">(" + kv + ")");
                    ks.push_back("jk.k" + std::to_string(ki) + " = " + cv + ";");
                }
                for (const auto& s : ks) out_ << "                " << s << "\n";
                if (!kgs.empty()) {
                    out_ << "                if (!(";
                    for (size_t gi = 0; gi < kgs.size(); ++gi) { if (gi) out_ << " && "; out_ << kgs[gi]; }
                    out_ << ")) continue;\n";
                }
                out_ << "                uint64_t h = hash_join_key_" << jid << "(jk);\n"
                     << "                lp[h >> 58].push_back({h, jk, static_cast<int32_t>(r_row)});\n"
                     << "            }\n"
                     << "        };\n"
                     << "        warp_parallel(bt, p1);\n"
                     << "        std::atomic<size_t> next_p{0};\n"
                     << "        auto p2 = [&](unsigned) {\n"
                     << "            for (;;) {\n"
                     << "                size_t pid = next_p.fetch_add(1, std::memory_order_relaxed);\n"
                     << "                if (pid >= 64ULL) break;\n"
                     << "                size_t cnt = 0;\n"
                     << "                for (unsigned t = 0; t < bt; ++t) cnt += t_parts[static_cast<size_t>(t) * 64ULL + pid].size();\n"
                     << "                auto& pt = jht_" << jid << ".parts[pid];\n"
                     << "                pt.init(cnt, " << (js.use_bloom_filter ? "true" : "false") << ");\n"
                     << "                for (unsigned t = 0; t < bt; ++t) {\n"
                     << "                    auto& vec = t_parts[static_cast<size_t>(t) * 64ULL + pid];\n"
                     << "                    for (const auto& br : vec) pt.insert(br.k, br.h, br.row_id);\n"
                     << "                    std::vector<BuildTmp_" << jid << ">().swap(vec);\n"
                     << "                }\n"
                     << "            }\n"
                     << "        };\n"
                     << "        warp_parallel(bt, p2);\n"
                     << "    }\n";
            } else if (js.build_filter) {
                out_ << "    struct BuildTmp_" << jid << " { JoinKey_" << jid << " k; uint64_t h; int32_t row_id; };\n";
                out_ << "    std::vector<BuildTmp_" << jid << "> bsurv_" << jid << ";\n";
                out_ << "    bsurv_" << jid << ".reserve(static_cast<size_t>(" << rc_var << " > 1024 ? " << rc_var << " / 4 : " << rc_var << "));\n";
                out_ << "    for (int64_t r_row = 0; r_row < " << rc_var << "; ++r_row) {\n";
                std::vector<std::string> bs;
                auto [bv, bok] = emit_expr(js.build_filter, bs, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                for (const auto& s : bs) out_ << "        " << s << "\n";
                out_ << "        if (!((" << bok << ") && ((" << bv << ") != 0))) continue;\n";
                out_ << "        JoinKey_" << jid << " jk{};\n";
                std::vector<std::string> ks, kgs;
                for (size_t ki = 0; ki < js.build_keys.size(); ++ki) {
                    auto [kv, kok] = emit_expr(js.build_keys[ki], ks, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    if (kok != "true") kgs.push_back("(" + kok + ")");
                    std::string cv = (js.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(js.key_types[ki])) + ">(" + kv + ")");
                    ks.push_back("jk.k" + std::to_string(ki) + " = " + cv + ";");
                }
                for (const auto& s : ks) out_ << "        " << s << "\n";
                if (!kgs.empty()) {
                    out_ << "        if (!(";
                    for (size_t gi = 0; gi < kgs.size(); ++gi) { if (gi) out_ << " && "; out_ << kgs[gi]; }
                    out_ << ")) continue;\n";
                }
                out_ << "        bsurv_" << jid << ".push_back({jk, hash_join_key_" << jid << "(jk), static_cast<int32_t>(r_row)});\n";
                out_ << "    }\n";
                out_ << "    jht_" << jid << ".init(bsurv_" << jid << ".size(), " << (js.use_bloom_filter ? "true" : "false") << ");\n";
                out_ << "    for (const auto& br : bsurv_" << jid << ") jht_" << jid << ".insert(br.k, br.h, br.row_id);\n";
            } else {
                out_ << "    jht_" << jid << ".init(static_cast<size_t>(" << rc_var << "), " << (js.use_bloom_filter ? "true" : "false") << ");\n";
                out_ << "    for (int64_t r_row = 0; r_row < " << rc_var << "; ++r_row) {\n";
                out_ << "        JoinKey_" << jid << " jk{};\n";
                std::vector<std::string> ks, kgs;
                for (size_t ki = 0; ki < js.build_keys.size(); ++ki) {
                    auto [kv, kok] = emit_expr(js.build_keys[ki], ks, "0", "st", "gk", "wr", nullptr, false, slot, "r_row");
                    if (kok != "true") kgs.push_back("(" + kok + ")");
                    std::string cv = (js.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(js.key_types[ki])) + ">(" + kv + ")");
                    ks.push_back("jk.k" + std::to_string(ki) + " = " + cv + ";");
                }
                for (const auto& s : ks) out_ << "        " << s << "\n";
                if (!kgs.empty()) {
                    out_ << "        if (!(";
                    for (size_t gi = 0; gi < kgs.size(); ++gi) { if (gi) out_ << " && "; out_ << kgs[gi]; }
                    out_ << ")) continue;\n";
                }
                out_ << "        jht_" << jid << ".insert(jk, hash_join_key_" << jid << "(jk), static_cast<int32_t>(r_row));\n";
                out_ << "    }\n";
            }
            if (js.join_type == "FULL") {
                out_ << "    std::vector<std::atomic<uint8_t>> r_matched_" << jid << "(static_cast<size_t>(" << rc_var << "));\n";
                out_ << "    for (auto& m : r_matched_" << jid << ") m.store(0, std::memory_order_relaxed);\n";
            }
        }
    }

    // Recursively emit probe filter + join chain 0..K-1 + post_join_filter + leaf body
    void emit_probe_pipeline(const std::vector<std::string>& leaf_body, const std::string& ind) {
        if (is_inverted_semi()) {
            for (const auto& s : leaf_body) out_ << ind << s << "\n";
            return;
        }
        // Check fast-path fusion for probe_filter + join 0 (Perfect Hash Join or Bloom)
        bool fused_j0 = false;
        if (!p_.joins.empty() && p_.probe_filter && is_branchless_safe(p_.probe_filter)) {
            const auto& j0 = p_.joins[0];
            if (j0.join_type == "INNER" && j0.perfect_join_range.has_value() && is_branchless_safe(j0.probe_keys[0])) {
                fused_j0 = true;
            } else if (j0.join_type == "INNER" && j0.use_bloom_filter && !j0.perfect_join_range.has_value() && j0.join_type != "CROSS" && j0.join_type != "ASOF") {
                bool all_bl = true;
                for (const auto& pk : j0.probe_keys) if (!is_branchless_safe(pk)) all_bl = false;
                if (all_bl) fused_j0 = true;
            }
        }

        if (!fused_j0 && p_.probe_filter) {
            std::vector<std::string> pf;
            auto [pv, pok] = emit_expr(p_.probe_filter, pf, "i", "st", "gk", "wr", nullptr, is_branchless_safe(p_.probe_filter));
            for (const auto& s : pf) out_ << ind << s << "\n";
            out_ << ind << "if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
        }

        emit_join_level(0, leaf_body, ind, fused_j0);
    }

    void emit_join_level(size_t j, const std::vector<std::string>& leaf_body, const std::string& ind, bool fused_j0) {
        if (j >= p_.joins.size()) {
            if (p_.post_join_filter) {
                std::vector<std::string> pj;
                auto [pv, pok] = emit_expr(p_.post_join_filter, pj);
                for (const auto& s : pj) out_ << ind << s << "\n";
                out_ << ind << "if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
            }
            for (const auto& s : leaf_body) out_ << ind << s << "\n";
            return;
        }

        const auto& js = p_.joins[j];
        std::string jid = std::to_string(j);
        std::string rvar = "r_" + std::to_string(js.table_slot);
        std::string ind2 = ind + "    ";

        if (js.join_type == "CROSS") {
            out_ << ind << "for (int64_t " << rvar << " = 0; " << rvar << " < t_rows[" << js.table_slot << "]; ++" << rvar << ") {\n";
            emit_join_level(j + 1, leaf_body, ind2, false);
            out_ << ind << "}\n";
            return;
        }

        if (js.join_type == "ASOF" || js.join_type == "LEFT_ASOF") {
            std::vector<std::string> ts_s;
            auto [tv, tok] = emit_expr(js.asof_probe_expr, ts_s);
            for (const auto& s : ts_s) out_ << ind << s << "\n";
            out_ << ind << "int64_t " << rvar << " = -1;\n";
            if (tok != "true") out_ << ind << "if (" << tok << ") {\n";
            if (js.key_types.empty()) {
                out_ << ind << "    " << rvar << " = jht_" << jid << ".find_match(static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "));\n";
            } else {
                int64_t alo = 0, ahi = 0;
                if (is_dense_asof(js, alo, ahi)) {
                    std::vector<std::string> ks;
                    auto [kv0, kok0] = emit_expr(js.probe_keys[0], ks);
                    for (const auto& s : ks) out_ << ind << "    " << s << "\n";
                    if (kok0 != "true") out_ << ind << "    if (" << kok0 << ") " << rvar << " = jht_" << jid << ".find_match(static_cast<int64_t>(" << kv0 << "), static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "));\n";
                    else out_ << ind << "    " << rvar << " = jht_" << jid << ".find_match(static_cast<int64_t>(" << kv0 << "), static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "));\n";
                } else {
                    out_ << ind << "    JoinKey_" << jid << " pjk{};\n";
                    std::vector<std::string> ks2, kgs;
                    for (size_t ki = 0; ki < js.probe_keys.size(); ++ki) {
                        auto [kv, kok] = emit_expr(js.probe_keys[ki], ks2);
                        if (kok != "true") kgs.push_back("(" + kok + ")");
                        std::string cv = (js.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(js.key_types[ki])) + ">(" + kv + ")");
                        ks2.push_back("pjk.k" + std::to_string(ki) + " = " + cv + ";");
                    }
                    for (const auto& s : ks2) out_ << ind << "    " << s << "\n";
                    if (!kgs.empty()) {
                        out_ << ind << "    if (";
                        for (size_t gi = 0; gi < kgs.size(); ++gi) { if (gi) out_ << " && "; out_ << kgs[gi]; }
                        out_ << ") " << rvar << " = jht_" << jid << ".find_match(pjk, hash_join_key_" << jid << "(pjk), static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "));\n";
                    } else {
                        out_ << ind << "    " << rvar << " = jht_" << jid << ".find_match(pjk, hash_join_key_" << jid << "(pjk), static_cast<" << cpp_type_name(js.asof_type) << ">(" << tv << "));\n";
                    }
                }
            }
            if (tok != "true") out_ << ind << "}\n";
            if (js.join_type == "ASOF") {
                out_ << ind << "if (" << rvar << " < 0) continue;\n";
            }
            if (js.post_filter) {
                std::vector<std::string> pjs;
                auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
                for (const auto& s : pjs) out_ << ind << s << "\n";
                if (js.join_type == "ASOF") out_ << ind << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
                else out_ << ind << "if (" << rvar << " >= 0 && !((" << pjok << ") && ((" << pjv << ") != 0))) " << rvar << " = -1;\n";
            }
            emit_join_level(j + 1, leaf_body, ind, false);
            return;
        }

        // Hash / Perfect Hash lookup -> `_jn_<j>` (or CSR range `_jlo_<j> .. _jhi_<j>`)
        std::string jn = "_jn_" + jid;
        bool is_pj = js.perfect_join_range.has_value();
        bool par_jb = is_parallel_join_build(js);
        std::string jt_ref = par_jb ? ("_jp_" + jid) : ("jht_" + jid);
        if (is_pj) {
            if (j == 0 && fused_j0) {
                std::vector<std::string> pf, ks;
                auto [pv, _1] = emit_expr(p_.probe_filter, pf, "i", "st", "gk", "wr", nullptr, true);
                for (const auto& s : pf) out_ << ind << s << "\n";
                auto [kv, _2] = emit_expr(js.probe_keys[0], ks, "i", "st", "gk", "wr", nullptr, true);
                for (const auto& s : ks) out_ << ind << s << "\n";
                out_ << ind << "uint64_t _pu0 = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ") - kJoinLo_0);\n";
                out_ << ind << "if (!(int((" << pv << ") != 0) & jht_0.bit_contains(_pu0))) continue;\n";
                out_ << ind << "uint32_t _jlo_0 = jht_0.offsets[_pu0], _jhi_0 = jht_0.offsets[_pu0 + 1];\n";
            } else {
                std::vector<std::string> ks;
                auto [kv, kok] = emit_expr(js.probe_keys[0], ks);
                for (const auto& s : ks) out_ << ind << s << "\n";
                if (kok != "true") out_ << ind << "uint64_t _pu_" << jid << " = (" << kok << ") ? static_cast<uint64_t>(static_cast<int64_t>(" << kv << ") - kJoinLo_" << jid << ") : kJoinSpan_" << jid << ";\n";
                else out_ << ind << "uint64_t _pu_" << jid << " = static_cast<uint64_t>(static_cast<int64_t>(" << kv << ") - kJoinLo_" << jid << ");\n";
                out_ << ind << "int _pbc_" << jid << " = jht_" << jid << ".bit_contains(_pu_" << jid << ");\n";
                out_ << ind << "uint32_t _jlo_" << jid << " = _pbc_" << jid << " ? jht_" << jid << ".offsets[_pu_" << jid << "] : 0U;\n";
                out_ << ind << "uint32_t _jhi_" << jid << " = _pbc_" << jid << " ? jht_" << jid << ".offsets[_pu_" << jid << " + 1] : 0U;\n";
            }
        } else {
            if (j == 0 && fused_j0) {
                std::vector<std::string> pf, ks;
                auto [pv, _1] = emit_expr(p_.probe_filter, pf, "i", "st", "gk", "wr", nullptr, true);
                for (const auto& s : pf) out_ << ind << s << "\n";
                out_ << ind << "int32_t _pf0 = ((" << pv << ") != 0) ? 1 : 0;\n";
                out_ << ind << "JoinKey_0 pjk0{};\n";
                for (size_t ki = 0; ki < js.probe_keys.size(); ++ki) {
                    auto [kv, _2] = emit_expr(js.probe_keys[ki], ks, "i", "st", "gk", "wr", nullptr, true);
                    std::string cv = (js.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(js.key_types[ki])) + ">(" + kv + ")");
                    ks.push_back("pjk0.k" + std::to_string(ki) + " = " + cv + ";");
                }
                for (const auto& s : ks) out_ << ind << s << "\n";
                out_ << ind << "uint64_t _pjh0 = hash_join_key_0(pjk0);\n";
                if (par_jb) {
                    out_ << ind << "const auto& _jp_0 = jht_0.parts[_pjh0 >> 58];\n";
                    out_ << ind << "if (!(_pf0 & _jp_0.bloom_may_contain(_pjh0))) continue;\n";
                    out_ << ind << "int32_t " << jn << " = _jp_0.find_head_no_bloom(pjk0, _pjh0);\n";
                } else {
                    out_ << ind << "if (!(_pf0 & jht_0.bloom_may_contain(_pjh0))) continue;\n";
                    out_ << ind << "int32_t " << jn << " = jht_0.find_head_no_bloom(pjk0, _pjh0);\n";
                }
            } else {
                out_ << ind << "JoinKey_" << jid << " pjk_" << jid << "{};\n";
                std::vector<std::string> ks, kgs;
                for (size_t ki = 0; ki < js.probe_keys.size(); ++ki) {
                    auto [kv, kok] = emit_expr(js.probe_keys[ki], ks);
                    if (kok != "true") kgs.push_back("(" + kok + ")");
                    std::string cv = (js.key_types[ki] == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(js.key_types[ki])) + ">(" + kv + ")");
                    ks.push_back("pjk_" + jid + ".k" + std::to_string(ki) + " = " + cv + ";");
                }
                for (const auto& s : ks) out_ << ind << s << "\n";
                std::string gexpr = "true";
                if (!kgs.empty()) {
                    gexpr.clear();
                    for (size_t gi = 0; gi < kgs.size(); ++gi) { if (gi) gexpr += " && "; gexpr += kgs[gi]; }
                }
                if (par_jb) {
                    out_ << ind << "uint64_t _pjh_" << jid << " = (" << gexpr << ") ? hash_join_key_" << jid << "(pjk_" << jid << ") : 0ULL;\n";
                    out_ << ind << "const auto& _jp_" << jid << " = jht_" << jid << ".parts[_pjh_" << jid << " >> 58];\n";
                    out_ << ind << "int32_t " << jn << " = (" << gexpr << ") ? _jp_" << jid << ".find_head(pjk_" << jid << ", _pjh_" << jid << ") : -1;\n";
                } else {
                    out_ << ind << "int32_t " << jn << " = (" << gexpr << ") ? jht_" << jid << ".find_head(pjk_" << jid << ", hash_join_key_" << jid << "(pjk_" << jid << ")) : -1;\n";
                }
            }
        }

        std::string loop_hdr = is_pj
            ? ("for (uint32_t _c" + jid + " = _jlo_" + jid + "; _c" + jid + " < _jhi_" + jid + "; ++_c" + jid + ") {\n")
            : ("for (int32_t _c" + jid + " = " + jn + "; _c" + jid + " >= 0; _c" + jid + " = " + jt_ref + ".next_node[_c" + jid + "]) {\n");
        if (js.join_type == "INNER") {
            out_ << ind << loop_hdr;
            out_ << ind2 << "[[maybe_unused]] int64_t " << rvar << " = " << jt_ref << ".row_ids[_c" << jid << "];\n";
            if (js.post_filter) {
                std::vector<std::string> pjs;
                auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
                for (const auto& s : pjs) out_ << ind2 << s << "\n";
                out_ << ind2 << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
            }
            emit_join_level(j + 1, leaf_body, ind2, false);
            out_ << ind << "}\n";
        } else if (js.join_type == "LEFT" || js.join_type == "FULL") {
            out_ << ind << "bool _m" << jid << " = false;\n";
            out_ << ind << loop_hdr;
            out_ << ind2 << "[[maybe_unused]] int64_t " << rvar << " = " << jt_ref << ".row_ids[_c" << jid << "];\n";
            if (js.post_filter) {
                std::vector<std::string> pjs;
                auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
                for (const auto& s : pjs) out_ << ind2 << s << "\n";
                out_ << ind2 << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
            }
            out_ << ind2 << "_m" << jid << " = true;\n";
            if (js.join_type == "FULL") {
                out_ << ind2 << "r_matched_" << jid << "[static_cast<size_t>(" << rvar << ")].store(1, std::memory_order_relaxed);\n";
            }
            emit_join_level(j + 1, leaf_body, ind2, false);
            out_ << ind << "}\n";
            out_ << ind << "if (!_m" << jid << ") {\n";
            out_ << ind2 << "[[maybe_unused]] int64_t " << rvar << " = -1;\n";
            emit_join_level(j + 1, leaf_body, ind2, false);
            out_ << ind << "}\n";
        } else if (js.join_type == "SEMI" || js.join_type == "ANTI") {
            out_ << ind << "bool _m" << jid << " = false;\n";
            out_ << ind << loop_hdr;
            out_ << ind2 << "[[maybe_unused]] int64_t " << rvar << " = " << jt_ref << ".row_ids[_c" << jid << "];\n";
            if (js.post_filter) {
                std::vector<std::string> pjs;
                auto [pjv, pjok] = emit_expr(js.post_filter, pjs);
                for (const auto& s : pjs) out_ << ind2 << s << "\n";
                out_ << ind2 << "if (!((" << pjok << ") && ((" << pjv << ") != 0))) continue;\n";
            }
            out_ << ind2 << "_m" << jid << " = true; break;\n";
            out_ << ind << "}\n";
            out_ << ind << "if (" << (js.join_type == "SEMI" ? "" : "!") << "_m" << jid << ") {\n";
            out_ << ind2 << "[[maybe_unused]] int64_t " << rvar << " = -1;\n";
            emit_join_level(j + 1, leaf_body, ind2, false);
            out_ << ind << "}\n";
        }
    }

    void emit_thread_launch() {
        out_ << "    warp_parallel(nthreads, worker);\n";
    }

    void emit_fast_4way_global_agg() {
        out_ << "    struct alignas(64) PadAgg { AggState st; };\n"
             << "    std::vector<PadAgg> locals(nthreads);\n"
             << "    std::atomic<size_t> next_rg{0};\n"
             << "    auto worker = [&](unsigned tid) {\n"
             << "        AggState st{};\n";
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            if (a.func == "COUNT_STAR" || a.func == "COUNT") {
                out_ << "        int64_t c" << ai << "_0=0,c" << ai << "_1=0,c" << ai << "_2=0,c" << ai << "_3=0;\n";
            } else if (a.func == "SUM") {
                out_ << "        " << cpp_type_name(a.dtype) << " s" << ai << "_0=0,s" << ai << "_1=0,s" << ai << "_2=0,s" << ai << "_3=0;\n";
                out_ << "        int64_t h" << ai << "_0=0,h" << ai << "_1=0,h" << ai << "_2=0,h" << ai << "_3=0;\n";
            } else if (a.func == "AVG") {
                out_ << "        double s" << ai << "_0=0,s" << ai << "_1=0,s" << ai << "_2=0,s" << ai << "_3=0;\n";
                out_ << "        int64_t c" << ai << "_0=0,c" << ai << "_1=0,c" << ai << "_2=0,c" << ai << "_3=0;\n";
            }
        }
        out_ << "        for (;;) {\n"
             << "            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);\n"
             << "            if (pos >= active_rgs.size()) break;\n"
             << "            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;\n"
             << "            int64_t hi = std::min(t_rows[0], lo + rg_size);\n"
             << "            int64_t i = lo;\n"
             << "            for (; i + 4 <= hi; i += 4) {\n";
        for (int lane = 0; lane < 4; ++lane) {
            std::string idx = "(i + " + std::to_string(lane) + ")";
            std::vector<std::string> ls;
            std::unordered_map<std::string, std::pair<std::string, std::string>> l_cse;
            std::string cvar = "1";
            if (p_.probe_filter) {
                auto [fv, _] = emit_expr(p_.probe_filter, ls, idx, "st", "gk", "wr", &l_cse, true);
                cvar = "_ok_" + std::to_string(lane);
                ls.push_back("int32_t " + cvar + " = ((" + fv + ") != 0) ? 1 : 0;");
            }
            for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
                const auto& a = p_.aggregates[ai];
                std::string aid = std::to_string(ai) + "_" + std::to_string(lane);
                if (a.func == "COUNT_STAR" || a.func == "COUNT") {
                    ls.push_back("c" + aid + " += " + cvar + ";");
                } else if (a.func == "SUM") {
                    auto [av, _] = emit_expr(a.arg, ls, idx, "st", "gk", "wr", &l_cse, true);
                    std::string ct = cpp_type_name(a.dtype);
                    if (p_.probe_filter) {
                        ls.push_back("s" + aid + " += " + cvar + " ? static_cast<" + ct + ">(" + av + ") : " + ct + "(0);");
                        ls.push_back("h" + aid + " += " + cvar + ";");
                    } else {
                        ls.push_back("s" + aid + " += static_cast<" + ct + ">(" + av + ");");
                        ls.push_back("h" + aid + " += 1;");
                    }
                } else if (a.func == "AVG") {
                    auto [av, _] = emit_expr(a.arg, ls, idx, "st", "gk", "wr", &l_cse, true);
                    if (p_.probe_filter) {
                        ls.push_back("s" + aid + " += " + cvar + " ? double(" + av + ") : 0.0;");
                        ls.push_back("c" + aid + " += " + cvar + ";");
                    } else {
                        ls.push_back("s" + aid + " += double(" + av + ");");
                        ls.push_back("c" + aid + " += 1;");
                    }
                }
            }
            for (const auto& s : ls) out_ << "                " << s << "\n";
        }
        out_ << "            }\n            for (; i < hi; ++i) {\n";
        std::vector<std::string> ts;
        std::unordered_map<std::string, std::pair<std::string, std::string>> t_cse;
        if (p_.probe_filter) {
            auto [fv, _] = emit_expr(p_.probe_filter, ts, "i", "st", "gk", "wr", &t_cse, true);
            ts.push_back("if ((" + fv + ") == 0) continue;");
        }
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            if (a.func == "COUNT_STAR" || a.func == "COUNT") ts.push_back("c" + std::to_string(ai) + "_0 += 1;");
            else if (a.func == "SUM") {
                auto [av, _] = emit_expr(a.arg, ts, "i", "st", "gk", "wr", &t_cse, true);
                ts.push_back("s" + std::to_string(ai) + "_0 += static_cast<" + std::string(cpp_type_name(a.dtype)) + ">(" + av + "); h" + std::to_string(ai) + "_0 += 1;");
            } else if (a.func == "AVG") {
                auto [av, _] = emit_expr(a.arg, ts, "i", "st", "gk", "wr", &t_cse, true);
                ts.push_back("s" + std::to_string(ai) + "_0 += double(" + av + "); c" + std::to_string(ai) + "_0 += 1;");
            }
        }
        for (const auto& s : ts) out_ << "                " << s << "\n";
        out_ << "            }\n        }\n";
        for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
            const auto& a = p_.aggregates[ai];
            if (a.func == "COUNT_STAR" || a.func == "COUNT") out_ << "        st.a" << ai << " = c" << ai << "_0+c" << ai << "_1+c" << ai << "_2+c" << ai << "_3;\n";
            else if (a.func == "SUM") {
                out_ << "        st.a" << ai << " = (s" << ai << "_0+s" << ai << "_1)+(s" << ai << "_2+s" << ai << "_3);\n";
                out_ << "        st.a" << ai << "_has = ((h" << ai << "_0|h" << ai << "_1|h" << ai << "_2|h" << ai << "_3)!=0)?1:0;\n";
            } else if (a.func == "AVG") {
                out_ << "        st.a" << ai << "_sum = (s" << ai << "_0+s" << ai << "_1)+(s" << ai << "_2+s" << ai << "_3);\n";
                out_ << "        st.a" << ai << "_cnt = c" << ai << "_0+c" << ai << "_1+c" << ai << "_2+c" << ai << "_3;\n";
            }
        }
        out_ << "        locals[tid].st = std::move(st);\n    };\n";
        emit_thread_launch();
        out_ << "    AggState final_st{};\n    for (unsigned tid = 0; tid < nthreads; ++tid) final_st.merge(locals[tid].st);\n";
        emit_global_agg_to_rows();
    }

    void emit_general_global_agg() {
        bool has_cd = false;
        for (const auto& a : p_.aggregates) if (a.func == "COUNT_DISTINCT") has_cd = true;
        out_ << "    struct alignas(64) PadAgg { AggState st; };\n"
             << "    std::vector<PadAgg> locals(nthreads);\n"
             << "    std::atomic<size_t> next_rg{0};\n"
             << "    auto worker = [&](unsigned tid) {\n"
             << "        AggState st{};\n";
        if (is_inverted_semi()) {
            out_ << "        size_t _slo = (semi_matched_rows.size() * tid) / nthreads;\n"
                 << "        size_t _shi = (semi_matched_rows.size() * (tid + 1)) / nthreads;\n"
                 << "        for (size_t _si = _slo; _si < _shi; ++_si) {\n"
                 << "            int64_t i = semi_matched_rows[_si];\n";
        } else {
            out_ << "        for (;;) {\n"
                 << "            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);\n"
                 << "            if (pos >= active_rgs.size()) break;\n"
                 << "            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;\n"
                 << "            int64_t hi = std::min(t_rows[0], lo + rg_size);\n"
                 << "            for (int64_t i = lo; i < hi; ++i) {\n";
        }
        std::vector<std::string> body;
        emit_agg_update_lines(body, "st", "");
        emit_probe_pipeline(body, "                ");
        if (is_inverted_semi()) out_ << "        }\n        locals[tid].st = std::move(st);\n    };\n";
        else out_ << "            }\n        }\n        locals[tid].st = std::move(st);\n    };\n";
        emit_thread_launch();
        out_ << "    AggState final_st{};\n    for (unsigned tid = 0; tid < nthreads; ++tid) final_st.merge(locals[tid].st);\n";
        if (p_.joins.size() == 1 && p_.joins[0].join_type == "FULL") {
            out_ << "    { int64_t i = -1; AggState& st = final_st;\n"
                 << "      for (int64_t r_1 = 0; r_1 < t_rows[1]; ++r_1) {\n"
                 << "          if (r_matched_0[static_cast<size_t>(r_1)].load(std::memory_order_relaxed)) continue;\n";
            if (p_.post_join_filter) {
                std::vector<std::string> pj;
                auto [pv, pok] = emit_expr(p_.post_join_filter, pj);
                for (const auto& s : pj) out_ << "          " << s << "\n";
                out_ << "          if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
            }
            for (const auto& s : body) out_ << "          " << s << "\n";
            out_ << "      }\n    }\n";
        }
        if (has_cd) out_ << "    final_st.finalize();\n";
        emit_global_agg_to_rows();
    }

    void emit_global_agg_to_rows() {
        out_ << "    std::vector<OutputRow> rows;\n";
        std::string ind = "    ";
        if (p_.having) {
            std::vector<std::string> hs;
            auto [hv, hok] = emit_expr(p_.having, hs, "0", "final_st");
            for (const auto& s : hs) out_ << "    " << s << "\n";
            out_ << "    if ((" << hok << ") && ((" << hv << ") != 0)) {\n";
            ind = "        ";
        }
        out_ << ind << "OutputRow row{};\n";
        for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
            std::vector<std::string> os;
            auto [ov, ook] = emit_expr(p_.outputs[oi].expr, os, "0", "final_st");
            for (const auto& s : os) out_ << ind << s << "\n";
            std::string cv = (p_.outputs[oi].expr->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(p_.outputs[oi].expr->dtype)) + ">(" + ov + ")");
            out_ << ind << "row.c" << oi << " = " << cv << ";\n";
            if (p_.outputs[oi].expr->nullable) out_ << ind << "row.v" << oi << " = (" << ook << ") ? 1 : 0;\n";
        }
        out_ << ind << "rows.push_back(row);\n";
        if (p_.having) out_ << "    }\n";
    }

    void emit_group_entry_to_row(const std::string& ind) {
        if (p_.having) {
            std::vector<std::string> hs;
            auto [hv, hok] = emit_expr(p_.having, hs, "0", "st", "gk");
            for (const auto& s : hs) out_ << ind << s << "\n";
            out_ << ind << "if (!((" << hok << ") && ((" << hv << ") != 0))) continue;\n";
        }
        out_ << ind << "OutputRow row{};\n";
        for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
            std::vector<std::string> os;
            auto [ov, ook] = emit_expr(p_.outputs[oi].expr, os, "0", "st", "gk");
            for (const auto& s : os) out_ << ind << s << "\n";
            std::string cv = (p_.outputs[oi].expr->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(p_.outputs[oi].expr->dtype)) + ">(" + ov + ")");
            out_ << ind << "row.c" << oi << " = " << cv << ";\n";
            if (p_.outputs[oi].expr->nullable) out_ << ind << "row.v" << oi << " = (" << ook << ") ? 1 : 0;\n";
        }
        out_ << ind << "rows.push_back(row);\n";
    }

    void emit_dense_array_group_agg() {
        size_t nk = p_.dense_agg_key_ranges.empty() ? 1 : p_.dense_agg_key_ranges.size();
        std::vector<int64_t> k_los(nk), k_spans(nk), k_strides(nk, 1);
        uint64_t span = 1;
        if (p_.dense_agg_key_ranges.empty()) {
            k_los[0] = p_.dense_agg_range->first;
            k_spans[0] = p_.dense_agg_range->second - p_.dense_agg_range->first + 1;
            span = static_cast<uint64_t>(k_spans[0]);
        } else {
            for (size_t k = 0; k < nk; ++k) {
                k_los[k] = p_.dense_agg_key_ranges[k].first;
                k_spans[k] = p_.dense_agg_key_ranges[k].second - p_.dense_agg_key_ranges[k].first + 1;
            }
            for (int k = static_cast<int>(nk) - 2; k >= 0; --k) {
                k_strides[static_cast<size_t>(k)] = k_strides[static_cast<size_t>(k + 1)] * k_spans[static_cast<size_t>(k + 1)];
            }
            span = static_cast<uint64_t>(k_strides[0] * k_spans[0]);
        }
        bool has_cd = false;
        bool all_agg_bl = true;
        bool all_keys_bl = true;
        for (size_t k = 0; k < nk; ++k) {
            if (!is_branchless_safe(std::get<1>(p_.group_keys[k]))) all_keys_bl = false;
        }
        for (const auto& a : p_.aggregates) {
            if (a.func == "COUNT_DISTINCT") has_cd = true;
            if (a.arg && !is_branchless_safe(a.arg)) all_agg_bl = false;
        }
        bool use_sink = p_.joins.empty() && p_.probe_filter && is_branchless_safe(p_.probe_filter) &&
                        all_keys_bl && span <= 8192 && !has_cd && all_agg_bl;
        uint64_t alloc_span = use_sink ? (span + 1) : span;

        out_ << "    constexpr size_t kDenseSpan = " << span << "ULL;\n";
        for (size_t k = 0; k < nk; ++k) {
            out_ << "    constexpr int64_t kDenseLo_" << k << " = " << k_los[k] << "LL;\n";
            if (nk > 1 && k_strides[k] > 1) out_ << "    constexpr size_t kDenseStride_" << k << " = " << k_strides[k] << "ULL;\n";
        }
        out_ << "    std::vector<std::vector<AggState>> d_aggs(nthreads);\n"
             << "    std::vector<std::vector<uint8_t>> d_seen(nthreads);\n"
             << "    for (unsigned t = 0; t < nthreads; ++t) { d_aggs[t].resize(" << alloc_span << "ULL); d_seen[t].assign(" << alloc_span << "ULL, 0); }\n"
             << "    std::atomic<size_t> next_rg{0};\n"
             << "    auto worker = [&](unsigned tid) {\n"
             << "        AggState* __restrict my_a = d_aggs[tid].data();\n"
             << "        uint8_t* __restrict my_s = d_seen[tid].data();\n";
        if (is_inverted_semi()) {
            out_ << "        size_t _slo = (semi_matched_rows.size() * tid) / nthreads;\n"
                 << "        size_t _shi = (semi_matched_rows.size() * (tid + 1)) / nthreads;\n"
                 << "        for (size_t _si = _slo; _si < _shi; ++_si) {\n"
                 << "            int64_t i = semi_matched_rows[_si];\n";
        } else {
            out_ << "        for (;;) {\n"
                 << "            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);\n"
                 << "            if (pos >= active_rgs.size()) break;\n"
                 << "            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;\n"
                 << "            int64_t hi = std::min(t_rows[0], lo + rg_size);\n"
                 << "            for (int64_t i = lo; i < hi; ++i) {\n";
        }
        auto emit_slot_expr = [&](std::vector<std::string>& stmts, bool branchless) -> std::string {
            std::string expr;
            for (size_t k = 0; k < nk; ++k) {
                const auto& gir = std::get<1>(p_.group_keys[k]);
                auto [kv, _] = emit_expr(gir, stmts, "i", "st", "gk", "wr", nullptr, branchless);
                std::string term = "static_cast<size_t>(static_cast<int64_t>(" + kv + ") - kDenseLo_" + std::to_string(k) + ")";
                if (nk > 1 && k_strides[k] > 1) term = "(" + term + " * kDenseStride_" + std::to_string(k) + ")";
                if (k > 0) expr += " + ";
                expr += term;
            }
            return expr;
        };
        if (use_sink) {
            std::vector<std::string> pfs, ks, agb;
            auto [pv, _1] = emit_expr(p_.probe_filter, pfs, "i", "st", "gk", "wr", nullptr, true);
            for (const auto& s : pfs) out_ << "                " << s << "\n";
            std::string raw_slot = emit_slot_expr(ks, true);
            for (const auto& s : ks) out_ << "                " << s << "\n";
            out_ << "                size_t _raw_slot = " << raw_slot << ";\n"
                 << "                size_t _slot = ((" << pv << ") != 0) ? _raw_slot : kDenseSpan;\n"
                 << "                my_s[_slot] = 1;\n"
                 << "                AggState& st = my_a[_slot];\n";
            emit_agg_update_lines(agb, "st", "                ");
            for (const auto& s : agb) out_ << s << "\n";
        } else {
            std::vector<std::string> body, ks;
            std::string raw_slot = emit_slot_expr(ks, false);
            for (const auto& s : ks) body.push_back(s);
            body.push_back("size_t _slot = " + raw_slot + ";");
            body.push_back("my_s[_slot] = 1;");
            body.push_back("AggState& st = my_a[_slot];");
            emit_agg_update_lines(body, "st", "");
            emit_probe_pipeline(body, "                ");
        }
        if (is_inverted_semi()) out_ << "        }\n    };\n";
        else out_ << "            }\n        }\n    };\n";
        emit_thread_launch();

        auto emit_unpack_gk = [&](const std::string& ind) {
            out_ << ind << "GroupKey gk{};\n";
            if (nk == 1) {
                const auto& g0 = std::get<1>(p_.group_keys[0]);
                out_ << ind << "gk.k0 = static_cast<" << cpp_type_name(g0->dtype) << ">(kDenseLo_0 + static_cast<int64_t>(s));\n";
            } else {
                out_ << ind << "size_t _rem = s;\n";
                for (size_t k = 0; k < nk; ++k) {
                    const auto& gk_ir = std::get<1>(p_.group_keys[k]);
                    if (k_strides[k] > 1) {
                        out_ << ind << "gk.k" << k << " = static_cast<" << cpp_type_name(gk_ir->dtype)
                             << ">(kDenseLo_" << k << " + static_cast<int64_t>(_rem / kDenseStride_" << k << ")); _rem %= kDenseStride_" << k << ";\n";
                    } else {
                        out_ << ind << "gk.k" << k << " = static_cast<" << cpp_type_name(gk_ir->dtype)
                             << ">(kDenseLo_" << k << " + static_cast<int64_t>(_rem));\n";
                    }
                }
            }
        };

        if (span >= 4096) {
            out_ << "    std::vector<std::vector<OutputRow>> m_rows(nthreads);\n"
                 << "    auto m_worker = [&](unsigned tid) {\n"
                 << "        size_t slo = (kDenseSpan * tid) / nthreads;\n"
                 << "        size_t shi = (kDenseSpan * (tid + 1)) / nthreads;\n"
                 << "        auto& rows = m_rows[tid];\n"
                 << "        for (size_t s = slo; s < shi; ++s) {\n"
                 << "            uint8_t any = 0; AggState st{};\n"
                 << "            for (unsigned t = 0; t < nthreads; ++t) if (d_seen[t][s]) { st.merge(d_aggs[t][s]); any = 1; }\n"
                 << "            if (!any) continue;\n";
            emit_unpack_gk("            ");
            emit_group_entry_to_row("            ");
            out_ << "        }\n    };\n"
                 << "    warp_parallel(nthreads, m_worker);\n"
                 << "    size_t total_out = 0; for (auto& v : m_rows) total_out += v.size();\n"
                 << "    std::vector<OutputRow> rows; rows.reserve(total_out);\n"
                 << "    for (auto& v : m_rows) rows.insert(rows.end(), v.begin(), v.end());\n";
        } else {
            out_ << "    std::vector<OutputRow> rows; rows.reserve(kDenseSpan);\n"
                 << "    for (size_t s = 0; s < kDenseSpan; ++s) {\n"
                 << "        uint8_t any = 0; AggState st{};\n"
                 << "        for (unsigned t = 0; t < nthreads; ++t) if (d_seen[t][s]) { st.merge(d_aggs[t][s]); any = 1; }\n"
                 << "        if (!any) continue;\n";
            emit_unpack_gk("        ");
            emit_group_entry_to_row("        ");
            out_ << "    }\n";
        }
    }

    void emit_group_key_extract(std::vector<std::string>& stmts) {
        stmts.push_back("GroupKey gk{};");
        for (size_t ki = 0; ki < p_.group_keys.size(); ++ki) {
            const auto& g = std::get<1>(p_.group_keys[ki]);
            auto [kv, kok] = emit_expr(g, stmts);
            std::string cv = (g->dtype == WarpType::GERMAN_STRING) ? kv : ("static_cast<" + std::string(cpp_type_name(g->dtype)) + ">(" + kv + ")");
            std::string zv = (g->dtype == WarpType::GERMAN_STRING) ? "GSView{}" : (std::string(cpp_type_name(g->dtype)) + "(0)");
            if (g->nullable) {
                stmts.push_back("gk.kv" + std::to_string(ki) + " = (" + kok + ") ? 1 : 0;");
                stmts.push_back("gk.k" + std::to_string(ki) + " = gk.kv" + std::to_string(ki) + " ? " + cv + " : " + zv + ";");
            } else {
                stmts.push_back("gk.k" + std::to_string(ki) + " = " + cv + ";");
            }
        }
    }

    void emit_thread_local_group_agg() {
        bool has_cd = false;
        for (const auto& a : p_.aggregates) if (a.func == "COUNT_DISTINCT") has_cd = true;
        int64_t init_cap = std::max<int64_t>(256, std::min<int64_t>(32768, p_.est_groups * 2));
        out_ << "    std::vector<FlatGroupMap> maps; maps.reserve(nthreads);\n"
             << "    for (unsigned t = 0; t < nthreads; ++t) maps.emplace_back(" << init_cap << ");\n"
             << "    std::atomic<size_t> next_rg{0};\n"
             << "    auto worker = [&](unsigned tid) {\n"
             << "        FlatGroupMap& gm = maps[tid];\n";
        if (is_inverted_semi()) {
            out_ << "        size_t _slo = (semi_matched_rows.size() * tid) / nthreads;\n"
                 << "        size_t _shi = (semi_matched_rows.size() * (tid + 1)) / nthreads;\n"
                 << "        for (size_t _si = _slo; _si < _shi; ++_si) {\n"
                 << "            int64_t i = semi_matched_rows[_si];\n";
        } else {
            out_ << "        for (;;) {\n"
                 << "            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);\n"
                 << "            if (pos >= active_rgs.size()) break;\n"
                 << "            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;\n"
                 << "            int64_t hi = std::min(t_rows[0], lo + rg_size);\n"
                 << "            for (int64_t i = lo; i < hi; ++i) {\n";
        }
        std::vector<std::string> body;
        emit_group_key_extract(body);
        body.push_back("uint64_t gh = hash_group_key(gk);");
        body.push_back("AggState& st = gm.get_or_insert(gk, gh);");
        emit_agg_update_lines(body, "st", "");
        emit_probe_pipeline(body, "                ");
        if (is_inverted_semi()) out_ << "        }\n    };\n";
        else out_ << "            }\n        }\n    };\n";
        emit_thread_launch();

        // Parallel tree merge across thread-local FlatGroupMaps (O(log T) steps instead of serial T-1 merges)
        out_ << "    for (unsigned step = 1; step < nthreads; step <<= 1) {\n"
             << "        unsigned npairs = (nthreads + (step << 1) - 1) / (step << 1);\n"
             << "        auto m_fn = [&](unsigned pi) {\n"
             << "            unsigned dst = pi * (step << 1);\n"
             << "            unsigned src = dst + step;\n"
             << "            if (src >= nthreads) return;\n"
             << "            FlatGroupMap& dm = maps[dst];\n"
             << "            for (auto& e : maps[src].slots) {\n"
             << "                if (!e.hash) continue;\n"
             << "                dm.get_or_insert(e.key, e.hash).merge(e.val);\n"
             << "            }\n"
             << "            std::vector<FlatGroupMap::Entry>().swap(maps[src].slots);\n"
             << "        };\n"
             << "        warp_parallel(npairs, m_fn);\n"
             << "    }\n"
             << "    FlatGroupMap& merged = maps[0];\n"
             << "    std::vector<OutputRow> rows; rows.reserve(merged.count);\n"
             << "    for (auto& e : merged.slots) {\n"
             << "        if (!e.hash) continue;\n"
             << "        const GroupKey& gk = e.key; AggState& st = e.val;\n";
        if (has_cd) out_ << "        st.finalize();\n";
        emit_group_entry_to_row("        ");
        out_ << "    }\n";
    }

    void emit_radix_group_agg() {
        bool rle = use_radix_rle();
        out_ << "    constexpr size_t kParts = 64;\n"
             << "    std::vector<std::vector<std::vector<RadixItem>>> t_parts(nthreads);\n"
             << "    size_t res_p = (t_rows[0] >= 65536) ? std::min<size_t>(" << (rle ? "4096ULL" : "8192ULL")
             << ", std::max<size_t>(" << (rle ? "256ULL" : "512ULL") << ", static_cast<size_t>(t_rows[0]) / (static_cast<size_t>(nthreads) * "
             << (rle ? "256ULL" : "128ULL") << " + 1ULL))) : 0ULL;\n"
             << "    for (unsigned t = 0; t < nthreads; ++t) { t_parts[t].resize(kParts); if (res_p) for (size_t p = 0; p < kParts; ++p) t_parts[t][p].reserve(res_p); }\n"
             << "    std::atomic<size_t> next_rg{0};\n"
             << "    auto worker = [&](unsigned tid) {\n"
             << "        auto& my_p = t_parts[tid];\n";
        if (rle) {
            out_ << "        bool has_rle = false;\n"
                 << "        GroupKey rle_gk{};\n"
                 << "        uint64_t rle_h = 0;\n"
                 << "        AggState rle_st{};\n"
                 << "        auto flush_rle = [&]() {\n"
                 << "            if (has_rle) { my_p[rle_h >> 58].push_back({rle_h, rle_gk, rle_st}); has_rle = false; }\n"
                 << "        };\n";
        }
        if (is_inverted_semi()) {
            out_ << "        size_t _slo = (semi_matched_rows.size() * tid) / nthreads;\n"
                 << "        size_t _shi = (semi_matched_rows.size() * (tid + 1)) / nthreads;\n"
                 << "        for (size_t _si = _slo; _si < _shi; ++_si) {\n"
                 << "            int64_t i = semi_matched_rows[_si];\n";
        } else {
            out_ << "        for (;;) {\n"
                 << "            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);\n"
                 << "            if (pos >= active_rgs.size()) break;\n"
                 << "            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;\n"
                 << "            int64_t hi = std::min(t_rows[0], lo + rg_size);\n"
                 << "            for (int64_t i = lo; i < hi; ++i) {\n";
        }
        std::vector<std::string> body;
        emit_group_key_extract(body);
        if (rle) {
            body.push_back("if (!has_rle || !(gk == rle_gk)) { flush_rle(); rle_gk = gk; rle_h = hash_group_key(gk); rle_st = AggState{}; has_rle = true; }");
            emit_agg_update_lines(body, "rle_st", "");
        } else {
            body.push_back("uint64_t gh = hash_group_key(gk);");
            body.push_back("RadixItem ri{}; ri.hash = gh; ri.key = gk;");
            for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
                const auto& a = p_.aggregates[ai];
                if (!a.arg) continue;
                auto [av, aok] = emit_expr(a.arg, body);
                std::string cv = (a.arg->dtype == WarpType::GERMAN_STRING) ? av : ("static_cast<" + std::string(cpp_type_name(a.arg->dtype)) + ">(" + av + ")");
                std::string zv = (a.arg->dtype == WarpType::GERMAN_STRING) ? "GSView{}" : (std::string(cpp_type_name(a.arg->dtype)) + "(0)");
                if (a.arg->nullable) {
                    body.push_back("ri.vv" + std::to_string(ai) + " = (" + aok + ") ? 1 : 0;");
                    body.push_back("ri.v" + std::to_string(ai) + " = ri.vv" + std::to_string(ai) + " ? " + cv + " : " + zv + ";");
                } else {
                    body.push_back("ri.v" + std::to_string(ai) + " = " + cv + ";");
                }
            }
            body.push_back("my_p[gh >> 58].push_back(ri);");
        }
        emit_probe_pipeline(body, "                ");
        if (is_inverted_semi()) out_ << "        }\n" << (rle ? "        flush_rle();\n" : "") << "    };\n";
        else out_ << "            }\n        }\n" << (rle ? "        flush_rle();\n" : "") << "    };\n";
        emit_thread_launch();

        int64_t est_pp = std::max<int64_t>(256, (p_.est_groups / 64) * 2 + 256);
        out_ << "    std::vector<std::vector<OutputRow>> part_rows(kParts);\n"
             << "    std::atomic<size_t> next_p{0};\n"
             << "    auto p_worker = [&](unsigned) {\n"
             << "        for (;;) {\n"
             << "            size_t pid = next_p.fetch_add(1, std::memory_order_relaxed);\n"
             << "            if (pid >= kParts) break;\n"
             << "            FlatGroupMap gm(" << est_pp << ");\n"
             << "            for (unsigned t = 0; t < nthreads; ++t) {\n"
             << "                for (const auto& ri : t_parts[t][pid]) {\n";
        if (rle) {
            out_ << "                    gm.get_or_insert(ri.key, ri.hash).merge(ri.val);\n";
        } else {
            out_ << "                    AggState& st = gm.get_or_insert(ri.key, ri.hash);\n";
            for (size_t ai = 0; ai < p_.aggregates.size(); ++ai) {
                const auto& a = p_.aggregates[ai];
                std::string aid = std::to_string(ai);
                if (a.func == "COUNT_STAR") { out_ << "                    st.a" << aid << " += 1;\n"; continue; }
                std::string in2 = "                    ";
                if (a.arg->nullable) { out_ << "                    if (ri.vv" << aid << ") {\n"; in2 = "                        "; }
                if (a.func == "COUNT") out_ << in2 << "st.a" << aid << " += 1;\n";
                else if (a.func == "SUM") out_ << in2 << "st.a" << aid << " += static_cast<" << cpp_type_name(a.dtype) << ">(ri.v" << aid << "); st.a" << aid << "_has = 1;\n";
                else if (a.func == "AVG") out_ << in2 << "st.a" << aid << "_sum += double(ri.v" << aid << "); st.a" << aid << "_cnt += 1;\n";
                else if (a.func == "MIN") out_ << in2 << "if (!st.a" << aid << "_has || " << lt_expr("ri.v" + aid, "st.a" + aid, a.dtype) << ") { st.a" << aid << " = ri.v" << aid << "; st.a" << aid << "_has = 1; }\n";
                else if (a.func == "MAX") out_ << in2 << "if (!st.a" << aid << "_has || " << gt_expr("ri.v" + aid, "st.a" + aid, a.dtype) << ") { st.a" << aid << " = ri.v" << aid << "; st.a" << aid << "_has = 1; }\n";
                if (a.arg->nullable) out_ << "                    }\n";
            }
        }
        out_ << "                }\n                std::vector<RadixItem>().swap(t_parts[t][pid]);\n            }\n"
             << "            auto& rows = part_rows[pid]; rows.reserve(gm.count);\n"
             << "            for (auto& e : gm.slots) {\n"
             << "                if (!e.hash) continue;\n"
             << "                const GroupKey& gk = e.key; AggState& st = e.val;\n";
        emit_group_entry_to_row("                ");
        out_ << "            }\n        }\n    };\n"
             << "    warp_parallel(nthreads, p_worker);\n"
             << "    size_t total_out = 0; for (auto& pr : part_rows) total_out += pr.size();\n"
             << "    std::vector<OutputRow> rows; rows.reserve(total_out);\n"
             << "    for (auto& pr : part_rows) rows.insert(rows.end(), pr.begin(), pr.end());\n";
    }

    void emit_window_pipeline() {
        auto same_col_expr = [](const ExprIRPtr& a, const ExprIRPtr& b) -> bool {
            return a && b && a->kind == ExprIR::Kind::ColRef && b->kind == ExprIR::Kind::ColRef &&
                   a->table_slot == b->table_slot && a->col_index == b->col_index && a->dtype == b->dtype;
        };
        auto same_win_sort = [&](size_t a_idx, size_t b_idx) -> bool {
            const auto& wa = p_.windows[a_idx];
            const auto& wb = p_.windows[b_idx];
            if (wa.partition_by.size() != wb.partition_by.size() || wa.order_by.size() != wb.order_by.size()) return false;
            for (size_t pi = 0; pi < wa.partition_by.size(); ++pi) {
                if (!same_col_expr(wa.partition_by[pi], wb.partition_by[pi])) return false;
            }
            for (size_t oi = 0; oi < wa.order_by.size(); ++oi) {
                if (!same_col_expr(wa.order_by[oi].expr, wb.order_by[oi].expr)) return false;
                if (wa.order_by[oi].desc != wb.order_by[oi].desc || wa.order_by[oi].nulls_first != wb.order_by[oi].nulls_first) return false;
            }
            return true;
        };

        // Check if all window specs share identical PARTITION BY keys for 1-pass parallel partitioned execution!
        bool can_hash_part = !p_.windows.empty() && !p_.windows[0].partition_by.empty();
        if (can_hash_part) {
            for (size_t wi = 1; wi < p_.windows.size(); ++wi) {
                if (p_.windows[wi].partition_by.size() != p_.windows[0].partition_by.size()) { can_hash_part = false; break; }
                for (size_t pi = 0; pi < p_.windows[0].partition_by.size(); ++pi) {
                    if (!same_col_expr(p_.windows[wi].partition_by[pi], p_.windows[0].partition_by[pi])) {
                        can_hash_part = false; break;
                    }
                }
            }
        }

        // Check if we can use Dense Direct-Partition Parallel CSR (single bounded integer partition key on probe table, no joins/filter!)
        bool dense_win_csr = false;
        int64_t dw_lo = 0, dw_hi = 0;
        if (can_hash_part && p_.joins.empty() && !p_.probe_filter && p_.windows[0].partition_by.size() == 1) {
            const auto& pk = p_.windows[0].partition_by[0];
            if (pk->kind == ExprIR::Kind::ColRef && pk->table_slot == 0 && !pk->nullable && is_integer(pk->dtype)) {
                const auto& cm = p_.probe_table->columns[static_cast<size_t>(pk->col_index)];
                bool any_b = false;
                for (const auto& z : cm.zone_maps) {
                    if (z.has_bounds && !z.is_float) {
                        if (!any_b) { dw_lo = z.min_i; dw_hi = z.max_i; any_b = true; }
                        else { if (z.min_i < dw_lo) dw_lo = z.min_i; if (z.max_i > dw_hi) dw_hi = z.max_i; }
                    }
                }
                if (any_b && dw_hi >= dw_lo && (dw_hi - dw_lo + 1) >= 2 && (dw_hi - dw_lo + 1) <= 4096) {
                    dense_win_csr = true;
                }
            }
        }

        auto emit_winrow_fill = [&](std::vector<std::string>& body) {
            body.push_back("WinRow wr{}; wr.r0 = i;");
            for (size_t j = 0; j < p_.joins.size(); ++j) {
                body.push_back("wr.r" + std::to_string(j + 1) + " = r_" + std::to_string(j + 1) + ";");
            }
            for (size_t wi = 0; wi < p_.windows.size(); ++wi) {
                const auto& ws = p_.windows[wi];
                std::string w = std::to_string(wi);
                for (size_t pi = 0; pi < ws.partition_by.size(); ++pi) {
                    auto [pv, pok] = emit_expr(ws.partition_by[pi], body);
                    std::string cv = (ws.partition_by[pi]->dtype == WarpType::GERMAN_STRING) ? pv : ("static_cast<" + std::string(cpp_type_name(ws.partition_by[pi]->dtype)) + ">(" + pv + ")");
                    body.push_back("wr.wp" + w + "_" + std::to_string(pi) + " = " + cv + ";");
                    if (ws.partition_by[pi]->nullable) body.push_back("wr.wpv" + w + "_" + std::to_string(pi) + " = (" + pok + ") ? 1 : 0;");
                }
                for (size_t oi = 0; oi < ws.order_by.size(); ++oi) {
                    auto [ov, ook] = emit_expr(ws.order_by[oi].expr, body);
                    std::string cv = (ws.order_by[oi].expr->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(ws.order_by[oi].expr->dtype)) + ">(" + ov + ")");
                    body.push_back("wr.wo" + w + "_" + std::to_string(oi) + " = " + cv + ";");
                    if (ws.order_by[oi].expr->nullable) body.push_back("wr.wov" + w + "_" + std::to_string(oi) + " = (" + ook + ") ? 1 : 0;");
                }
                if (ws.arg) {
                    auto [av, aok] = emit_expr(ws.arg, body);
                    std::string cv = (ws.arg->dtype == WarpType::GERMAN_STRING) ? av : ("static_cast<" + std::string(cpp_type_name(ws.arg->dtype)) + ">(" + av + ")");
                    body.push_back("wr.wa" + w + " = " + cv + ";");
                    if (ws.arg->nullable) body.push_back("wr.wav" + w + " = (" + aok + ") ? 1 : 0;");
                }
                if (ws.default_expr) {
                    auto [dv, dok] = emit_expr(ws.default_expr, body);
                    std::string cv = (ws.default_expr->dtype == WarpType::GERMAN_STRING) ? dv : ("static_cast<" + std::string(cpp_type_name(ws.default_expr->dtype)) + ">(" + dv + ")");
                    body.push_back("wr.wd" + w + " = " + cv + ";");
                    if (ws.default_expr->nullable) body.push_back("wr.wdv" + w + " = (" + dok + ") ? 1 : 0;");
                }
            }
        };

        if (dense_win_csr) {
            uint64_t wspan = static_cast<uint64_t>(dw_hi - dw_lo + 1);
            std::string pk_col = "s0_c" + std::to_string(p_.windows[0].partition_by[0]->col_index);
            out_ << "    constexpr int64_t kDWLo = " << dw_lo << "LL;\n"
                 << "    constexpr size_t kWParts = " << wspan << "ULL;\n"
                 << "    unsigned wbt = (t_rows[0] >= 65536) ? nthreads : 1U;\n"
                 << "    std::vector<std::vector<uint32_t>> dw_cnt(wbt, std::vector<uint32_t>(kWParts, 0U));\n"
                 << "    auto dw_cnt_fn = [&](unsigned tid) {\n"
                 << "        int64_t rlo = (t_rows[0] * tid) / wbt;\n"
                 << "        int64_t rhi = (t_rows[0] * (tid + 1)) / wbt;\n"
                 << "        uint32_t* __restrict c = dw_cnt[tid].data();\n"
                 << "        for (int64_t i = rlo; i < rhi; ++i) {\n"
                 << "            uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << pk_col << "[i]) - kDWLo);\n"
                 << "            if (u < kWParts) ++c[u];\n"
                 << "        }\n    };\n"
                 << "    warp_parallel(wbt, dw_cnt_fn);\n"
                 << "    std::vector<size_t> dw_off(kWParts + 1, 0);\n"
                 << "    size_t dw_tot = 0;\n"
                 << "    for (size_t b = 0; b < kWParts; ++b) {\n"
                 << "        dw_off[b] = dw_tot;\n"
                 << "        for (unsigned t = 0; t < wbt; ++t) { uint32_t cnt = dw_cnt[t][b]; dw_cnt[t][b] = static_cast<uint32_t>(dw_tot); dw_tot += cnt; }\n"
                 << "    }\n"
                 << "    dw_off[kWParts] = dw_tot;\n"
                 << "    int32_t* dw_rows = dw_tot ? static_cast<int32_t*>(std::malloc(dw_tot * sizeof(int32_t))) : nullptr;\n"
                 << "    auto dw_scat_fn = [&](unsigned tid) {\n"
                 << "        int64_t rlo = (t_rows[0] * tid) / wbt;\n"
                 << "        int64_t rhi = (t_rows[0] * (tid + 1)) / wbt;\n"
                 << "        uint32_t* __restrict pos = dw_cnt[tid].data();\n"
                 << "        int32_t* __restrict dst = dw_rows;\n"
                 << "        for (int64_t i = rlo; i < rhi; ++i) {\n"
                 << "            uint64_t u = static_cast<uint64_t>(static_cast<int64_t>(" << pk_col << "[i]) - kDWLo);\n"
                 << "            if (u < kWParts) dst[pos[u]++] = static_cast<int32_t>(i);\n"
                 << "        }\n    };\n"
                 << "    warp_parallel(wbt, dw_scat_fn);\n"
                 << "    std::vector<std::vector<OutputRow>> wp_out(kWParts);\n"
                 << "    std::atomic<size_t> next_wp{0};\n"
                 << "    auto w_worker = [&](unsigned) {\n"
                 << "        std::vector<WinRow> buf_vec;\n"
                 << "        for (;;) {\n"
                 << "            size_t pid = next_wp.fetch_add(1, std::memory_order_relaxed);\n"
                 << "            if (pid >= kWParts) break;\n"
                 << "            size_t b_lo = dw_off[pid], b_hi = dw_off[pid + 1];\n"
                 << "            size_t b_sz = b_hi - b_lo;\n"
                 << "            if (b_sz == 0) continue;\n"
                 << "            buf_vec.resize(b_sz);\n"
                 << "            for (size_t _k = 0; _k < b_sz; ++_k) {\n"
                 << "                int64_t i = static_cast<int64_t>(dw_rows[b_lo + _k]);\n";
            std::vector<std::string> body;
            emit_winrow_fill(body);
            for (const auto& s : body) out_ << "                " << s << "\n";
            out_ << "                buf_vec[_k] = wr;\n"
                 << "            }\n"
                 << "            WinRow* buf = buf_vec.data();\n";
        } else {
            size_t n_parts = can_hash_part ? 64 : 1;
            out_ << "    constexpr size_t kWParts = " << n_parts << ";\n"
                 << "    std::vector<std::vector<std::vector<WinRow>>> tw_parts(nthreads);\n"
                 << "    size_t wres_p = (t_rows[0] >= 65536) ? 256ULL : 0ULL;\n"
                 << "    for (unsigned t = 0; t < nthreads; ++t) { tw_parts[t].resize(kWParts); if (wres_p) for (size_t p = 0; p < kWParts; ++p) tw_parts[t][p].reserve(wres_p); }\n"
                 << "    std::atomic<size_t> next_rg{0};\n"
                 << "    auto worker = [&](unsigned tid) {\n"
                 << "        auto& my_p = tw_parts[tid];\n"
                 << "        for (;;) {\n"
                 << "            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);\n"
                 << "            if (pos >= active_rgs.size()) break;\n"
                 << "            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;\n"
                 << "            int64_t hi = std::min(t_rows[0], lo + rg_size);\n"
                 << "            for (int64_t i = lo; i < hi; ++i) {\n";
            std::vector<std::string> body;
            emit_winrow_fill(body);
            if (can_hash_part) {
                body.push_back("uint64_t wh = 0x517cc1b727220a95ULL;");
                for (size_t pi = 0; pi < p_.windows[0].partition_by.size(); ++pi) {
                    std::ostringstream hos;
                    emit_hash_field(hos, "wr.wp0_" + std::to_string(pi), p_.windows[0].partition_by[pi]->dtype, "wp" + std::to_string(pi));
                    std::string hs = hos.str();
                    size_t ppos = 0;
                    while ((ppos = hs.find("h = warp_mix64(h ^", ppos)) != std::string::npos) {
                        hs.replace(ppos, 18, "wh = warp_mix64(wh ^");
                        ppos += 20;
                    }
                    body.push_back(hs);
                }
                body.push_back("my_p[wh >> 58].push_back(wr);");
            } else {
                body.push_back("my_p[0].push_back(wr);");
            }
            emit_probe_pipeline(body, "                ");
            out_ << "            }\n        }\n    };\n";
            emit_thread_launch();

            out_ << "    std::vector<std::vector<OutputRow>> wp_out(kWParts);\n"
                 << "    std::atomic<size_t> next_wp{0};\n"
                 << "    auto w_worker = [&](unsigned) {\n"
                 << "        for (;;) {\n"
                 << "            size_t pid = next_wp.fetch_add(1, std::memory_order_relaxed);\n"
                 << "            if (pid >= kWParts) break;\n"
                 << "            size_t tot = 0; for (unsigned t = 0; t < nthreads; ++t) tot += tw_parts[t][pid].size();\n"
                 << "            if (tot == 0) continue;\n"
                 << "            std::vector<WinRow> buf_vec; buf_vec.reserve(tot);\n"
                 << "            for (unsigned t = 0; t < nthreads; ++t) {\n"
                 << "                buf_vec.insert(buf_vec.end(), tw_parts[t][pid].begin(), tw_parts[t][pid].end());\n"
                 << "                std::vector<WinRow>().swap(tw_parts[t][pid]);\n"
                 << "            }\n"
                 << "            WinRow* buf = buf_vec.data();\n"
                 << "            size_t b_sz = buf_vec.size();\n";
        }

        for (size_t wi = 0; wi < p_.windows.size(); ++wi) {
            const auto& ws = p_.windows[wi];
            std::string w = std::to_string(wi);
            bool skip_sort = (wi > 0 && same_win_sort(wi - 1, wi));
            auto is_radix_key = [](const ExprIRPtr& e) -> bool {
                return e && !e->nullable && (is_integer(e->dtype) || is_float(e->dtype) || e->dtype == WarpType::BOOL);
            };
            auto emit_u64_key = [](const std::string& expr, WarpType dt, bool desc) -> std::string {
                std::string u;
                if (is_float(dt)) {
                    u = "[&](){ double _dv = double(" + expr + "); uint64_t _b = 0; std::memcpy(&_b, &_dv, 8); uint64_t _m = (_b >> 63) ? ~0ULL : (1ULL << 63); return _b ^ _m; }()";
                } else if (dt == WarpType::BOOL) {
                    u = "static_cast<uint64_t>(" + expr + ")";
                } else {
                    u = "(static_cast<uint64_t>(static_cast<int64_t>(" + expr + ")) ^ (1ULL << 63))";
                }
                return desc ? ("(~(" + u + "))") : u;
            };
            bool need_part_sort = !ws.partition_by.empty() && !dense_win_csr;
            bool need_ord_sort = !ws.order_by.empty();
            bool can_radix_sort = (!skip_sort && (!need_part_sort || (ws.partition_by.size() == 1 && is_radix_key(ws.partition_by[0]))) &&
                                   (!need_ord_sort || (ws.order_by.size() == 1 && is_radix_key(ws.order_by[0].expr))) &&
                                   (need_part_sort || need_ord_sort));
            if (can_radix_sort) {
                bool two_keys = (need_part_sort && need_ord_sort);
                out_ << "            if (b_sz >= 256) {\n";
                if (two_keys) {
                    std::string kh = emit_u64_key("buf[k].wp" + w + "_0", ws.partition_by[0]->dtype, false);
                    std::string kl = emit_u64_key("buf[k].wo" + w + "_0", ws.order_by[0].expr->dtype, ws.order_by[0].desc);
                    out_ << "                struct RRec { uint64_t hi; uint64_t lo; uint32_t idx; };\n"
                         << "                std::vector<RRec> rsrc(b_sz), rtmp(b_sz);\n"
                         << "                uint64_t f_hi = 0, f_lo = 0, d_hi = 0, d_lo = 0;\n"
                         << "                for (size_t k = 0; k < b_sz; ++k) {\n"
                         << "                    uint64_t kh = " << kh << ";\n"
                         << "                    uint64_t kl = " << kl << ";\n"
                         << "                    rsrc[k] = {kh, kl, static_cast<uint32_t>(k)};\n"
                         << "                    if (k == 0) { f_hi = kh; f_lo = kl; } else { d_hi |= (kh ^ f_hi); d_lo |= (kl ^ f_lo); }\n"
                         << "                }\n"
                         << "                auto rpass = [&](int shift, bool use_hi) {\n"
                         << "                    uint32_t cnt[256] = {};\n"
                         << "                    if (use_hi) { for (size_t k = 0; k < b_sz; ++k) ++cnt[(rsrc[k].hi >> shift) & 0xFFU]; }\n"
                         << "                    else { for (size_t k = 0; k < b_sz; ++k) ++cnt[(rsrc[k].lo >> shift) & 0xFFU]; }\n"
                         << "                    uint32_t sum = 0; for (int b = 0; b < 256; ++b) { uint32_t c = cnt[b]; cnt[b] = sum; sum += c; }\n"
                         << "                    if (use_hi) { for (size_t k = 0; k < b_sz; ++k) rtmp[cnt[(rsrc[k].hi >> shift) & 0xFFU]++] = rsrc[k]; }\n"
                         << "                    else { for (size_t k = 0; k < b_sz; ++k) rtmp[cnt[(rsrc[k].lo >> shift) & 0xFFU]++] = rsrc[k]; }\n"
                         << "                    rsrc.swap(rtmp);\n"
                         << "                };\n"
                         << "                for (int sh = 0; sh < 64; sh += 8) if ((d_lo >> sh) & 0xFFULL) rpass(sh, false);\n"
                         << "                for (int sh = 0; sh < 64; sh += 8) if ((d_hi >> sh) & 0xFFULL) rpass(sh, true);\n"
                         << "                std::vector<WinRow> sbuf(b_sz);\n"
                         << "                for (size_t k = 0; k < b_sz; ++k) sbuf[k] = buf[rsrc[k].idx];\n"
                         << "                std::memcpy(buf, sbuf.data(), b_sz * sizeof(WinRow));\n";
                } else {
                    std::string k1 = need_part_sort
                                         ? emit_u64_key("buf[k].wp" + w + "_0", ws.partition_by[0]->dtype, false)
                                         : emit_u64_key("buf[k].wo" + w + "_0", ws.order_by[0].expr->dtype, ws.order_by[0].desc);
                    out_ << "                struct RRec { uint64_t key; uint32_t idx; };\n"
                         << "                std::vector<RRec> rsrc(b_sz), rtmp(b_sz);\n"
                         << "                uint64_t f_k = 0, d_k = 0;\n"
                         << "                for (size_t k = 0; k < b_sz; ++k) {\n"
                         << "                    uint64_t kv = " << k1 << ";\n"
                         << "                    rsrc[k] = {kv, static_cast<uint32_t>(k)};\n"
                         << "                    if (k == 0) f_k = kv; else d_k |= (kv ^ f_k);\n"
                         << "                }\n"
                         << "                for (int sh = 0; sh < 64; sh += 8) {\n"
                         << "                    if (!((d_k >> sh) & 0xFFULL)) continue;\n"
                         << "                    uint32_t cnt[256] = {};\n"
                         << "                    for (size_t k = 0; k < b_sz; ++k) ++cnt[(rsrc[k].key >> sh) & 0xFFU];\n"
                         << "                    uint32_t sum = 0; for (int b = 0; b < 256; ++b) { uint32_t c = cnt[b]; cnt[b] = sum; sum += c; }\n"
                         << "                    for (size_t k = 0; k < b_sz; ++k) rtmp[cnt[(rsrc[k].key >> sh) & 0xFFU]++] = rsrc[k];\n"
                         << "                    rsrc.swap(rtmp);\n"
                         << "                }\n"
                         << "                std::vector<WinRow> sbuf(b_sz);\n"
                         << "                for (size_t k = 0; k < b_sz; ++k) sbuf[k] = buf[rsrc[k].idx];\n"
                         << "                std::memcpy(buf, sbuf.data(), b_sz * sizeof(WinRow));\n";
                }
                out_ << "            } else {\n";
            }
            if (!skip_sort && (need_part_sort || need_ord_sort)) {
                out_ << "            std::sort(buf, buf + b_sz, [](const WinRow& a, const WinRow& b) {\n";
                if (need_part_sort) {
                    for (size_t pi = 0; pi < ws.partition_by.size(); ++pi) {
                        std::string f = "wp" + w + "_" + std::to_string(pi);
                        std::string fv = "wpv" + w + "_" + std::to_string(pi);
                        WarpType dt = ws.partition_by[pi]->dtype;
                        if (ws.partition_by[pi]->nullable) {
                            out_ << "                if (a." << fv << " != b." << fv << ") return a." << fv << " > b." << fv << ";\n";
                            out_ << "                if (a." << fv << ") {\n";
                        }
                        if (dt == WarpType::GERMAN_STRING) {
                            out_ << "                int c = gs_cmp(a." << f << ", b." << f << "); if (c != 0) return c < 0;\n";
                        } else {
                            out_ << "                if (a." << f << " != b." << f << ") return a." << f << " < b." << f << ";\n";
                        }
                        if (ws.partition_by[pi]->nullable) out_ << "                }\n";
                    }
                }
                for (size_t oi = 0; oi < ws.order_by.size(); ++oi) {
                    std::string f = "wo" + w + "_" + std::to_string(oi);
                    std::string fv = "wov" + w + "_" + std::to_string(oi);
                    WarpType dt = ws.order_by[oi].expr->dtype;
                    if (ws.order_by[oi].expr->nullable) {
                        out_ << "                if (a." << fv << " != b." << fv << ") return " << (ws.order_by[oi].nulls_first ? ("a." + fv + " == 0") : ("a." + fv + " != 0")) << ";\n";
                        out_ << "                if (a." << fv << ") {\n";
                    }
                    if (dt == WarpType::GERMAN_STRING) {
                        out_ << "                int c = gs_cmp(a." << f << ", b." << f << "); if (c != 0) return c " << (ws.order_by[oi].desc ? "> 0" : "< 0") << ";\n";
                    } else {
                        out_ << "                if (a." << f << " != b." << f << ") return a." << f << " " << (ws.order_by[oi].desc ? ">" : "<") << " b." << f << ";\n";
                    }
                    if (ws.order_by[oi].expr->nullable) out_ << "                }\n";
                }
                out_ << "                return a.r0 < b.r0;\n            });\n";
                if (can_radix_sort) out_ << "            }\n";
            }

            // Evaluate window function `wi` per contiguous partition run `[p_lo, p_hi)`
            out_ << "            for (size_t p_lo = 0; p_lo < b_sz; ) {\n"
                 << "                size_t p_hi = p_lo + 1;\n";
            if (!ws.partition_by.empty() && !dense_win_csr) {
                out_ << "                while (p_hi < b_sz";
                for (size_t pi = 0; pi < ws.partition_by.size(); ++pi) {
                    std::string f = "wp" + w + "_" + std::to_string(pi);
                    std::string fv = "wpv" + w + "_" + std::to_string(pi);
                    std::string eq = eq_expr("buf[p_lo]." + f, "buf[p_hi]." + f, ws.partition_by[pi]->dtype);
                    if (ws.partition_by[pi]->nullable) {
                        out_ << " && (buf[p_lo]." << fv << " == buf[p_hi]." << fv << " && (!buf[p_lo]." << fv << " || " << eq << "))";
                    } else {
                        out_ << " && " << eq;
                    }
                }
                out_ << ") ++p_hi;\n";
            } else {
                out_ << "                p_hi = b_sz;\n";
            }

            auto emit_order_eq = [&](const std::string& ia, const std::string& ib) -> std::string {
                if (ws.order_by.empty()) return "true";
                std::string cond;
                for (size_t oi = 0; oi < ws.order_by.size(); ++oi) {
                    if (oi) cond += " && ";
                    std::string f = "wo" + w + "_" + std::to_string(oi);
                    std::string fv = "wov" + w + "_" + std::to_string(oi);
                    std::string eq = eq_expr("buf[" + ia + "]." + f, "buf[" + ib + "]." + f, ws.order_by[oi].expr->dtype);
                    if (ws.order_by[oi].expr->nullable) cond += "(buf[" + ia + "]." + fv + " == buf[" + ib + "]." + fv + " && (!buf[" + ia + "]." + fv + " || " + eq + "))";
                    else cond += eq;
                }
                return cond;
            };

            if (ws.func == "ROW_NUMBER") {
                out_ << "                for (size_t k = p_lo; k < p_hi; ++k) buf[k].w" << w << " = static_cast<int64_t>(k - p_lo + 1);\n";
            } else if (ws.func == "RANK") {
                out_ << "                int64_t rnk = 1;\n"
                     << "                for (size_t k = p_lo; k < p_hi; ++k) {\n"
                     << "                    if (k > p_lo && !(" << emit_order_eq("k - 1", "k") << ")) rnk = static_cast<int64_t>(k - p_lo + 1);\n"
                     << "                    buf[k].w" << w << " = rnk;\n                }\n";
            } else if (ws.func == "DENSE_RANK") {
                out_ << "                int64_t drnk = 1;\n"
                     << "                for (size_t k = p_lo; k < p_hi; ++k) {\n"
                     << "                    if (k > p_lo && !(" << emit_order_eq("k - 1", "k") << ")) ++drnk;\n"
                     << "                    buf[k].w" << w << " = drnk;\n                }\n";
            } else if (ws.func == "LAG" || ws.func == "LEAD") {
                int64_t off = (ws.func == "LAG") ? -ws.lag_offset : ws.lag_offset;
                out_ << "                for (size_t k = p_lo; k < p_hi; ++k) {\n"
                     << "                    int64_t tgt = static_cast<int64_t>(k) + (" << off << "LL);\n"
                     << "                    if (tgt >= static_cast<int64_t>(p_lo) && tgt < static_cast<int64_t>(p_hi)) {\n"
                     << "                        buf[k].w" << w << " = buf[static_cast<size_t>(tgt)].wa" << w << ";\n";
                if (ws.nullable) {
                    if (ws.arg->nullable) out_ << "                        buf[k].wv" << w << " = buf[static_cast<size_t>(tgt)].wav" << w << ";\n";
                    else out_ << "                        buf[k].wv" << w << " = 1;\n";
                }
                out_ << "                    } else {\n";
                if (ws.default_expr) {
                    out_ << "                        buf[k].w" << w << " = buf[k].wd" << w << ";\n";
                    if (ws.nullable) out_ << "                        buf[k].wv" << w << " = " << (ws.default_expr->nullable ? ("buf[k].wdv" + w) : "1") << ";\n";
                } else if (ws.nullable) {
                    out_ << "                        buf[k].wv" << w << " = 0;\n";
                }
                out_ << "                    }\n                }\n";
            } else {
                // Window aggregate: SUM, COUNT, COUNT_STAR, AVG, MIN, MAX
                bool is_running = (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedPreceding &&
                                   ws.frame_end.kind == FrameBoundAst::Kind::CurrentRow && ws.has_frame);
                bool is_running_default = (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedPreceding &&
                                           ws.frame_end.kind == FrameBoundAst::Kind::CurrentRow && !ws.has_frame);
                bool is_whole_part = (ws.frame_start.kind == FrameBoundAst::Kind::UnboundedPreceding &&
                                      ws.frame_end.kind == FrameBoundAst::Kind::UnboundedFollowing);
                if (is_whole_part) {
                    out_ << "                double psum = 0.0; int64_t pisum = 0, pcnt = 0; uint8_t phas = 0;\n";
                    if (ws.func == "MIN") out_ << "                " << cpp_type_name(ws.dtype) << " pmm = " << init_min_val(ws.dtype) << ";\n";
                    if (ws.func == "MAX") out_ << "                " << cpp_type_name(ws.dtype) << " pmm = " << init_max_val(ws.dtype) << ";\n";
                    out_ << "                for (size_t k = p_lo; k < p_hi; ++k) {\n";
                    if (ws.func == "COUNT_STAR") out_ << "                    ++pcnt;\n";
                    else {
                        if (ws.arg->nullable) out_ << "                    if (buf[k].wav" << w << ") {\n";
                        if (ws.func == "COUNT") out_ << "                        ++pcnt;\n";
                        else if (ws.func == "SUM") {
                            if (is_float(ws.dtype)) out_ << "                        psum += double(buf[k].wa" << w << "); phas = 1;\n";
                            else out_ << "                        pisum += static_cast<int64_t>(buf[k].wa" << w << "); phas = 1;\n";
                        } else if (ws.func == "AVG") out_ << "                        psum += double(buf[k].wa" << w << "); ++pcnt;\n";
                        else if (ws.func == "MIN") out_ << "                        if (!phas || " << lt_expr("buf[k].wa" + w, "pmm", ws.dtype) << ") { pmm = buf[k].wa" << w << "; phas = 1; }\n";
                        else if (ws.func == "MAX") out_ << "                        if (!phas || " << gt_expr("buf[k].wa" + w, "pmm", ws.dtype) << ") { pmm = buf[k].wa" << w << "; phas = 1; }\n";
                        if (ws.arg->nullable) out_ << "                    }\n";
                    }
                    out_ << "                }\n                for (size_t k = p_lo; k < p_hi; ++k) {\n";
                    if (ws.func == "COUNT_STAR" || ws.func == "COUNT") out_ << "                    buf[k].w" << w << " = pcnt;\n";
                    else if (ws.func == "SUM") out_ << "                    buf[k].w" << w << " = " << (is_float(ws.dtype) ? "psum" : "pisum") << "; buf[k].wv" << w << " = phas;\n";
                    else if (ws.func == "AVG") out_ << "                    buf[k].w" << w << " = (pcnt > 0) ? (psum / double(pcnt)) : 0.0; buf[k].wv" << w << " = (pcnt > 0) ? 1 : 0;\n";
                    else if (ws.func == "MIN" || ws.func == "MAX") out_ << "                    buf[k].w" << w << " = pmm; buf[k].wv" << w << " = phas;\n";
                    out_ << "                }\n";
                } else if (is_running || is_running_default) {
                    // For SQL default RANGE UNBOUNDED PRECEDING..CURRENT ROW, peers with identical ORDER BY get same running value!
                    out_ << "                double psum = 0.0; int64_t pisum = 0, pcnt = 0; uint8_t phas = 0;\n";
                    if (ws.func == "MIN") out_ << "                " << cpp_type_name(ws.dtype) << " pmm = " << init_min_val(ws.dtype) << ";\n";
                    if (ws.func == "MAX") out_ << "                " << cpp_type_name(ws.dtype) << " pmm = " << init_max_val(ws.dtype) << ";\n";
                    out_ << "                for (size_t k = p_lo; k < p_hi; ) {\n"
                         << "                    size_t peer_hi = k + 1;\n";
                    if (is_running_default && !ws.order_by.empty()) {
                        out_ << "                    while (peer_hi < p_hi && (" << emit_order_eq("k", "peer_hi") << ")) ++peer_hi;\n";
                    }
                    out_ << "                    for (size_t j = k; j < peer_hi; ++j) {\n";
                    if (ws.func == "COUNT_STAR") out_ << "                        ++pcnt;\n";
                    else {
                        if (ws.arg->nullable) out_ << "                        if (buf[j].wav" << w << ") {\n";
                        if (ws.func == "COUNT") out_ << "                            ++pcnt;\n";
                        else if (ws.func == "SUM") {
                            if (is_float(ws.dtype)) out_ << "                            psum += double(buf[j].wa" << w << "); phas = 1;\n";
                            else out_ << "                            pisum += static_cast<int64_t>(buf[j].wa" << w << "); phas = 1;\n";
                        } else if (ws.func == "AVG") out_ << "                            psum += double(buf[j].wa" << w << "); ++pcnt;\n";
                        else if (ws.func == "MIN") out_ << "                            if (!phas || " << lt_expr("buf[j].wa" + w, "pmm", ws.dtype) << ") { pmm = buf[j].wa" << w << "; phas = 1; }\n";
                        else if (ws.func == "MAX") out_ << "                            if (!phas || " << gt_expr("buf[j].wa" + w, "pmm", ws.dtype) << ") { pmm = buf[j].wa" << w << "; phas = 1; }\n";
                        if (ws.arg->nullable) out_ << "                        }\n";
                    }
                    out_ << "                    }\n                    for (size_t j = k; j < peer_hi; ++j) {\n";
                    if (ws.func == "COUNT_STAR" || ws.func == "COUNT") out_ << "                        buf[j].w" << w << " = pcnt;\n";
                    else if (ws.func == "SUM") out_ << "                        buf[j].w" << w << " = " << (is_float(ws.dtype) ? "psum" : "pisum") << "; buf[j].wv" << w << " = phas;\n";
                    else if (ws.func == "AVG") out_ << "                        buf[j].w" << w << " = (pcnt > 0) ? (psum / double(pcnt)) : 0.0; buf[j].wv" << w << " = (pcnt > 0) ? 1 : 0;\n";
                    else if (ws.func == "MIN" || ws.func == "MAX") out_ << "                        buf[j].w" << w << " = pmm; buf[j].wv" << w << " = phas;\n";
                    out_ << "                    }\n                    k = peer_hi;\n                }\n";
                } else {
                    // General ROWS BETWEEN start AND end frame
                    auto bound_expr = [](const FrameBoundAst& fb) -> std::string {
                        switch (fb.kind) {
                            case FrameBoundAst::Kind::UnboundedPreceding: return "static_cast<int64_t>(p_lo)";
                            case FrameBoundAst::Kind::UnboundedFollowing: return "static_cast<int64_t>(p_hi) - 1";
                            case FrameBoundAst::Kind::CurrentRow: return "static_cast<int64_t>(k)";
                            case FrameBoundAst::Kind::Preceding: return "static_cast<int64_t>(k) - " + std::to_string(fb.offset) + "LL";
                            case FrameBoundAst::Kind::Following: return "static_cast<int64_t>(k) + " + std::to_string(fb.offset) + "LL";
                        }
                        return "static_cast<int64_t>(k)";
                    };
                    out_ << "                for (size_t k = p_lo; k < p_hi; ++k) {\n"
                         << "                    int64_t flo = std::max<int64_t>(static_cast<int64_t>(p_lo), " << bound_expr(ws.frame_start) << ");\n"
                         << "                    int64_t fhi = std::min<int64_t>(static_cast<int64_t>(p_hi) - 1, " << bound_expr(ws.frame_end) << ");\n"
                         << "                    double psum = 0.0; int64_t pisum = 0, pcnt = 0; uint8_t phas = 0;\n";
                    if (ws.func == "MIN") out_ << "                    " << cpp_type_name(ws.dtype) << " pmm = " << init_min_val(ws.dtype) << ";\n";
                    if (ws.func == "MAX") out_ << "                    " << cpp_type_name(ws.dtype) << " pmm = " << init_max_val(ws.dtype) << ";\n";
                    out_ << "                    for (int64_t j = flo; j <= fhi; ++j) {\n";
                    if (ws.func == "COUNT_STAR") out_ << "                        ++pcnt;\n";
                    else {
                        if (ws.arg->nullable) out_ << "                        if (buf[static_cast<size_t>(j)].wav" << w << ") {\n";
                        if (ws.func == "COUNT") out_ << "                            ++pcnt;\n";
                        else if (ws.func == "SUM") {
                            if (is_float(ws.dtype)) out_ << "                            psum += double(buf[static_cast<size_t>(j)].wa" << w << "); phas = 1;\n";
                            else out_ << "                            pisum += static_cast<int64_t>(buf[static_cast<size_t>(j)].wa" << w << "); phas = 1;\n";
                        } else if (ws.func == "AVG") out_ << "                            psum += double(buf[static_cast<size_t>(j)].wa" << w << "); ++pcnt;\n";
                        else if (ws.func == "MIN") out_ << "                            if (!phas || " << lt_expr("buf[static_cast<size_t>(j)].wa" + w, "pmm", ws.dtype) << ") { pmm = buf[static_cast<size_t>(j)].wa" << w << "; phas = 1; }\n";
                        else if (ws.func == "MAX") out_ << "                            if (!phas || " << gt_expr("buf[static_cast<size_t>(j)].wa" + w, "pmm", ws.dtype) << ") { pmm = buf[static_cast<size_t>(j)].wa" << w << "; phas = 1; }\n";
                        if (ws.arg->nullable) out_ << "                        }\n";
                    }
                    out_ << "                    }\n";
                    if (ws.func == "COUNT_STAR" || ws.func == "COUNT") out_ << "                    buf[k].w" << w << " = pcnt;\n";
                    else if (ws.func == "SUM") out_ << "                    buf[k].w" << w << " = " << (is_float(ws.dtype) ? "psum" : "pisum") << "; buf[k].wv" << w << " = phas;\n";
                    else if (ws.func == "AVG") out_ << "                    buf[k].w" << w << " = (pcnt > 0) ? (psum / double(pcnt)) : 0.0; buf[k].wv" << w << " = (pcnt > 0) ? 1 : 0;\n";
                    else if (ws.func == "MIN" || ws.func == "MAX") out_ << "                    buf[k].w" << w << " = pmm; buf[k].wv" << w << " = phas;\n";
                    out_ << "                }\n";
                }
            }
            out_ << "                p_lo = p_hi;\n            }\n";
        }

        // Convert WinRow -> OutputRow (pushing Top-K heap into each parallel partition when ORDER BY + small LIMIT)
        bool can_topn_push = (!p_.order_by.empty() && p_.limit.has_value() && (*p_.limit + p_.offset) > 0 &&
                              (*p_.limit + p_.offset) <= 4096 && !p_.distinct);
        int64_t topk = can_topn_push ? (*p_.limit + p_.offset) : 0;
        if (can_topn_push) {
            out_ << "            auto& outv = wp_out[pid]; outv.reserve(" << topk << "ULL);\n"
                 << "            OutputRowLess wcmp{};\n";
        } else {
            out_ << "            auto& outv = wp_out[pid]; outv.reserve(b_sz);\n";
        }
        out_ << "            for (size_t _bi = 0; _bi < b_sz; ++_bi) {\n"
             << "                const auto& wr = buf[_bi];\n"
             << "                int64_t i = wr.r0;\n";
        for (size_t j = 0; j < p_.joins.size(); ++j) {
            out_ << "                int64_t r_" << (j + 1) << " = wr.r" << (j + 1) << ";\n";
        }
        out_ << "                OutputRow row{};\n";
        for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
            std::vector<std::string> os;
            auto [ov, ook] = emit_expr(p_.outputs[oi].expr, os, "i", "st", "gk", "wr");
            for (const auto& s : os) out_ << "                " << s << "\n";
            std::string cv = (p_.outputs[oi].expr->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(p_.outputs[oi].expr->dtype)) + ">(" + ov + ")");
            out_ << "                row.c" << oi << " = " << cv << ";\n";
            if (p_.outputs[oi].expr->nullable) out_ << "                row.v" << oi << " = (" << ook << ") ? 1 : 0;\n";
        }
        if (can_topn_push) {
            out_ << "                if (outv.size() < " << topk << "ULL) {\n"
                 << "                    outv.push_back(row);\n"
                 << "                    if (outv.size() == " << topk << "ULL) std::make_heap(outv.begin(), outv.end(), wcmp);\n"
                 << "                } else if (wcmp(row, outv.front())) {\n"
                 << "                    std::pop_heap(outv.begin(), outv.end(), wcmp); outv.back() = row; std::push_heap(outv.begin(), outv.end(), wcmp);\n"
                 << "                }\n            }\n        }\n    };\n";
        } else {
            out_ << "                outv.push_back(row);\n            }\n        }\n    };\n";
        }
        out_ << "    warp_parallel(kWParts == 1 ? 1U : nthreads, w_worker);\n";
        if (dense_win_csr) out_ << "    std::free(dw_rows);\n";
        out_ << "    size_t total_out = 0; for (auto& v : wp_out) total_out += v.size();\n"
             << "    std::vector<OutputRow> rows; rows.reserve(total_out);\n"
             << "    for (auto& v : wp_out) rows.insert(rows.end(), v.begin(), v.end());\n";
    }

    void emit_unaggregated_scan() {
        if (is_inverted_semi()) {
            out_ << "    std::vector<std::vector<OutputRow>> rg_rows(nthreads);\n"
                 << "    auto worker = [&](unsigned tid) {\n"
                 << "        size_t _slo = (semi_matched_rows.size() * tid) / nthreads;\n"
                 << "        size_t _shi = (semi_matched_rows.size() * (tid + 1)) / nthreads;\n"
                 << "        auto& out_vec = rg_rows[tid];\n"
                 << "        for (size_t _si = _slo; _si < _shi; ++_si) {\n"
                 << "            int64_t i = semi_matched_rows[_si];\n";
        } else {
            out_ << "    std::vector<std::vector<OutputRow>> rg_rows(active_rgs.size());\n"
                 << "    std::atomic<size_t> next_rg{0};\n"
                 << "    auto worker = [&](unsigned) {\n"
                 << "        for (;;) {\n"
                 << "            size_t pos = next_rg.fetch_add(1, std::memory_order_relaxed);\n"
                 << "            if (pos >= active_rgs.size()) break;\n"
                 << "            int64_t lo = static_cast<int64_t>(active_rgs[pos]) * rg_size;\n"
                 << "            int64_t hi = std::min(t_rows[0], lo + rg_size);\n"
                 << "            auto& out_vec = rg_rows[pos];\n"
                 << "            for (int64_t i = lo; i < hi; ++i) {\n";
        }
        std::vector<std::string> body;
        body.push_back("OutputRow row{};");
        for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
            auto [ov, ook] = emit_expr(p_.outputs[oi].expr, body);
            std::string cv = (p_.outputs[oi].expr->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(p_.outputs[oi].expr->dtype)) + ">(" + ov + ")");
            body.push_back("row.c" + std::to_string(oi) + " = " + cv + ";");
            if (p_.outputs[oi].expr->nullable) body.push_back("row.v" + std::to_string(oi) + " = (" + ook + ") ? 1 : 0;");
        }
        body.push_back("out_vec.push_back(row);");
        emit_probe_pipeline(body, "                ");
        if (is_inverted_semi()) out_ << "        }\n    };\n";
        else out_ << "            }\n        }\n    };\n";
        emit_thread_launch();
        out_ << "    size_t total_out = 0; for (auto& v : rg_rows) total_out += v.size();\n"
             << "    std::vector<OutputRow> rows; rows.reserve(total_out);\n"
             << "    for (auto& v : rg_rows) rows.insert(rows.end(), v.begin(), v.end());\n";
        if (p_.joins.size() == 1 && p_.joins[0].join_type == "FULL") {
            out_ << "    { int64_t i = -1;\n"
                 << "      for (int64_t r_1 = 0; r_1 < t_rows[1]; ++r_1) {\n"
                 << "          if (r_matched_0[static_cast<size_t>(r_1)].load(std::memory_order_relaxed)) continue;\n";
            if (p_.post_join_filter) {
                std::vector<std::string> pj;
                auto [pv, pok] = emit_expr(p_.post_join_filter, pj);
                for (const auto& s : pj) out_ << "          " << s << "\n";
                out_ << "          if (!((" << pok << ") && ((" << pv << ") != 0))) continue;\n";
            }
            out_ << "          OutputRow row{};\n";
            for (size_t oi = 0; oi < p_.outputs.size(); ++oi) {
                std::vector<std::string> os;
                auto [ov, ook] = emit_expr(p_.outputs[oi].expr, os);
                for (const auto& s : os) out_ << "          " << s << "\n";
                std::string cv = (p_.outputs[oi].expr->dtype == WarpType::GERMAN_STRING) ? ov : ("static_cast<" + std::string(cpp_type_name(p_.outputs[oi].expr->dtype)) + ">(" + ov + ")");
                out_ << "          row.c" << oi << " = " << cv << ";\n";
                if (p_.outputs[oi].expr->nullable) out_ << "          row.v" << oi << " = (" << ook << ") ? 1 : 0;\n";
            }
            out_ << "          rows.push_back(row);\n      }\n    }\n";
        }
    }

    void emit_post_sort_limit() {
        if (p_.distinct) {
            out_ << R"(    {
        size_t cap = 64; while (cap < rows.size() * 2 + 64) cap <<= 1;
        std::vector<uint64_t> hs(cap, 0); std::vector<size_t> idxs(cap, 0); size_t mask = cap - 1;
        std::vector<OutputRow> dedup; dedup.reserve(rows.size());
        for (const auto& r : rows) {
            uint64_t h = out_row_hash(r); size_t slot = h & mask; bool found = false;
            while (hs[slot]) { if (hs[slot] == h && out_row_eq(dedup[idxs[slot]], r)) { found = true; break; } slot = (slot + 1) & mask; }
            if (!found) { hs[slot] = h; idxs[slot] = dedup.size(); dedup.push_back(r); }
        }
        rows.swap(dedup);
    }
)";
        }
        if (!p_.order_by.empty()) {
            if (p_.limit.has_value() && (*p_.limit + p_.offset) <= 4096) {
                int64_t k = *p_.limit + p_.offset;
                out_ << "    if (rows.size() > " << k << "ULL) {\n"
                     << "        OutputRowLess cmp{};\n"
                     << "        std::vector<OutputRow> heap(rows.begin(), rows.begin() + " << k << ");\n"
                     << "        std::make_heap(heap.begin(), heap.end(), cmp);\n"
                     << "        for (size_t i = " << k << "; i < rows.size(); ++i) {\n"
                     << "            if (cmp(rows[i], heap.front())) {\n"
                     << "                std::pop_heap(heap.begin(), heap.end(), cmp); heap.back() = rows[i]; std::push_heap(heap.begin(), heap.end(), cmp);\n"
                     << "            }\n        }\n"
                     << "        std::sort(heap.begin(), heap.end(), cmp); rows.swap(heap);\n"
                     << "    } else { std::sort(rows.begin(), rows.end(), OutputRowLess{}); }\n";
            } else {
                out_ << "    std::sort(rows.begin(), rows.end(), OutputRowLess{});\n";
            }
        }
        if (p_.offset > 0) {
            out_ << "    if (rows.size() > " << p_.offset << "ULL) rows.erase(rows.begin(), rows.begin() + " << p_.offset << "); else rows.clear();\n";
        }
        if (p_.limit.has_value()) {
            out_ << "    if (rows.size() > " << *p_.limit << "ULL) rows.resize(" << *p_.limit << "ULL);\n";
        }
    }

    void emit_output_writer_fn() {
        out_ << "static __attribute__((noinline)) void post_sort_limit(std::vector<OutputRow>& rows) {\n";
        emit_post_sort_limit();
        out_ << "}\n\n";
        out_ << "static __attribute__((noinline)) void write_output_rows(const std::vector<OutputRow>& rows, const char* out_dir, bool quiet, double exec_ms) {\n";
        out_ << "    if (out_dir) {\n        const size_t n_out = rows.size();\n";
        for (size_t vi = 0; vi < visible_out_indices_.size(); ++vi) {
            size_t oi = visible_out_indices_[vi];
            const auto& oc = p_.outputs[oi];
            if (oc.expr->dtype == WarpType::GERMAN_STRING) {
                out_ << "        {\n"
                     << "            std::vector<DiskGS> dgs(n_out); std::vector<char> blob;\n"
                     << "            for (size_t i = 0; i < n_out; ++i) {\n"
                     << "                const GSView& g = rows[i].c" << oi << ";\n"
                     << "                dgs[i].len = g.len; dgs[i].prefix = g.prefix;\n"
                     << "                if (g.len <= 12) { dgs[i].offset = 0; std::memcpy(dgs[i].inline_tail, g.inline_tail, 8); }\n"
                     << "                else { dgs[i].offset = blob.size(); blob.insert(blob.end(), g.ptr, g.ptr + g.len); }\n"
                     << "            }\n"
                     << "            write_bin_file(out_dir, \"out_" << vi << ".data.bin\", dgs.data(), n_out * sizeof(DiskGS));\n"
                     << "            write_bin_file(out_dir, \"out_" << vi << ".blob.bin\", blob.data(), blob.size());\n"
                     << "        }\n";
            } else {
                std::string ct = cpp_type_name(oc.expr->dtype);
                out_ << "        { std::vector<" << ct << "> buf(n_out); for (size_t i = 0; i < n_out; ++i) buf[i] = rows[i].c" << oi
                     << "; write_bin_file(out_dir, \"out_" << vi << ".data.bin\", buf.data(), n_out * sizeof(" << ct << ")); }\n";
            }
            if (oc.expr->nullable) {
                out_ << "        { std::vector<uint8_t> vb(n_out); for (size_t i = 0; i < n_out; ++i) vb[i] = rows[i].v" << oi
                     << "; write_bin_file(out_dir, \"out_" << vi << ".valid.bin\", vb.data(), n_out); }\n";
            }
        }
        out_ << "        char mpath[1024]; std::snprintf(mpath, sizeof(mpath), \"%s/result.meta.json\", out_dir);\n"
             << "        FILE* mf = std::fopen(mpath, \"wb\");\n"
             << "        if (mf) { std::fprintf(mf, \"{\\\"num_rows\\\": %zu, \\\"exec_ms\\\": %.4f}\\n\", n_out, exec_ms); std::fclose(mf); }\n"
             << "    } else {\n";
        std::string hdr;
        for (size_t vi = 0; vi < visible_out_indices_.size(); ++vi) {
            if (vi) hdr += ",";
            hdr += p_.outputs[visible_out_indices_[vi]].name;
        }
        out_ << "        std::printf(\"" << cpp_escape(hdr) << "\\n\");\n"
             << "        for (size_t i = 0; i < rows.size(); ++i) {\n";
        for (size_t vi = 0; vi < visible_out_indices_.size(); ++vi) {
            size_t oi = visible_out_indices_[vi];
            const auto& oc = p_.outputs[oi];
            if (vi) out_ << "            std::putchar(',');\n";
            std::string ind = "            ";
            if (oc.expr->nullable) {
                out_ << "            if (!rows[i].v" << oi << ") { std::printf(\"NULL\"); } else {\n";
                ind = "                ";
            }
            WarpType dt = oc.expr->dtype;
            if (dt == WarpType::GERMAN_STRING) {
                out_ << ind << "{ char tb[12]; const char* p = gs_bytes(rows[i].c" << oi << ", tb); std::fwrite(p, 1, rows[i].c" << oi << ".len, stdout); }\n";
            } else if (dt == WarpType::DICT_STRING && !oc.dict_values.empty()) {
                out_ << ind << "{ int32_t code = rows[i].c" << oi << "; std::printf(\"%s\", (code >= 0 && code < kDictLen_" << oi << ") ? kDictStr_" << oi << "[code] : \"\"); }\n";
            } else if (dt == WarpType::INT64) {
                out_ << ind << "std::printf(\"%lld\", (long long)rows[i].c" << oi << ");\n";
            } else if (dt == WarpType::INT32 || dt == WarpType::DATE32) {
                out_ << ind << "std::printf(\"%d\", (int)rows[i].c" << oi << ");\n";
            } else if (dt == WarpType::BOOL) {
                out_ << ind << "std::printf(\"%s\", rows[i].c" << oi << " ? \"true\" : \"false\");\n";
            } else {
                out_ << ind << "std::printf(\"%.6f\", double(rows[i].c" << oi << "));\n";
            }
            if (oc.expr->nullable) out_ << "            }\n";
        }
        out_ << "            std::putchar('\\n');\n        }\n"
             << "        if (!quiet) std::fprintf(stderr, \"warpdb: rows=%zu exec_ms=%.3f\\n\", rows.size(), exec_ms);\n    }\n}\n\n";
    }

    void emit_main() {
        size_t n_slots = 1 + p_.joins.size();
        out_ << "int main(int argc, char** argv) {\n";
        out_ << "    const char* t_dirs[" << n_slots << "] = {";
        for (size_t s = 0; s < n_slots; ++s) {
            if (s) out_ << ", ";
            if (bake_paths_) {
                const auto& tbl = (s == 0) ? p_.probe_table : p_.joins[s - 1].build_table;
                out_ << "\"" << cpp_escape(tbl->path) << "\"";
            } else {
                out_ << "nullptr";
            }
        }
        out_ << "};\n    int64_t t_rows[" << n_slots << "] = {";
        for (size_t s = 0; s < n_slots; ++s) {
            if (s) out_ << ", ";
            const auto& tbl = (s == 0) ? p_.probe_table : p_.joins[s - 1].build_table;
            out_ << tbl->num_rows << "LL";
        }
        out_ << "};\n"
             << "    const char* out_dir = nullptr;\n"
             << "    const char* rg_file = nullptr;\n"
             << "    int64_t rg_size = " << p_.probe_table->row_group_size << "LL;\n"
             << "    unsigned nthreads = warp_hw_threads();\n"
             << "    bool quiet = false;\n"
             << "    bool serve_mode = false;\n";
        for (const auto& kv : p_.params) {
            out_ << "    " << cpp_type_name(kv.second) << " param_" << kv.first << "{};\n";
        }

        out_ << "    for (int a = 1; a < argc; ++a) {\n"
             << "        if ((std::strcmp(argv[a], \"--left\") == 0 || std::strcmp(argv[a], \"--t0\") == 0) && a + 1 < argc) t_dirs[0] = argv[++a];\n"
             << "        else if ((std::strcmp(argv[a], \"--left-rows\") == 0 || std::strcmp(argv[a], \"--t0-rows\") == 0) && a + 1 < argc) t_rows[0] = std::strtoll(argv[++a], nullptr, 10);\n";
        for (size_t s = 1; s < n_slots; ++s) {
            if (s == 1) {
                out_ << "        else if ((std::strcmp(argv[a], \"--right\") == 0 || std::strcmp(argv[a], \"--t1\") == 0) && a + 1 < argc) t_dirs[1] = argv[++a];\n"
                     << "        else if ((std::strcmp(argv[a], \"--right-rows\") == 0 || std::strcmp(argv[a], \"--t1-rows\") == 0) && a + 1 < argc) t_rows[1] = std::strtoll(argv[++a], nullptr, 10);\n";
            } else {
                out_ << "        else if (std::strcmp(argv[a], \"--t" << s << "\") == 0 && a + 1 < argc) t_dirs[" << s << "] = argv[++a];\n"
                     << "        else if (std::strcmp(argv[a], \"--t" << s << "-rows\") == 0 && a + 1 < argc) t_rows[" << s << "] = std::strtoll(argv[++a], nullptr, 10);\n";
            }
        }
        out_ << "        else if (std::strcmp(argv[a], \"--out-dir\") == 0 && a + 1 < argc) out_dir = argv[++a];\n"
             << "        else if (std::strcmp(argv[a], \"--rg-file\") == 0 && a + 1 < argc) rg_file = argv[++a];\n"
             << "        else if (std::strcmp(argv[a], \"--threads\") == 0 && a + 1 < argc) nthreads = static_cast<unsigned>(std::strtoul(argv[++a], nullptr, 10));\n"
             << "        else if (std::strcmp(argv[a], \"--quiet\") == 0) quiet = true;\n"
             << "        else if (std::strcmp(argv[a], \"--serve\") == 0) serve_mode = true;\n";
        for (const auto& kv : p_.params) {
            if (kv.second == WarpType::GERMAN_STRING) {
                out_ << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) param_" << kv.first << " = gs_from_cstr(argv[++a]);\n";
            } else if (is_float(kv.second)) {
                out_ << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) param_" << kv.first << " = static_cast<" << cpp_type_name(kv.second) << ">(std::strtod(argv[++a], nullptr));\n";
            } else {
                out_ << "        else if (std::strcmp(argv[a], \"--p" << kv.first << "\") == 0 && a + 1 < argc) param_" << kv.first << " = static_cast<" << cpp_type_name(kv.second) << ">(std::strtoll(argv[++a], nullptr, 10));\n";
            }
        }
        out_ << "    }\n    unsigned default_nthreads = nthreads;\n";
        for (size_t s = 0; s < n_slots; ++s) {
            out_ << "    if (!t_dirs[" << s << "]) { std::fprintf(stderr, \"warpdb: missing table dir " << s << "\\n\"); return 2; }\n";
        }

        // mmap ONLY pruned columns per table slot
        out_ << "    char fpath[1024];\n";
        for (size_t s = 0; s < n_slots; ++s) {
            for (const auto& cm : p_.cols_used_per_slot[s]) {
                std::string pfx = "s" + std::to_string(s) + "_c" + std::to_string(cm.index);
                out_ << "    MmapBuf " << pfx << "_mb; std::snprintf(fpath, sizeof(fpath), \"%s/" << cm.data_file << "\", t_dirs[" << s << "]); " << pfx << "_mb.open_ro(fpath);\n";
                if (cm.dtype == WarpType::GERMAN_STRING) {
                    out_ << "    const DiskGS* __restrict " << pfx << " = static_cast<const DiskGS*>(" << pfx << "_mb.ptr);\n";
                    out_ << "    MmapBuf " << pfx << "_bb; std::snprintf(fpath, sizeof(fpath), \"%s/" << cm.blob_file << "\", t_dirs[" << s << "]); " << pfx << "_bb.open_ro(fpath);\n";
                    out_ << "    const char* __restrict " << pfx << "_b = static_cast<const char*>(" << pfx << "_bb.ptr);\n";
                } else {
                    out_ << "    const " << cpp_type_name(cm.dtype) << "* __restrict " << pfx << " = static_cast<const " << cpp_type_name(cm.dtype) << "*>(" << pfx << "_mb.ptr);\n";
                }
                if (cm.has_nulls && !cm.valid_file.empty()) {
                    out_ << "    MmapBuf " << pfx << "_mv; std::snprintf(fpath, sizeof(fpath), \"%s/" << cm.valid_file << "\", t_dirs[" << s << "]); " << pfx << "_mv.open_ro(fpath);\n";
                    out_ << "    const uint8_t* __restrict " << pfx << "_v = static_cast<const uint8_t*>(" << pfx << "_mv.ptr);\n";
                }
            }
        }

        out_ << "    auto run_once = [&]() {\n"
             << "    std::vector<int32_t> active_rgs = load_active_rgs(rg_file, t_rows[0], rg_size);\n"
             << "    if (active_rgs.size() < nthreads && !active_rgs.empty()) nthreads = static_cast<unsigned>(active_rgs.size());\n"
             << "    if (nthreads == 0) nthreads = 1;\n"
             << "    double t_exec_start = warp_now_ms();\n";

        if (!p_.joins.empty()) emit_join_builds();

        if (p_.has_windows) {
            emit_window_pipeline();
        } else if (p_.is_aggregate && p_.group_keys.empty()) {
            if (can_use_fast_4way_global_agg()) emit_fast_4way_global_agg();
            else emit_general_global_agg();
        } else if (p_.is_aggregate && !p_.group_keys.empty()) {
            if (p_.dense_agg_range.has_value()) emit_dense_array_group_agg();
            else if (p_.use_radix_agg) emit_radix_group_agg();
            else emit_thread_local_group_agg();
        } else {
            emit_unaggregated_scan();
        }

        out_ << "    post_sort_limit(rows);\n"
             << "    double exec_ms = warp_now_ms() - t_exec_start;\n"
             << "    write_output_rows(rows, out_dir, quiet, exec_ms);\n";
        out_ << "    };\n"
             << "    if (!serve_mode) { run_once(); std::fflush(nullptr); _exit(0); }\n"
             << "    char req_line[8192];\n"
             << "    while (std::fgets(req_line, sizeof(req_line), stdin)) {\n"
             << "        size_t rlen = std::strlen(req_line);\n"
             << "        while (rlen > 0 && (req_line[rlen - 1] == '\\n' || req_line[rlen - 1] == '\\r')) req_line[--rlen] = '\\0';\n"
             << "        if (rlen == 0 || std::strcmp(req_line, \"QUIT\") == 0) break;\n"
             << "        char* fields[64]; int nf = 0; char* cur_p = req_line;\n"
             << "        while (nf < 64) { fields[nf++] = cur_p; char* tab = std::strchr(cur_p, '\\t'); if (!tab) break; *tab = '\\0'; cur_p = tab + 1; }\n"
             << "        if (nf < 3) break;\n"
             << "        out_dir = fields[0];\n"
             << "        rg_file = (std::strcmp(fields[1], \"-\") == 0) ? nullptr : fields[1];\n"
             << "        unsigned req_t = static_cast<unsigned>(std::strtoul(fields[2], nullptr, 10));\n"
             << "        nthreads = (req_t > 0) ? req_t : default_nthreads;\n";
        int pord = 0;
        for (const auto& kv : p_.params) {
            int fidx = 3 + pord++;
            if (kv.second == WarpType::GERMAN_STRING) {
                out_ << "        if (nf > " << fidx << ") param_" << kv.first << " = gs_from_cstr(fields[" << fidx << "]);\n";
            } else if (is_float(kv.second)) {
                out_ << "        if (nf > " << fidx << ") param_" << kv.first << " = static_cast<" << cpp_type_name(kv.second) << ">(std::strtod(fields[" << fidx << "], nullptr));\n";
            } else {
                out_ << "        if (nf > " << fidx << ") param_" << kv.first << " = static_cast<" << cpp_type_name(kv.second) << ">(std::strtoll(fields[" << fidx << "], nullptr, 10));\n";
            }
        }
        out_ << "        run_once();\n        std::fputs(\"OK\\n\", stdout); std::fflush(stdout);\n    }\n"
             << "    std::fflush(nullptr); _exit(0);\n}\n";
    }
};

}  // namespace

std::string generate_query_cpp(const QueryPlan& plan, bool bake_table_paths) {
    return Codegen(plan, bake_table_paths).generate();
}

}  // namespace warpdb
