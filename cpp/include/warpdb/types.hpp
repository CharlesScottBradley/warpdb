#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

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
    TIMESTAMP = 8,
    TIMESTAMPTZ = 9,
    TIME = 10,
    DECIMAL64 = 11,
    DECIMAL128 = 12,
    LIST = 13,
    STRUCT = 14,
    MAP = 15,
    UUID = 16,
};

struct WarpUuid {
    uint8_t b[16]{};
};
static_assert(sizeof(WarpUuid) == 16, "WarpUuid must be 16 bytes");

inline uint64_t uuid_hi_be(const WarpUuid& u) {
    uint64_t hi = 0;
    for (int i = 0; i < 8; ++i) hi = (hi << 8) | static_cast<uint64_t>(u.b[i]);
    return hi;
}

inline uint64_t uuid_lo_be(const WarpUuid& u) {
    uint64_t lo = 0;
    for (int i = 0; i < 8; ++i) lo = (lo << 8) | static_cast<uint64_t>(u.b[8 + i]);
    return lo;
}

inline int64_t uuid_zone_key(const WarpUuid& u) {
    return static_cast<int64_t>(uuid_hi_be(u) ^ (1ULL << 63));
}

inline bool uuid_eq(const WarpUuid& a, const WarpUuid& b) {
    for (int i = 0; i < 16; ++i) if (a.b[i] != b.b[i]) return false;
    return true;
}

inline int uuid_cmp(const WarpUuid& a, const WarpUuid& b) {
    uint64_t ah = uuid_hi_be(a), bh = uuid_hi_be(b);
    if (ah != bh) return ah < bh ? -1 : 1;
    uint64_t al = uuid_lo_be(a), bl = uuid_lo_be(b);
    if (al != bl) return al < bl ? -1 : 1;
    return 0;
}

inline uint64_t uuid_hash(const WarpUuid& u) {
    uint64_t a = uuid_hi_be(u);
    uint64_t b = uuid_lo_be(u);
    uint64_t h = a ^ (b * 0x9e3779b97f4a7c15ULL);
    h ^= h >> 33; h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL;
    return h ^ (h >> 33);
}

inline __int128 uuid_to_raw128(const WarpUuid& u) {
    __int128 v = 0;
    __builtin_memcpy(&v, u.b, 16);
    return v;
}

inline WarpUuid uuid_from_raw128(__int128 v) {
    WarpUuid u{};
    __builtin_memcpy(u.b, &v, 16);
    return u;
}

inline bool try_parse_uuid_literal(std::string_view s, WarpUuid& out) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    if (s.size() >= 2 && s.front() == '{' && s.back() == '}') {
        s.remove_prefix(1);
        s.remove_suffix(1);
    }
    auto hex_nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    size_t bi = 0;
    if (s.size() == 36) {
        if (s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') return false;
        for (size_t i = 0; i < 36; ) {
            if (i == 8 || i == 13 || i == 18 || i == 23) { ++i; continue; }
            int hi = hex_nib(s[i]);
            int lo = hex_nib(s[i + 1]);
            if (hi < 0 || lo < 0) return false;
            out.b[bi++] = static_cast<uint8_t>((hi << 4) | lo);
            i += 2;
        }
        return bi == 16;
    }
    if (s.size() == 32) {
        for (size_t i = 0; i < 32; i += 2) {
            int hi = hex_nib(s[i]);
            int lo = hex_nib(s[i + 1]);
            if (hi < 0 || lo < 0) return false;
            out.b[bi++] = static_cast<uint8_t>((hi << 4) | lo);
        }
        return bi == 16;
    }
    return false;
}

inline WarpUuid parse_uuid_literal(std::string_view s) {
    WarpUuid u{};
    if (!try_parse_uuid_literal(s, u)) {
        throw std::runtime_error("Invalid UUID literal: " + std::string(s));
    }
    return u;
}

