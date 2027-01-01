#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include "warpdb/utf8_case_table.hpp"

namespace warpdb {

// SWAR 8-byte check: returns true iff every byte in [p, p + n) has high bit 0 (pure 7-bit ASCII).
inline bool utf8_is_pure_ascii(const char* p, size_t n) {
    size_t i = 0;
    for (; i + 8ULL <= n; i += 8ULL) {
        uint64_t w = 0;
        std::memcpy(&w, p + i, 8ULL);
        if (w & 0x8080808080808080ULL) return false;
    }
    for (; i < n; ++i) {
        if (static_cast<unsigned char>(p[i]) & 0x80U) return false;
    }
    return true;
}

// Advance byte offset `pos` by one UTF-8 codepoint (RFC 3629 1..4B sequences; malformed bytes advance >= 1).
inline size_t utf8_next_cp(const char* p, size_t n, size_t pos) {
    if (pos >= n) return n;
    unsigned char b0 = static_cast<unsigned char>(p[pos]);
    if (b0 < 0x80U) return pos + 1ULL;
    size_t seq = 1ULL;
    if ((b0 & 0xE0U) == 0xC0U) seq = 2ULL;
    else if ((b0 & 0xF0U) == 0xE0U) seq = 3ULL;
    else if ((b0 & 0xF8U) == 0xF0U) seq = 4ULL;
    else return pos + 1ULL;
    if (pos + seq > n) seq = n - pos;
    size_t cur = pos + 1ULL;
    while (cur < pos + seq && (static_cast<unsigned char>(p[cur]) & 0xC0U) == 0x80U) ++cur;
    return cur;
}

// Count UTF-8 codepoints in [p, p + n) with an O(n/8) SWAR fast path for pure ASCII.
inline int32_t utf8_char_count(const char* p, size_t n) {
    if (utf8_is_pure_ascii(p, n)) return static_cast<int32_t>(n);
    int32_t cnt = 0;
    for (size_t pos = 0; pos < n; pos = utf8_next_cp(p, n, pos)) ++cnt;
    return cnt;
}

// Compute byte slice [byte_lo, byte_hi) for 1-based codepoint SUBSTRING(s, start1, cnt).
// Matches PostgreSQL substr(text, int4, int4) boundary semantics with full 64-bit / 128-bit overflow safety.
inline void utf8_substr_bounds(
    const char* p,
    size_t n,
    int64_t start1,
    int64_t cnt,
    size_t& byte_lo,
    size_t& byte_hi) {
    byte_lo = 0;
    byte_hi = 0;
    if (cnt <= 0 || n == 0ULL) return;
    __int128 s0 = static_cast<__int128>(start1) - 1;
    __int128 e0 = s0 + static_cast<__int128>(cnt);
    if (s0 < 0) s0 = 0;
    if (s0 >= e0) return;
    if (utf8_is_pure_ascii(p, n)) {
        if (s0 >= static_cast<__int128>(n)) return;
        byte_lo = static_cast<size_t>(s0);
        byte_hi = (e0 > static_cast<__int128>(n)) ? n : static_cast<size_t>(e0);
        return;
    }
    __int128 cp = 0;
    size_t pos = 0;
    while (pos < n && cp < s0) {
        pos = utf8_next_cp(p, n, pos);
        ++cp;
    }
    if (pos >= n) return;
    byte_lo = pos;
    while (pos < n && cp < e0) {
        pos = utf8_next_cp(p, n, pos);
        ++cp;
    }
    byte_hi = pos;
}

inline void utf8_left_bounds(const char* p, size_t n, int64_t take_n, size_t& byte_lo, size_t& byte_hi) {
    byte_lo = 0;
    byte_hi = 0;
    if (n == 0ULL || take_n == 0) return;
    if (utf8_is_pure_ascii(p, n)) {
        __int128 take = (take_n < 0) ? (static_cast<__int128>(n) + static_cast<__int128>(take_n))
                                     : static_cast<__int128>(take_n);
        if (take <= 0) return;
        byte_hi = (take >= static_cast<__int128>(n)) ? n : static_cast<size_t>(take);
        return;
    }
    __int128 take = static_cast<__int128>(take_n);
    if (take < 0) {
        take = static_cast<__int128>(utf8_char_count(p, n)) + take;
        if (take <= 0) return;
    }
    __int128 cp = 0;
    size_t pos = 0;
    while (pos < n && cp < take) {
        pos = utf8_next_cp(p, n, pos);
        ++cp;
    }
    byte_hi = pos;
}

inline void utf8_right_bounds(const char* p, size_t n, int64_t take_n, size_t& byte_lo, size_t& byte_hi) {
    byte_lo = 0;
    byte_hi = 0;
    if (n == 0ULL || take_n == 0) return;
    if (utf8_is_pure_ascii(p, n)) {
        __int128 take = (take_n < 0) ? (static_cast<__int128>(n) + static_cast<__int128>(take_n))
                                     : static_cast<__int128>(take_n);
        if (take <= 0) return;
        if (take >= static_cast<__int128>(n)) {
            byte_lo = 0;
            byte_hi = n;
        } else {
            byte_lo = n - static_cast<size_t>(take);
            byte_hi = n;
        }
        return;
    }
    __int128 total_cp = static_cast<__int128>(utf8_char_count(p, n));
    __int128 take = (take_n < 0) ? (total_cp + static_cast<__int128>(take_n))
                                 : static_cast<__int128>(take_n);
    if (take <= 0) return;
    if (take >= total_cp) {
        byte_lo = 0;
        byte_hi = n;
        return;
    }
    __int128 skip = total_cp - take;
    __int128 cp = 0;
    size_t pos = 0;
    while (pos < n && cp < skip) {
        pos = utf8_next_cp(p, n, pos);
        ++cp;
    }
    byte_lo = pos;
    byte_hi = n;
}

// 1-based UTF-8 codepoint STRPOS(haystack, needle): empty needle -> 1, not found -> 0.
inline int32_t utf8_strpos(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return 1;
    if (hay.size() < needle.size()) return 0;
    size_t hit = hay.find(needle);
    if (hit == std::string_view::npos) return 0;
    return utf8_char_count(hay.data(), hit) + 1;
}

// Decode one UTF-8 codepoint at `pos` and advance `pos`.
// Returns decoded codepoint and sets `valid = true`; on malformed byte advances by 1 and sets `valid = false`.
inline uint32_t utf8_decode_cp(const char* p, size_t n, size_t& pos, bool& valid) {
    valid = false;
    if (pos >= n) return 0U;
    unsigned char b0 = static_cast<unsigned char>(p[pos]);
    if (b0 < 0x80U) {
        ++pos;
        valid = true;
        return b0;
    }
    if ((b0 & 0xE0U) == 0xC0U && pos + 2ULL <= n) {
        unsigned char b1 = static_cast<unsigned char>(p[pos + 1]);
        if ((b1 & 0xC0U) == 0x80U) {
            uint32_t cp = (static_cast<uint32_t>(b0 & 0x1FU) << 6) | static_cast<uint32_t>(b1 & 0x3FU);
            if (cp >= 0x80U) { pos += 2ULL; valid = true; return cp; }
        }
    } else if ((b0 & 0xF0U) == 0xE0U && pos + 3ULL <= n) {
        unsigned char b1 = static_cast<unsigned char>(p[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(p[pos + 2]);
        if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U) {
            uint32_t cp = (static_cast<uint32_t>(b0 & 0x0FU) << 12) |
                          (static_cast<uint32_t>(b1 & 0x3FU) << 6) |
                          static_cast<uint32_t>(b2 & 0x3FU);
            if (cp >= 0x800U && (cp < 0xD800U || cp > 0xDFFFU)) { pos += 3ULL; valid = true; return cp; }
        }
    } else if ((b0 & 0xF8U) == 0xF0U && pos + 4ULL <= n) {
        unsigned char b1 = static_cast<unsigned char>(p[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(p[pos + 2]);
        unsigned char b3 = static_cast<unsigned char>(p[pos + 3]);
        if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U && (b3 & 0xC0U) == 0x80U) {
            uint32_t cp = (static_cast<uint32_t>(b0 & 0x07U) << 18) |
                          (static_cast<uint32_t>(b1 & 0x3FU) << 12) |
                          (static_cast<uint32_t>(b2 & 0x3FU) << 6) |
                          static_cast<uint32_t>(b3 & 0x3FU);
            if (cp >= 0x10000U && cp <= 0x10FFFFU) { pos += 4ULL; valid = true; return cp; }
        }
    }
    ++pos;
    return b0;
}

inline size_t utf8_encode_cp(uint32_t cp, char* dst) {
    if (cp < 0x80U) {
        dst[0] = static_cast<char>(cp);
        return 1ULL;
    }
    if (cp < 0x800U) {
        dst[0] = static_cast<char>(0xC0U | (cp >> 6));
        dst[1] = static_cast<char>(0x80U | (cp & 0x3FU));
        return 2ULL;
    }
    if (cp < 0x10000U) {
        dst[0] = static_cast<char>(0xE0U | (cp >> 12));
        dst[1] = static_cast<char>(0x80U | ((cp >> 6) & 0x3FU));
        dst[2] = static_cast<char>(0x80U | (cp & 0x3FU));
        return 3ULL;
    }
    dst[0] = static_cast<char>(0xF0U | (cp >> 18));
    dst[1] = static_cast<char>(0x80U | ((cp >> 12) & 0x3FU));
    dst[2] = static_cast<char>(0x80U | ((cp >> 6) & 0x3FU));
    dst[3] = static_cast<char>(0x80U | (cp & 0x3FU));
    return 4ULL;
}

inline std::string utf8_tolower_str(std::string_view s) {
    if (utf8_is_pure_ascii(s.data(), s.size())) {
        std::string out(s);
        for (char& c : out) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        }
        return out;
    }
    std::string out;
    out.reserve(s.size() + 8ULL);
    size_t pos = 0;
    while (pos < s.size()) {
        bool valid = false;
        size_t start = pos;
        uint32_t cp = utf8_decode_cp(s.data(), s.size(), pos, valid);
        if (!valid) {
            out.push_back(s[start]);
            continue;
        }
        uint32_t lo = utf8_tolower_cp(cp);
        char buf[4];
        size_t bn = utf8_encode_cp(lo, buf);
        out.append(buf, bn);
    }
    return out;
}

inline std::string utf8_toupper_str(std::string_view s) {
    if (utf8_is_pure_ascii(s.data(), s.size())) {
        std::string out(s);
        for (char& c : out) {
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
        }
        return out;
    }
    std::string out;
    out.reserve(s.size() + 8ULL);
    size_t pos = 0;
    while (pos < s.size()) {
        bool valid = false;
        size_t start = pos;
        uint32_t cp = utf8_decode_cp(s.data(), s.size(), pos, valid);
        if (!valid) {
            out.push_back(s[start]);
            continue;
        }
        uint32_t up = utf8_toupper_cp(cp);
        char buf[4];
        size_t bn = utf8_encode_cp(up, buf);
        out.append(buf, bn);
    }
    return out;
}

// UTF-8 codepoint-aware SQL LIKE / PG C.UTF-8 Unicode ILIKE matcher ('_' matches 1 UTF-8 codepoint).
inline bool utf8_like_match(std::string_view s, std::string_view p, bool ci) {
    const char* sp = s.data();
    const size_t slen = s.size();
    const char* pp = p.data();
    const size_t plen = p.size();
    const bool ascii_fast = !ci || (utf8_is_pure_ascii(sp, slen) && utf8_is_pure_ascii(pp, plen));
    size_t si = 0, pi = 0;
    size_t star_p = std::string_view::npos;
    size_t star_s = 0;
    if (ascii_fast) {
        auto eq_byte = [ci](char a, char b) {
            if (!ci) return a == b;
            unsigned char ua = static_cast<unsigned char>(a);
            unsigned char ub = static_cast<unsigned char>(b);
            if (ua >= 'A' && ua <= 'Z') ua = static_cast<unsigned char>(ua + 32U);
            if (ub >= 'A' && ub <= 'Z') ub = static_cast<unsigned char>(ub + 32U);
            return ua == ub;
        };
        while (si < slen) {
            if (pi < plen && pp[pi] == '%') {
                star_p = pi++;
                star_s = si;
            } else if (pi < plen && pp[pi] == '_') {
                si = utf8_next_cp(sp, slen, si);
                ++pi;
            } else if (pi < plen && eq_byte(sp[si], pp[pi])) {
                ++si;
                ++pi;
            } else if (star_p != std::string_view::npos) {
                pi = star_p + 1ULL;
                star_s = utf8_next_cp(sp, slen, star_s);
                si = star_s;
            } else {
                return false;
            }
        }
        while (pi < plen && pp[pi] == '%') ++pi;
        return pi == plen;
    }
    while (si < slen) {
        if (pi < plen && pp[pi] == '%') {
            star_p = pi++;
            star_s = si;
        } else if (pi < plen && pp[pi] == '_') {
            si = utf8_next_cp(sp, slen, si);
            ++pi;
        } else if (pi < plen) {
            size_t nsi = si, npi = pi;
            bool sv = false, pv = false;
            uint32_t scp = utf8_decode_cp(sp, slen, nsi, sv);
            uint32_t pcp = utf8_decode_cp(pp, plen, npi, pv);
            bool eq = (sv && pv) ? (utf8_tolower_cp(scp) == utf8_tolower_cp(pcp)) : (scp == pcp);
            if (eq) {
                si = nsi;
                pi = npi;
            } else if (star_p != std::string_view::npos) {
                pi = star_p + 1ULL;
                star_s = utf8_next_cp(sp, slen, star_s);
                si = star_s;
            } else {
                return false;
            }
        } else if (star_p != std::string_view::npos) {
            pi = star_p + 1ULL;
            star_s = utf8_next_cp(sp, slen, star_s);
            si = star_s;
        } else {
            return false;
        }
    }
    while (pi < plen && pp[pi] == '%') ++pi;
    return pi == plen;
}

}  // namespace warpdb
