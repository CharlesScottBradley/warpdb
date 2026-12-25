#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>

namespace warpdb {

enum class WarpType : int32_t {
    INT32 = 0,
    INT64 = 1,
    FLOAT32 = 2,
    FLOAT64 = 3,
    BOOL = 4,
    DATE32 = 5,
    DICT_STRING = 6,
    GERMAN_STRING = 7,
};

inline std::string to_lower(std::string_view s) {
    std::string out(s.size(), '\0');
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

inline std::string to_upper(std::string_view s) {
    std::string out(s.size(), '\0');
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[i])));
    }
    return out;
}

inline const char* warp_type_name(WarpType t) {
    switch (t) {
        case WarpType::INT32: return "int32";
        case WarpType::INT64: return "int64";
        case WarpType::FLOAT32: return "float32";
        case WarpType::FLOAT64: return "float64";
        case WarpType::BOOL: return "bool";
        case WarpType::DATE32: return "date32";
        case WarpType::DICT_STRING: return "dict_string";
        case WarpType::GERMAN_STRING: return "string";
    }
    return "int64";
}

inline WarpType parse_warp_type(std::string_view name) {
    std::string lo = to_lower(name);
    if (lo == "int32") return WarpType::INT32;
    if (lo == "int64") return WarpType::INT64;
    if (lo == "float32") return WarpType::FLOAT32;
    if (lo == "float64") return WarpType::FLOAT64;
    if (lo == "bool") return WarpType::BOOL;
    if (lo == "date32") return WarpType::DATE32;
    if (lo == "dict_string") return WarpType::DICT_STRING;
    if (lo == "string" || lo == "german_string" || lo == "varchar" || lo == "text") return WarpType::GERMAN_STRING;
    throw std::runtime_error("Unsupported WarpType: " + std::string(name));
}

inline WarpType sql_type_to_warp(std::string_view name) {
    std::string u = to_upper(name);
    if (u == "INT" || u == "INTEGER" || u == "INT4" || u == "INT32" || u == "SMALLINT" || u == "TINYINT") return WarpType::INT32;
    if (u == "BIGINT" || u == "INT8" || u == "INT64" || u == "LONG") return WarpType::INT64;
    if (u == "FLOAT" || u == "REAL" || u == "FLOAT4" || u == "FLOAT32") return WarpType::FLOAT32;
    if (u == "DOUBLE" || u == "DOUBLE PRECISION" || u == "FLOAT8" || u == "FLOAT64" || u == "DECIMAL" || u == "NUMERIC") return WarpType::FLOAT64;
    if (u == "BOOL" || u == "BOOLEAN") return WarpType::BOOL;
    if (u == "DATE" || u == "DATE32") return WarpType::DATE32;
    if (u == "VARCHAR" || u == "TEXT" || u == "STRING" || u == "CHAR") return WarpType::GERMAN_STRING;
    throw std::runtime_error("Unsupported SQL type: " + std::string(name));
}

inline const char* cpp_type_name(WarpType t) {
    switch (t) {
        case WarpType::INT32: return "int32_t";
        case WarpType::INT64: return "int64_t";
        case WarpType::FLOAT32: return "float";
        case WarpType::FLOAT64: return "double";
        case WarpType::BOOL: return "uint8_t";
        case WarpType::DATE32: return "int32_t";
        case WarpType::DICT_STRING: return "int32_t";
        case WarpType::GERMAN_STRING: return "GSView";
    }
    return "int64_t";
}

inline size_t warp_type_itemsize(WarpType t) {
    switch (t) {
        case WarpType::INT32: return 4;
        case WarpType::INT64: return 8;
        case WarpType::FLOAT32: return 4;
        case WarpType::FLOAT64: return 8;
        case WarpType::BOOL: return 1;
        case WarpType::DATE32: return 4;
        case WarpType::DICT_STRING: return 4;
        case WarpType::GERMAN_STRING: return 16;
    }
    return 8;
}

inline bool is_integer(WarpType t) {
    return t == WarpType::INT32 || t == WarpType::INT64 || t == WarpType::DATE32;
}