inline std::string format_uuid_literal(const WarpUuid& u) {
    static constexpr char kHex[17] = "0123456789abcdef";
    std::string out(36, '-');
    static constexpr size_t kPos[16] = {0, 2, 4, 6, 9, 11, 14, 16, 19, 21, 24, 26, 28, 30, 32, 34};
    for (int i = 0; i < 16; ++i) {
        out[kPos[i]] = kHex[(u.b[i] >> 4) & 0x0FU];
        out[kPos[i] + 1] = kHex[u.b[i] & 0x0FU];
    }
    return out;
}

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
        case WarpType::TIMESTAMP: return "timestamp";
        case WarpType::TIMESTAMPTZ: return "timestamptz";
        case WarpType::TIME: return "time";
        case WarpType::DECIMAL64: return "decimal64";
        case WarpType::DECIMAL128: return "decimal128";
        case WarpType::LIST: return "list";
        case WarpType::STRUCT: return "struct";
        case WarpType::MAP: return "map";
        case WarpType::UUID: return "uuid";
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
    if (lo == "timestamp" || lo == "timestamp_us" || lo == "datetime") return WarpType::TIMESTAMP;
    if (lo == "timestamptz" || lo == "timestamp_tz") return WarpType::TIMESTAMPTZ;
    if (lo == "time" || lo == "time64") return WarpType::TIME;
    if (lo == "decimal64") return WarpType::DECIMAL64;
    if (lo == "decimal128") return WarpType::DECIMAL128;
    if (lo == "list" || lo == "array") return WarpType::LIST;
    if (lo == "struct") return WarpType::STRUCT;
    if (lo == "map") return WarpType::MAP;
    if (lo == "uuid") return WarpType::UUID;
    throw std::runtime_error("Unsupported WarpType: " + std::string(name));
}

inline WarpType sql_type_to_warp(std::string_view name) {
    std::string u = to_upper(name);
    if (u == "INT" || u == "INTEGER" || u == "INT4" || u == "INT32" || u == "SMALLINT" || u == "TINYINT") return WarpType::INT32;
    if (u == "BIGINT" || u == "INT8" || u == "INT64" || u == "LONG") return WarpType::INT64;
    if (u == "FLOAT" || u == "REAL" || u == "FLOAT4" || u == "FLOAT32") return WarpType::FLOAT32;
    if (u == "DOUBLE" || u == "DOUBLE PRECISION" || u == "FLOAT8" || u == "FLOAT64") return WarpType::FLOAT64;
    if (u == "DECIMAL" || u == "NUMERIC" || u == "DECIMAL64") return WarpType::DECIMAL64;
    if (u == "DECIMAL128") return WarpType::DECIMAL128;
    if (u == "BOOL" || u == "BOOLEAN") return WarpType::BOOL;
    if (u == "DATE" || u == "DATE32") return WarpType::DATE32;
    if (u == "TIMESTAMP" || u == "DATETIME" || u == "TIMESTAMP_US") return WarpType::TIMESTAMP;
    if (u == "TIMESTAMPTZ" || u == "TIMESTAMP WITH TIME ZONE") return WarpType::TIMESTAMPTZ;
    if (u == "TIME" || u == "TIME64") return WarpType::TIME;
    if (u == "UUID") return WarpType::UUID;
    if (u == "VARCHAR" || u == "TEXT" || u == "STRING" || u == "CHAR") return WarpType::GERMAN_STRING;
    if (u == "LIST" || u == "ARRAY" || (u.size() >= 2 && u.substr(u.size() - 2) == "[]") || u.rfind("LIST", 0) == 0 || u.rfind("ARRAY", 0) == 0) return WarpType::LIST;
    if (u == "STRUCT" || u.rfind("STRUCT", 0) == 0) return WarpType::STRUCT;
    if (u == "MAP" || u.rfind("MAP", 0) == 0) return WarpType::MAP;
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
        case WarpType::TIMESTAMP: return "int64_t";
        case WarpType::TIMESTAMPTZ: return "int64_t";
        case WarpType::TIME: return "int64_t";
        case WarpType::DECIMAL64: return "int64_t";
        case WarpType::DECIMAL128: return "__int128";
        case WarpType::UUID: return "WarpUuid";
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP: return "WarpNested";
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
        case WarpType::TIMESTAMP: return 8;
        case WarpType::TIMESTAMPTZ: return 8;
        case WarpType::TIME: return 8;
        case WarpType::DECIMAL64: return 8;
        case WarpType::DECIMAL128: return 16;
        case WarpType::UUID: return 16;
        case WarpType::LIST: return 4;
        case WarpType::STRUCT: return 0;
        case WarpType::MAP: return 4;
    }
    return 8;
}

