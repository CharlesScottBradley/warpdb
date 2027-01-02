#include "warpdb/lakehouse_io.hpp"
#include "warpdb/runtime_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <unordered_set>

namespace warpdb {

using namespace runtime_detail;

namespace {

void collect_delete_cols_query(
    const QueryStmt& qs,
    const std::string& target_lower,
    const TableMeta& tm,
    std::unordered_set<std::string>& cols_out,
    bool& can_project);

void collect_delete_cols_expr(
    const ExprAstPtr& e,
    const std::string& target_lower,
    const TableMeta& tm,
    bool in_subquery,
    std::unordered_set<std::string>& cols_out,
    bool& can_project) {
    if (!e || !can_project) return;
    switch (e->kind) {
        case ExprAst::Kind::Star:
            can_project = false;
            return;
        case ExprAst::Kind::Column: {
            std::string col_l = to_lower(e->sval);
            if (e->table_name.empty()) {
                int ci = tm.find_col(col_l);
                if (ci >= 0) {
                    if (is_nested(tm.columns[static_cast<size_t>(ci)].dtype)) {
                        can_project = false;
                        return;
                    }
                    cols_out.insert(col_l);
                } else if (!in_subquery && col_l != "__warp_rowid__") {
                    can_project = false;
                    return;
                }
            } else if (to_lower(e->table_name) == target_lower) {
                int ci = tm.find_col(col_l);
                if (ci < 0 || is_nested(tm.columns[static_cast<size_t>(ci)].dtype)) {
                    can_project = false;
                    return;
                }
                cols_out.insert(col_l);
            }
            return;
        }
        case ExprAst::Kind::FieldAccess:
            can_project = false;
            return;
        default:
            break;
    }
    collect_delete_cols_expr(e->left, target_lower, tm, in_subquery, cols_out, can_project);
    collect_delete_cols_expr(e->right, target_lower, tm, in_subquery, cols_out, can_project);
    collect_delete_cols_expr(e->third, target_lower, tm, in_subquery, cols_out, can_project);
    collect_delete_cols_expr(e->filter_expr, target_lower, tm, in_subquery, cols_out, can_project);
    for (const auto& a : e->args) {
        collect_delete_cols_expr(a, target_lower, tm, in_subquery, cols_out, can_project);
    }
    for (const auto& wp : e->whens) {
        collect_delete_cols_expr(wp.first, target_lower, tm, in_subquery, cols_out, can_project);
        collect_delete_cols_expr(wp.second, target_lower, tm, in_subquery, cols_out, can_project);
    }
    if (e->window.has_value()) {
        for (const auto& pe : e->window->partition_by) {
            collect_delete_cols_expr(pe, target_lower, tm, in_subquery, cols_out, can_project);
        }
        for (const auto& oe : e->window->order_by) {
            collect_delete_cols_expr(oe.expr, target_lower, tm, in_subquery, cols_out, can_project);
        }
    }
    if (e->subquery) {
        collect_delete_cols_query(*e->subquery, target_lower, tm, cols_out, can_project);
    }
}

void collect_delete_cols_source(
    const TableSourceAst& src,
    const std::string& target_lower,
    const TableMeta& tm,
    std::unordered_set<std::string>& cols_out,
    bool& can_project) {
    if (!can_project) return;
    if (!src.table_name.empty() && to_lower(src.table_name) == target_lower) {
        // Self-referential subquery over the DELETE target table: fall back to full columns.
        can_project = false;
        return;
    }
    if (src.subquery) {
        collect_delete_cols_query(*src.subquery, target_lower, tm, cols_out, can_project);
    }
    collect_delete_cols_expr(src.unnest_expr, target_lower, tm, true, cols_out, can_project);
    for (const auto& row : src.values_rows) {
        for (const auto& ve : row) {
            collect_delete_cols_expr(ve, target_lower, tm, true, cols_out, can_project);
        }
    }
    for (const auto& ta : src.tvf_args) {
        collect_delete_cols_expr(ta, target_lower, tm, true, cols_out, can_project);
    }
}

void collect_delete_cols_query(
    const QueryStmt& qs,
    const std::string& target_lower,
    const TableMeta& tm,
    std::unordered_set<std::string>& cols_out,
    bool& can_project) {
    if (!can_project) return;
    if (qs.pivot.has_value() || qs.unpivot.has_value()) {
        can_project = false;
        return;
    }
    for (const auto& cte : qs.ctes) {
        if (cte.query) collect_delete_cols_query(*cte.query, target_lower, tm, cols_out, can_project);
    }
    for (const auto& br : qs.branches) {
        if (!br) continue;
        if (br->has_from) {
            collect_delete_cols_source(br->from, target_lower, tm, cols_out, can_project);
        }
        for (const auto& j : br->joins) {
            collect_delete_cols_source(j.right, target_lower, tm, cols_out, can_project);
            collect_delete_cols_expr(j.on_expr, target_lower, tm, true, cols_out, can_project);
        }
        for (const auto& it : br->items) {
            collect_delete_cols_expr(it.expr, target_lower, tm, true, cols_out, can_project);
        }
        collect_delete_cols_expr(br->where_expr, target_lower, tm, true, cols_out, can_project);
        for (const auto& ge : br->group_by) {
            collect_delete_cols_expr(ge, target_lower, tm, true, cols_out, can_project);
        }
        for (const auto& gs : br->grouping_sets) {
            for (const auto& ge : gs) {
                collect_delete_cols_expr(ge, target_lower, tm, true, cols_out, can_project);
            }
        }
        collect_delete_cols_expr(br->having_expr, target_lower, tm, true, cols_out, can_project);
        collect_delete_cols_expr(br->qualify_expr, target_lower, tm, true, cols_out, can_project);
        for (const auto& oe : br->order_by) {
            collect_delete_cols_expr(oe.expr, target_lower, tm, true, cols_out, can_project);
        }
    }
    for (const auto& oe : qs.outer_order_by) {
        collect_delete_cols_expr(oe.expr, target_lower, tm, true, cols_out, can_project);
    }
}

void flatten_and_conjuncts(const ExprAstPtr& e, std::vector<ExprAstPtr>& out) {
    if (!e) return;
    if (e->kind == ExprAst::Kind::Binary && e->sval == "AND") {
        flatten_and_conjuncts(e->left, out);
        flatten_and_conjuncts(e->right, out);
        return;
    }
    out.push_back(e);
}

bool expr_is_pure_sub_ref(
    const ExprAstPtr& e,
    const std::string& sub_lower,
    const std::string& sub_alias,
    const TableMeta& sub_tm,
    const std::string& target_lower) {
    if (!e) return true;
    switch (e->kind) {
        case ExprAst::Kind::Column: {
            if (!e->table_name.empty()) {
                std::string tl = to_lower(e->table_name);
                if (tl == target_lower && tl != sub_alias && tl != sub_lower) return false;
                if (tl != sub_alias && tl != sub_lower) return false;
                return sub_tm.find_col(e->sval) >= 0;
            }
            return sub_tm.find_col(e->sval) >= 0;
        }
        case ExprAst::Kind::Star:
        case ExprAst::Kind::ScalarSubquery:
        case ExprAst::Kind::InSubquery:
        case ExprAst::Kind::ExistsSubquery:
            return false;
        default:
            break;
    }
    if (!expr_is_pure_sub_ref(e->left, sub_lower, sub_alias, sub_tm, target_lower)) return false;
    if (!expr_is_pure_sub_ref(e->right, sub_lower, sub_alias, sub_tm, target_lower)) return false;
    if (!expr_is_pure_sub_ref(e->third, sub_lower, sub_alias, sub_tm, target_lower)) return false;
    if (!expr_is_pure_sub_ref(e->filter_expr, sub_lower, sub_alias, sub_tm, target_lower)) return false;
    for (const auto& a : e->args) {
        if (!expr_is_pure_sub_ref(a, sub_lower, sub_alias, sub_tm, target_lower)) return false;
    }
    for (const auto& wp : e->whens) {
        if (!expr_is_pure_sub_ref(wp.first, sub_lower, sub_alias, sub_tm, target_lower)) return false;
        if (!expr_is_pure_sub_ref(wp.second, sub_lower, sub_alias, sub_tm, target_lower)) return false;
    }
    return true;
}

bool is_eval_val_exact_for_fast_key(WarpType target_dt, const EvalVal& ev) {
    if (ev.is_null) return true;
    if (target_dt == WarpType::INT32 || target_dt == WarpType::INT64) {
        return ev.dtype == WarpType::INT32 || ev.dtype == WarpType::INT64;
    }
    if (target_dt == WarpType::GERMAN_STRING || target_dt == WarpType::DICT_STRING) {
        return is_string(ev.dtype);
    }
    if (target_dt == WarpType::DATE32 || target_dt == WarpType::TIMESTAMP ||
        target_dt == WarpType::TIMESTAMPTZ || target_dt == WarpType::TIME ||
        target_dt == WarpType::UUID) {
        return ev.dtype == target_dt;
    }
    return false;
}

std::string readable_sql_type(const ResultColumn& rc) {
    switch (rc.dtype) {
        case WarpType::BOOL: return "BOOLEAN";
        case WarpType::INT32: return "INTEGER";
        case WarpType::INT64: return "BIGINT";
        case WarpType::FLOAT32: return "FLOAT";
        case WarpType::FLOAT64: return "DOUBLE";
        case WarpType::DATE32: return "DATE";
        case WarpType::TIMESTAMP: return "TIMESTAMP";
        case WarpType::TIMESTAMPTZ: return "TIMESTAMPTZ";
        case WarpType::TIME: return "TIME";
        case WarpType::DECIMAL64:
        case WarpType::DECIMAL128:
            return "DECIMAL(" + std::to_string(rc.decimal_precision > 0 ? rc.decimal_precision : 18) + "," +
                   std::to_string(rc.decimal_scale) + ")";
        case WarpType::DICT_STRING:
        case WarpType::GERMAN_STRING: return "VARCHAR";
        case WarpType::UUID: return "UUID";
        case WarpType::INTERVAL: return "INTERVAL";
        case WarpType::BYTEA: return "BYTEA";
        case WarpType::INET: return "INET";
        case WarpType::LIST: return "LIST";
        case WarpType::STRUCT: return "STRUCT";
        case WarpType::MAP: return "MAP";
    }
    return "UNKNOWN";
}

ResultTable summarize_result_table(const ResultTable& src) {
    ResultTable out;
    ResultColumn c_name; c_name.name = "column_name"; c_name.dtype = WarpType::GERMAN_STRING;
    ResultColumn c_type; c_type.name = "column_type"; c_type.dtype = WarpType::GERMAN_STRING;
    ResultColumn c_min;  c_min.name = "min"; c_min.dtype = WarpType::GERMAN_STRING; c_min.nullable = true;
    ResultColumn c_max;  c_max.name = "max"; c_max.dtype = WarpType::GERMAN_STRING; c_max.nullable = true;
    ResultColumn c_uniq; c_uniq.name = "approx_unique"; c_uniq.dtype = WarpType::INT64;
    ResultColumn c_avg;  c_avg.name = "avg"; c_avg.dtype = WarpType::GERMAN_STRING; c_avg.nullable = true;
    ResultColumn c_std;  c_std.name = "std"; c_std.dtype = WarpType::GERMAN_STRING; c_std.nullable = true;
    ResultColumn c_cnt;  c_cnt.name = "count"; c_cnt.dtype = WarpType::INT64;
    ResultColumn c_npct; c_npct.name = "null_percentage"; c_npct.dtype = WarpType::GERMAN_STRING;

    auto push_gs = [](ResultColumn& col, const std::string& s, bool is_null = false) {
        if (col.nullable) col.valid.push_back(is_null ? 0 : 1);
        GermanString g = is_null ? GermanString{} : gs_encode(s, col.blob);
        col.data.insert(col.data.end(), reinterpret_cast<const uint8_t*>(&g),
                        reinterpret_cast<const uint8_t*>(&g) + sizeof(GermanString));
    };
    auto push_i64 = [](ResultColumn& col, int64_t v) {
        col.data.insert(col.data.end(), reinterpret_cast<const uint8_t*>(&v),
                        reinterpret_cast<const uint8_t*>(&v) + 8);
    };
    auto fmt_dbl = [](double d) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.6g", d);
        return std::string(buf);
    };

