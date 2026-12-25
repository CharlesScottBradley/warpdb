#include "warpdb/planner.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>
#include <sstream>
#include <stdexcept>

#include "warpdb/german_string.hpp"

namespace warpdb {

namespace {

bool like_match_cpp(std::string_view s, std::string_view p, bool ci) {
    size_t si = 0, pi = 0, star_pi = std::string_view::npos, star_si = 0;
    while (si < s.size()) {
        if (pi < p.size() && p[pi] == '%') {
            star_pi = pi++;
            star_si = si;
        } else if (pi < p.size() && (p[pi] == '_' || (ci ? std::tolower(static_cast<unsigned char>(p[pi])) == std::tolower(static_cast<unsigned char>(s[si])) : p[pi] == s[si]))) {
            ++si;
            ++pi;
        } else if (star_pi != std::string_view::npos) {
            pi = star_pi + 1;
            si = ++star_si;
        } else {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == '%') ++pi;
    return pi == p.size();
}

void collect_slots(const ExprIRPtr& e, std::set<int32_t>& out) {
    if (!e) return;
    if (e->kind == ExprIR::Kind::ColRef) {
        out.insert(e->table_slot);
        return;
    }
    collect_slots(e->left, out);
    collect_slots(e->right, out);
    for (const auto& a : e->args) collect_slots(a, out);
    for (const auto& wt : e->whens) {
        collect_slots(wt.first, out);
        collect_slots(wt.second, out);
    }
}

void split_conjuncts(const ExprIRPtr& e, std::vector<ExprIRPtr>& out) {
    if (!e) return;
    if (e->kind == ExprIR::Kind::Binary && e->op == "AND") {
        split_conjuncts(e->left, out);
        split_conjuncts(e->right, out);
        return;
    }
    out.push_back(e);
}

ExprIRPtr combine_conjuncts(const std::vector<ExprIRPtr>& conjs) {
    if (conjs.empty()) return nullptr;
    ExprIRPtr cur = conjs[0];
    for (size_t i = 1; i < conjs.size(); ++i) {
        auto n = std::make_shared<ExprIR>();
        n->kind = ExprIR::Kind::Binary;
        n->op = "AND";
        n->dtype = WarpType::BOOL;
        n->nullable = cur->nullable || conjs[i]->nullable;
        n->left = cur;
        n->right = conjs[i];
        cur = n;
    }
    return cur;
}

std::string expr_key_str(const ExprIRPtr& e) {
    if (!e) return "";
    std::ostringstream oss;
    oss << static_cast<int>(e->kind) << ":" << static_cast<int>(e->dtype) << ":" << e->op << ":";
    switch (e->kind) {
        case ExprIR::Kind::Lit:
            oss << e->is_null << ":" << e->ival << ":" << e->dval << ":" << e->sval;
            break;
        case ExprIR::Kind::Param:
            oss << e->param_index;
            break;
        case ExprIR::Kind::ColRef:
            oss << e->table_slot << "." << e->col_index;
            break;
        case ExprIR::Kind::GroupKeyRef:
        case ExprIR::Kind::AggRef:
        case ExprIR::Kind::WinRef:
            oss << e->ref_index;
            break;
        default:
            oss << "(" << expr_key_str(e->left) << "," << expr_key_str(e->right);
            for (const auto& a : e->args) oss << "," << expr_key_str(a);
            for (const auto& w : e->whens) oss << ",W(" << expr_key_str(w.first) << "," << expr_key_str(w.second) << ")";
            oss << ")";
            break;
    }
    return oss.str();
}

bool ast_contains_agg(const ExprAstPtr& e) {
    if (!e) return false;
    if (e->kind == ExprAst::Kind::FuncCall) {
        if (e->window.has_value()) return false; // window fn is NOT a group aggregate
        const auto& fn = e->sval;
        if (fn == "COUNT" || fn == "SUM" || fn == "AVG" || fn == "MIN" || fn == "MAX") return true;
    }
    if (ast_contains_agg(e->left) || ast_contains_agg(e->right) || ast_contains_agg(e->third)) return true;
    for (const auto& a : e->args) if (ast_contains_agg(a)) return true;
    for (const auto& w : e->whens) if (ast_contains_agg(w.first) || ast_contains_agg(w.second)) return true;
    return false;
}

bool ast_contains_window(const ExprAstPtr& e) {
    if (!e) return false;
    if (e->kind == ExprAst::Kind::FuncCall && e->window.has_value()) return true;
    if (ast_contains_window(e->left) || ast_contains_window(e->right) || ast_contains_window(e->third)) return true;
    for (const auto& a : e->args) if (ast_contains_window(a)) return true;
    for (const auto& w : e->whens) if (ast_contains_window(w.first) || ast_contains_window(w.second)) return true;
    return false;
}

struct SlotInfo {
    std::string alias;
    std::shared_ptr<TableMeta> table;
    int32_t slot = 0;
    bool nullable_from_outer = false;
};

struct Binder {
    std::vector<SlotInfo> slots;
    std::unordered_map<std::string, int32_t> alias_to_slot;
    const std::unordered_map<std::string, std::shared_ptr<UdfSpec>>& udfs;
    std::map<int32_t, WarpType>& param_types;
    std::vector<AggSpec>* aggs = nullptr;
    std::vector<std::tuple<std::string, ExprIRPtr, std::vector<std::string>>>* group_keys = nullptr;
    std::unordered_map<std::string, int32_t> group_key_index;
    std::vector<WindowSpec>* windows = nullptr;

    void rebuild_alias_map() {
        alias_to_slot.clear();
        for (const auto& s : slots) {
            alias_to_slot[to_lower(s.alias)] = s.slot;
            if (alias_to_slot.find(to_lower(s.table->name)) == alias_to_slot.end()) {
                alias_to_slot[to_lower(s.table->name)] = s.slot;
            }
        }
    }

    ExprIRPtr make_lit_double(double v) {
        auto e = std::make_shared<ExprIR>();
        e->kind = ExprIR::Kind::Lit;
        e->dtype = WarpType::FLOAT64;
        e->dval = v;
        return e;
    }

    ExprIRPtr make_lit_str(const std::string& s) {
        auto e = std::make_shared<ExprIR>();
        e->kind = ExprIR::Kind::Lit;
        e->dtype = WarpType::GERMAN_STRING;
        e->sval = s;
        return e;
    }

    ExprIRPtr bind_col(const std::string& tname, const std::string& cname) {
        int32_t found_slot = -1;
        int32_t found_ci = -1;
        if (!tname.empty()) {
            auto it = alias_to_slot.find(to_lower(tname));
            if (it == alias_to_slot.end()) {
                throw std::runtime_error("Unknown table alias: " + tname);
            }
            found_slot = it->second;
            found_ci = slots[static_cast<size_t>(found_slot)].table->find_col(cname);
            if (found_ci < 0) {
                throw std::runtime_error("Column '" + cname + "' not found in table '" + tname + "'");
            }
        } else {
            for (const auto& s : slots) {
                int32_t ci = s.table->find_col(cname);
                if (ci >= 0) {
                    if (found_slot >= 0) {
                        throw std::runtime_error("Ambiguous column name: " + cname);
                    }
                    found_slot = s.slot;
                    found_ci = ci;
                }
            }
            if (found_slot < 0) {
                throw std::runtime_error("Column not found: " + cname);
            }
        }
        const auto& si = slots[static_cast<size_t>(found_slot)];
        const auto& cm = si.table->columns[static_cast<size_t>(found_ci)];
        auto e = std::make_shared<ExprIR>();
        e->kind = ExprIR::Kind::ColRef;
        e->table_slot = found_slot;
        e->col_index = cm.index;
        e->col_name = cm.name;
        e->dtype = cm.dtype;
        e->col_has_nulls = cm.has_nulls;
        e->nullable = cm.has_nulls || si.nullable_from_outer;
        e->dict_values = cm.dict_values;
        return e;
    }

    ExprIRPtr maybe_match_group_key(const ExprIRPtr& raw) {
        if (!group_keys || group_key_index.empty()) return raw;
        auto it = group_key_index.find(expr_key_str(raw));
        if (it != group_key_index.end()) {
            const auto& gk = (*group_keys)[static_cast<size_t>(it->second)];
            auto r = std::make_shared<ExprIR>();
            r->kind = ExprIR::Kind::GroupKeyRef;
            r->ref_index = it->second;
            r->dtype = std::get<1>(gk)->dtype;
            r->nullable = std::get<1>(gk)->nullable;
            r->dict_values = std::get<2>(gk);
            return r;
        }
        return raw;
    }

    ExprIRPtr bind(const ExprAstPtr& a, bool allow_agg = false, bool allow_win = false) {
        if (!a) return nullptr;

        // If we are in post-aggregate context, check if this entire AST matches a GROUP BY key first
        if (allow_agg && group_keys && !group_key_index.empty() && !ast_contains_agg(a)) {
            if (a->kind == ExprAst::Kind::Column || a->kind == ExprAst::Kind::Binary || a->kind == ExprAst::Kind::Cast || a->kind == ExprAst::Kind::FuncCall || a->kind == ExprAst::Kind::Extract) {
                // Temporarily bind without agg/group substitution to check exact group key match
                auto saved_gk = group_keys;
                group_keys = nullptr;
                ExprIRPtr raw_try;
                bool ok = true;
                try { raw_try = bind(a, false, false); } catch (...) { ok = false; }
                group_keys = saved_gk;
                if (ok && raw_try) {
                    auto it = group_key_index.find(expr_key_str(raw_try));
                    if (it != group_key_index.end()) {
                        const auto& gk = (*group_keys)[static_cast<size_t>(it->second)];
                        auto r = std::make_shared<ExprIR>();
                        r->kind = ExprIR::Kind::GroupKeyRef;
                        r->ref_index = it->second;
                        r->dtype = std::get<1>(gk)->dtype;
                        r->nullable = std::get<1>(gk)->nullable;
                        r->dict_values = std::get<2>(gk);
                        return r;
                    }
                }
            }
        }

        switch (a->kind) {
            case ExprAst::Kind::LitNull: {
                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::Lit;
                e->is_null = true;
                e->nullable = true;
                e->dtype = WarpType::INT64;
                return e;
            }
            case ExprAst::Kind::LitBool: {
                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::Lit;
                e->dtype = WarpType::BOOL;
                e->bval = a->bval;
                e->ival = a->bval ? 1 : 0;
                return e;
            }
            case ExprAst::Kind::LitInt: {
                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::Lit;
                e->dtype = (a->ival >= INT32_MIN && a->ival <= INT32_MAX) ? WarpType::INT32 : WarpType::INT64;
                e->ival = a->ival;
                return e;
            }
            case ExprAst::Kind::LitFloat:
                return make_lit_double(a->dval);
            case ExprAst::Kind::LitString:
                return make_lit_str(a->sval);
            case ExprAst::Kind::LitDate: {
                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::Lit;
                e->dtype = WarpType::DATE32;
                e->ival = a->ival;
                e->sval = a->sval;
                return e;
            }
            case ExprAst::Kind::LitInterval: {
                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::Lit;
                e->dtype = WarpType::INT64;
                e->ival = a->ival;
                e->sval = a->sval; // DAY, MONTH, YEAR
                return e;
            }
            case ExprAst::Kind::Param: {
                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::Param;
                e->param_index = static_cast<int32_t>(a->ival);
                e->dtype = WarpType::FLOAT64; // refined by context
                if (param_types.find(e->param_index) == param_types.end()) {
                    param_types[e->param_index] = WarpType::FLOAT64;
                } else {
                    e->dtype = param_types[e->param_index];
                }
                return e;
            }
            case ExprAst::Kind::Column: {
                auto c = bind_col(a->table_name, a->sval);
                return maybe_match_group_key(c);
            }
            case ExprAst::Kind::Unary: {
                auto sub = bind(a->left, allow_agg, allow_win);
                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::Unary;
                e->op = a->sval;
                e->left = sub;
                if (e->op == "IS_NULL" || e->op == "IS_NOT_NULL") {
                    e->dtype = WarpType::BOOL;
                    e->nullable = false;
                } else if (e->op == "NOT") {
                    e->dtype = WarpType::BOOL;
                    e->nullable = sub->nullable;
                } else {
                    e->dtype = sub->dtype;
                    e->nullable = sub->nullable;
                }
                return e;
            }
            case ExprAst::Kind::Cast: {
                WarpType target = sql_type_to_warp(a->sval);
                if (target == WarpType::DATE32 && a->left->kind == ExprAst::Kind::LitString) {
                    auto e = std::make_shared<ExprIR>();
                    e->kind = ExprIR::Kind::Lit;
                    e->dtype = WarpType::DATE32;
                    e->ival = parse_date_literal(a->left->sval);
                    e->sval = a->left->sval;
                    return e;
                }
                auto sub = bind(a->left, allow_agg, allow_win);
                if (sub->kind == ExprIR::Kind::Lit && sub->is_null) {
                    sub->dtype = target;
                    return sub;
                }
                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::Cast;
                e->left = sub;
                e->dtype = target;
                e->nullable = sub->nullable;
                return e;
            }
            case ExprAst::Kind::Extract: {
                auto sub = bind(a->left, allow_agg, allow_win);
                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::DateFunc;
                e->op = "EXTRACT_" + a->sval; // EXTRACT_YEAR, EXTRACT_MONTH, EXTRACT_DAY
                e->left = sub;
                e->dtype = WarpType::INT32;
                e->nullable = sub->nullable;
                return e;
            }
            case ExprAst::Kind::Between: {
                // a BETWEEN lo AND hi => (a >= lo) AND (a <= hi); NOT BETWEEN => NOT(...)
                auto ge_ast = std::make_shared<ExprAst>();
                ge_ast->kind = ExprAst::Kind::Binary; ge_ast->sval = ">="; ge_ast->left = a->left; ge_ast->right = a->right;
                auto le_ast = std::make_shared<ExprAst>();
                le_ast->kind = ExprAst::Kind::Binary; le_ast->sval = "<="; le_ast->left = a->left; le_ast->right = a->third;
                auto and_ast = std::make_shared<ExprAst>();
                and_ast->kind = ExprAst::Kind::Binary; and_ast->sval = "AND"; and_ast->left = ge_ast; and_ast->right = le_ast;
                if (a->negated) {
                    auto not_ast = std::make_shared<ExprAst>();
                    not_ast->kind = ExprAst::Kind::Unary; not_ast->sval = "NOT"; not_ast->left = and_ast;
                    return bind(not_ast, allow_agg, allow_win);
                }
                return bind(and_ast, allow_agg, allow_win);
            }
            case ExprAst::Kind::InList: {
                auto arg = bind(a->left, allow_agg, allow_win);
                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::InList;
                e->left = arg;
                e->negated = a->negated;
                e->dtype = WarpType::BOOL;
                e->nullable = arg->nullable;
                for (const auto& item_ast : a->args) {
                    auto iv = bind(item_ast, allow_agg, allow_win);
                    if (iv->kind != ExprIR::Kind::Lit) {
                        throw std::runtime_error("IN list items must be literals");
                    }
                    if (iv->is_null) {
                        e->nullable = true;
                    } else if (arg->dtype == WarpType::DICT_STRING && iv->dtype == WarpType::GERMAN_STRING) {
                        int32_t code = -1;
                        for (size_t di = 0; di < arg->dict_values.size(); ++di) {
                            if (arg->dict_values[di] == iv->sval) { code = static_cast<int32_t>(di); break; }
                        }
                        iv->dtype = WarpType::DICT_STRING;
                        iv->ival = code;
                    } else if (arg->dtype == WarpType::DATE32 && iv->dtype == WarpType::GERMAN_STRING) {
                        iv->dtype = WarpType::DATE32;
                        iv->ival = parse_date_literal(iv->sval);
                    }
                    e->args.push_back(iv);
                }
                return e;
            }
            case ExprAst::Kind::Like: {
                auto arg = bind(a->left, allow_agg, allow_win);
                if (a->right->kind != ExprAst::Kind::LitString) {
                    throw std::runtime_error("LIKE pattern must be a string literal");
                }
                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::Like;
                e->left = arg;
                e->sval = a->right->sval;
                e->negated = a->negated;
                e->case_insensitive = a->case_insensitive;
                e->dtype = WarpType::BOOL;
                e->nullable = arg->nullable;
                if (arg->dtype == WarpType::DICT_STRING) {
                    for (size_t di = 0; di < arg->dict_values.size(); ++di) {
                        if (like_match_cpp(arg->dict_values[di], e->sval, e->case_insensitive)) {
                            e->matched_dict_codes.push_back(static_cast<int32_t>(di));
                        }
                    }
                }
                return e;
            }
            case ExprAst::Kind::Case: {
                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::Case;
                bool any_null = false;
                bool has_type = false;
                WarpType rt = WarpType::INT64;
                for (const auto& wt : a->whens) {
                    auto w_ir = bind(wt.first, allow_agg, allow_win);
                    auto t_ir = bind(wt.second, allow_agg, allow_win);
                    if (!(t_ir->kind == ExprIR::Kind::Lit && t_ir->is_null)) {
                        rt = has_type ? promote_numeric(rt, t_ir->dtype) : t_ir->dtype;
                        has_type = true;
                        if (t_ir->dtype == WarpType::DICT_STRING && e->dict_values.empty()) e->dict_values = t_ir->dict_values;
                    } else {
                        any_null = true;
                    }
                    any_null = any_null || t_ir->nullable;
                    e->whens.emplace_back(w_ir, t_ir);
                }
                ExprIRPtr else_ir;
                if (a->left) {
                    else_ir = bind(a->left, allow_agg, allow_win);
                    if (!(else_ir->kind == ExprIR::Kind::Lit && else_ir->is_null)) {
                        rt = has_type ? promote_numeric(rt, else_ir->dtype) : else_ir->dtype;
                        has_type = true;
                    } else {
                        any_null = true;
                    }
                    any_null = any_null || else_ir->nullable;
                } else {
                    else_ir = std::make_shared<ExprIR>();
                    else_ir->kind = ExprIR::Kind::Lit;
                    else_ir->is_null = true;
                    else_ir->nullable = true;
                    else_ir->dtype = rt;
                    any_null = true;
                }
                e->left = else_ir;
                e->dtype = rt;
                e->nullable = any_null;
                return e;
            }
            case ExprAst::Kind::Binary: {
                // Handle DATE +/- INTERVAL cleanly
                if ((a->sval == "+" || a->sval == "-") && a->right->kind == ExprAst::Kind::LitInterval) {
                    auto lhs = bind(a->left, allow_agg, allow_win);
                    int64_t delta = (a->sval == "-") ? -a->right->ival : a->right->ival;
                    std::string unit = a->right->sval;
                    if (lhs->kind == ExprIR::Kind::Lit && lhs->dtype == WarpType::DATE32) {
                        int32_t d = static_cast<int32_t>(lhs->ival);
                        if (unit == "DAY") d += static_cast<int32_t>(delta);
                        else if (unit == "MONTH") d = add_months_date(d, static_cast<int32_t>(delta));
                        else if (unit == "YEAR") d = add_months_date(d, static_cast<int32_t>(delta * 12));
                        auto lit = std::make_shared<ExprIR>();
                        lit->kind = ExprIR::Kind::Lit;
                        lit->dtype = WarpType::DATE32;
                        lit->ival = d;
                        return lit;
                    }
                    auto e = std::make_shared<ExprIR>();
                    e->kind = ExprIR::Kind::DateFunc;
                    e->op = (unit == "DAY") ? "ADD_DAYS" : (unit == "MONTH" ? "ADD_MONTHS" : "ADD_YEARS");
                    e->left = lhs;
                    e->ival = delta;
                    e->dtype = WarpType::DATE32;
                    e->nullable = lhs->nullable;
                    return e;
                }
                if (a->sval == "||") {
                    auto lhs = bind(a->left, allow_agg, allow_win);
                    auto rhs = bind(a->right, allow_agg, allow_win);
                    auto e = std::make_shared<ExprIR>();
                    e->kind = ExprIR::Kind::StringFunc;
                    e->op = "CONCAT";
                    e->args = {lhs, rhs};
                    e->dtype = WarpType::GERMAN_STRING;
                    e->nullable = lhs->nullable || rhs->nullable;
                    return e;
                }

                auto lhs = bind(a->left, allow_agg, allow_win);
                auto rhs = bind(a->right, allow_agg, allow_win);

                // Infer parameter types from peer operand
                if (lhs->kind == ExprIR::Kind::Param && rhs->kind != ExprIR::Kind::Param) {
                    lhs->dtype = rhs->dtype;
                    param_types[lhs->param_index] = rhs->dtype;
                } else if (rhs->kind == ExprIR::Kind::Param && lhs->kind != ExprIR::Kind::Param) {
                    rhs->dtype = lhs->dtype;
                    param_types[rhs->param_index] = lhs->dtype;
                }

                // Resolve DATE literal strings
                if (lhs->dtype == WarpType::DATE32 && rhs->kind == ExprIR::Kind::Lit && rhs->dtype == WarpType::GERMAN_STRING) {
                    rhs->dtype = WarpType::DATE32;
                    rhs->ival = parse_date_literal(rhs->sval);
                } else if (rhs->dtype == WarpType::DATE32 && lhs->kind == ExprIR::Kind::Lit && lhs->dtype == WarpType::GERMAN_STRING) {
                    lhs->dtype = WarpType::DATE32;
                    lhs->ival = parse_date_literal(lhs->sval);
                }

                // Resolve DICT_STRING = 'literal' directly to dict code
                if (a->sval == "=" || a->sval == "!=") {
                    if (lhs->dtype == WarpType::DICT_STRING && rhs->kind == ExprIR::Kind::Lit && rhs->dtype == WarpType::GERMAN_STRING) {
                        int32_t code = -1;
                        for (size_t di = 0; di < lhs->dict_values.size(); ++di) {
                            if (lhs->dict_values[di] == rhs->sval) { code = static_cast<int32_t>(di); break; }
                        }
                        rhs->dtype = WarpType::DICT_STRING;
                        rhs->ival = code;
                    } else if (rhs->dtype == WarpType::DICT_STRING && lhs->kind == ExprIR::Kind::Lit && lhs->dtype == WarpType::GERMAN_STRING) {
                        int32_t code = -1;
                        for (size_t di = 0; di < rhs->dict_values.size(); ++di) {
                            if (rhs->dict_values[di] == lhs->sval) { code = static_cast<int32_t>(di); break; }
                        }
                        lhs->dtype = WarpType::DICT_STRING;
                        lhs->ival = code;
                    }
                }

                auto e = std::make_shared<ExprIR>();
                e->kind = ExprIR::Kind::Binary;
                e->op = a->sval;
                e->left = lhs;
                e->right = rhs;
                e->nullable = lhs->nullable || rhs->nullable;
                if (e->op == "AND" || e->op == "OR" || e->op == "=" || e->op == "!=" || e->op == "<" || e->op == "<=" || e->op == ">" || e->op == ">=") {
                    e->dtype = WarpType::BOOL;
                } else if (e->op == "/") {
                    e->dtype = WarpType::FLOAT64;
                } else if (e->op == "%") {
                    e->dtype = WarpType::INT64;
                } else {
                    e->dtype = promote_numeric(lhs->dtype, rhs->dtype);
                }
                return e;
            }
            case ExprAst::Kind::FuncCall: {
                const std::string& fn = a->sval;

                // Window function call
                if (a->window.has_value()) {
                    if (!allow_win || !windows) {
                        throw std::runtime_error("Window function not allowed in this clause: " + fn);
                    }
                    WindowSpec ws;
                    if (fn == "COUNT" && (a->args.empty() || a->args[0]->kind == ExprAst::Kind::Star)) {
                        ws.func = "COUNT_STAR";
                        ws.dtype = WarpType::INT64;
                        ws.nullable = false;
                    } else if (fn == "ROW_NUMBER" || fn == "RANK" || fn == "DENSE_RANK") {
                        ws.func = fn;
                        ws.dtype = WarpType::INT64;
                        ws.nullable = false;
                    } else if (fn == "LAG" || fn == "LEAD") {
                        ws.func = fn;
                        if (a->args.empty()) throw std::runtime_error(fn + " requires at least 1 argument");
                        ws.arg = bind(a->args[0], allow_agg, false);
                        if (a->args.size() >= 2 && a->args[1]->kind == ExprAst::Kind::LitInt) {
                            ws.lag_offset = a->args[1]->ival;
                        }
                        if (a->args.size() >= 3) {
                            ws.default_expr = bind(a->args[2], allow_agg, false);
                        }
                        ws.dtype = ws.arg->dtype;
                        ws.nullable = ws.default_expr ? (ws.arg->nullable || ws.default_expr->nullable) : true;
                    } else if (fn == "SUM" || fn == "AVG" || fn == "MIN" || fn == "MAX" || fn == "COUNT") {
                        ws.func = fn;
                        ws.arg = bind(a->args[0], allow_agg, false);
                        if (fn == "COUNT") { ws.dtype = WarpType::INT64; ws.nullable = false; }
                        else if (fn == "AVG") { ws.dtype = WarpType::FLOAT64; ws.nullable = true; }
                        else if (fn == "SUM") { ws.dtype = is_float(ws.arg->dtype) ? WarpType::FLOAT64 : WarpType::INT64; ws.nullable = true; }
                        else { ws.dtype = ws.arg->dtype; ws.nullable = true; }
                    } else {
                        throw std::runtime_error("Unsupported window function: " + fn);
                    }

                    const auto& w_ast = *a->window;
                    for (const auto& pe : w_ast.partition_by) {
                        ws.partition_by.push_back(bind(pe, allow_agg, false));
                    }
                    for (const auto& oe : w_ast.order_by) {
                        WindowOrderKey ok;
                        ok.expr = bind(oe.expr, allow_agg, false);
                        ok.desc = oe.desc;
                        ok.nulls_first = oe.nulls_specified ? oe.nulls_first : false;
                        ws.order_by.push_back(std::move(ok));
                    }
                    ws.has_frame = w_ast.has_frame;
                    if (w_ast.has_frame) {
                        ws.frame_start = w_ast.start;
                        ws.frame_end = w_ast.end;
                    } else if (!ws.order_by.empty()) {
                        ws.frame_start = {FrameBoundAst::Kind::UnboundedPreceding, 0};
                        ws.frame_end = {FrameBoundAst::Kind::CurrentRow, 0};
                    } else {
                        ws.frame_start = {FrameBoundAst::Kind::UnboundedPreceding, 0};
                        ws.frame_end = {FrameBoundAst::Kind::UnboundedFollowing, 0};
                    }

                    int32_t widx = static_cast<int32_t>(windows->size());
                    windows->push_back(std::move(ws));
                    auto ref = std::make_shared<ExprIR>();
                    ref->kind = ExprIR::Kind::WinRef;
                    ref->ref_index = widx;
                    ref->dtype = (*windows)[static_cast<size_t>(widx)].dtype;
                    ref->nullable = (*windows)[static_cast<size_t>(widx)].nullable;
                    if ((*windows)[static_cast<size_t>(widx)].arg) {
                        ref->dict_values = (*windows)[static_cast<size_t>(widx)].arg->dict_values;
                    }
                    return ref;
                }

                // Aggregate functions
                if (fn == "COUNT" || fn == "SUM" || fn == "AVG" || fn == "MIN" || fn == "MAX") {
                    if (!allow_agg || !aggs) {
                        throw std::runtime_error("Aggregate function '" + fn + "' not allowed here");
                    }
                    AggSpec spec;
                    if (fn == "COUNT" && (a->args.empty() || a->args[0]->kind == ExprAst::Kind::Star)) {
                        spec.func = "COUNT_STAR";
                        spec.dtype = WarpType::INT64;
                        spec.nullable = false;
                    } else if (fn == "COUNT" && a->distinct) {
                        spec.func = "COUNT_DISTINCT";
                        spec.arg = bind(a->args[0], false, false);
                        spec.dtype = WarpType::INT64;
                        spec.nullable = false;
                    } else {
                        spec.func = fn;
                        spec.arg = bind(a->args[0], false, false);
                        if (fn == "COUNT") { spec.dtype = WarpType::INT64; spec.nullable = false; }
                        else if (fn == "AVG") { spec.dtype = WarpType::FLOAT64; spec.nullable = true; }
                        else if (fn == "SUM") { spec.dtype = is_float(spec.arg->dtype) ? WarpType::FLOAT64 : WarpType::INT64; spec.nullable = true; }
                        else { spec.dtype = spec.arg->dtype; spec.nullable = true; }
                    }
                    // Deduplicate identical aggregate specs
                    int32_t aidx = -1;
                    std::string ak = spec.func + ":" + expr_key_str(spec.arg);
                    for (size_t k = 0; k < aggs->size(); ++k) {
                        if (((*aggs)[k].func + ":" + expr_key_str((*aggs)[k].arg)) == ak) {
                            aidx = static_cast<int32_t>(k);
                            break;
                        }
                    }
                    if (aidx < 0) {
                        aidx = static_cast<int32_t>(aggs->size());
                        aggs->push_back(spec);
                    }
                    auto ref = std::make_shared<ExprIR>();
                    ref->kind = ExprIR::Kind::AggRef;
                    ref->ref_index = aidx;
                    ref->dtype = (*aggs)[static_cast<size_t>(aidx)].dtype;
                    ref->nullable = (*aggs)[static_cast<size_t>(aidx)].nullable;
                    if ((*aggs)[static_cast<size_t>(aidx)].arg) {
                        ref->dict_values = (*aggs)[static_cast<size_t>(aidx)].arg->dict_values;
                    }
                    return ref;
                }

                if (fn == "COALESCE") {
                    auto e = std::make_shared<ExprIR>();
                    e->kind = ExprIR::Kind::Coalesce;
                    bool has_t = false;
                    WarpType rt = WarpType::INT64;
                    bool all_null = true;
                    for (const auto& arg_a : a->args) {
                        auto arg_ir = bind(arg_a, allow_agg, allow_win);
                        if (!(arg_ir->kind == ExprIR::Kind::Lit && arg_ir->is_null)) {
                            rt = has_t ? promote_numeric(rt, arg_ir->dtype) : arg_ir->dtype;
                            has_t = true;
                            if (!arg_ir->nullable) all_null = false;
                            if (arg_ir->dtype == WarpType::DICT_STRING && e->dict_values.empty()) e->dict_values = arg_ir->dict_values;
                        }
                        e->args.push_back(arg_ir);
                    }
                    e->dtype = rt;
                    e->nullable = all_null;
                    return e;
                }

                // Math unary functions
                if (fn == "ABS" || fn == "SQRT" || fn == "EXP" || fn == "LN" || fn == "LOG" || fn == "ROUND" || fn == "FLOOR" || fn == "CEIL" || fn == "CEILING" || fn == "ERF") {
                    auto arg = bind(a->args[0], allow_agg, allow_win);
                    auto e = std::make_shared<ExprIR>();
                    e->kind = ExprIR::Kind::Unary;
                    e->op = (fn == "LN") ? "LOG" : (fn == "CEILING" ? "CEIL" : fn);
                    e->left = arg;
                    e->dtype = (e->op == "ABS") ? arg->dtype : WarpType::FLOAT64;
                    e->nullable = arg->nullable;
                    return e;
                }
                if (fn == "POW" || fn == "POWER") {
                    auto lhs = bind(a->args[0], allow_agg, allow_win);
                    auto rhs = bind(a->args[1], allow_agg, allow_win);
                    auto e = std::make_shared<ExprIR>();
                    e->kind = ExprIR::Kind::Binary;
                    e->op = "POW";
                    e->left = lhs;
                    e->right = rhs;
                    e->dtype = WarpType::FLOAT64;
                    e->nullable = lhs->nullable || rhs->nullable;
                    return e;
                }

                // String functions
                if (fn == "LENGTH" || fn == "CHAR_LENGTH" || fn == "STRLEN") {
                    auto arg = bind(a->args[0], allow_agg, allow_win);
                    auto e = std::make_shared<ExprIR>();
                    e->kind = ExprIR::Kind::StringFunc;
                    e->op = "LENGTH";
                    e->args = {arg};
                    e->dtype = WarpType::INT32;
                    e->nullable = arg->nullable;
                    return e;
                }
                if (fn == "SUBSTRING" || fn == "SUBSTR" || fn == "LOWER" || fn == "UPPER" || fn == "TRIM" || fn == "CONCAT") {
                    auto e = std::make_shared<ExprIR>();
                    e->kind = ExprIR::Kind::StringFunc;
                    e->op = (fn == "SUBSTR") ? "SUBSTRING" : fn;
                    e->dtype = WarpType::GERMAN_STRING;
                    bool any_n = false;
                    for (const auto& arg_a : a->args) {
                        auto ai = bind(arg_a, allow_agg, allow_win);
                        any_n = any_n || ai->nullable;
                        e->args.push_back(ai);
                    }
                    e->nullable = (e->op == "CONCAT") ? false : any_n;
                    return e;
                }

                // Inline C++23 UDF
                auto uit = udfs.find(to_lower(fn));
                if (uit != udfs.end()) {
                    const auto& spec = uit->second;
                    if (a->args.size() != spec->args.size()) {
                        throw std::runtime_error("UDF '" + fn + "' expects " + std::to_string(spec->args.size()) + " args, got " + std::to_string(a->args.size()));
                    }
                    auto e = std::make_shared<ExprIR>();
                    e->kind = ExprIR::Kind::UdfCall;
                    e->udf = spec;
                    e->dtype = spec->ret_type;
                    bool any_n = false;
                    for (const auto& arg_a : a->args) {
                        auto ai = bind(arg_a, allow_agg, allow_win);
                        any_n = any_n || ai->nullable;
                        e->args.push_back(ai);
                    }
                    e->nullable = any_n;
                    return e;
                }

                throw std::runtime_error("Unsupported SQL function: " + fn);
            }
            default:
                throw std::runtime_error("Unsupported AST node in planner binder");
        }
    }
};

void collect_cols_and_udfs(
    const ExprIRPtr& e,
    std::vector<std::set<int32_t>>& cols_per_slot,
    std::map<std::string, std::shared_ptr<UdfSpec>>& udfs_used) {
    if (!e) return;
    if (e->kind == ExprIR::Kind::ColRef) {
        if (e->table_slot >= 0 && static_cast<size_t>(e->table_slot) < cols_per_slot.size()) {
            cols_per_slot[static_cast<size_t>(e->table_slot)].insert(e->col_index);
        }
        return;
    }
    if (e->kind == ExprIR::Kind::UdfCall && e->udf) {
        udfs_used[e->udf->name] = e->udf;
    }
    collect_cols_and_udfs(e->left, cols_per_slot, udfs_used);
    collect_cols_and_udfs(e->right, cols_per_slot, udfs_used);
    for (const auto& a : e->args) collect_cols_and_udfs(a, cols_per_slot, udfs_used);
    for (const auto& w : e->whens) {
        collect_cols_and_udfs(w.first, cols_per_slot, udfs_used);
        collect_cols_and_udfs(w.second, cols_per_slot, udfs_used);
    }
}

ZoneMapStats prune_probe_zone_maps(
    const TableMeta& tbl,
    const ExprIRPtr& probe_filter,
    const std::map<int32_t, ParamValue>& param_bindings) {
    int32_t n_rg = tbl.num_row_groups();
    ZoneMapStats out;
    out.total_row_groups = n_rg;
    if (n_rg == 0 || !probe_filter) {
        out.active_row_groups = n_rg;
        out.active_rg_indices.resize(static_cast<size_t>(n_rg));
        for (int32_t g = 0; g < n_rg; ++g) out.active_rg_indices[static_cast<size_t>(g)] = g;
        return out;
    }

    struct Check {
        int32_t col_idx;
        WarpType dt;
        std::string op; // =, <, <=, >, >=, IS_NULL, IS_NOT_NULL, PREFIX_RANGE
        int64_t ival = 0;
        double dval = 0.0;
        uint32_t p_lo = 0;
        uint32_t p_hi = 0xFFFFFFFFU;
    };

    std::vector<ExprIRPtr> conjs;
    split_conjuncts(probe_filter, conjs);
    std::vector<Check> checks;

    auto extract_val = [&](const ExprIRPtr& v, WarpType col_dt, int64_t& iv, double& dv, std::string& sv) -> bool {
        if (v->kind == ExprIR::Kind::Lit && !v->is_null) {
            iv = v->ival;
            dv = is_float(v->dtype) ? v->dval : static_cast<double>(v->ival);
            sv = v->sval;
            return true;
        }
        if (v->kind == ExprIR::Kind::Param) {
            auto it = param_bindings.find(v->param_index);
            if (it == param_bindings.end() || it->second.is_null) return false;
            const auto& pv = it->second;
            if (col_dt == WarpType::DATE32 && !pv.sval.empty()) {
                iv = parse_date_literal(pv.sval);
                dv = static_cast<double>(iv);
                return true;
            }
            if (col_dt == WarpType::GERMAN_STRING) {
                sv = pv.sval;
                return true;
            }
            iv = pv.ival;
            dv = is_float(pv.dtype) ? pv.dval : static_cast<double>(pv.ival);
            return true;
        }
        return false;
    };

    for (const auto& c : conjs) {
        if (c->kind == ExprIR::Kind::Unary && (c->op == "IS_NULL" || c->op == "IS_NOT_NULL") &&
            c->left && c->left->kind == ExprIR::Kind::ColRef && c->left->table_slot == 0) {
            checks.push_back({c->left->col_index, c->left->dtype, c->op});
        } else if (c->kind == ExprIR::Kind::Like && !c->negated && !c->case_insensitive &&
                   c->left && c->left->kind == ExprIR::Kind::ColRef && c->left->table_slot == 0 &&
                   c->left->dtype == WarpType::GERMAN_STRING) {
            uint32_t plo = 0, phi = 0;
            if (gs_like_prefix_bounds(c->sval, plo, phi)) {
                checks.push_back({c->left->col_index, WarpType::GERMAN_STRING, "PREFIX_RANGE", 0, 0.0, plo, phi});
            }
        } else if (c->kind == ExprIR::Kind::Binary &&
                   (c->op == "=" || c->op == "<" || c->op == "<=" || c->op == ">" || c->op == ">=")) {
            ExprIRPtr col_e;
            ExprIRPtr val_e;
            std::string op = c->op;
            if (c->left->kind == ExprIR::Kind::ColRef && c->left->table_slot == 0) {
                col_e = c->left; val_e = c->right;
            } else if (c->right->kind == ExprIR::Kind::ColRef && c->right->table_slot == 0) {
                col_e = c->right; val_e = c->left;
                if (op == "<") op = ">";
                else if (op == "<=") op = ">=";
                else if (op == ">") op = "<";
                else if (op == ">=") op = "<=";
            }
            if (col_e && val_e) {
                int64_t iv = 0; double dv = 0.0; std::string sv;
                if (extract_val(val_e, col_e->dtype, iv, dv, sv)) {
                    if (col_e->dtype == WarpType::GERMAN_STRING) {
                        uint32_t p = gs_pack_prefix(sv.data(), sv.size());
                        if (op == "=") checks.push_back({col_e->col_index, WarpType::GERMAN_STRING, "PREFIX_RANGE", 0, 0.0, p, p});
                        else if (op == ">" || op == ">=") checks.push_back({col_e->col_index, WarpType::GERMAN_STRING, "PREFIX_RANGE", 0, 0.0, p, 0xFFFFFFFFU});
                        else if (op == "<" || op == "<=") checks.push_back({col_e->col_index, WarpType::GERMAN_STRING, "PREFIX_RANGE", 0, 0.0, 0U, p});
                    } else if (col_e->dtype != WarpType::DICT_STRING || op == "=") {
                        checks.push_back({col_e->col_index, col_e->dtype, op, iv, dv});
                    }
                }
            }
        }
    }

    if (checks.empty()) {
        out.active_row_groups = n_rg;
        out.active_rg_indices.resize(static_cast<size_t>(n_rg));
        for (int32_t g = 0; g < n_rg; ++g) out.active_rg_indices[static_cast<size_t>(g)] = g;
        return out;
    }

    for (int32_t rg = 0; rg < n_rg; ++rg) {
        int64_t rg_rows = std::min(tbl.row_group_size, tbl.num_rows - static_cast<int64_t>(rg) * tbl.row_group_size);
        bool possible = true;
        for (const auto& ck : checks) {
            const auto& cm = tbl.columns[static_cast<size_t>(ck.col_idx)];
            if (static_cast<size_t>(rg) >= cm.zone_maps.size()) continue;
            const auto& zm = cm.zone_maps[static_cast<size_t>(rg)];
            if (ck.op == "IS_NULL") {
                if (zm.null_count == 0) { possible = false; break; }
                continue;
            }
            if (ck.op == "IS_NOT_NULL") {
                if (zm.null_count == rg_rows) { possible = false; break; }
                continue;
            }
            if (!zm.has_bounds) {
                if (zm.null_count == rg_rows) { possible = false; break; }
                continue;
            }
            if (ck.op == "PREFIX_RANGE") {
                if (zm.max_prefix < ck.p_lo || zm.min_prefix > ck.p_hi) { possible = false; break; }
            } else if (zm.is_float) {
                if (ck.op == "=" && (ck.dval < zm.min_d || ck.dval > zm.max_d)) { possible = false; break; }
                if (ck.op == "<" && zm.min_d >= ck.dval) { possible = false; break; }
                if (ck.op == "<=" && zm.min_d > ck.dval) { possible = false; break; }
                if (ck.op == ">" && zm.max_d <= ck.dval) { possible = false; break; }
                if (ck.op == ">=" && zm.max_d < ck.dval) { possible = false; break; }
            } else {
                if (ck.op == "=" && (ck.ival < zm.min_i || ck.ival > zm.max_i)) { possible = false; break; }
                if (ck.op == "<" && zm.min_i >= ck.ival) { possible = false; break; }
                if (ck.op == "<=" && zm.min_i > ck.ival) { possible = false; break; }
                if (ck.op == ">" && zm.max_i <= ck.ival) { possible = false; break; }
                if (ck.op == ">=" && zm.max_i < ck.ival) { possible = false; break; }
            }
        }
        if (possible) out.active_rg_indices.push_back(rg);
    }
    out.active_row_groups = static_cast<int32_t>(out.active_rg_indices.size());
    out.pruned_row_groups = n_rg - out.active_row_groups;
    return out;
}

}  // namespace

SQLPlanner::SQLPlanner(
    const std::unordered_map<std::string, std::shared_ptr<TableMeta>>& tables,
    const std::unordered_map<std::string, std::shared_ptr<UdfSpec>>& udfs)
    : tables_(tables), udfs_(udfs) {}

QueryPlan SQLPlanner::plan_select(const SelectStmt& stmt, const std::map<int32_t, ParamValue>& param_bindings) {
    if (!stmt.has_from) {
        throw std::runtime_error("SELECT without FROM must be resolved by runtime");
    }

    auto resolve_tbl = [&](const std::string& name) -> std::shared_ptr<TableMeta> {
        auto it = tables_.find(to_lower(name));
        if (it == tables_.end()) {
            throw std::runtime_error("Unknown table: '" + name + "'");
        }
        return it->second;
    };

    QueryPlan plan;
    // Build initial slot list: slot 0 = FROM table, slots 1..K = joined tables
    struct RawJoin {
        std::string join_type;
        std::shared_ptr<TableMeta> table;
        std::string alias;
        ExprAstPtr on_ast;
        bool swapped = false;
    };

    std::shared_ptr<TableMeta> probe_tbl = resolve_tbl(stmt.from.table_name);
    std::string probe_alias = stmt.from.alias.empty() ? probe_tbl->name : stmt.from.alias;
    std::vector<RawJoin> raw_joins;
    for (const auto& j : stmt.joins) {
        auto rt = resolve_tbl(j.right.table_name);
        std::string ra = j.right.alias.empty() ? rt->name : j.right.alias;
        raw_joins.push_back({j.join_type, rt, ra, j.on_expr, false});
    }

    // Normalize single RIGHT JOIN -> LEFT JOIN by swapping
    if (raw_joins.size() == 1 && raw_joins[0].join_type == "RIGHT") {
        auto orig_l = probe_tbl;
        auto orig_la = probe_alias;
        probe_tbl = raw_joins[0].table;
        probe_alias = raw_joins[0].alias;
        raw_joins[0].table = orig_l;
        raw_joins[0].alias = orig_la;
        raw_joins[0].join_type = "LEFT";
        raw_joins[0].swapped = true;
    }

    // For single INNER JOIN, put larger table as probe so smaller table builds
    if (raw_joins.size() == 1 && raw_joins[0].join_type == "INNER" && raw_joins[0].table->num_rows > probe_tbl->num_rows) {
        auto orig_l = probe_tbl;
        auto orig_la = probe_alias;
        probe_tbl = raw_joins[0].table;
        probe_alias = raw_joins[0].alias;
        raw_joins[0].table = orig_l;
        raw_joins[0].alias = orig_la;
        raw_joins[0].swapped = true;
    }

    // For multi-way all-INNER joins, ensure largest table is probe (slot 0) if first join's ON still connects cleanly
    if (raw_joins.size() > 1) {
        bool all_inner = true;
        for (const auto& rj : raw_joins) if (rj.join_type != "INNER") { all_inner = false; break; }
        if (all_inner) {
            // Check if raw_joins[0].table is larger than probe_tbl -> swap slot 0 and 1 safely
            if (raw_joins[0].table->num_rows > probe_tbl->num_rows) {
                auto orig_l = probe_tbl;
                auto orig_la = probe_alias;
                probe_tbl = raw_joins[0].table;
                probe_alias = raw_joins[0].alias;
                raw_joins[0].table = orig_l;
                raw_joins[0].alias = orig_la;
                raw_joins[0].swapped = true;
            }
        }
    }

    plan.probe_table = probe_tbl;
    plan.probe_alias = probe_alias;

    Binder binder{{}, {}, udfs_, plan.params, nullptr, nullptr, {}, nullptr};
    bool probe_nullable_outer = false;
    for (const auto& rj : raw_joins) {
        if (rj.join_type == "FULL" || rj.join_type == "RIGHT") probe_nullable_outer = true;
    }
    binder.slots.push_back({probe_alias, probe_tbl, 0, probe_nullable_outer});
    for (size_t j = 0; j < raw_joins.size(); ++j) {
        bool null_r = (raw_joins[j].join_type == "LEFT" || raw_joins[j].join_type == "FULL" || raw_joins[j].join_type == "LEFT_ASOF");
        binder.slots.push_back({raw_joins[j].alias, raw_joins[j].table, static_cast<int32_t>(j + 1), null_r});
    }
    binder.rebuild_alias_map();

    // Split WHERE conjuncts for pushdown
    std::vector<ExprIRPtr> probe_conjs;
    std::vector<std::vector<ExprIRPtr>> build_conjs(raw_joins.size());
    std::vector<ExprIRPtr> post_conjs;
    if (stmt.where_expr) {
        auto where_ir = binder.bind(stmt.where_expr, false, false);
        std::vector<ExprIRPtr> all_c;
        split_conjuncts(where_ir, all_c);
        for (const auto& c : all_c) {
            std::set<int32_t> refs;
            collect_slots(c, refs);
            if (refs.empty() || (refs.size() == 1 && *refs.begin() == 0)) {
                if (!probe_nullable_outer) probe_conjs.push_back(c);
                else post_conjs.push_back(c);
            } else if (refs.size() == 1) {
                int32_t s = *refs.begin();
                int32_t ji = s - 1;
                if (ji >= 0 && static_cast<size_t>(ji) < raw_joins.size() &&
                    (raw_joins[static_cast<size_t>(ji)].join_type == "INNER" ||
                     raw_joins[static_cast<size_t>(ji)].join_type == "SEMI" ||
                     raw_joins[static_cast<size_t>(ji)].join_type == "ASOF")) {
                    build_conjs[static_cast<size_t>(ji)].push_back(c);
                } else {
                    post_conjs.push_back(c);
                }
            } else {
                post_conjs.push_back(c);
            }
        }
    }

    // Bind JOIN ON clauses into JoinStep structs
    for (size_t j = 0; j < raw_joins.size(); ++j) {
        const auto& rj = raw_joins[j];
        int32_t b_slot = static_cast<int32_t>(j + 1);
        JoinStep js;
        js.join_type = rj.join_type;
        js.table_slot = b_slot;
        js.build_table = rj.table;
        js.build_alias = rj.alias;
        js.swapped = rj.swapped;
        js.use_bloom_filter = (rj.join_type == "INNER" || rj.join_type == "SEMI" || rj.join_type == "ANTI");

        std::vector<ExprIRPtr> step_post;
        if (rj.on_ast) {
            // Temporarily bind ON without outer-null forcing on right table so build filters see true nullability
            auto on_ir = binder.bind(rj.on_ast, false, false);
            std::vector<ExprIRPtr> on_conjs;
            split_conjuncts(on_ir, on_conjs);
            for (const auto& c : on_conjs) {
                if (c->kind == ExprIR::Kind::Binary && c->op == "=") {
                    std::set<int32_t> rl, rr;
                    collect_slots(c->left, rl);
                    collect_slots(c->right, rr);
                    bool l_is_probe = !rl.empty() && *rl.rbegin() < b_slot;
                    bool r_is_build = (rr.size() == 1 && *rr.begin() == b_slot);
                    bool l_is_build = (rl.size() == 1 && *rl.begin() == b_slot);
                    bool r_is_probe = !rr.empty() && *rr.rbegin() < b_slot;
                    if (l_is_probe && r_is_build) {
                        WarpType kt = (c->left->dtype == WarpType::DICT_STRING && c->right->dtype == WarpType::DICT_STRING)
                                          ? WarpType::GERMAN_STRING
                                          : promote_numeric(c->left->dtype, c->right->dtype);
                        js.probe_keys.push_back(c->left);
                        js.build_keys.push_back(c->right);
                        js.key_types.push_back(kt);
                        continue;
                    }
                    if (l_is_build && r_is_probe) {
                        WarpType kt = (c->left->dtype == WarpType::DICT_STRING && c->right->dtype == WarpType::DICT_STRING)
                                          ? WarpType::GERMAN_STRING
                                          : promote_numeric(c->left->dtype, c->right->dtype);
                        js.probe_keys.push_back(c->right);
                        js.build_keys.push_back(c->left);
                        js.key_types.push_back(kt);
                        continue;
                    }
                }
                if ((rj.join_type == "ASOF" || rj.join_type == "LEFT_ASOF") && c->kind == ExprIR::Kind::Binary &&
                    (c->op == ">=" || c->op == "<=" || c->op == ">" || c->op == "<")) {
                    std::set<int32_t> rl, rr;
                    collect_slots(c->left, rl);
                    collect_slots(c->right, rr);
                    bool l_is_probe = !rl.empty() && *rl.rbegin() < b_slot;
                    bool r_is_build = (rr.size() == 1 && *rr.begin() == b_slot);
                    bool l_is_build = (rl.size() == 1 && *rl.begin() == b_slot);
                    bool r_is_probe = !rr.empty() && *rr.rbegin() < b_slot;
                    if (l_is_probe && r_is_build) {
                        js.asof_op = c->op;
                        js.asof_probe_expr = c->left;
                        js.asof_build_expr = c->right;
                        js.asof_type = promote_numeric(c->left->dtype, c->right->dtype);
                        continue;
                    }
                    if (l_is_build && r_is_probe) {
                        std::string fop = c->op;
                        if (fop == ">=") fop = "<=";
                        else if (fop == "<=") fop = ">=";
                        else if (fop == ">") fop = "<";
                        else if (fop == "<") fop = ">";
                        js.asof_op = fop;
                        js.asof_probe_expr = c->right;
                        js.asof_build_expr = c->left;
                        js.asof_type = promote_numeric(c->left->dtype, c->right->dtype);
                        continue;
                    }
                }
                std::set<int32_t> refs;
                collect_slots(c, refs);
                if (refs.size() == 1 && *refs.begin() == b_slot) {
                    build_conjs[j].push_back(c);
                } else {
                    step_post.push_back(c);
                }
            }
        }
        if ((rj.join_type == "ASOF" || rj.join_type == "LEFT_ASOF") && !js.asof_probe_expr) {
            throw std::runtime_error("ASOF JOIN requires an inequality condition (>=, <=, >, <) in ON");
        }
        if (rj.join_type != "CROSS" && rj.join_type != "ASOF" && rj.join_type != "LEFT_ASOF" && js.probe_keys.empty()) {
            throw std::runtime_error(rj.join_type + " JOIN requires at least one equality key in ON");
        }

        // Perfect Hash Join eligibility (bounded single integer build key <= 2M span, non-ASOF)
        if (rj.join_type != "CROSS" && rj.join_type != "ASOF" && rj.join_type != "LEFT_ASOF" && rj.join_type != "FULL" &&
            js.build_keys.size() == 1 &&
            (js.key_types[0] == WarpType::INT32 || js.key_types[0] == WarpType::INT64 || js.key_types[0] == WarpType::DATE32) &&
            js.build_keys[0]->kind == ExprIR::Kind::ColRef) {
            const auto& bcm = rj.table->columns[static_cast<size_t>(js.build_keys[0]->col_index)];
            bool any_b = false;
            int64_t jlo = 0, jhi = 0;
            for (const auto& z : bcm.zone_maps) {
                if (z.has_bounds && !z.is_float) {
                    if (!any_b) { jlo = z.min_i; jhi = z.max_i; any_b = true; }
                    else { if (z.min_i < jlo) jlo = z.min_i; if (z.max_i > jhi) jhi = z.max_i; }
                }
            }
            if (any_b && jhi >= jlo && (jhi - jlo + 1) <= 2097152LL) {
                js.perfect_join_range = std::make_pair(jlo, jhi);
            }
        }

        js.build_filter = combine_conjuncts(build_conjs[j]);
        js.post_filter = combine_conjuncts(step_post);
        plan.joins.push_back(std::move(js));
    }

    plan.probe_filter = combine_conjuncts(probe_conjs);
    plan.post_join_filter = combine_conjuncts(post_conjs);

    // Expand SELECT * and t.*
    std::vector<SelectItemAst> expanded_items;
    for (const auto& it : stmt.items) {
        if (it.expr->kind == ExprAst::Kind::Star) {
            for (const auto& s : binder.slots) {
                if (!it.expr->table_name.empty() && to_lower(it.expr->table_name) != to_lower(s.alias) && to_lower(it.expr->table_name) != to_lower(s.table->name)) {
                    continue;
                }
                if (s.slot > 0) {
                    const auto& jt = plan.joins[static_cast<size_t>(s.slot - 1)].join_type;
                    if (jt == "SEMI" || jt == "ANTI") continue;
                }
                for (const auto& cm : s.table->columns) {
                    auto ca = std::make_shared<ExprAst>();
                    ca->kind = ExprAst::Kind::Column;
                    ca->table_name = s.alias;
                    ca->sval = cm.name;
                    expanded_items.push_back({ca, cm.name});
                }
            }
        } else {
            expanded_items.push_back(it);
        }
    }

    // Detect aggregate and window queries
    bool has_agg = !stmt.group_by.empty() || ast_contains_agg(stmt.having_expr);
    bool has_win = false;
    for (const auto& it : expanded_items) {
        if (ast_contains_agg(it.expr)) has_agg = true;
        if (ast_contains_window(it.expr)) has_win = true;
    }
    plan.is_aggregate = has_agg;
    plan.has_windows = has_win;

    // Bind GROUP BY keys
    if (has_agg) {
        binder.aggs = &plan.aggregates;
        binder.group_keys = &plan.group_keys;
        for (size_t gi = 0; gi < stmt.group_by.size(); ++gi) {
            ExprAstPtr ga = stmt.group_by[gi];
            // Support GROUP BY 1 (ordinal) or alias
            if (ga->kind == ExprAst::Kind::LitInt && ga->ival >= 1 && static_cast<size_t>(ga->ival) <= expanded_items.size()) {
                ga = expanded_items[static_cast<size_t>(ga->ival - 1)].expr;
            } else if (ga->kind == ExprAst::Kind::Column && ga->table_name.empty()) {
                for (const auto& it : expanded_items) {
                    if (!it.alias.empty() && to_lower(it.alias) == to_lower(ga->sval)) {
                        ga = it.expr;
                        break;
                    }
                }
            }
            auto gir = binder.bind(ga, false, false);
            std::string gname = (ga->kind == ExprAst::Kind::Column) ? ga->sval : ("_g" + std::to_string(gi));
            int32_t kidx = static_cast<int32_t>(plan.group_keys.size());
            binder.group_key_index[expr_key_str(gir)] = kidx;
            plan.group_keys.emplace_back(gname, gir, gir->dict_values);
        }
    }
    if (has_win) {
        binder.windows = &plan.windows;
    }

    // Bind SELECT list
    std::unordered_map<std::string, int32_t> out_alias_idx;
    for (size_t oi = 0; oi < expanded_items.size(); ++oi) {
        const auto& item = expanded_items[oi];
        auto oir = binder.bind(item.expr, has_agg, has_win);
        std::string oname = item.alias;
        if (oname.empty()) {
            if (item.expr->kind == ExprAst::Kind::Column) oname = item.expr->sval;
            else oname = "c" + std::to_string(oi);
        }
        OutputCol oc;
        oc.name = oname;
        oc.expr = oir;
        oc.dict_values = oir->dict_values;
        out_alias_idx[to_lower(oname)] = static_cast<int32_t>(plan.outputs.size());
        plan.outputs.push_back(std::move(oc));
    }

    // Bind HAVING
    if (stmt.having_expr) {
        plan.having = binder.bind(stmt.having_expr, true, false);
    }

    // Bind ORDER BY
    for (const auto& oa : stmt.order_by) {
        int32_t col_idx = -1;
        if (oa.expr->kind == ExprAst::Kind::LitInt && oa.expr->ival >= 1 && static_cast<size_t>(oa.expr->ival) <= plan.outputs.size()) {
            col_idx = static_cast<int32_t>(oa.expr->ival - 1);
        } else if (oa.expr->kind == ExprAst::Kind::Column && oa.expr->table_name.empty()) {
            auto it = out_alias_idx.find(to_lower(oa.expr->sval));
            if (it != out_alias_idx.end()) col_idx = it->second;
        }
        if (col_idx < 0) {
            auto oir = binder.bind(oa.expr, has_agg, has_win);
            std::string ok = expr_key_str(oir);
            for (size_t oi = 0; oi < plan.outputs.size(); ++oi) {
                if (expr_key_str(plan.outputs[oi].expr) == ok) {
                    col_idx = static_cast<int32_t>(oi);
                    break;
                }
            }
            if (col_idx < 0) {
                col_idx = static_cast<int32_t>(plan.outputs.size());
                OutputCol oc;
                oc.name = "__ord_" + std::to_string(col_idx);
                oc.expr = oir;
                oc.dict_values = oir->dict_values;
                oc.hidden_order_col = true;
                plan.outputs.push_back(std::move(oc));
            }
        }
        bool nf = oa.nulls_specified ? oa.nulls_first : false;
        plan.order_by.push_back({col_idx, oa.desc, nf});
    }

    plan.distinct = stmt.distinct;
    plan.limit = stmt.limit;
    plan.offset = stmt.offset;

    // Group-by strategy: Dense direct-indexed array vs 2-pass Radix vs Thread-Local Hash
    if (plan.is_aggregate && !plan.group_keys.empty()) {
        bool has_cd = false;
        for (const auto& ag : plan.aggregates) if (ag.func == "COUNT_DISTINCT") has_cd = true;

        int64_t est = 64;
        if (plan.group_keys.size() == 1) {
            const auto& g_ir = std::get<1>(plan.group_keys[0]);
            if (g_ir->kind == ExprIR::Kind::ColRef) {
                const auto& cm = binder.slots[static_cast<size_t>(g_ir->table_slot)].table->columns[static_cast<size_t>(g_ir->col_index)];
                if (cm.dtype == WarpType::DICT_STRING) {
                    est = std::max<int64_t>(16, static_cast<int64_t>(cm.dict_values.size()));
                    if (!g_ir->nullable && !has_cd && est <= 262144 && !cm.dict_values.empty()) {
                        plan.dense_agg_range = std::make_pair(0LL, static_cast<int64_t>(cm.dict_values.size()) - 1);
                    }
                } else if (is_integer(cm.dtype) && !cm.zone_maps.empty()) {
                    bool any_b = false;
                    int64_t lo = 0, hi = 0;
                    for (const auto& z : cm.zone_maps) {
                        if (z.has_bounds && !z.is_float) {
                            if (!any_b) { lo = z.min_i; hi = z.max_i; any_b = true; }
                            else { if (z.min_i < lo) lo = z.min_i; if (z.max_i > hi) hi = z.max_i; }
                        }
                    }
                    if (any_b && hi >= lo) {
                        int64_t span = hi - lo + 1;
                        est = std::min(plan.probe_table->num_rows, span);
                        if (!g_ir->nullable && !has_cd && span <= 262144) {
                            plan.dense_agg_range = std::make_pair(lo, hi);
                        }
                    }
                } else if (cm.dtype == WarpType::GERMAN_STRING) {
                    est = std::min<int64_t>(plan.probe_table->num_rows, 65536);
                }
            }
        } else {
            est = std::min<int64_t>(plan.probe_table->num_rows, 4096);
        }
        plan.est_groups = std::max<int64_t>(16, est);
        if (!plan.dense_agg_range.has_value() && !has_cd && plan.est_groups > 4096 && plan.probe_table->num_rows >= 50000) {
            plan.use_radix_agg = true;
        }
    }

    // Projection pruning: collect exact columns & UDFs referenced
    size_t n_slots = 1 + plan.joins.size();
    std::vector<std::set<int32_t>> cols_per_slot(n_slots);
    std::map<std::string, std::shared_ptr<UdfSpec>> udfs_map;

    collect_cols_and_udfs(plan.probe_filter, cols_per_slot, udfs_map);
    collect_cols_and_udfs(plan.post_join_filter, cols_per_slot, udfs_map);
    for (const auto& js : plan.joins) {
        for (const auto& pk : js.probe_keys) collect_cols_and_udfs(pk, cols_per_slot, udfs_map);
        for (const auto& bk : js.build_keys) collect_cols_and_udfs(bk, cols_per_slot, udfs_map);
        collect_cols_and_udfs(js.build_filter, cols_per_slot, udfs_map);
        collect_cols_and_udfs(js.post_filter, cols_per_slot, udfs_map);
        collect_cols_and_udfs(js.asof_probe_expr, cols_per_slot, udfs_map);
        collect_cols_and_udfs(js.asof_build_expr, cols_per_slot, udfs_map);
    }
    for (const auto& gk : plan.group_keys) collect_cols_and_udfs(std::get<1>(gk), cols_per_slot, udfs_map);
    for (const auto& ag : plan.aggregates) collect_cols_and_udfs(ag.arg, cols_per_slot, udfs_map);
    collect_cols_and_udfs(plan.having, cols_per_slot, udfs_map);
    for (const auto& ws : plan.windows) {
        collect_cols_and_udfs(ws.arg, cols_per_slot, udfs_map);
        collect_cols_and_udfs(ws.default_expr, cols_per_slot, udfs_map);
        for (const auto& pe : ws.partition_by) collect_cols_and_udfs(pe, cols_per_slot, udfs_map);
        for (const auto& oe : ws.order_by) collect_cols_and_udfs(oe.expr, cols_per_slot, udfs_map);
    }
    for (const auto& oc : plan.outputs) collect_cols_and_udfs(oc.expr, cols_per_slot, udfs_map);

    plan.cols_used_per_slot.resize(n_slots);
    for (size_t s = 0; s < n_slots; ++s) {
        const auto& tbl = (s == 0) ? plan.probe_table : plan.joins[s - 1].build_table;
        for (int32_t ci : cols_per_slot[s]) {
            plan.cols_used_per_slot[s].push_back(tbl->columns[static_cast<size_t>(ci)]);
        }
    }
    for (const auto& kv : udfs_map) plan.udfs_used.push_back(kv.second);

    // Probe zone-map pruning
    plan.zone_maps = prune_probe_zone_maps(*plan.probe_table, plan.probe_filter, param_bindings);

    return plan;
}

std::string format_explain_plan(const QueryPlan& plan) {
    std::ostringstream oss;
    oss << "WarpDB Physical Execution Plan\n";
    oss << "  Probe Table: " << plan.probe_table->name << " (" << plan.probe_table->num_rows << " rows)\n";
    oss << "  Pruned Probe Cols: [";
    for (size_t i = 0; i < plan.cols_used_per_slot[0].size(); ++i) {
        if (i > 0) oss << ", ";
        oss << plan.cols_used_per_slot[0][i].name;
    }
    oss << "]\n";
    oss << "  Zone Maps: " << plan.zone_maps.active_row_groups << "/" << plan.zone_maps.total_row_groups
        << " row groups scanned (" << plan.zone_maps.pruned_row_groups << " pruned)\n";
    for (size_t j = 0; j < plan.joins.size(); ++j) {
        const auto& js = plan.joins[j];
        oss << "  Join[" << j << "]: " << js.join_type << " ";
        if (js.join_type == "ASOF" || js.join_type == "LEFT_ASOF") {
            oss << "ASOF MERGE/BSEARCH (" << js.asof_op << ")";
        } else if (js.perfect_join_range.has_value()) {
            oss << "PERFECT HASH JOIN (span=" << (js.perfect_join_range->second - js.perfect_join_range->first + 1) << ")";
        } else {
            oss << "HASH JOIN (bloom=" << (js.use_bloom_filter ? "true" : "false") << ")";
        }
        oss << " build=" << js.build_table->name << " (" << js.build_table->num_rows << " rows, swapped=" << (js.swapped ? "true" : "false") << ")\n";
    }
    if (plan.is_aggregate) {
        oss << "  Aggregation: ";
        if (plan.dense_agg_range.has_value()) {
            oss << "Direct-Indexed Dense Array (span=" << (plan.dense_agg_range->second - plan.dense_agg_range->first + 1) << ")";
        } else if (plan.use_radix_agg) {
            oss << "Radix-Partitioned Parallel HashAgg (64 parts)";
        } else if (!plan.group_keys.empty()) {
            oss << "Thread-Local Open-Addressed HashAgg";
        } else {
            oss << "Global Parallel Agg";
        }
        oss << " (keys=" << plan.group_keys.size() << ", aggs=" << plan.aggregates.size() << ", est_groups=" << plan.est_groups << ")\n";
    }
    if (plan.has_windows) {
        oss << "  Windows: " << plan.windows.size() << " partitioned/ordered window expressions\n";
    }
    if (!plan.udfs_used.empty()) {
        oss << "  Inline C++23 UDFs: [";
        for (size_t i = 0; i < plan.udfs_used.size(); ++i) {
            if (i > 0) oss << ", ";
            oss << plan.udfs_used[i]->name;
        }
        oss << "]\n";
    }
    if (!plan.order_by.empty()) {
        if (plan.limit.has_value() && (*plan.limit + plan.offset) <= 4096) {
            oss << "  Sort: Top-N Heap (k=" << (*plan.limit + plan.offset) << ")\n";
        } else {
            oss << "  Sort: Full Sort\n";
        }
    }
    return oss.str();
}

}  // namespace warpdb