inline bool is_nested(WarpType t) {
    return t == WarpType::LIST || t == WarpType::STRUCT || t == WarpType::MAP;
}

struct TypeDesc {
    WarpType dtype = WarpType::INT64;
    std::string field_name;
    int32_t decimal_precision = 0;
    int32_t decimal_scale = 0;
    std::vector<TypeDesc> children;

    static TypeDesc scalar(WarpType t, int32_t prec = 0, int32_t sc = 0, std::string fname = "") {
        TypeDesc d;
        d.dtype = t;
        d.field_name = std::move(fname);
        d.decimal_precision = prec;
        d.decimal_scale = sc;
        return d;
    }

    static TypeDesc list_of(TypeDesc elem, std::string fname = "") {
        TypeDesc d;
        d.dtype = WarpType::LIST;
        d.field_name = std::move(fname);
        if (elem.field_name.empty()) elem.field_name = "item";
        d.children.push_back(std::move(elem));
        return d;
    }

    static TypeDesc struct_of(std::vector<TypeDesc> fields, std::string fname = "") {
        TypeDesc d;
        d.dtype = WarpType::STRUCT;
        d.field_name = std::move(fname);
        d.children = std::move(fields);
        return d;
    }

    static TypeDesc map_of(TypeDesc key, TypeDesc val, std::string fname = "") {
        key.field_name = "key";
        val.field_name = "value";
        TypeDesc ent;
        ent.dtype = WarpType::STRUCT;
        ent.field_name = "entries";
        ent.children.push_back(std::move(key));
        ent.children.push_back(std::move(val));
        TypeDesc d;
        d.dtype = WarpType::MAP;
        d.field_name = std::move(fname);
        d.children.push_back(std::move(ent));
        return d;
    }

    bool operator==(const TypeDesc& o) const {
        return dtype == o.dtype && field_name == o.field_name &&
               decimal_precision == o.decimal_precision && decimal_scale == o.decimal_scale &&
               children == o.children;
    }
};

inline std::string format_type_desc(const TypeDesc& td) {
    if (td.dtype == WarpType::LIST) {
        if (!td.children.empty()) return "list<" + format_type_desc(td.children[0]) + ">";
        return "list<int64>";
    }
    if (td.dtype == WarpType::STRUCT) {
        std::string out = "struct<";
        for (size_t i = 0; i < td.children.size(); ++i) {
            if (i) out += ", ";
            out += td.children[i].field_name + " " + format_type_desc(td.children[i]);
        }
        out += ">";
        return out;
    }
    if (td.dtype == WarpType::MAP) {
        if (!td.children.empty() && td.children[0].children.size() >= 2) {
            return "map<" + format_type_desc(td.children[0].children[0]) + ", " + format_type_desc(td.children[0].children[1]) + ">";
        }
        return "map<string, int64>";
    }
    return warp_type_name(td.dtype);
}

inline bool is_timestamp(WarpType t) {
    return t == WarpType::TIMESTAMP || t == WarpType::TIMESTAMPTZ;
}

inline bool is_temporal(WarpType t) {
    return t == WarpType::DATE32 || t == WarpType::TIMESTAMP || t == WarpType::TIMESTAMPTZ || t == WarpType::TIME;
}

inline bool is_decimal(WarpType t) {
    return t == WarpType::DECIMAL64 || t == WarpType::DECIMAL128;
}

inline bool is_integer(WarpType t) {
    return t == WarpType::INT32 || t == WarpType::INT64 || t == WarpType::DATE32 ||
           t == WarpType::TIMESTAMP || t == WarpType::TIMESTAMPTZ || t == WarpType::TIME;
}

inline bool is_float(WarpType t) {
    return t == WarpType::FLOAT32 || t == WarpType::FLOAT64;
}

inline bool is_numeric(WarpType t) {
    return t == WarpType::INT32 || t == WarpType::INT64 || t == WarpType::FLOAT32 ||
           t == WarpType::FLOAT64 || t == WarpType::BOOL ||
           t == WarpType::DECIMAL64 || t == WarpType::DECIMAL128;
}

inline bool is_string(WarpType t) {
    return t == WarpType::DICT_STRING || t == WarpType::GERMAN_STRING;
}