    int64_t nr = src.num_rows;
    for (const auto& col : src.columns) {
        push_gs(c_name, col.name);
        push_gs(c_type, readable_sql_type(col));
        push_i64(c_cnt, nr);

        int64_t null_cnt = 0;
        int64_t non_null = 0;
        double mean = 0.0, m2 = 0.0;
        bool is_num = (col.dtype == WarpType::INT32 || col.dtype == WarpType::INT64 ||
                       col.dtype == WarpType::FLOAT32 || col.dtype == WarpType::FLOAT64 ||
                       col.dtype == WarpType::DECIMAL64 || col.dtype == WarpType::DECIMAL128);
        bool has_mm = false;
        double min_d = 0.0, max_d = 0.0;
        int64_t min_i = 0, max_i = 0;
        __int128 min_128 = 0, max_128 = 0;
        std::string min_s, max_s;
        std::unordered_set<std::string> uniq_s;
        std::unordered_set<int64_t> uniq_i;
        std::unordered_set<uint64_t> uniq_u;

        for (int64_t r = 0; r < nr; ++r) {
            if (col.nullable && static_cast<size_t>(r) < col.valid.size() && col.valid[static_cast<size_t>(r)] == 0) {
                ++null_cnt;
                continue;
            }
            ++non_null;
            if (is_nested(col.dtype)) continue;
            switch (col.dtype) {
                case WarpType::BOOL: {
                    int64_t v = col.data[static_cast<size_t>(r)] ? 1 : 0;
                    uniq_i.insert(v);
                    if (!has_mm) { min_i = max_i = v; has_mm = true; }
                    else { if (v < min_i) min_i = v; if (v > max_i) max_i = v; }
                    break;
                }
                case WarpType::INT32:
                case WarpType::DATE32: {
                    int64_t v = static_cast<int64_t>(reinterpret_cast<const int32_t*>(col.data.data())[r]);
                    uniq_i.insert(v);
                    if (!has_mm) { min_i = max_i = v; has_mm = true; }
                    else { if (v < min_i) min_i = v; if (v > max_i) max_i = v; }
                    if (is_num) {
                        double x = static_cast<double>(v);
                        double d1 = x - mean; mean += d1 / static_cast<double>(non_null); m2 += d1 * (x - mean);
                    }
                    break;
                }
                case WarpType::INT64:
                case WarpType::TIMESTAMP:
                case WarpType::TIMESTAMPTZ:
                case WarpType::TIME:
                case WarpType::DECIMAL64: {
                    int64_t v = reinterpret_cast<const int64_t*>(col.data.data())[r];
                    uniq_i.insert(v);
                    if (!has_mm) { min_i = max_i = v; has_mm = true; }
                    else { if (v < min_i) min_i = v; if (v > max_i) max_i = v; }
                    if (is_num) {
                        double x = (col.dtype == WarpType::DECIMAL64)
                                       ? (static_cast<double>(v) / static_cast<double>(pow10_i64(col.decimal_scale)))
                                       : static_cast<double>(v);
                        double d1 = x - mean; mean += d1 / static_cast<double>(non_null); m2 += d1 * (x - mean);
                    }
                    break;
                }
                case WarpType::DECIMAL128: {
                    __int128 v = reinterpret_cast<const __int128*>(col.data.data())[r];
                    uniq_s.insert(i128_to_string(v));
                    if (!has_mm) { min_128 = max_128 = v; has_mm = true; }
                    else { if (v < min_128) min_128 = v; if (v > max_128) max_128 = v; }
                    double x = static_cast<double>(v) / static_cast<double>(pow10_i128(col.decimal_scale));
                    double d1 = x - mean; mean += d1 / static_cast<double>(non_null); m2 += d1 * (x - mean);
                    break;
                }
                case WarpType::FLOAT32:
                case WarpType::FLOAT64: {
                    double v = (col.dtype == WarpType::FLOAT32)
                                   ? static_cast<double>(reinterpret_cast<const float*>(col.data.data())[r])
                                   : reinterpret_cast<const double*>(col.data.data())[r];
                    uint64_t bits = 0;
                    if (std::isnan(v)) bits = 0x7ff8000000000000ULL;
                    else { double nv = (v == 0.0) ? 0.0 : v; std::memcpy(&bits, &nv, 8); }
                    uniq_u.insert(bits);
                    if (!std::isnan(v)) {
                        if (!has_mm) { min_d = max_d = v; has_mm = true; }
                        else { if (v < min_d) min_d = v; if (v > max_d) max_d = v; }
                    }
                    double d1 = v - mean; mean += d1 / static_cast<double>(non_null); m2 += d1 * (v - mean);
                    break;
                }
                case WarpType::DICT_STRING: {
                    int32_t cd = reinterpret_cast<const int32_t*>(col.data.data())[r];
                    std::string sv = (cd >= 0 && static_cast<size_t>(cd) < col.dict_values.size())
                                         ? col.dict_values[static_cast<size_t>(cd)] : "";
                    uniq_s.insert(sv);
                    if (!has_mm) { min_s = max_s = sv; has_mm = true; }
                    else { if (sv < min_s) min_s = sv; if (sv > max_s) max_s = sv; }
                    break;
                }
                case WarpType::GERMAN_STRING: {
                    std::string sv = gs_decode(reinterpret_cast<const GermanString*>(col.data.data())[r], col.blob.data());
                    uniq_s.insert(sv);
                    if (!has_mm) { min_s = max_s = sv; has_mm = true; }
                    else { if (sv < min_s) min_s = sv; if (sv > max_s) max_s = sv; }
                    break;
                }
                case WarpType::UUID: {
                    std::string sv = format_uuid_literal(reinterpret_cast<const WarpUuid*>(col.data.data())[r]);
                    uniq_s.insert(sv);
                    if (!has_mm) { min_s = max_s = sv; has_mm = true; }
                    else { if (sv < min_s) min_s = sv; if (sv > max_s) max_s = sv; }
                    break;
                }
                case WarpType::INTERVAL: {
                    std::string sv = format_interval_literal(reinterpret_cast<const WarpInterval*>(col.data.data())[r]);
                    uniq_s.insert(sv);
                    if (!has_mm) { min_s = max_s = sv; has_mm = true; }
                    else { if (sv < min_s) min_s = sv; if (sv > max_s) max_s = sv; }
                    break;
                }
                case WarpType::INET: {
                    std::string sv = format_inet_literal(reinterpret_cast<const WarpInet*>(col.data.data())[r]);
                    uniq_s.insert(sv);
                    if (!has_mm) { min_s = max_s = sv; has_mm = true; }
                    else { if (sv < min_s) min_s = sv; if (sv > max_s) max_s = sv; }
                    break;
                }
                case WarpType::BYTEA: {
                    const auto* gs = reinterpret_cast<const GermanString*>(col.data.data());
                    std::string sv = format_bytea_hex(gs_decode(gs[r], col.blob.data()));
                    uniq_s.insert(sv);
                    if (!has_mm) { min_s = max_s = sv; has_mm = true; }
                    else { if (sv < min_s) min_s = sv; if (sv > max_s) max_s = sv; }
                    break;
                }
                case WarpType::LIST:
                case WarpType::STRUCT:
                case WarpType::MAP:
                    break;
            }
        }

        if (!has_mm) {
            push_gs(c_min, "", true);
            push_gs(c_max, "", true);
        } else if (col.dtype == WarpType::BOOL) {
            push_gs(c_min, min_i ? "true" : "false");
            push_gs(c_max, max_i ? "true" : "false");
        } else if (col.dtype == WarpType::INT32 || col.dtype == WarpType::INT64) {
            push_gs(c_min, std::to_string(min_i));
            push_gs(c_max, std::to_string(max_i));
        } else if (col.dtype == WarpType::DATE32) {
            push_gs(c_min, format_date_literal(static_cast<int32_t>(min_i)));
            push_gs(c_max, format_date_literal(static_cast<int32_t>(max_i)));
        } else if (col.dtype == WarpType::TIMESTAMP || col.dtype == WarpType::TIMESTAMPTZ) {
            push_gs(c_min, format_timestamp_literal(min_i, col.dtype == WarpType::TIMESTAMPTZ));
            push_gs(c_max, format_timestamp_literal(max_i, col.dtype == WarpType::TIMESTAMPTZ));
        } else if (col.dtype == WarpType::TIME) {
            push_gs(c_min, format_time_literal(min_i));
            push_gs(c_max, format_time_literal(max_i));
        } else if (col.dtype == WarpType::DECIMAL64) {
            push_gs(c_min, format_decimal_i128(static_cast<__int128>(min_i), col.decimal_scale));
            push_gs(c_max, format_decimal_i128(static_cast<__int128>(max_i), col.decimal_scale));
        } else if (col.dtype == WarpType::DECIMAL128) {
            push_gs(c_min, format_decimal_i128(min_128, col.decimal_scale));
            push_gs(c_max, format_decimal_i128(max_128, col.decimal_scale));
        } else if (col.dtype == WarpType::FLOAT32 || col.dtype == WarpType::FLOAT64) {
            push_gs(c_min, fmt_dbl(min_d));
            push_gs(c_max, fmt_dbl(max_d));
        } else {
            push_gs(c_min, min_s);
            push_gs(c_max, max_s);
        }

        int64_t uniq = static_cast<int64_t>(std::max({uniq_s.size(), uniq_i.size(), uniq_u.size()}));
        push_i64(c_uniq, uniq);

        if (is_num && non_null > 0) {
            push_gs(c_avg, fmt_dbl(mean));
            if (non_null >= 2) push_gs(c_std, fmt_dbl(std::sqrt(m2 / static_cast<double>(non_null - 1))));
            else push_gs(c_std, "", true);
        } else {
            push_gs(c_avg, "", true);
            push_gs(c_std, "", true);
        }

        char pbuf[32];
        double pct = (nr > 0) ? (100.0 * static_cast<double>(null_cnt) / static_cast<double>(nr)) : 0.0;
        std::snprintf(pbuf, sizeof(pbuf), "%.2f%%", pct);
        push_gs(c_npct, pbuf);
        ++out.num_rows;
    }