inline bool is_float(WarpType t) {
    return t == WarpType::FLOAT32 || t == WarpType::FLOAT64;
}

inline bool is_numeric(WarpType t) {
    return t == WarpType::INT32 || t == WarpType::INT64 || t == WarpType::FLOAT32 || t == WarpType::FLOAT64 || t == WarpType::BOOL;
}

inline bool is_string(WarpType t) {
    return t == WarpType::DICT_STRING || t == WarpType::GERMAN_STRING;
}

inline WarpType promote_numeric(WarpType a, WarpType b) {
    if (a == b) return a;
    if (a == WarpType::GERMAN_STRING || b == WarpType::GERMAN_STRING) return WarpType::GERMAN_STRING;
    if (a == WarpType::DICT_STRING || b == WarpType::DICT_STRING) return WarpType::GERMAN_STRING;
    if (a == WarpType::FLOAT64 || b == WarpType::FLOAT64) return WarpType::FLOAT64;
    if (a == WarpType::FLOAT32 || b == WarpType::FLOAT32) {
        if (a == WarpType::INT64 || b == WarpType::INT64) return WarpType::FLOAT64;
        return WarpType::FLOAT32;
    }
    if (a == WarpType::INT64 || b == WarpType::INT64) return WarpType::INT64;
    if (a == WarpType::INT32 || b == WarpType::INT32) return WarpType::INT32;
    if (a == WarpType::DATE32 && b == WarpType::DATE32) return WarpType::DATE32;
    return WarpType::FLOAT64;
}

// Civil calendar conversions (Howard Hinnant algorithm, exact days since 1970-01-01)
inline int32_t days_from_civil(int32_t y, uint32_t m, uint32_t d) {
    y -= (m <= 2) ? 1 : 0;
    const int32_t era = (y >= 0 ? y : y - 399) / 400;
    const uint32_t yoe = static_cast<uint32_t>(y - era * 400);
    const uint32_t doy = (153 * (m + (m > 2 ? static_cast<uint32_t>(-3) : 9)) + 2) / 5 + d - 1;
    const uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int32_t>(doe) - 719468;
}

inline void civil_from_days(int32_t z, int32_t& y, uint32_t& m, uint32_t& d) {
    z += 719468;
    const int32_t era = (z >= 0 ? z : z - 146096) / 146097;
    const uint32_t doe = static_cast<uint32_t>(z - era * 146097);
    const uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<int32_t>(yoe) + era * 400;
    const uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const uint32_t mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : static_cast<uint32_t>(-9));
    y += (m <= 2) ? 1 : 0;
}

inline int32_t parse_date_literal(std::string_view s) {
    int y = 0, m = 0, d = 0;
    std::string tmp(s);
    if (std::sscanf(tmp.c_str(), "%d-%d-%d", &y, &m, &d) != 3) {
        throw std::runtime_error("Invalid DATE literal: " + tmp);
    }
    return days_from_civil(y, static_cast<uint32_t>(m), static_cast<uint32_t>(d));
}

inline std::string format_date_literal(int32_t days) {
    int32_t y = 0;
    uint32_t m = 0, d = 0;
    civil_from_days(days, y, m, d);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02u-%02u", y, m, d);
    return std::string(buf);
}

inline int32_t add_months_date(int32_t days, int32_t delta_months) {
    int32_t y = 0;
    uint32_t m = 0, d = 0;
    civil_from_days(days, y, m, d);
    int32_t total_m = (y * 12) + static_cast<int32_t>(m - 1) + delta_months;
    int32_t ny = total_m / 12;
    int32_t nm0 = total_m % 12;
    if (nm0 < 0) { nm0 += 12; ny -= 1; }
    uint32_t nm = static_cast<uint32_t>(nm0 + 1);
    static const uint32_t mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (ny % 4 == 0 && (ny % 100 != 0 || ny % 400 == 0));
    uint32_t max_d = mdays[nm - 1] + ((nm == 2 && leap) ? 1U : 0U);
    if (d > max_d) d = max_d;
    return days_from_civil(ny, nm, d);
}

}  // namespace warpdb