inline int64_t pow10_i64(int32_t s) {
    static constexpr int64_t kP10[19] = {
        1LL, 10LL, 100LL, 1000LL, 10000LL, 100000LL, 1000000LL, 10000000LL, 100000000LL,
        1000000000LL, 10000000000LL, 100000000000LL, 1000000000000LL, 10000000000000LL,
        100000000000000LL, 1000000000000000LL, 10000000000000000LL, 100000000000000000LL,
        1000000000000000000LL
    };
    if (s <= 0) return 1LL;
    if (s >= 18) return kP10[18];
    return kP10[s];
}

inline __int128 pow10_i128(int32_t s) {
    __int128 v = 1;
    for (int32_t i = 0; i < s && i < 38; ++i) v *= 10;
    return v;
}

inline WarpType promote_numeric(WarpType a, WarpType b) {
    if (a == b) return a;
    if (a == WarpType::UUID || b == WarpType::UUID) return WarpType::GERMAN_STRING;
    if (a == WarpType::GERMAN_STRING || b == WarpType::GERMAN_STRING) return WarpType::GERMAN_STRING;
    if (a == WarpType::DICT_STRING || b == WarpType::DICT_STRING) return WarpType::GERMAN_STRING;
    if (is_timestamp(a) && (is_timestamp(b) || b == WarpType::DATE32)) return (a == WarpType::TIMESTAMPTZ || b == WarpType::TIMESTAMPTZ) ? WarpType::TIMESTAMPTZ : WarpType::TIMESTAMP;
    if (is_timestamp(b) && a == WarpType::DATE32) return b;
    if (a == WarpType::TIME && b == WarpType::TIME) return WarpType::TIME;
    if (a == WarpType::FLOAT64 || b == WarpType::FLOAT64) return WarpType::FLOAT64;
    if (a == WarpType::FLOAT32 || b == WarpType::FLOAT32) {
        if (a == WarpType::INT64 || b == WarpType::INT64 || is_decimal(a) || is_decimal(b)) return WarpType::FLOAT64;
        return WarpType::FLOAT32;
    }
    if (a == WarpType::DECIMAL128 || b == WarpType::DECIMAL128) return WarpType::DECIMAL128;
    if (a == WarpType::DECIMAL64 || b == WarpType::DECIMAL64) return WarpType::DECIMAL64;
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

inline int64_t parse_time_literal(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    int hh = 0, mm = 0, ss = 0;
    size_t pos = 0;
    auto read_int = [&](int& out, int max_d) -> bool {
        int val = 0, cnt = 0;
        while (pos < s.size() && cnt < max_d && std::isdigit(static_cast<unsigned char>(s[pos]))) {
            val = val * 10 + (s[pos++] - '0');
            ++cnt;
        }
        if (cnt == 0) return false;
        out = val;
        return true;
    };
    if (!read_int(hh, 2) || pos >= s.size() || s[pos++] != ':' || !read_int(mm, 2)) {
        throw std::runtime_error("Invalid TIME literal: " + std::string(s));
    }
    if (pos < s.size() && s[pos] == ':') {
        ++pos;
        if (!read_int(ss, 2)) throw std::runtime_error("Invalid TIME literal: " + std::string(s));
    }
    int64_t frac_us = 0;
    if (pos < s.size() && s[pos] == '.') {
        ++pos;
        int64_t mul = 100000;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) {
            if (mul > 0) { frac_us += static_cast<int64_t>(s[pos] - '0') * mul; mul /= 10; }
            ++pos;
        }
    }
    return ((static_cast<int64_t>(hh) * 3600LL + static_cast<int64_t>(mm) * 60LL + static_cast<int64_t>(ss)) * 1000000LL) + frac_us;
}

inline std::string format_time_literal(int64_t us) {
    if (us < 0) us = 0;
    int64_t tot_s = us / 1000000LL;
    int64_t frac = us % 1000000LL;
    int64_t hh = tot_s / 3600LL;
    int64_t mm = (tot_s % 3600LL) / 60LL;
    int64_t ss = tot_s % 60LL;
    char buf[48];
    if (frac == 0) {
        std::snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld", static_cast<long long>(hh), static_cast<long long>(mm), static_cast<long long>(ss));
    } else {
        std::snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld.%06lld", static_cast<long long>(hh), static_cast<long long>(mm), static_cast<long long>(ss), static_cast<long long>(frac));
        std::string out(buf);
        while (out.size() > 9 && out.back() == '0') out.pop_back();
        return out;
    }
    return std::string(buf);
}