    out.columns = {std::move(c_name), std::move(c_type), std::move(c_min), std::move(c_max),
                   std::move(c_uniq), std::move(c_avg), std::move(c_std), std::move(c_cnt), std::move(c_npct)};
    return out;
}

}  // namespace

namespace runtime_detail {

void push_eval_val_to_dml_col(ResultColumn& rc, const EvalVal& v, size_t row_idx) {
    if (v.is_null) {
        if (!rc.nullable) {
            rc.nullable = true;
            rc.valid.assign(row_idx, 1);
        }
        rc.valid.push_back(0);
        size_t isz = warp_type_itemsize(rc.dtype);
        rc.data.insert(rc.data.end(), isz, 0);
        return;
    }
    if (rc.nullable) rc.valid.push_back(1);
    auto append_pod = [&](const auto& x) {
        const auto* p = reinterpret_cast<const uint8_t*>(&x);
        rc.data.insert(rc.data.end(), p, p + sizeof(x));
    };
    bool is_str = is_string(v.dtype);
    switch (rc.dtype) {
        case WarpType::INT32: {
            int32_t x = is_str ? static_cast<int32_t>(std::strtoll(v.str.c_str(), nullptr, 10))
                               : static_cast<int32_t>(ev_as_int64(v));
            append_pod(x);
            break;
        }
        case WarpType::INT64: {
            int64_t x = is_str ? static_cast<int64_t>(std::strtoll(v.str.c_str(), nullptr, 10))
                               : ev_as_int64(v);
            append_pod(x);
            break;
        }
        case WarpType::DATE32: {
            int32_t x = is_str ? parse_date_literal(v.str) : static_cast<int32_t>(v.i64);
            append_pod(x);
            break;
        }
        case WarpType::TIMESTAMP:
        case WarpType::TIMESTAMPTZ: {
            int64_t x = is_str ? parse_timestamp_literal(v.str)
                               : (v.dtype == WarpType::DATE32 ? (v.i64 * 86400000000LL) : v.i64);
            append_pod(x);
            break;
        }
        case WarpType::TIME: {
            int64_t x = is_str ? parse_time_literal(v.str) : v.i64;
            append_pod(x);
            break;
        }
        case WarpType::FLOAT32: {
            float x = is_str ? std::strtof(v.str.c_str(), nullptr) : static_cast<float>(ev_as_double(v));
            append_pod(x);
            break;
        }
        case WarpType::FLOAT64: {
            double x = is_str ? std::strtod(v.str.c_str(), nullptr) : ev_as_double(v);
            append_pod(x);
            break;
        }
        case WarpType::BOOL: {
            uint8_t x = 0;
            if (is_str) {
                std::string lo = to_lower(v.str);
                x = (lo == "true" || lo == "1" || lo == "t" || lo == "yes") ? 1 : 0;
            } else {
                x = (ev_as_double(v) != 0.0) ? 1 : 0;
            }
            rc.data.push_back(x);
            break;
        }
        case WarpType::DECIMAL64: {
            int64_t x = 0;
            if (is_str) x = static_cast<int64_t>(parse_decimal_i128(v.str, rc.decimal_scale));
            else x = coerce_eval_val(v, WarpType::DECIMAL64, rc.decimal_precision, rc.decimal_scale).i64;
            append_pod(x);
            break;
        }
        case WarpType::DECIMAL128: {
            __int128 x = 0;
            if (is_str) x = parse_decimal_i128(v.str, rc.decimal_scale);
            else x = coerce_eval_val(v, WarpType::DECIMAL128, rc.decimal_precision, rc.decimal_scale).i128;
            append_pod(x);
            break;
        }
        case WarpType::GERMAN_STRING:
        case WarpType::DICT_STRING: {
            GermanString g = gs_encode(ev_as_str(v), rc.blob);
            append_pod(g);
            break;
        }
        case WarpType::UUID: {
            WarpUuid u = (v.dtype == WarpType::UUID) ? uuid_from_raw128(v.i128) : parse_uuid_literal(ev_as_str(v));
            append_pod(u);
            break;
        }
        case WarpType::INTERVAL: {
            WarpInterval iv = (v.dtype == WarpType::INTERVAL) ? interval_from_raw128(v.i128) : parse_interval_literal(ev_as_str(v));
            append_pod(iv);
            break;
        }
        case WarpType::INET: {
            WarpInet iv = (v.dtype == WarpType::INET) ? v.inet_val : parse_inet_literal(ev_as_str(v));
            append_pod(iv);
            break;
        }
        case WarpType::BYTEA: {
            std::string raw;
            if (v.dtype == WarpType::BYTEA) raw = v.str;
            else if (!try_parse_bytea_hex(ev_as_str(v), raw)) throw std::runtime_error("Invalid BYTEA value");
            append_pod(gs_encode(raw, rc.blob));
            break;
        }
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP:
            throw std::runtime_error("INSERT VALUES into nested columns requires INSERT INTO ... SELECT");
    }
}

}  // namespace runtime_detail

