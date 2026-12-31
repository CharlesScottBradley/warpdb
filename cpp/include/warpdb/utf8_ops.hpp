#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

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

// Advance byte offset `pos` by one UTF-8 codepoint (1 to 4 bytes; valid or malformed bytes advance >= 1).
inline size_t utf8_next_cp(const char* p, size_t n, size_t pos) {
    if (pos >= n) return n;
    if ((static_cast<unsigned char>(p[pos]) & 0x80U) == 0U) return pos + 1ULL;
    ++pos;
    while (pos < n && (static_cast<unsigned char>(p[pos]) & 0xC0U) == 0x80U) ++pos;
    return pos;
}

// Count UTF-8 codepoints in [p, p + n) with an O(n/8) SWAR fast path for pure ASCII.
inline int32_t utf8_char_count(const char* p, size_t n) {
    if (utf8_is_pure_ascii(p, n)) return static_cast<int32_t>(n);
    int32_t cnt = 0;
    for (size_t i = 0; i < n; ++i) {
        if ((static_cast<unsigned char>(p[i]) & 0xC0U) != 0x80U) ++cnt;
    }
    return cnt;
}

// Compute byte slice [byte_lo, byte_hi) for 1-based codepoint SUBSTRING(s, start1, cnt).
// Matches PostgreSQL substr(text, int4, int4) boundary semantics:
//   s0 = start1 - 1, e0 = s0 + cnt, clamped to [0, cp_len]; cnt <= 0 yields empty slice.
inline void utf8_substr_bounds(
    const char* p,
    size_t n,
    int32_t start1,
    int32_t cnt,
    size_t& byte_lo,
    size_t& byte_hi) {
    byte_lo = 0;
    byte_hi = 0;
    if (cnt <= 0 || n == 0ULL) return;
    int64_t s0 = static_cast<int64_t>(start1) - 1;
    int64_t e0 = s0 + static_cast<int64_t>(cnt);
    if (s0 < 0) s0 = 0;
    if (s0 >= e0) return;
    if (utf8_is_pure_ascii(p, n)) {
        if (s0 >= static_cast<int64_t>(n)) return;
        byte_lo = static_cast<size_t>(s0);
        byte_hi = (e0 > static_cast<int64_t>(n)) ? n : static_cast<size_t>(e0);
        return;
    }
    int64_t cp = 0;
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

inline void utf8_left_bounds(const char* p, size_t n, int32_t take_n, size_t& byte_lo, size_t& byte_hi) {
    byte_lo = 0;
    byte_hi = 0;
    if (n == 0ULL || take_n == 0) return;
    if (utf8_is_pure_ascii(p, n)) {
        int64_t take = (take_n < 0) ? (static_cast<int64_t>(n) + take_n) : static_cast<int64_t>(take_n);
        if (take <= 0) return;
        byte_hi = (take >= static_cast<int64_t>(n)) ? n : static_cast<size_t>(take);
        return;
    }
    int64_t take = take_n;
    if (take < 0) {
        take = static_cast<int64_t>(utf8_char_count(p, n)) + take;
        if (take <= 0) return;
    }
    int64_t cp = 0;
    size_t pos = 0;
    while (pos < n && cp < take) {
        pos = utf8_next_cp(p, n, pos);
        ++cp;
    }
    byte_hi = pos;
}

inline void utf8_right_bounds(const char* p, size_t n, int32_t take_n, size_t& byte_lo, size_t& byte_hi) {
    byte_lo = 0;
    byte_hi = 0;
    if (n == 0ULL || take_n == 0) return;
    if (utf8_is_pure_ascii(p, n)) {
        int64_t take = (take_n < 0) ? (static_cast<int64_t>(n) + take_n) : static_cast<int64_t>(take_n);
        if (take <= 0) return;
        if (take >= static_cast<int64_t>(n)) {
            byte_lo = 0;
            byte_hi = n;
        } else {
            byte_lo = n - static_cast<size_t>(take);
            byte_hi = n;
        }
        return;
    }
    int64_t total_cp = static_cast<int64_t>(utf8_char_count(p, n));
    int64_t take = (take_n < 0) ? (total_cp + take_n) : static_cast<int64_t>(take_n);
    if (take <= 0) return;
    if (take >= total_cp) {
        byte_lo = 0;
        byte_hi = n;
        return;
    }
    int64_t skip = total_cp - take;
    int64_t cp = 0;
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

// UTF-8 codepoint-aware SQL LIKE / ASCII-casefold ILIKE matcher ('_' matches 1 UTF-8 codepoint).
inline bool utf8_like_match(std::string_view s, std::string_view p, bool ci) {
    const char* sp = s.data();
    const size_t slen = s.size();
    const char* pp = p.data();
    const size_t plen = p.size();
    size_t si = 0, pi = 0;
    size_t star_p = std::string_view::npos;
    size_t star_s = 0;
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

}  // namespace warpdb