inline int64_t parse_timestamp_literal(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    size_t sep = s.find(' ');
    if (sep == std::string_view::npos) sep = s.find('T');
    if (sep == std::string_view::npos) sep = s.find('t');
    int32_t days = parse_date_literal(sep == std::string_view::npos ? s : s.substr(0, sep));
    if (sep == std::string_view::npos) {
        return static_cast<int64_t>(days) * 86400000000LL;
    }
    std::string_view rest = s.substr(sep + 1);
    while (!rest.empty() && std::isspace(static_cast<unsigned char>(rest.front()))) rest.remove_prefix(1);
    // Optional timezone suffix Z or +/-HH[:MM]
    int64_t tz_offset_us = 0;
    if (!rest.empty() && (rest.back() == 'Z' || rest.back() == 'z')) {
        rest.remove_suffix(1);
    } else {
        size_t tzp = rest.find_last_of("+-");
        if (tzp != std::string_view::npos && tzp >= 5) {
            int sign = (rest[tzp] == '-') ? -1 : 1;
            std::string_view tzs = rest.substr(tzp + 1);
            int tzh = 0, tzm = 0;
            std::string tztmp(tzs);
            if (std::sscanf(tztmp.c_str(), "%d:%d", &tzh, &tzm) >= 1) {
                tz_offset_us = static_cast<int64_t>(sign) * (static_cast<int64_t>(tzh) * 3600LL + static_cast<int64_t>(tzm) * 60LL) * 1000000LL;
                rest = rest.substr(0, tzp);
            }
        }
    }
    int64_t time_us = parse_time_literal(rest);
    return static_cast<int64_t>(days) * 86400000000LL + time_us - tz_offset_us;
}

inline std::string format_timestamp_literal(int64_t us, bool with_tz = false) {
    int64_t days = us / 86400000000LL;
    int64_t rem = us % 86400000000LL;
    if (rem < 0) { rem += 86400000000LL; --days; }
    std::string out = format_date_literal(static_cast<int32_t>(days)) + " " + format_time_literal(rem);
    if (with_tz) out += "+00";
    return out;
}

inline int64_t add_months_timestamp(int64_t us, int32_t delta_months) {
    int64_t days = us / 86400000000LL;
    int64_t rem = us % 86400000000LL;
    if (rem < 0) { rem += 86400000000LL; --days; }
    int32_t nd = add_months_date(static_cast<int32_t>(days), delta_months);
    return static_cast<int64_t>(nd) * 86400000000LL + rem;
}

inline std::string i128_to_string(__int128 v) {
    if (v == 0) return "0";
    bool neg = v < 0;
    unsigned __int128 u = neg ? (static_cast<unsigned __int128>(-(v + 1)) + 1) : static_cast<unsigned __int128>(v);
    std::string s;
    while (u > 0) {
        s.push_back(static_cast<char>('0' + static_cast<int>(u % 10)));
        u /= 10;
    }
    if (neg) s.push_back('-');
    std::reverse(s.begin(), s.end());
    return s;
}

inline std::string format_decimal_i128(__int128 v, int32_t scale) {
    if (scale <= 0) return i128_to_string(v);
    bool neg = v < 0;
    unsigned __int128 u = neg ? (static_cast<unsigned __int128>(-(v + 1)) + 1) : static_cast<unsigned __int128>(v);
    std::string digits;
    while (u > 0) {
        digits.push_back(static_cast<char>('0' + static_cast<int>(u % 10)));
        u /= 10;
    }
    while (static_cast<int32_t>(digits.size()) <= scale) digits.push_back('0');
    std::reverse(digits.begin(), digits.end());
    size_t dot = digits.size() - static_cast<size_t>(scale);
    std::string out;
    if (neg) out.push_back('-');
    out.append(digits, 0, dot);
    out.push_back('.');
    out.append(digits, dot, static_cast<size_t>(scale));
    return out;
}

