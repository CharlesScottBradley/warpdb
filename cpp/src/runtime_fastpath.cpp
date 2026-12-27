#include "warpdb/runtime_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "warpdb/lz4_mini.hpp"

namespace warpdb {

namespace runtime_detail {

namespace {
constexpr uint64_t kWarpShmMagicFast = 0x5741525053484D31ULL;

int32_t add_months_civil(int32_t days, int32_t delta_months) {
    int64_t z = static_cast<int64_t>(days) + 719468LL;
    int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    uint32_t doe = static_cast<uint32_t>(z - era * 146097LL);
    uint32_t yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    int64_t y = static_cast<int64_t>(yoe) + era * 400LL;
    uint32_t doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    uint32_t mp = (5U * doy + 2U) / 153U;
    int32_t d = static_cast<int32_t>(doy - (153U * mp + 2U) / 5U + 1U);
    int32_t m = static_cast<int32_t>(mp < 10U ? mp + 3U : mp - 9U);
    y += (m <= 2) ? 1 : 0;
    int64_t tm = y * 12LL + (m - 1) + delta_months;
    int64_t ny = tm / 12LL;
    int32_t nm = static_cast<int32_t>(tm % 12LL);
    if (nm < 0) { nm += 12; --ny; }
    nm += 1;
    static constexpr int32_t mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    bool leap = ((ny % 4 == 0) && (ny % 100 != 0)) || (ny % 400 == 0);
    int32_t dim = (nm == 2 && leap) ? 29 : mdays[nm - 1];
    if (d > dim) d = dim;
    int64_t cy = ny - (nm <= 2 ? 1 : 0);
    int64_t cera = (cy >= 0 ? cy : cy - 399LL) / 400LL;
    uint32_t cyoe = static_cast<uint32_t>(cy - cera * 400LL);
    uint32_t cdoy = (153U * static_cast<uint32_t>(nm > 2 ? nm - 3 : nm + 9) + 2U) / 5U + static_cast<uint32_t>(d - 1);
    uint32_t cdoe = cyoe * 365U + cyoe / 4U - cyoe / 100U + cdoy;
    return static_cast<int32_t>(cera * 146097LL + static_cast<int64_t>(cdoe) - 719468LL);
}

std::string trim_str_impl(const std::string& s, const std::string* chars, bool do_l, bool do_r) {
    size_t lo = 0, hi = s.size();
    if (!chars) {
        if (do_l) while (lo < hi && std::isspace(static_cast<unsigned char>(s[lo]))) ++lo;
        if (do_r) while (hi > lo && std::isspace(static_cast<unsigned char>(s[hi - 1]))) --hi;
    } else {
        uint8_t lut[256] = {};
        for (unsigned char c : *chars) lut[c] = 1;
        if (do_l) while (lo < hi && lut[static_cast<unsigned char>(s[lo])]) ++lo;
        if (do_r) while (hi > lo && lut[static_cast<unsigned char>(s[hi - 1])]) --hi;
    }
    return s.substr(lo, hi - lo);
}
}  // namespace

double cv_as_double(const ConstVal& v) {
    switch (v.dtype) {
        case WarpType::INT32:
        case WarpType::INT64:
        case WarpType::DATE32:
        case WarpType::TIMESTAMP:
        case WarpType::TIMESTAMPTZ:
        case WarpType::TIME:
            return static_cast<double>(v.ival);
        case WarpType::FLOAT32:
        case WarpType::FLOAT64:
            return v.dval;
        case WarpType::BOOL:
            return v.bval ? 1.0 : 0.0;
        case WarpType::DECIMAL64:
            return static_cast<double>(v.ival) / static_cast<double>(pow10_i64(v.dec_scale));
        case WarpType::DECIMAL128:
            return static_cast<double>(v.i128val) / static_cast<double>(pow10_i128(v.dec_scale));
        case WarpType::GERMAN_STRING:
        case WarpType::DICT_STRING:
            return std::stod(v.sval);
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP:
            return 0.0;
    }
    return 0.0;
}

int64_t cv_as_int64(const ConstVal& v) {
    switch (v.dtype) {
        case WarpType::INT32:
        case WarpType::INT64:
        case WarpType::DATE32:
        case WarpType::TIMESTAMP:
        case WarpType::TIMESTAMPTZ:
        case WarpType::TIME:
            return v.ival;
        case WarpType::FLOAT32:
        case WarpType::FLOAT64:
            return static_cast<int64_t>(v.dval);
        case WarpType::BOOL:
            return v.bval ? 1LL : 0LL;
        case WarpType::DECIMAL64:
            return v.ival / pow10_i64(v.dec_scale);
        case WarpType::DECIMAL128:
            return static_cast<int64_t>(v.i128val / pow10_i128(v.dec_scale));
        case WarpType::GERMAN_STRING:
        case WarpType::DICT_STRING:
            return std::stoll(v.sval);
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP:
            return 0;
    }
    return 0;
}

std::string cv_as_string(const ConstVal& v) {
    switch (v.dtype) {
        case WarpType::GERMAN_STRING:
        case WarpType::DICT_STRING:
            return v.sval;
        case WarpType::INT32:
        case WarpType::INT64:
            return std::to_string(v.ival);
        case WarpType::FLOAT32:
        case WarpType::FLOAT64: {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.15g", v.dval);
            return std::string(buf);
        }
        case WarpType::BOOL:
            return v.bval ? "true" : "false";
        case WarpType::DATE32:
            return format_date_literal(static_cast<int32_t>(v.ival));
        case WarpType::TIMESTAMP:
            return format_timestamp_literal(v.ival, false);
        case WarpType::TIMESTAMPTZ:
            return format_timestamp_literal(v.ival, true);
        case WarpType::TIME:
            return format_time_literal(v.ival);
        case WarpType::DECIMAL64:
            return format_decimal_i128(static_cast<__int128>(v.ival), v.dec_scale);
        case WarpType::DECIMAL128:
            return format_decimal_i128(v.i128val, v.dec_scale);
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP:
            return "";
    }
    return "";
}

bool eval_const_expr(const ExprAstPtr& e, const std::map<int32_t, ParamValue>& params, ConstVal& out) {
    if (!e) return false;
    switch (e->kind) {
        case ExprAst::Kind::LitNull:
            out = ConstVal{};
            out.is_null = true;
            out.dtype = WarpType::INT64;
            return true;
        case ExprAst::Kind::LitBool:
            out = ConstVal{};
            out.dtype = WarpType::BOOL;
            out.bval = e->bval;
            out.ival = e->bval ? 1 : 0;
            return true;
        case ExprAst::Kind::LitInt:
            out = ConstVal{};
            out.dtype = WarpType::INT64;
            out.ival = e->ival;
            out.dval = static_cast<double>(e->ival);
            return true;
        case ExprAst::Kind::LitFloat:
            out = ConstVal{};
            out.dtype = WarpType::FLOAT64;
            out.dval = e->dval;
            return true;
        case ExprAst::Kind::LitString:
            out = ConstVal{};
            out.dtype = WarpType::GERMAN_STRING;
            out.sval = e->sval;
            return true;
        case ExprAst::Kind::LitDate:
            out = ConstVal{};
            out.dtype = WarpType::DATE32;
            out.ival = e->ival;
            return true;
        case ExprAst::Kind::LitTimestamp:
            out = ConstVal{};
            out.dtype = WarpType::TIMESTAMP;
            out.ival = e->ival;
            return true;
        case ExprAst::Kind::LitTimestamptz:
            out = ConstVal{};
            out.dtype = WarpType::TIMESTAMPTZ;
            out.ival = e->ival;
            return true;
        case ExprAst::Kind::LitTime:
            out = ConstVal{};
            out.dtype = WarpType::TIME;
            out.ival = e->ival;
            return true;
        case ExprAst::Kind::Param: {
            auto it = params.find(static_cast<int32_t>(e->ival));
            if (it == params.end()) return false;
            out = ConstVal{};
            out.dtype = it->second.dtype;
            out.is_null = it->second.is_null;
            out.ival = it->second.ival;
            out.i128val = it->second.i128val;
            out.dval = it->second.dval;
            out.sval = it->second.sval;
            out.bval = (it->second.ival != 0);
            return true;
        }
        case ExprAst::Kind::Unary: {
            ConstVal a;
            if (!eval_const_expr(e->left, params, a)) return false;
            if (e->sval == "IS_NULL") {
                out = ConstVal{};
                out.dtype = WarpType::BOOL;
                out.bval = e->negated ? !a.is_null : a.is_null;
                return true;
            }
            if (a.is_null) {
                out = a;
                return true;
            }
            if (e->sval == "-") {
                out = a;
                if (is_float(a.dtype)) out.dval = -a.dval;
                else if (a.dtype == WarpType::DECIMAL128) out.i128val = -a.i128val;
                else out.ival = -a.ival;
                return true;
            }
            if (e->sval == "+") {
                out = a;
                return true;
            }
            if (e->sval == "NOT") {
                out = ConstVal{};
                out.dtype = WarpType::BOOL;
                out.bval = !a.bval;
                return true;
            }
            return false;
        }
        case ExprAst::Kind::Binary: {
            const std::string& op = e->sval;
            if ((op == "+" || op == "-") && e->right && e->right->kind == ExprAst::Kind::LitInterval) {
                ConstVal l;
                if (!eval_const_expr(e->left, params, l)) return false;
                if (l.is_null) { out = l; return true; }
                int64_t delta = (op == "-") ? -e->right->ival : e->right->ival;
                std::string unit = e->right->sval;
                auto unit_us = [](const std::string& u, int64_t d, int64_t& us_out) -> bool {
                    if (u == "MICROSECOND") { us_out = d; return true; }
                    if (u == "MILLISECOND") { us_out = d * 1000LL; return true; }
                    if (u == "SECOND") { us_out = d * 1000000LL; return true; }
                    if (u == "MINUTE") { us_out = d * 60000000LL; return true; }
                    if (u == "HOUR") { us_out = d * 3600000000LL; return true; }
                    if (u == "DAY") { us_out = d * 86400000000LL; return true; }
                    if (u == "WEEK") { us_out = d * 7LL * 86400000000LL; return true; }
                    return false;
                };
                if (is_timestamp(l.dtype)) {
                    out = l;
                    int64_t dus = 0;
                    if (unit_us(unit, delta, dus)) {
                        out.ival = l.ival + dus;
                    } else if (unit == "MONTH" || unit == "YEAR") {
                        int64_t days = l.ival / 86400000000LL;
                        int64_t rem = l.ival % 86400000000LL;
                        if (rem < 0) { rem += 86400000000LL; --days; }
                        int32_t nd = add_months_civil(static_cast<int32_t>(days), static_cast<int32_t>(unit == "YEAR" ? delta * 12 : delta));
                        out.ival = static_cast<int64_t>(nd) * 86400000000LL + rem;
                    } else {
                        return false;
                    }
                    return true;
                }
                if (l.dtype == WarpType::TIME) {
                    int64_t dus = 0;
                    if (!unit_us(unit, delta, dus)) return false;
                    out = l;
                    out.ival = l.ival + dus;
                    return true;
                }
                if (l.dtype == WarpType::DATE32) {
                    if (unit == "WEEK") { unit = "DAY"; delta *= 7; }
                    int64_t dus = 0;
                    if (unit == "HOUR" || unit == "MINUTE" || unit == "SECOND" || unit == "MILLISECOND" || unit == "MICROSECOND") {
                        unit_us(unit, delta, dus);
                        out = ConstVal{};
                        out.dtype = WarpType::TIMESTAMP;
                        out.ival = l.ival * 86400000000LL + dus;
                        return true;
                    }
                    out = l;
                    if (unit == "DAY") out.ival = l.ival + delta;
                    else if (unit == "MONTH") out.ival = add_months_civil(static_cast<int32_t>(l.ival), static_cast<int32_t>(delta));
                    else if (unit == "YEAR") out.ival = add_months_civil(static_cast<int32_t>(l.ival), static_cast<int32_t>(delta * 12));
                    else return false;
                    return true;
                }
                return false;
            }
            ConstVal l, r;
            if (!eval_const_expr(e->left, params, l)) return false;
            if (!eval_const_expr(e->right, params, r)) return false;
            if (op == "AND") {
                out = ConstVal{};
                out.dtype = WarpType::BOOL;
                if ((!l.is_null && !l.bval) || (!r.is_null && !r.bval)) { out.bval = false; return true; }
                if (l.is_null || r.is_null) { out.is_null = true; return true; }
                out.bval = l.bval && r.bval;
                return true;
            }
            if (op == "OR") {
                out = ConstVal{};
                out.dtype = WarpType::BOOL;
                if ((!l.is_null && l.bval) || (!r.is_null && r.bval)) { out.bval = true; return true; }
                if (l.is_null || r.is_null) { out.is_null = true; return true; }
                out.bval = l.bval || r.bval;
                return true;
            }
            if (op == "||") {
                out = ConstVal{};
                out.dtype = WarpType::GERMAN_STRING;
                if (l.is_null || r.is_null) { out.is_null = true; return true; }
                out.sval = cv_as_string(l) + cv_as_string(r);
                return true;
            }
            if (l.is_null || r.is_null) {
                out = ConstVal{};
                out.is_null = true;
                out.dtype = (op == "=" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=")
                                ? WarpType::BOOL
                                : promote_numeric(l.dtype, r.dtype);
                return true;
            }
            if (op == "+" || op == "-" || op == "*" || op == "/" || op == "%") {
                if (is_temporal(l.dtype) || is_temporal(r.dtype) || is_decimal(l.dtype) || is_decimal(r.dtype)) {
                    return false;
                }
                WarpType pt = promote_numeric(l.dtype, r.dtype);
                if (op == "/") pt = WarpType::FLOAT64;
                out = ConstVal{};
                out.dtype = pt;
                if (is_float(pt)) {
                    double a = cv_as_double(l), b = cv_as_double(r);
                    if (op == "+") out.dval = a + b;
                    else if (op == "-") out.dval = a - b;
                    else if (op == "*") out.dval = a * b;
                    else if (op == "/") {
                        if (b == 0.0) { out.is_null = true; return true; }
                        out.dval = a / b;
                    } else if (op == "%") {
                        if (b == 0.0) { out.is_null = true; return true; }
                        out.dval = std::fmod(a, b);
                    }
                    return true;
                }
                int64_t a = cv_as_int64(l), b = cv_as_int64(r);
                if (op == "+") out.ival = a + b;
                else if (op == "-") out.ival = a - b;
                else if (op == "*") out.ival = a * b;
                else if (op == "%") {
                    if (b == 0) { out.is_null = true; return true; }
                    out.ival = a % b;
                }
                return true;
            }
            if (op == "=" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") {
                out = ConstVal{};
                out.dtype = WarpType::BOOL;
                if (is_string(l.dtype) && is_string(r.dtype)) {
                    int cmp = l.sval.compare(r.sval);
                    if (op == "=") out.bval = (cmp == 0);
                    else if (op == "!=") out.bval = (cmp != 0);
                    else if (op == "<") out.bval = (cmp < 0);
                    else if (op == "<=") out.bval = (cmp <= 0);
                    else if (op == ">") out.bval = (cmp > 0);
                    else out.bval = (cmp >= 0);
                    return true;
                }
                double a = cv_as_double(l), b = cv_as_double(r);
                if (op == "=") out.bval = (a == b);
                else if (op == "!=") out.bval = (a != b);
                else if (op == "<") out.bval = (a < b);
                else if (op == "<=") out.bval = (a <= b);
                else if (op == ">") out.bval = (a > b);
                else out.bval = (a >= b);
                return true;
            }
            return false;
        }
        case ExprAst::Kind::Cast: {
            ConstVal a;
            if (!eval_const_expr(e->left, params, a)) return false;
            WarpType target = sql_type_to_warp(e->sval);
            int32_t prec = e->cast_precision;
            int32_t sc = e->cast_scale;
            if (target == WarpType::DECIMAL64 && prec > 18) target = WarpType::DECIMAL128;
            if (is_decimal(target) && prec <= 0) prec = (target == WarpType::DECIMAL128) ? 38 : 18;
            out = ConstVal{};
            out.dtype = target;
            out.dec_prec = prec;
            out.dec_scale = sc;
            if (a.is_null) { out.is_null = true; return true; }
            try {
                if (target == WarpType::GERMAN_STRING) {
                    out.sval = cv_as_string(a);
                } else if (target == WarpType::INT32 || target == WarpType::INT64) {
                    if (is_string(a.dtype)) {
                        size_t idx = 0;
                        int64_t v = std::stoll(a.sval, &idx);
                        while (idx < a.sval.size() && std::isspace(static_cast<unsigned char>(a.sval[idx]))) ++idx;
                        if (idx != a.sval.size()) throw std::invalid_argument("trailing");
                        out.ival = (target == WarpType::INT32) ? static_cast<int32_t>(v) : v;
                    } else if (is_float(a.dtype)) {
                        int64_t v = static_cast<int64_t>(std::llrint(a.dval));
                        out.ival = (target == WarpType::INT32) ? static_cast<int32_t>(v) : v;
                    } else {
                        int64_t v = cv_as_int64(a);
                        out.ival = (target == WarpType::INT32) ? static_cast<int32_t>(v) : v;
                    }
                } else if (target == WarpType::FLOAT32 || target == WarpType::FLOAT64) {
                    if (is_string(a.dtype)) {
                        size_t idx = 0;
                        double v = std::stod(a.sval, &idx);
                        while (idx < a.sval.size() && std::isspace(static_cast<unsigned char>(a.sval[idx]))) ++idx;
                        if (idx != a.sval.size()) throw std::invalid_argument("trailing");
                        out.dval = (target == WarpType::FLOAT32) ? static_cast<float>(v) : v;
                    } else {
                        double v = cv_as_double(a);
                        out.dval = (target == WarpType::FLOAT32) ? static_cast<float>(v) : v;
                    }
                } else if (target == WarpType::BOOL) {
                    if (is_string(a.dtype)) {
                        std::string lo = to_lower(a.sval);
                        if (lo == "true" || lo == "1" || lo == "t" || lo == "yes") out.bval = true;
                        else if (lo == "false" || lo == "0" || lo == "f" || lo == "no") out.bval = false;
                        else throw std::invalid_argument("bad bool");
                    } else {
                        out.bval = (cv_as_double(a) != 0.0);
                    }
                } else if (target == WarpType::DATE32) {
                    if (is_string(a.dtype)) out.ival = parse_date_literal(a.sval);
                    else if (is_timestamp(a.dtype)) {
                        int64_t d = a.ival / 86400000000LL;
                        if (a.ival < 0 && a.ival % 86400000000LL != 0) --d;
                        out.ival = d;
                    } else if (a.dtype == WarpType::DATE32) out.ival = a.ival;
                    else return false;
                } else if (target == WarpType::TIMESTAMP || target == WarpType::TIMESTAMPTZ) {
                    if (is_string(a.dtype)) out.ival = parse_timestamp_literal(a.sval);
                    else if (a.dtype == WarpType::DATE32) out.ival = a.ival * 86400000000LL;
                    else if (is_timestamp(a.dtype)) out.ival = a.ival;
                    else return false;
                } else if (target == WarpType::TIME) {
                    if (is_string(a.dtype)) out.ival = parse_time_literal(a.sval);
                    else if (a.dtype == WarpType::TIME) out.ival = a.ival;
                    else return false;
                } else if (target == WarpType::DECIMAL64 || target == WarpType::DECIMAL128) {
                    std::string sv = cv_as_string(a);
                    __int128 dv = parse_decimal_i128(sv, sc);
                    out.i128val = dv;
                    out.ival = static_cast<int64_t>(dv);
                } else {
                    return false;
                }
                return true;
            } catch (...) {
                if (e->bval) { // TRY_CAST flag
                    out.is_null = true;
                    return true;
                }
                throw;
            }
        }
        case ExprAst::Kind::FuncCall: {
            if (e->window.has_value()) return false;
            const std::string& fn = e->sval;
            if ((fn == "NOW" || fn == "CURRENT_TIMESTAMP") && e->args.empty()) {
                auto now = std::chrono::system_clock::now();
                auto us = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
                out = ConstVal{};
                out.dtype = WarpType::TIMESTAMPTZ;
                out.ival = static_cast<int64_t>(us);
                return true;
            }
            if (fn == "CURRENT_DATE" && e->args.empty()) {
                auto now = std::chrono::system_clock::now();
                auto secs = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
                int64_t d = secs / 86400LL;
                if (secs < 0 && secs % 86400LL != 0) --d;
                out = ConstVal{};
                out.dtype = WarpType::DATE32;
                out.ival = d;
                return true;
            }
            if (fn == "COALESCE" && !e->args.empty()) {
                for (const auto& a : e->args) {
                    ConstVal v;
                    if (!eval_const_expr(a, params, v)) return false;
                    if (!v.is_null) { out = std::move(v); return true; }
                }
                out = ConstVal{};
                out.is_null = true;
                return true;
            }
            if (fn == "NULLIF" && e->args.size() == 2) {
                ConstVal a, b;
                if (!eval_const_expr(e->args[0], params, a) || !eval_const_expr(e->args[1], params, b)) return false;
                if (a.is_null) { out = a; return true; }
                if (!b.is_null) {
                    bool eq = is_string(a.dtype) && is_string(b.dtype) ? (a.sval == b.sval) : (cv_as_double(a) == cv_as_double(b));
                    if (eq) { out = a; out.is_null = true; return true; }
                }
                out = a;
                return true;
            }
            if (fn == "IF" && e->args.size() == 3) {
                ConstVal c, t, f;
                if (!eval_const_expr(e->args[0], params, c) || !eval_const_expr(e->args[1], params, t) || !eval_const_expr(e->args[2], params, f)) return false;
                out = (!c.is_null && c.bval) ? t : f;
                return true;
            }
            if (fn == "LENGTH" && e->args.size() == 1) {
                ConstVal a;
                if (!eval_const_expr(e->args[0], params, a)) return false;
                out = ConstVal{};
                out.dtype = WarpType::INT64;
                if (a.is_null) { out.is_null = true; return true; }
                out.ival = static_cast<int64_t>(cv_as_string(a).size());
                return true;
            }
            if (fn == "LOWER" && e->args.size() == 1) {
                ConstVal a;
                if (!eval_const_expr(e->args[0], params, a)) return false;
                out = ConstVal{};
                out.dtype = WarpType::GERMAN_STRING;
                if (a.is_null) { out.is_null = true; return true; }
                out.sval = to_lower(cv_as_string(a));
                return true;
            }
            if (fn == "UPPER" && e->args.size() == 1) {
                ConstVal a;
                if (!eval_const_expr(e->args[0], params, a)) return false;
                out = ConstVal{};
                out.dtype = WarpType::GERMAN_STRING;
                if (a.is_null) { out.is_null = true; return true; }
                out.sval = to_upper(cv_as_string(a));
                return true;
            }
            if ((fn == "TRIM" || fn == "BTRIM" || fn == "LTRIM" || fn == "RTRIM") &&
                (e->args.size() == 1 || e->args.size() == 2)) {
                ConstVal a;
                if (!eval_const_expr(e->args[0], params, a)) return false;
                ConstVal ch;
                bool has_ch = (e->args.size() == 2);
                if (has_ch && !eval_const_expr(e->args[1], params, ch)) return false;
                out = ConstVal{};
                out.dtype = WarpType::GERMAN_STRING;
                if (a.is_null || (has_ch && ch.is_null)) { out.is_null = true; return true; }
                bool do_l = (fn != "RTRIM");
                bool do_r = (fn != "LTRIM");
                std::string cs = has_ch ? cv_as_string(ch) : std::string();
                out.sval = trim_str_impl(cv_as_string(a), has_ch ? &cs : nullptr, do_l, do_r);
                return true;
            }
            if (fn == "ABS" && e->args.size() == 1) {
                ConstVal a;
                if (!eval_const_expr(e->args[0], params, a)) return false;
                out = a;
                if (a.is_null) return true;
                if (is_float(a.dtype)) out.dval = std::abs(a.dval);
                else if (a.dtype == WarpType::DECIMAL128) out.i128val = a.i128val < 0 ? -a.i128val : a.i128val;
                else out.ival = std::abs(a.ival);
                return true;
            }
            return false;
        }
        default:
            return false;
    }
}

ResultColumn const_val_to_column(const std::string& name, const ConstVal& cv) {
    ResultColumn rc;
    rc.name = name;
    rc.dtype = cv.dtype;
    rc.decimal_precision = cv.dec_prec;
    rc.decimal_scale = cv.dec_scale;
    rc.nullable = cv.is_null;
    if (rc.nullable) rc.valid.push_back(0);
    switch (cv.dtype) {
        case WarpType::INT32:
        case WarpType::DATE32: {
            int32_t v = static_cast<int32_t>(cv.ival);
            rc.data.assign(reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 4);
            break;
        }
        case WarpType::INT64:
        case WarpType::TIMESTAMP:
        case WarpType::TIMESTAMPTZ:
        case WarpType::TIME:
        case WarpType::DECIMAL64: {
            int64_t v = cv.ival;
            rc.data.assign(reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 8);
            break;
        }
        case WarpType::DECIMAL128: {
            __int128 v = cv.i128val;
            rc.data.assign(reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 16);
            break;
        }
        case WarpType::FLOAT32: {
            float v = static_cast<float>(cv.dval);
            rc.data.assign(reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 4);
            break;
        }
        case WarpType::FLOAT64: {
            double v = cv.dval;
            rc.data.assign(reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 8);
            break;
        }
        case WarpType::BOOL: {
            rc.data.push_back(cv.bval ? 1 : 0);
            break;
        }
        case WarpType::DICT_STRING:
        case WarpType::GERMAN_STRING: {
            rc.dtype = WarpType::GERMAN_STRING;
            GermanString gs = cv.is_null ? GermanString{} : gs_encode(cv.sval, rc.blob);
            rc.data.assign(reinterpret_cast<const uint8_t*>(&gs), reinterpret_cast<const uint8_t*>(&gs) + sizeof(GermanString));
            break;
        }
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP:
            break;
    }
    return rc;
}

bool pread_exact(int fd, void* dst, size_t nbytes, off_t off) {
    uint8_t* p = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < nbytes) {
        ssize_t got = ::pread(fd, p + done, nbytes - done, off + static_cast<off_t>(done));
        if (got <= 0) return false;
        done += static_cast<size_t>(got);
    }
    return true;
}

bool slice_disk_column(
    const TableMeta& tm,
    const ColumnMeta& cm,
    int64_t start_row,
    int64_t count,
    const std::string& out_name,
    ResultColumn& rc) {
    if (is_nested(cm.dtype)) return false;
    rc = ResultColumn{};
    rc.name = out_name;
    rc.dtype = cm.dtype;
    rc.decimal_precision = cm.decimal_precision;
    rc.decimal_scale = cm.decimal_scale;
    rc.nullable = cm.has_nulls;
    rc.dict_values = cm.dict_values;

    if (count <= 0) return true;

    if (cm.has_nulls && !cm.valid_file.empty()) {
        int vfd = ::open((tm.path + "/" + cm.valid_file).c_str(), O_RDONLY);
        if (vfd < 0) return false;
        rc.valid.resize(static_cast<size_t>(count));
        bool ok = pread_exact(vfd, rc.valid.data(), static_cast<size_t>(count), static_cast<off_t>(start_row));
        ::close(vfd);
        if (!ok) return false;
    }

    size_t item_sz = warp_type_itemsize(cm.dtype);

    if (cm.phys_encoding == PhysEncoding::CONSTANT) {
        rc.data.resize(static_cast<size_t>(count) * item_sz);
        for (int64_t i = 0; i < count; ++i) {
            uint8_t* dst = rc.data.data() + static_cast<size_t>(i) * item_sz;
            if (cm.dtype == WarpType::INT32 || cm.dtype == WarpType::DATE32 || cm.dtype == WarpType::DICT_STRING) {
                int32_t v = static_cast<int32_t>(cm.phys_base);
                std::memcpy(dst, &v, 4);
            } else if (cm.dtype == WarpType::INT64 || cm.dtype == WarpType::TIMESTAMP ||
                       cm.dtype == WarpType::TIMESTAMPTZ || cm.dtype == WarpType::TIME ||
                       cm.dtype == WarpType::DECIMAL64) {
                int64_t v = cm.phys_base;
                std::memcpy(dst, &v, 8);
            } else if (cm.dtype == WarpType::FLOAT32) {
                float v = static_cast<float>(cm.phys_base_d);
                std::memcpy(dst, &v, 4);
            } else if (cm.dtype == WarpType::FLOAT64) {
                double v = cm.phys_base_d;
                std::memcpy(dst, &v, 8);
            } else if (cm.dtype == WarpType::BOOL) {
                dst[0] = cm.phys_base ? 1 : 0;
            } else {
                return false;
            }
        }
        return true;
    }

    std::string dpath = tm.path + "/" + cm.data_file;
    int dfd = ::open(dpath.c_str(), O_RDONLY);
    if (dfd < 0) return false;

    if (cm.phys_encoding == PhysEncoding::RAW) {
        if (cm.dtype == WarpType::GERMAN_STRING) {
            std::vector<GermanString> raw_gs(static_cast<size_t>(count));
            bool ok = pread_exact(dfd, raw_gs.data(), static_cast<size_t>(count) * sizeof(GermanString),
                                  static_cast<off_t>(start_row * static_cast<int64_t>(sizeof(GermanString))));
            ::close(dfd);
            if (!ok) return false;
            int bfd = -1;
            if (!cm.blob_file.empty()) {
                bfd = ::open((tm.path + "/" + cm.blob_file).c_str(), O_RDONLY);
            }
            rc.data.reserve(static_cast<size_t>(count) * sizeof(GermanString));
            std::string tmp;
            for (int64_t i = 0; i < count; ++i) {
                if (rc.nullable && i < static_cast<int64_t>(rc.valid.size()) && rc.valid[static_cast<size_t>(i)] == 0) {
                    GermanString z{};
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&z), reinterpret_cast<const uint8_t*>(&z) + sizeof(GermanString));
                    continue;
                }
                const auto& g = raw_gs[static_cast<size_t>(i)];
                if (g.len <= 12) {
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&g), reinterpret_cast<const uint8_t*>(&g) + sizeof(GermanString));
                } else {
                    if (bfd < 0) return false;
                    tmp.resize(g.len);
                    if (!pread_exact(bfd, tmp.data(), g.len, static_cast<off_t>(g.offset))) {
                        ::close(bfd);
                        return false;
                    }
                    GermanString ng = gs_encode(tmp, rc.blob);
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&ng), reinterpret_cast<const uint8_t*>(&ng) + sizeof(GermanString));
                }
            }
            if (bfd >= 0) ::close(bfd);
            return true;
        }
        rc.data.resize(static_cast<size_t>(count) * item_sz);
        bool ok = pread_exact(dfd, rc.data.data(), rc.data.size(), static_cast<off_t>(start_row * static_cast<int64_t>(item_sz)));
        ::close(dfd);
        return ok;
    }

    if (cm.phys_encoding == PhysEncoding::DICT_U8 || cm.phys_encoding == PhysEncoding::DICT_U16) {
        size_t w = (cm.phys_encoding == PhysEncoding::DICT_U8) ? 1 : 2;
        std::vector<uint8_t> raw(static_cast<size_t>(count) * w);
        bool ok = pread_exact(dfd, raw.data(), raw.size(), static_cast<off_t>(start_row * static_cast<int64_t>(w)));
        ::close(dfd);
        if (!ok) return false;
        rc.data.resize(static_cast<size_t>(count) * 4);
        auto* out32 = reinterpret_cast<int32_t*>(rc.data.data());
        for (int64_t i = 0; i < count; ++i) {
            if (w == 1) out32[i] = static_cast<int32_t>(raw[static_cast<size_t>(i)]);
            else {
                uint16_t u = 0;
                std::memcpy(&u, raw.data() + static_cast<size_t>(i) * 2, 2);
                out32[i] = static_cast<int32_t>(u);
            }
        }
        return true;
    }

    if (cm.phys_encoding == PhysEncoding::FOR_U8 || cm.phys_encoding == PhysEncoding::FOR_U16 || cm.phys_encoding == PhysEncoding::FOR_U32) {
        size_t w = (cm.phys_encoding == PhysEncoding::FOR_U8) ? 1 : (cm.phys_encoding == PhysEncoding::FOR_U16 ? 2 : 4);
        std::vector<uint8_t> raw(static_cast<size_t>(count) * w);
        bool ok = pread_exact(dfd, raw.data(), raw.size(), static_cast<off_t>(start_row * static_cast<int64_t>(w)));
        ::close(dfd);
        if (!ok) return false;
        rc.data.resize(static_cast<size_t>(count) * item_sz);
        for (int64_t i = 0; i < count; ++i) {
            uint64_t delta = 0;
            if (w == 1) delta = raw[static_cast<size_t>(i)];
            else if (w == 2) { uint16_t u = 0; std::memcpy(&u, raw.data() + static_cast<size_t>(i) * 2, 2); delta = u; }
            else { uint32_t u = 0; std::memcpy(&u, raw.data() + static_cast<size_t>(i) * 4, 4); delta = u; }
            int64_t val = cm.phys_base + static_cast<int64_t>(delta);
            uint8_t* dst = rc.data.data() + static_cast<size_t>(i) * item_sz;
            if (item_sz == 4) { int32_t v32 = static_cast<int32_t>(val); std::memcpy(dst, &v32, 4); }
            else { std::memcpy(dst, &val, 8); }
        }
        return true;
    }

    if (cm.phys_encoding == PhysEncoding::SCALED_U8 || cm.phys_encoding == PhysEncoding::SCALED_I16 || cm.phys_encoding == PhysEncoding::SCALED_I32) {
        size_t w = (cm.phys_encoding == PhysEncoding::SCALED_U8) ? 1 : (cm.phys_encoding == PhysEncoding::SCALED_I16 ? 2 : 4);
        std::vector<uint8_t> raw(static_cast<size_t>(count) * w);
        bool ok = pread_exact(dfd, raw.data(), raw.size(), static_cast<off_t>(start_row * static_cast<int64_t>(w)));
        ::close(dfd);
        if (!ok) return false;
        static constexpr double kPow10[5] = {1.0, 10.0, 100.0, 1000.0, 10000.0};
        double denom = kPow10[std::clamp(cm.phys_scale, 0, 4)];
        rc.data.resize(static_cast<size_t>(count) * 8);
        auto* out_d = reinterpret_cast<double*>(rc.data.data());
        for (int64_t i = 0; i < count; ++i) {
            int64_t sv = 0;
            if (w == 1) sv = raw[static_cast<size_t>(i)];
            else if (w == 2) { int16_t v = 0; std::memcpy(&v, raw.data() + static_cast<size_t>(i) * 2, 2); sv = v; }
            else { int32_t v = 0; std::memcpy(&v, raw.data() + static_cast<size_t>(i) * 4, 4); sv = v; }
            out_d[i] = static_cast<double>(sv) / denom;
        }
        return true;
    }

    if (cm.phys_encoding == PhysEncoding::STR_LZ4) {
        uint64_t n_rg = 0;
        if (!pread_exact(dfd, &n_rg, 8, 0)) { ::close(dfd); return false; }
        int64_t rg_sz = tm.row_group_size > 0 ? tm.row_group_size : kDefaultRowGroupSize;
        int64_t g_first = start_row / rg_sz;
        int64_t g_last = (start_row + count - 1) / rg_sz;
        if (g_last >= static_cast<int64_t>(n_rg)) { ::close(dfd); return false; }

        size_t rg_span = static_cast<size_t>(g_last - g_first + 2);
        std::vector<uint64_t> rg_offs(rg_span);
        if (!pread_exact(dfd, rg_offs.data(), rg_span * 8, static_cast<off_t>(8 + g_first * 8))) {
            ::close(dfd);
            return false;
        }

        rc.data.reserve(static_cast<size_t>(count) * sizeof(GermanString));
        std::vector<uint8_t> comp_buf;
        std::vector<uint8_t> raw_buf;

        for (int64_t g = g_first; g <= g_last; ++g) {
            int64_t rg_lo = g * rg_sz;
            int64_t rg_hi = std::min(tm.num_rows, rg_lo + rg_sz);
            size_t rcnt = static_cast<size_t>(rg_hi - rg_lo);

            uint64_t bo = rg_offs[static_cast<size_t>(g - g_first)];
            uint64_t be = rg_offs[static_cast<size_t>(g - g_first + 1)];
            if (be < bo + 8) { ::close(dfd); return false; }
            size_t bsz = static_cast<size_t>(be - bo);
            comp_buf.resize(bsz);
            if (!pread_exact(dfd, comp_buf.data(), bsz, static_cast<off_t>(bo))) { ::close(dfd); return false; }

            uint32_t raw_hdr = 0, comp_bytes = 0;
            std::memcpy(&raw_hdr, comp_buf.data(), 4);
            std::memcpy(&comp_bytes, comp_buf.data() + 4, 4);
            bool is_u8 = (raw_hdr & 0x80000000U) != 0U;
            uint32_t raw_bytes = raw_hdr & 0x7FFFFFFFU;
            size_t k_lo = static_cast<size_t>(std::max<int64_t>(start_row, rg_lo) - rg_lo);
            size_t k_hi = static_cast<size_t>(std::min<int64_t>(start_row + count, rg_hi) - rg_lo);

            const uint8_t* payload = nullptr;
            if (comp_bytes == 0) {
                payload = comp_buf.data() + 8;
            } else if (is_u8) {
                size_t stop_bytes = std::min<size_t>(raw_bytes, rcnt + k_hi * 255ULL);
                raw_buf.resize(stop_bytes);
                if (!lz4_decompress_prefix(comp_buf.data() + 8, comp_bytes, raw_buf.data(), stop_bytes, stop_bytes)) {
                    ::close(dfd);
                    return false;
                }
                payload = raw_buf.data();
            } else {
                raw_buf.resize(raw_bytes);
                if (!lz4_decompress_block(comp_buf.data() + 8, comp_bytes, raw_buf.data(), raw_bytes)) {
                    ::close(dfd);
                    return false;
                }
                payload = raw_buf.data();
            }

            if (is_u8) {
                const uint8_t* rlens = payload;
                const char* rchars = reinterpret_cast<const char*>(payload + rcnt);
                size_t cur_ch = 0;
                for (size_t k = 0; k < k_lo; ++k) cur_ch += rlens[k];
                for (size_t k = k_lo; k < k_hi; ++k) {
                    size_t sl = rlens[k];
                    int64_t out_i = (rg_lo + static_cast<int64_t>(k)) - start_row;
                    if (rc.nullable && static_cast<size_t>(out_i) < rc.valid.size() && rc.valid[static_cast<size_t>(out_i)] == 0) {
                        GermanString z{};
                        rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&z), reinterpret_cast<const uint8_t*>(&z) + sizeof(GermanString));
                    } else {
                        GermanString ng = gs_encode(std::string_view(rchars + cur_ch, sl), rc.blob);
                        rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&ng), reinterpret_cast<const uint8_t*>(&ng) + sizeof(GermanString));
                    }
                    cur_ch += sl;
                }
            } else {
                const auto* roffs = reinterpret_cast<const uint32_t*>(payload);
                const char* rchars = reinterpret_cast<const char*>(payload + (rcnt + 1) * sizeof(uint32_t));
                for (size_t k = k_lo; k < k_hi; ++k) {
                    int64_t out_i = (rg_lo + static_cast<int64_t>(k)) - start_row;
                    if (rc.nullable && static_cast<size_t>(out_i) < rc.valid.size() && rc.valid[static_cast<size_t>(out_i)] == 0) {
                        GermanString z{};
                        rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&z), reinterpret_cast<const uint8_t*>(&z) + sizeof(GermanString));
                    } else {
                        size_t o0 = roffs[k], o1 = roffs[k + 1];
                        GermanString ng = gs_encode(std::string_view(rchars + o0, o1 - o0), rc.blob);
                        rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&ng), reinterpret_cast<const uint8_t*>(&ng) + sizeof(GermanString));
                    }
                }
            }
        }
        ::close(dfd);
        return true;
    }

    ::close(dfd);
    return false;
}