bool Session::execute_dml_or_utility(const ParsedStmt& parsed, const ExecOptions& opts, ExecResult& out) {
    if (parsed.kind == ParsedStmt::Kind::Insert) {
        std::string lname = to_lower(parsed.insert_stmt.table_name);
        auto it = tables_.find(lname);
        if (it == tables_.end()) throw std::runtime_error("Unknown table in INSERT: " + parsed.insert_stmt.table_name);
        auto tm = it->second;
        if (tm->is_inmem_shm) throw std::runtime_error("Cannot INSERT into read-only in-memory Arrow table: " + parsed.insert_stmt.table_name);
        std::string root_dir = tm->v4_root_dir.empty() ? tm->path : tm->v4_root_dir;
        AutocommitLockGuard ac_lk(this, root_dir);
        tx_snapshot_table_before_write(lname);
        v4_ensure_upgraded(root_dir);
        tm = open_v4_table_meta(root_dir, tm->name);

        ResultTable batch;
        bool allow_wal = true;
        if (parsed.insert_stmt.query) {
            auto local_tables = tables_;
            ExecOptions qopts = opts;
            qopts.use_worker = 0;
            auto qr = execute_query_stmt(*parsed.insert_stmt.query, qopts, local_tables);
            batch = std::move(qr.table);
            if (!parsed.insert_stmt.col_names.empty()) {
                if (parsed.insert_stmt.col_names.size() != batch.columns.size()) {
                    throw std::runtime_error("INSERT column list size mismatch with SELECT output");
                }
                for (size_t ci = 0; ci < batch.columns.size(); ++ci) {
                    batch.columns[ci].name = parsed.insert_stmt.col_names[ci];
                }
            } else {
                if (batch.columns.size() != tm->columns.size()) {
                    throw std::runtime_error("INSERT SELECT column count mismatch with table '" + tm->name + "'");
                }
                for (size_t ci = 0; ci < batch.columns.size(); ++ci) {
                    batch.columns[ci].name = tm->columns[ci].name;
                }
            }
        } else {
            allow_wal = true;
            std::vector<int32_t> target_cols;
            if (!parsed.insert_stmt.col_names.empty()) {
                for (const auto& cn : parsed.insert_stmt.col_names) {
                    int32_t ci = tm->find_col(cn);
                    if (ci < 0) throw std::runtime_error("Unknown column '" + cn + "' in INSERT");
                    target_cols.push_back(ci);
                }
            } else {
                for (size_t ci = 0; ci < tm->columns.size(); ++ci) target_cols.push_back(static_cast<int32_t>(ci));
            }
            batch.columns.resize(target_cols.size());
            for (size_t k = 0; k < target_cols.size(); ++k) {
                const auto& cm = tm->columns[static_cast<size_t>(target_cols[k])];
                batch.columns[k].name = cm.name;
                batch.columns[k].dtype = (cm.dtype == WarpType::DICT_STRING) ? WarpType::GERMAN_STRING : cm.dtype;
                batch.columns[k].decimal_precision = cm.decimal_precision;
                batch.columns[k].decimal_scale = cm.decimal_scale;
            }
            for (size_t ri = 0; ri < parsed.insert_stmt.values_rows.size(); ++ri) {
                const auto& row_exprs = parsed.insert_stmt.values_rows[ri];
                if (row_exprs.size() != target_cols.size()) {
                    throw std::runtime_error("INSERT VALUES row " + std::to_string(ri) + " column count mismatch");
                }
                for (size_t k = 0; k < target_cols.size(); ++k) {
                    EvalVal dv;
                    if (!eval_scalar_ast(row_exprs[k], opts.params, dv)) {
                        throw std::runtime_error("Unsupported expression in INSERT VALUES clause");
                    }
                    push_eval_val_to_dml_col(batch.columns[k], dv, ri);
                }
                ++batch.num_rows;
            }
        }

        int64_t inserted = batch.num_rows;
        close_workers();
        invalidate_v4_cache(root_dir);
        tables_[lname] = v4_append_rows(root_dir, batch, allow_wal);
        out = ExecResult{};
        out.table = make_status_table("inserted_rows", std::to_string(inserted));
        out.stats.backend = "fastpath";
        out.stats.num_compiles = 0;
        out.stats.rows_returned = 1;
        return true;
    }

    if (parsed.kind == ParsedStmt::Kind::Delete) {
        std::string lname = to_lower(parsed.delete_stmt.table_name);
        auto it = tables_.find(lname);
        if (it == tables_.end()) throw std::runtime_error("Unknown table in DELETE: " + parsed.delete_stmt.table_name);
        auto tm = it->second;
        if (tm->is_inmem_shm) throw std::runtime_error("Cannot DELETE from read-only in-memory Arrow table");
        std::string root_dir = tm->v4_root_dir.empty() ? tm->path : tm->v4_root_dir;
        AutocommitLockGuard ac_lk(this, root_dir);
        tx_snapshot_table_before_write(lname);
        v4_ensure_upgraded(root_dir);
        close_workers();
        invalidate_v4_cache(root_dir);

        int64_t deleted = 0;
        if (!parsed.delete_stmt.where_expr) {
            deleted = open_v4_table_meta(root_dir, tm->name)->live_rows();
            tables_[lname] = v4_truncate(root_dir, /*preserve_segments=*/in_tx_);
        } else {
            uint64_t snap_epoch = 0;
            uint64_t snap_wal_frames = UINT64_MAX;
            auto cur_meta = open_v4_table_meta(root_dir, tm->name);
            bool fast_matched = false;
            std::vector<int64_t> fast_rids;
            constexpr int64_t kFastKeyMaxProbeRows = 8192;

            // Zero-copy mmap PK-lookup fast path for point / IN-list / IN-subquery / composite EXISTS deletes
            if (cur_meta && !cur_meta->columns.empty()) {
                const auto& w = parsed.delete_stmt.where_expr;
                auto extract_target_col = [&](const ExprAstPtr& e, std::string& out_col) -> bool {
                    if (!e || e->kind != ExprAst::Kind::Column) return false;
                    if (!e->table_name.empty() && to_lower(e->table_name) != lname) return false;
                    int32_t ci = cur_meta->find_col(e->sval);
                    if (ci < 0) return false;
                    out_col = cur_meta->columns[static_cast<size_t>(ci)].name;
                    return true;
                };
                std::function<bool(const ExprAstPtr&)> expr_has_agg_win_srf_or_subq = [&](const ExprAstPtr& e) -> bool {
                    if (!e) return false;
                    if (e->window.has_value() || e->filter_expr != nullptr ||
                        e->kind == ExprAst::Kind::ScalarSubquery || e->kind == ExprAst::Kind::InSubquery ||
                        e->kind == ExprAst::Kind::ExistsSubquery) {
                        return true;
                    }
                    if (e->kind == ExprAst::Kind::FuncCall) {
                        std::string fn_u = to_upper(e->sval);
                        if (fn_u == "UNNEST" || fn_u == "COUNT" || fn_u == "SUM" || fn_u == "AVG" ||
                            fn_u == "MIN" || fn_u == "MAX" || fn_u == "STDDEV" || fn_u == "STDDEV_SAMP" ||
                            fn_u == "STDDEV_POP" || fn_u == "VARIANCE" || fn_u == "VAR_SAMP" || fn_u == "VAR_POP" ||
                            fn_u == "MEDIAN" || fn_u == "PERCENTILE_CONT" || fn_u == "PERCENTILE_DISC" ||
                            fn_u == "QUANTILE" || fn_u == "QUANTILE_CONT" || fn_u == "QUANTILE_DISC" ||
                            fn_u == "STRING_AGG" || fn_u == "GROUP_CONCAT" || fn_u == "ARRAY_AGG" || fn_u == "LIST" ||
                            fn_u == "ANY_VALUE" || fn_u == "FIRST" || fn_u == "LAST" ||
                            fn_u == "ARG_MIN" || fn_u == "ARG_MAX" || fn_u == "BIT_AND" || fn_u == "BIT_OR" ||
                            fn_u == "BIT_XOR" || fn_u == "BOOL_AND" || fn_u == "BOOL_OR" || fn_u == "EVERY" ||
                            fn_u == "APPROX_COUNT_DISTINCT") {
                            return true;
                        }
                        auto uit = udfs_.find(to_lower(e->sval));
                        if (uit != udfs_.end() && uit->second && uit->second->is_aggregate) return true;
                    }
                    if (expr_has_agg_win_srf_or_subq(e->left) ||
                        expr_has_agg_win_srf_or_subq(e->right) ||
                        expr_has_agg_win_srf_or_subq(e->third)) {
                        return true;
                    }
                    for (const auto& a : e->args) {
                        if (expr_has_agg_win_srf_or_subq(a)) return true;
                    }
                    for (const auto& wp : e->whens) {
                        if (expr_has_agg_win_srf_or_subq(wp.first) || expr_has_agg_win_srf_or_subq(wp.second)) return true;
                    }
                    return false;
                };

                if (w->kind == ExprAst::Kind::InSubquery && !w->negated && w->subquery &&
                    w->subquery->ctes.empty() && w->subquery->branches.size() == 1 &&
                    w->subquery->branches[0] && w->subquery->branches[0]->has_from &&
                    !w->subquery->branches[0]->from.table_name.empty() &&
                    w->subquery->branches[0]->joins.empty() &&
                    w->subquery->branches[0]->group_by.empty() &&
                    w->subquery->branches[0]->grouping_sets.empty() &&
                    !w->subquery->branches[0]->having_expr &&
                    !w->subquery->branches[0]->qualify_expr &&
                    w->subquery->branches[0]->items.size() == 1) {
                    std::string tcol;
                    const auto& br = w->subquery->branches[0];
                    std::string sub_l = to_lower(br->from.table_name);
                    std::string sub_a = br->from.alias.empty() ? sub_l : to_lower(br->from.alias);
                    auto sit = tables_.find(sub_l);
                    if (extract_target_col(w->left, tcol) && sub_l != lname && sit != tables_.end() && sit->second &&
                        expr_is_pure_sub_ref(br->items[0].expr, sub_l, sub_a, *sit->second, lname) &&
                        expr_is_pure_sub_ref(br->where_expr, sub_l, sub_a, *sit->second, lname)) {
                        auto sub_tables = tables_;
                        ExecOptions qopts = opts;
                        qopts.use_worker = 0;
                        auto sub_res = execute_query_stmt(*w->subquery, qopts, sub_tables);
                        if (sub_res.table.columns.size() == 1 && sub_res.table.num_rows <= kFastKeyMaxProbeRows) {
                            fast_matched = v4_find_rowids_by_key(
                                root_dir, {tcol}, sub_res.table, fast_rids, &snap_epoch, &snap_wal_frames);
                        }
                    }
                } else if (w->kind == ExprAst::Kind::ExistsSubquery && !w->negated && w->subquery &&
                           w->subquery->ctes.empty() && w->subquery->branches.size() == 1 &&
                           w->subquery->branches[0] && w->subquery->branches[0]->has_from &&
                           !w->subquery->branches[0]->from.table_name.empty() &&
                           w->subquery->branches[0]->joins.empty() &&
                           !w->subquery->branches[0]->distinct &&
                           w->subquery->branches[0]->group_by.empty() &&
                           w->subquery->branches[0]->grouping_sets.empty() &&
                           !w->subquery->branches[0]->having_expr &&
                           !w->subquery->branches[0]->qualify_expr &&
                           !w->subquery->branches[0]->limit.has_value() &&
                           w->subquery->branches[0]->offset == 0 &&
                           w->subquery->branches[0]->where_expr != nullptr) {
                    const auto& br = w->subquery->branches[0];
                    bool items_pure_scalar = true;
                    for (const auto& itm : br->items) {
                        if (expr_has_agg_win_srf_or_subq(itm.expr)) { items_pure_scalar = false; break; }
                    }
                    std::string sub_l = to_lower(br->from.table_name);
                    std::string sub_a = br->from.alias.empty() ? sub_l : to_lower(br->from.alias);
                    auto sit = tables_.find(sub_l);
                    if (items_pure_scalar && sub_l != lname && sub_a != lname && sit != tables_.end() && sit->second) {
                        const auto& sub_tm = *sit->second;
                        std::vector<ExprAstPtr> conjs;
                        flatten_and_conjuncts(br->where_expr, conjs);
                        std::vector<std::string> target_cols;
                        std::vector<ExprAstPtr> sub_col_exprs;
                        std::unordered_set<std::string> seen_tcols;
                        bool ok = !conjs.empty();
                        auto classify_col = [&](const ExprAstPtr& c) -> int {
                            // returns 1 = target, 2 = sub, 0 = unknown/ambiguous
                            if (!c || c->kind != ExprAst::Kind::Column) return 0;
                            if (!c->table_name.empty()) {
                                std::string tl = to_lower(c->table_name);
                                if (tl == lname) return cur_meta->find_col(c->sval) >= 0 ? 1 : 0;
                                if (tl == sub_a || tl == sub_l) return sub_tm.find_col(c->sval) >= 0 ? 2 : 0;
                                return 0;
                            }
                            bool in_t = cur_meta->find_col(c->sval) >= 0;
                            bool in_s = sub_tm.find_col(c->sval) >= 0;
                            if (in_t && !in_s) return 1;
                            if (in_s && !in_t) return 2;
                            return 0;
                        };
                        for (const auto& cj : conjs) {
                            if (!cj || cj->kind != ExprAst::Kind::Binary || cj->sval != "=") { ok = false; break; }
                            int cl = classify_col(cj->left);
                            int cr = classify_col(cj->right);
                            ExprAstPtr t_ast, s_ast;
                            if (cl == 1 && cr == 2) { t_ast = cj->left; s_ast = cj->right; }
                            else if (cl == 2 && cr == 1) { t_ast = cj->right; s_ast = cj->left; }
                            else { ok = false; break; }
                            int32_t tci = cur_meta->find_col(t_ast->sval);
                            std::string tname = cur_meta->columns[static_cast<size_t>(tci)].name;
                            if (!seen_tcols.insert(to_lower(tname)).second) { ok = false; break; }
                            target_cols.push_back(tname);
                            sub_col_exprs.push_back(s_ast);
                        }
                        if (ok && !target_cols.empty()) {
                            QueryStmt pq;
                            auto psel = std::make_shared<SelectStmt>();
                            psel->has_from = true;
                            psel->from = br->from;
                            for (size_t k = 0; k < sub_col_exprs.size(); ++k) {
                                psel->items.push_back({sub_col_exprs[k], "_k" + std::to_string(k)});
                            }
                            pq.branches.push_back(psel);
                            auto sub_tables = tables_;
                            ExecOptions qopts = opts;
                            qopts.use_worker = 0;
                            auto sub_res = execute_query_stmt(pq, qopts, sub_tables);
                            if (sub_res.table.columns.size() == target_cols.size() &&
                                sub_res.table.num_rows <= kFastKeyMaxProbeRows) {
                                fast_matched = v4_find_rowids_by_key(
                                    root_dir, target_cols, sub_res.table, fast_rids, &snap_epoch, &snap_wal_frames);
                            }
                        }
                    }
                } else if ((w->kind == ExprAst::Kind::Binary && w->sval == "=") ||
                           (w->kind == ExprAst::Kind::InList && !w->negated &&
                            static_cast<int64_t>(w->args.size()) <= kFastKeyMaxProbeRows)) {
                    std::string tcol;
                    std::vector<ExprAstPtr> val_exprs;
                    if (w->kind == ExprAst::Kind::Binary) {
                        if (extract_target_col(w->left, tcol)) {
                            val_exprs.push_back(w->right);
                        } else if (extract_target_col(w->right, tcol)) {
                            val_exprs.push_back(w->left);
                        }
                    } else if (extract_target_col(w->left, tcol)) {
                        val_exprs = w->args;
                    }
                    if (!tcol.empty() && !val_exprs.empty()) {
                        int32_t tci = cur_meta->find_col(tcol);
                        const auto& cm = cur_meta->columns[static_cast<size_t>(tci)];
                        WarpType target_dt = (cm.dtype == WarpType::DICT_STRING) ? WarpType::GERMAN_STRING : cm.dtype;
                        bool ok = true;
                        ResultTable probe;
                        ResultColumn pc;
                        pc.name = "_k0";
                        pc.dtype = target_dt;
                        pc.decimal_precision = cm.decimal_precision;
                        pc.decimal_scale = cm.decimal_scale;
                        for (size_t vi = 0; vi < val_exprs.size(); ++vi) {
                            EvalVal ev;
                            if (!eval_scalar_ast(val_exprs[vi], opts.params, ev) ||
                                !is_eval_val_exact_for_fast_key(target_dt, ev)) {
                                ok = false;
                                break;
                            }
                            if (!ev.is_null && target_dt == WarpType::INT32 &&
                                (ev.i64 < std::numeric_limits<int32_t>::min() ||
                                 ev.i64 > std::numeric_limits<int32_t>::max())) {
                                // Out-of-range int64 literal cannot match any int32 row -> skip probe row cleanly
                                continue;
                            }
                            push_eval_val_to_dml_col(pc, ev, static_cast<size_t>(probe.num_rows));
                            ++probe.num_rows;
                        }
                        if (ok) {
                            probe.columns.push_back(std::move(pc));
                            fast_matched = v4_find_rowids_by_key(
                                root_dir, {tcol}, probe, fast_rids, &snap_epoch, &snap_wal_frames);
                        }
                    }
                }
            }

            if (fast_matched) {
                if (!fast_rids.empty()) {
                    std::shared_ptr<TableMeta> fresh_tm;
                    deleted = v4_delete_rowids(root_dir, fast_rids, &fresh_tm, snap_epoch, /*allow_wal=*/true, snap_wal_frames);
                    tables_[lname] = fresh_tm;
                } else {
                    tables_[lname] = open_v4_table_meta(root_dir, tm->name);
                }
            } else {
                std::unordered_set<std::string> ref_cols;
                bool can_project = (cur_meta != nullptr && !cur_meta->columns.empty());
                if (can_project) {
                    collect_delete_cols_expr(parsed.delete_stmt.where_expr, lname, *cur_meta, false, ref_cols, can_project);
                }
                std::vector<std::string> proj_vec;
                const std::vector<std::string>* proj_ptr = nullptr;
                if (can_project && ref_cols.size() < cur_meta->columns.size()) {
                    proj_vec.assign(ref_cols.begin(), ref_cols.end());
                    proj_ptr = &proj_vec;
                }
                ResultTable live = v4_read_live_table(root_dir, /*include_rowid=*/true, &snap_epoch, proj_ptr);
                if (live.num_rows > 0) {
                    auto src_shm = pack_result_to_shm("__dml_src", live);
                    std::unordered_map<std::string, std::shared_ptr<TableMeta>> dml_scope = tables_;
                    dml_scope[lname] = src_shm;
                    dml_scope["__dml_src"] = src_shm;
                    QueryStmt q;
                    auto sel = std::make_shared<SelectStmt>();
                    sel->has_from = true;
                    sel->from.table_name = lname;
                    sel->from.alias = lname;
                    auto rc_ast = std::make_shared<ExprAst>();
                    rc_ast->kind = ExprAst::Kind::Column;
                    rc_ast->sval = "__warp_rowid__";
                    sel->items.push_back({rc_ast, "__warp_rowid__"});
                    sel->where_expr = parsed.delete_stmt.where_expr;
                    q.branches.push_back(sel);
                    ExecOptions qopts = opts;
                    qopts.use_worker = 0;
                    ExecResult qr;
                    try {
                        qr = execute_query_stmt(q, qopts, dml_scope);
                    } catch (...) {
                        unlink_table_shm(*src_shm);
                        throw;
                    }
                    unlink_table_shm(*src_shm);
                    std::vector<int64_t> rids(static_cast<size_t>(qr.table.num_rows));
                    if (qr.table.num_rows > 0) {
                        std::memcpy(rids.data(), qr.table.columns[0].data.data(), static_cast<size_t>(qr.table.num_rows) * 8);
                    }
                    std::shared_ptr<TableMeta> fresh_tm;
                    deleted = v4_delete_rowids(root_dir, rids, &fresh_tm, snap_epoch);
                    tables_[lname] = fresh_tm;
                } else {
                    tables_[lname] = open_v4_table_meta(root_dir, tm->name);
                }
            }
        }
        out = ExecResult{};
        out.table = make_status_table("deleted_rows", std::to_string(deleted));
        out.stats.rows_returned = 1;
        return true;
    }

    if (parsed.kind == ParsedStmt::Kind::Update) {
        std::string lname = to_lower(parsed.update_stmt.table_name);
        auto it = tables_.find(lname);
        if (it == tables_.end()) throw std::runtime_error("Unknown table in UPDATE: " + parsed.update_stmt.table_name);
        auto tm = it->second;
        if (tm->is_inmem_shm) throw std::runtime_error("Cannot UPDATE read-only in-memory Arrow table");
        std::string root_dir = tm->v4_root_dir.empty() ? tm->path : tm->v4_root_dir;
        AutocommitLockGuard ac_lk(this, root_dir);
        tx_snapshot_table_before_write(lname);
        v4_ensure_upgraded(root_dir);
        close_workers();
        invalidate_v4_cache(root_dir);
        tm = open_v4_table_meta(root_dir, tm->name);

        std::unordered_map<std::string, ExprAstPtr> assign_map;
        for (const auto& kv : parsed.update_stmt.assignments) {
            if (tm->find_col(kv.first) < 0) {
                throw std::runtime_error("Unknown column '" + kv.first + "' in UPDATE SET");
            }
            assign_map[to_lower(kv.first)] = kv.second;
        }

        int64_t updated = 0;
        uint64_t snap_epoch = 0;
        ResultTable live = v4_read_live_table(root_dir, /*include_rowid=*/true, &snap_epoch);
        if (live.num_rows > 0) {
            auto src_shm = pack_result_to_shm("__dml_src", live);
            std::unordered_map<std::string, std::shared_ptr<TableMeta>> dml_scope = tables_;
            dml_scope[lname] = src_shm;
            dml_scope["__dml_src"] = src_shm;
            QueryStmt q;
            auto sel = std::make_shared<SelectStmt>();
            sel->has_from = true;
            sel->from.table_name = lname;
            sel->from.alias = lname;
            auto rid_ast = std::make_shared<ExprAst>();
            rid_ast->kind = ExprAst::Kind::Column;
            rid_ast->sval = "__warp_rowid__";
            sel->items.push_back({rid_ast, "__warp_rowid__"});
            for (const auto& cm : tm->columns) {
                auto ait = assign_map.find(to_lower(cm.name));
                if (ait != assign_map.end()) {
                    sel->items.push_back({ait->second, cm.name});
                } else {
                    auto ca = std::make_shared<ExprAst>();
                    ca->kind = ExprAst::Kind::Column;
                    ca->sval = cm.name;
                    sel->items.push_back({ca, cm.name});
                }
            }
            sel->where_expr = parsed.update_stmt.where_expr;
            q.branches.push_back(sel);
            ExecOptions qopts = opts;
            qopts.use_worker = 0;
            ExecResult qr;
            try {
                qr = execute_query_stmt(q, qopts, dml_scope);
            } catch (...) {
                unlink_table_shm(*src_shm);
                throw;
            }
            unlink_table_shm(*src_shm);
            if (qr.table.num_rows > 0) {
                std::vector<int64_t> rids(static_cast<size_t>(qr.table.num_rows));
                std::memcpy(rids.data(), qr.table.columns[0].data.data(), static_cast<size_t>(qr.table.num_rows) * 8);
                ResultTable repl;
                repl.num_rows = qr.table.num_rows;
                for (size_t ci = 1; ci < qr.table.columns.size(); ++ci) {
                    repl.columns.push_back(std::move(qr.table.columns[ci]));
                }
                std::shared_ptr<TableMeta> fresh_tm;
                updated = v4_update_rowids(root_dir, rids, repl, &fresh_tm, snap_epoch);
                tables_[lname] = fresh_tm;
            } else {
                tables_[lname] = tm;
            }
        }
        out = ExecResult{};
        out.table = make_status_table("updated_rows", std::to_string(updated));
        out.stats.rows_returned = 1;
        return true;
    }

    if (parsed.kind == ParsedStmt::Kind::Summarize) {
        auto t0 = std::chrono::steady_clock::now();
        ExecResult src_er;
        auto run_table_star = [&](const std::string& tname) {
            auto local_tables = tables_;
            QueryStmt q;
            auto sel = std::make_shared<SelectStmt>();
            sel->has_from = true;
            sel->from.table_name = tname;
            sel->from.alias = tname;
            auto star = std::make_shared<ExprAst>();
            star->kind = ExprAst::Kind::Star;
            sel->items.push_back({star, ""});
            q.branches.push_back(sel);
            return execute_query_stmt(q, opts, local_tables);
        };
        if (parsed.query) {
            auto local_tables = tables_;
            src_er = execute_query_stmt(*parsed.query, opts, local_tables);
        } else {
            std::string lname = to_lower(parsed.target_name);
            auto vit = views_.find(lname);
            auto tit = tables_.find(lname);
            if (tit == tables_.end() && vit != views_.end()) {
                auto local_tables = tables_;
                ParsedStmt vp = parse_sql(vit->second);
                src_er = execute_query_stmt(*vp.query, opts, local_tables);
            } else if (tit != tables_.end()) {
                auto tm = tit->second;
                if (tm->format_version >= 4 && !tm->v4_root_dir.empty()) {
                    tm = open_v4_table_meta(tm->v4_root_dir, tm->name);
                    tables_[lname] = tm;
                }
                if (tm->needs_v4_materialize() && !tm->v4_root_dir.empty()) {
                    src_er.table = v4_read_live_table(tm->v4_root_dir);
                } else if (tm->num_rows <= 262144 && !table_has_nested_cols(*tm)) {
                    ResultTable rt;
                    rt.num_rows = tm->num_rows;
                    bool loaded = false;
                    if (tm->is_inmem_shm && tm->shm_fd >= 0) {
                        struct stat st{};
                        if (::fstat(tm->shm_fd, &st) == 0 && st.st_size > 0) {
                            void* ptr = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_SHARED, tm->shm_fd, 0);
                            if (ptr != MAP_FAILED) {
                                loaded = true;
                                rt.columns.resize(tm->columns.size());
                                for (size_t c = 0; c < tm->columns.size(); ++c) {
                                    if (!slice_shm_column(
                                            static_cast<const uint8_t*>(ptr), static_cast<size_t>(st.st_size),
                                            tm->columns[c], 0, tm->num_rows, tm->columns[c].name, rt.columns[c])) {
                                        loaded = false;
                                        break;
                                    }
                                }
                                ::munmap(ptr, static_cast<size_t>(st.st_size));
                            }
                        }
                    } else if (!tm->is_inmem_shm && tm->deleted_count == 0) {
                        loaded = true;
                        rt.columns.resize(tm->columns.size());
                        for (size_t c = 0; c < tm->columns.size(); ++c) {
                            if (!slice_disk_column(*tm, tm->columns[c], 0, tm->num_rows, tm->columns[c].name, rt.columns[c])) {
                                loaded = false;
                                break;
                            }
                        }
                    }
                    if (loaded) {
                        src_er.table = std::move(rt);
                    } else {
                        src_er = run_table_star(parsed.target_name);
                    }
                } else {
                    src_er = run_table_star(parsed.target_name);
                }
            } else {
                throw std::runtime_error("Unknown table or view in SUMMARIZE: " + parsed.target_name);
            }
        }
        out = ExecResult{};
        out.table = summarize_result_table(src_er.table);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        out.stats = src_er.stats;
        if (out.stats.backend.empty()) out.stats.backend = "eval";
        out.stats.exec_ms = ms;
        out.stats.wall_exec_ms = ms;
        out.stats.rows_returned = out.table.num_rows;
        return true;
    }

    if (parsed.kind == ParsedStmt::Kind::CopyTo) {
        authorize_io_path(parsed.copy_to.path, true);
        auto local_tables = tables_;
        ExecOptions qopts = opts;
        qopts.use_worker = 0;
        ExecResult qr;
        if (parsed.copy_to.query) {
            qr = execute_query_stmt(*parsed.copy_to.query, qopts, local_tables);
        } else {
            SelectStmt sel;
            sel.has_from = true;
            sel.from.table_name = parsed.copy_to.table_name;
            sel.from.alias = parsed.copy_to.table_name;
            auto st_ast = std::make_shared<ExprAst>();
            st_ast->kind = ExprAst::Kind::Star;
            sel.items.push_back({st_ast, ""});
            qr = execute_select_stmt(sel, qopts, local_tables);
        }
        HttpSessionContext hctx = make_http_ctx(&last_http_stats_);
        if (parsed.copy_to.format == "iceberg") {
            int64_t snap_id = export_iceberg_append(qr.table, parsed.copy_to.path, &hctx, effective_spill_dir());
            out = ExecResult{};
            out.table = make_status_table(
                "status", "copied:" + std::to_string(qr.table.num_rows) + ":iceberg:snap=" + std::to_string(snap_id));
            out.stats = qr.stats;
            out.stats.http_requests = last_http_stats_.requests;
            out.stats.http_bytes_read = last_http_stats_.bytes_read;
            out.stats.rows_returned = 1;
            return true;
        }
        std::string write_path = parsed.copy_to.path;
        std::string remote_dest;
        std::string content_type = "application/octet-stream";
        struct TmpCleanup { std::string p; ~TmpCleanup() { if (!p.empty()) ::unlink(p.c_str()); } } tmp_guard;
        if (is_remote_url(parsed.copy_to.path)) {
            remote_dest = parsed.copy_to.path;
            std::string tdir = effective_spill_dir();
            write_path = tdir + "/warp_copy_" + std::to_string(::getpid()) + "_" + std::to_string(++tmp_seq_) + ".tmp";
            tmp_guard.p = write_path;
        }
        if (parsed.copy_to.format == "parquet") {
            write_result_to_parquet(qr.table, write_path);
            content_type = "application/octet-stream";
        } else if (parsed.copy_to.format == "csv") {
            write_result_to_csv(qr.table, write_path);
            content_type = "text/csv";
        } else if (parsed.copy_to.format == "json" || parsed.copy_to.format == "ndjson" || parsed.copy_to.format == "jsonl") {
            write_result_to_json(qr.table, write_path, false);
            content_type = "application/x-ndjson";
        } else if (parsed.copy_to.format == "json_array") {
            write_result_to_json(qr.table, write_path, true);
            content_type = "application/json";
        } else {
            throw std::runtime_error("Unsupported COPY TO format: " + parsed.copy_to.format);
        }
        if (!remote_dest.empty()) {
            http_put_file(remote_dest, write_path, content_type, {}, hctx);
        }
        out = ExecResult{};
        out.table = make_status_table("status", "copied:" + std::to_string(qr.table.num_rows) + ":" + parsed.copy_to.format);
        out.stats = qr.stats;
        out.stats.http_requests = last_http_stats_.requests;
        out.stats.http_bytes_read = last_http_stats_.bytes_read;
        out.stats.rows_returned = 1;
        return true;
    }

    return false;
}

}  // namespace warpdb