inline __int128 parse_decimal_i128(std::string_view s, int32_t target_scale) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    bool neg = false;
    if (!s.empty() && (s[0] == '-' || s[0] == '+')) {
        neg = (s[0] == '-');
        s.remove_prefix(1);
    }
    unsigned __int128 acc = 0;
    bool seen_dot = false;
    int32_t frac_digits = 0;
    bool round_up = false;
    bool saw_digit = false;
    for (char ch : s) {
        if (ch == '.') {
            if (seen_dot) break;
            seen_dot = true;
            continue;
        }
        if (!std::isdigit(static_cast<unsigned char>(ch))) break;
        saw_digit = true;
        int d = ch - '0';
        if (!seen_dot) {
            acc = acc * 10 + static_cast<unsigned __int128>(d);
        } else if (frac_digits < target_scale) {
            acc = acc * 10 + static_cast<unsigned __int128>(d);
            ++frac_digits;
        } else if (frac_digits == target_scale) {
            if (d >= 5) round_up = true;
            ++frac_digits;
        }
    }
    if (!saw_digit) throw std::runtime_error("Invalid DECIMAL literal: " + std::string(s));
    while (frac_digits < target_scale) {
        acc *= 10;
        ++frac_digits;
    }
    if (round_up) acc += 1;
    return neg ? -static_cast<__int128>(acc) : static_cast<__int128>(acc);
}

inline bool parse_decimal_literal_digits(std::string_view s, int32_t& out_int_dig, int32_t& out_scale) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    if (!s.empty() && (s.front() == '+' || s.front() == '-')) s.remove_prefix(1);
    if (s.empty()) return false;
    bool seen_dot = false;
    bool saw_digit = false;
    bool saw_nonzero_int = false;
    int32_t int_dig = 0;
    int32_t frac_dig = 0;
    int32_t sig_frac_dig = 0;
    for (char ch : s) {
        if (ch == '.') {
            if (seen_dot) return false;
            seen_dot = true;
            continue;
        }
        if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
        saw_digit = true;
        if (!seen_dot) {
            if (ch != '0' || saw_nonzero_int) {
                saw_nonzero_int = true;
                ++int_dig;
            }
        } else {
            ++frac_dig;
            if (ch != '0') sig_frac_dig = frac_dig;
        }
    }
    if (!saw_digit) return false;
    out_int_dig = std::max<int32_t>(1, int_dig);
    out_scale = sig_frac_dig;
    return true;
}

inline bool checked_parse_decimal_i128(
    std::string_view s,
    int32_t prec,
    int32_t target_scale,
    __int128& out,
    bool* exact_out = nullptr) {
    if (prec <= 0 || prec > 38 || target_scale < 0 || target_scale > prec) return false;
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    bool neg = false;
    if (!s.empty() && (s.front() == '-' || s.front() == '+')) {
        neg = (s.front() == '-');
        s.remove_prefix(1);
    }
    unsigned __int128 max_abs = static_cast<unsigned __int128>(pow10_i128(prec) - 1);
    unsigned __int128 acc = 0;
    bool seen_dot = false;
    int32_t frac_digits = 0;
    bool round_up = false;
    bool saw_digit = false;
    bool exact = true;
    for (char ch : s) {
        if (ch == '.') {
            if (seen_dot) return false;
            seen_dot = true;
            continue;
        }
        if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
        saw_digit = true;
        unsigned __int128 d = static_cast<unsigned __int128>(ch - '0');
        if (!seen_dot) {
            if (acc > (max_abs - d) / 10) return false;
            acc = acc * 10 + d;
        } else if (frac_digits < target_scale) {
            if (acc > (max_abs - d) / 10) return false;
            acc = acc * 10 + d;
            ++frac_digits;
        } else {
            if (d != 0) exact = false;
            if (frac_digits == target_scale && d >= 5) round_up = true;
            ++frac_digits;
        }
    }
    if (!saw_digit) return false;
    while (frac_digits < target_scale) {
        if (acc > max_abs / 10) return false;
        acc *= 10;
        ++frac_digits;
    }
    if (round_up) {
        if (acc >= max_abs) return false;
        acc += 1;
    }
    if (exact_out) *exact_out = exact;
    out = neg ? -static_cast<__int128>(acc) : static_cast<__int128>(acc);
    return true;
}

}  // namespace warpdb