bool slice_shm_column(
    const uint8_t* shm_base,
    size_t shm_len,
    const ColumnMeta& cm,
    int64_t start_row,
    int64_t count,
    const std::string& out_name,
    ResultColumn& rc) {
    if (is_nested(cm.dtype)) return false;
    if (shm_len < 16) return false;
    const auto* hdr = reinterpret_cast<const uint64_t*>(shm_base);
    if (hdr[0] != kWarpShmMagicFast) return false;
    uint64_t ncols = hdr[1];
    if (cm.index < 0 || static_cast<uint64_t>(cm.index) >= ncols) return false;

    size_t ci = static_cast<size_t>(cm.index);
    uint64_t d_off = hdr[2 + ci * 6 + 0];
    uint64_t d_len = hdr[2 + ci * 6 + 1];
    uint64_t v_off = hdr[2 + ci * 6 + 2];
    uint64_t v_len = hdr[2 + ci * 6 + 3];
    uint64_t b_off = hdr[2 + ci * 6 + 4];

    rc = ResultColumn{};
    rc.name = out_name;
    rc.dtype = cm.dtype;
    rc.decimal_precision = cm.decimal_precision;
    rc.decimal_scale = cm.decimal_scale;
    rc.nullable = cm.has_nulls;
    rc.dict_values = cm.dict_values;

    if (count <= 0) return true;

    if (cm.has_nulls && v_len > 0) {
        if (v_off + static_cast<uint64_t>(start_row + count) > shm_len) return false;
        const uint8_t* vp = shm_base + v_off + start_row;
        rc.valid.assign(vp, vp + count);
    }

    size_t item_sz = warp_type_itemsize(cm.dtype);
    uint64_t need_end = static_cast<uint64_t>(start_row + count) * item_sz;
    if (need_end > d_len || d_off + need_end > shm_len) return false;

    if (cm.dtype == WarpType::GERMAN_STRING) {
        const auto* gs = reinterpret_cast<const GermanString*>(shm_base + d_off);
        const char* blob = reinterpret_cast<const char*>(shm_base + b_off);
        rc.data.reserve(static_cast<size_t>(count) * sizeof(GermanString));
        for (int64_t i = 0; i < count; ++i) {
            if (rc.nullable && static_cast<size_t>(i) < rc.valid.size() && rc.valid[static_cast<size_t>(i)] == 0) {
                GermanString z{};
                rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&z), reinterpret_cast<const uint8_t*>(&z) + sizeof(GermanString));
                continue;
            }
            std::string sv = gs_decode(gs[start_row + i], blob);
            GermanString ng = gs_encode(sv, rc.blob);
            rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&ng), reinterpret_cast<const uint8_t*>(&ng) + sizeof(GermanString));
        }
        return true;
    }

    const uint8_t* dp = shm_base + d_off + static_cast<size_t>(start_row) * item_sz;
    rc.data.assign(dp, dp + static_cast<size_t>(count) * item_sz);
    return true;
}

}  // namespace runtime_detail

std::optional<ExecResult> Session::try_execute_fastpath(
    const SelectStmt& stmt,
    const ExecOptions& opts,
    const std::unordered_map<std::string, std::shared_ptr<TableMeta>>& scope_tables) {
    if (opts.emit_facts) return std::nullopt;
    if (!stmt.joins.empty() || !stmt.group_by.empty() || !stmt.grouping_sets.empty() ||
        stmt.group_by_all || stmt.order_by_all || stmt.having_expr || stmt.qualify_expr ||
        !stmt.order_by.empty() || stmt.distinct || stmt.from.subquery || stmt.from.unnest_expr != nullptr) {
        return std::nullopt;
    }

    auto t0 = std::chrono::steady_clock::now();

    // Case 1: Constant-only SELECT without FROM (e.g., SELECT 1 + 2, NOW(), CURRENT_DATE)
    if (!stmt.has_from) {
        if (stmt.where_expr) return std::nullopt;
        if (stmt.items.empty()) return std::nullopt;
        if (stmt.limit.has_value() && *stmt.limit <= 0) {
            // Let standard planner produce exact empty typed schema
            return std::nullopt;
        }
        if (stmt.offset > 0) return std::nullopt;

        ResultTable rt;
        rt.num_rows = 1;
        rt.columns.reserve(stmt.items.size());
        for (size_t i = 0; i < stmt.items.size(); ++i) {
            runtime_detail::ConstVal cv;
            if (!runtime_detail::eval_const_expr(stmt.items[i].expr, opts.params, cv)) return std::nullopt;
            std::string cname = stmt.items[i].alias.empty() ? infer_default_col_name(stmt.items[i].expr, i) : stmt.items[i].alias;
            rt.columns.push_back(runtime_detail::const_val_to_column(cname, cv));
        }
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ExecResult er;
        er.table = std::move(rt);
        er.stats.backend = "fastpath";
        er.stats.parse_plan_codegen_ms = 0.0;
        er.stats.compile_ms = 0.0;
        er.stats.exec_ms = ms;
        er.stats.wall_exec_ms = ms;
        er.stats.rows_returned = 1;
        er.stats.num_stages = 1;
        er.stats.num_compiles = 0;
        er.stats.cache_hit = true;
        return er;
    }

    // Case 1b: Parquet footer-only COUNT(*) (unfiltered or Hive-partition-only filtered)
    if (stmt.has_from && !stmt.from.file_path.empty() && stmt.from.file_format == "parquet" &&
        stmt.joins.empty() && stmt.group_by.empty() && !stmt.having_expr && stmt.order_by.empty() &&
        !stmt.distinct && !stmt.from.subquery && stmt.offset == 0 && (!stmt.limit.has_value() || *stmt.limit >= 1) &&
        stmt.items.size() == 1 && stmt.items[0].expr &&
        stmt.items[0].expr->kind == ExprAst::Kind::FuncCall &&
        !stmt.items[0].expr->window.has_value() &&
        stmt.items[0].expr->sval == "COUNT" && !stmt.items[0].expr->distinct && !stmt.items[0].expr->filter_expr) {
        const auto& fc = *stmt.items[0].expr;
        bool is_count_star = fc.args.empty() ||
                             (fc.args.size() == 1 && fc.args[0] &&
                              (fc.args[0]->kind == ExprAst::Kind::Star || fc.args[0]->kind == ExprAst::Kind::LitInt));
        if (is_count_star) {
            std::vector<PqFilterPred> preds;
            bool all_exact = true;
            if (stmt.where_expr) {
                runtime_detail::extract_pq_filter_preds(stmt.where_expr, &opts.params, preds, all_exact);
            }
            if (all_exact) {
                HttpStats hst{};
                HttpSessionContext hctx = make_http_ctx(&hst);
                int64_t cnt = parquet_count_rows_fast(stmt.from.file_path, preds, &hctx);
                if (cnt >= 0) {
                    ResultTable rt;
                    rt.num_rows = 1;
                    ResultColumn rc;
                    rc.name = stmt.items[0].alias.empty() ? infer_default_col_name(stmt.items[0].expr, 0) : stmt.items[0].alias;
                    rc.dtype = WarpType::INT64;
                    rc.data.assign(reinterpret_cast<const uint8_t*>(&cnt), reinterpret_cast<const uint8_t*>(&cnt) + 8);
                    rt.columns.push_back(std::move(rc));

                    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                    ExecResult er;
                    er.table = std::move(rt);
                    er.stats.backend = "fastpath";
                    er.stats.compile_ms = 0.0;
                    er.stats.exec_ms = ms;
                    er.stats.wall_exec_ms = ms;
                    er.stats.rows_returned = 1;
                    er.stats.num_stages = 1;
                    er.stats.num_compiles = 0;
                    er.stats.http_requests = hst.requests;
                    er.stats.http_bytes_read = hst.bytes_read;
                    er.stats.cache_hit = true;
                    return er;
                }
            }
        }
    }

    if (stmt.where_expr) return std::nullopt;

    // Must reference a registered concrete table (not a view or unmaterialized file)
    if (!stmt.from.file_path.empty() || stmt.from.table_name.empty()) return std::nullopt;
    std::string tname_l = to_lower(stmt.from.table_name);
    auto tit = scope_tables.find(tname_l);
    if (tit == scope_tables.end() || !tit->second || tit->second->is_virtual) return std::nullopt;
    const TableMeta& tm = *tit->second;

    // Case 2: Unfiltered SELECT COUNT(*) [AS alias] FROM t
    if (stmt.items.size() == 1 && stmt.items[0].expr &&
        stmt.items[0].expr->kind == ExprAst::Kind::FuncCall &&
        !stmt.items[0].expr->window.has_value() &&
        stmt.items[0].expr->sval == "COUNT" &&
        !stmt.items[0].expr->distinct &&
        !stmt.items[0].expr->filter_expr) {
        const auto& fc = *stmt.items[0].expr;
        bool is_count_star = fc.args.empty() ||
                             (fc.args.size() == 1 && fc.args[0] &&
                              (fc.args[0]->kind == ExprAst::Kind::Star || fc.args[0]->kind == ExprAst::Kind::LitInt));
        if (is_count_star && stmt.offset == 0 && (!stmt.limit.has_value() || *stmt.limit >= 1)) {
            ResultTable rt;
            rt.num_rows = 1;
            ResultColumn rc;
            rc.name = stmt.items[0].alias.empty() ? infer_default_col_name(stmt.items[0].expr, 0) : stmt.items[0].alias;
            rc.dtype = WarpType::INT64;
            int64_t cnt = tm.live_rows();
            rc.data.assign(reinterpret_cast<const uint8_t*>(&cnt), reinterpret_cast<const uint8_t*>(&cnt) + 8);
            rt.columns.push_back(std::move(rc));

            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            ExecResult er;
            er.table = std::move(rt);
            er.stats.backend = "fastpath";
            er.stats.compile_ms = 0.0;
            er.stats.exec_ms = ms;
            er.stats.wall_exec_ms = ms;
            er.stats.rows_returned = 1;
            er.stats.num_stages = 1;
            er.stats.num_compiles = 0;
            er.stats.row_groups_total = tm.num_row_groups();
            er.stats.row_groups_scanned = 0;
            er.stats.row_groups_pruned = tm.num_row_groups();
            er.stats.cache_hit = true;
            return er;
        }
    }

    // Case 3: Unfiltered SELECT [cols | *] FROM t LIMIT k [OFFSET o] (k <= 1024)
    if (!stmt.limit.has_value() || *stmt.limit > 1024 || *stmt.limit < 0 || stmt.offset < 0 ||
        tm.deleted_count > 0 || tm.needs_v4_materialize()) {
        return std::nullopt;
    }

    std::string alias_l = to_lower(stmt.from.alias.empty() ? stmt.from.table_name : stmt.from.alias);
    std::vector<std::pair<int32_t, std::string>> proj; // (col_idx, output_name)
    for (const auto& it : stmt.items) {
        if (!it.expr) return std::nullopt;
        if (it.expr->kind == ExprAst::Kind::Star) {
            if (!it.expr->star_exclude.empty() || !it.expr->star_replace.empty()) return std::nullopt;
            if (!it.expr->table_name.empty()) {
                std::string tn = to_lower(it.expr->table_name);
                if (tn != alias_l && tn != tname_l) return std::nullopt;
            }
            for (const auto& cm : tm.columns) proj.emplace_back(cm.index, cm.name);
        } else if (it.expr->kind == ExprAst::Kind::Column) {
            if (!it.expr->table_name.empty()) {
                std::string tn = to_lower(it.expr->table_name);
                if (tn != alias_l && tn != tname_l) return std::nullopt;
            }
            int32_t ci = tm.find_col(it.expr->sval);
            if (ci < 0) return std::nullopt;
            std::string out_nm = it.alias.empty() ? tm.columns[static_cast<size_t>(ci)].name : it.alias;
            proj.emplace_back(ci, out_nm);
        } else {
            return std::nullopt;
        }
    }
    if (proj.empty()) return std::nullopt;

    int64_t start_row = std::min(stmt.offset, tm.num_rows);
    int64_t count = std::min(*stmt.limit, tm.num_rows - start_row);

    ResultTable rt;
    rt.num_rows = count;
    rt.columns.resize(proj.size());

    if (tm.is_inmem_shm) {
        if (tm.shm_fd < 0) return std::nullopt;
        struct stat st{};
        if (::fstat(tm.shm_fd, &st) != 0 || st.st_size <= 0) return std::nullopt;
        size_t sz = static_cast<size_t>(st.st_size);
        void* ptr = ::mmap(nullptr, sz, PROT_READ, MAP_SHARED, tm.shm_fd, 0);
        if (ptr == MAP_FAILED) return std::nullopt;
        bool ok = true;
        const auto* base = static_cast<const uint8_t*>(ptr);
        for (size_t i = 0; i < proj.size(); ++i) {
            if (!runtime_detail::slice_shm_column(base, sz, tm.columns[static_cast<size_t>(proj[i].first)], start_row, count, proj[i].second, rt.columns[i])) {
                ok = false;
                break;
            }
        }
        ::munmap(ptr, sz);
        if (!ok) return std::nullopt;
    } else {
        for (size_t i = 0; i < proj.size(); ++i) {
            if (!runtime_detail::slice_disk_column(tm, tm.columns[static_cast<size_t>(proj[i].first)], start_row, count, proj[i].second, rt.columns[i])) {
                return std::nullopt;
            }
        }
    }

    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    ExecResult er;
    er.table = std::move(rt);
    er.stats.backend = "fastpath";
    er.stats.compile_ms = 0.0;
    er.stats.exec_ms = ms;
    er.stats.wall_exec_ms = ms;
    er.stats.rows_returned = count;
    er.stats.num_stages = 1;
    er.stats.num_compiles = 0;
    er.stats.row_groups_total = tm.num_row_groups();
    er.stats.row_groups_scanned = (count > 0) ? 1 : 0;
    er.stats.row_groups_pruned = std::max<int32_t>(0, tm.num_row_groups() - er.stats.row_groups_scanned);
    er.stats.cache_hit = true;
    return er;
}

}  // namespace warpdb
