#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace warpdb {

// Pure C++23 zero-dependency LZ4 block codec (standard LZ4 block format, safe bounds, FTLC/Clang/GCC clean).
inline size_t lz4_compress_block(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out) {
    out.clear();
    if (src_len == 0) return 0;
    out.reserve(src_len + (src_len >> 4) + 16);

    static constexpr size_t kHashBits = 15;
    static constexpr size_t kHashSize = 1U << kHashBits;
    static constexpr size_t kMinMatch = 4;
    static constexpr size_t kMFLimit = 12;
    static constexpr size_t kLastLiterals = 5;

    std::vector<int32_t> htab(kHashSize, -1);

    auto hash4 = [](const uint8_t* p) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, p, 4);
        return (v * 2654435761U) >> (32 - kHashBits);
    };
    auto emit_len_ext = [&](size_t len) {
        while (len >= 255) {
            out.push_back(255);
            len -= 255;
        }
        out.push_back(static_cast<uint8_t>(len));
    };

    size_t anchor = 0;
    size_t ip = 0;
    const size_t limit = (src_len > kMFLimit) ? (src_len - kMFLimit) : 0;
    const size_t match_limit = (src_len > kLastLiterals) ? (src_len - kLastLiterals) : 0;

    if (src_len >= kMFLimit + 1) {
        htab[hash4(src)] = 0;
        ip = 1;
        while (ip < limit) {
            uint32_t h = hash4(src + ip);
            int32_t ref_i = htab[h];
            htab[h] = static_cast<int32_t>(ip);

            bool matched = false;
            size_t ref = 0;
            if (ref_i >= 0) {
                ref = static_cast<size_t>(ref_i);
                size_t dist = ip - ref;
                if (dist > 0 && dist <= 65535 &&
                    std::memcmp(src + ref, src + ip, 4) == 0) {
                    matched = true;
                }
            }
            if (!matched) {
                // Skip step accelerates incompressible data
                ip += 1 + ((ip - anchor) >> 6);
                continue;
            }

            // Extend match backward if possible
            while (ip > anchor && ref > 0 && src[ip - 1] == src[ref - 1]) {
                --ip;
                --ref;
            }

            // Emit literal run [anchor .. ip)
            size_t lit_len = ip - anchor;
            size_t tok_pos = out.size();
            out.push_back(0);
            uint8_t tok = static_cast<uint8_t>((lit_len >= 15 ? 15 : lit_len) << 4);
            if (lit_len >= 15) emit_len_ext(lit_len - 15);
            if (lit_len > 0) {
                size_t old_sz = out.size();
                out.resize(old_sz + lit_len);
                std::memcpy(out.data() + old_sz, src + anchor, lit_len);
            }

            // Emit 16-bit LE match offset
            uint16_t off = static_cast<uint16_t>(ip - ref);
            out.push_back(static_cast<uint8_t>(off & 0xFFU));
            out.push_back(static_cast<uint8_t>((off >> 8) & 0xFFU));

            // Extend match forward
            size_t mlen = kMinMatch;
            while (ip + mlen < match_limit && src[ref + mlen] == src[ip + mlen]) {
                ++mlen;
            }
            size_t ml_code = mlen - kMinMatch;
            tok |= static_cast<uint8_t>(ml_code >= 15 ? 15 : ml_code);
            out[tok_pos] = tok;
            if (ml_code >= 15) emit_len_ext(ml_code - 15);

            ip += mlen;
            anchor = ip;
            if (ip < limit && ip >= 2) {
                htab[hash4(src + ip - 2)] = static_cast<int32_t>(ip - 2);
            }
        }
    }

    // Final literals
    size_t last_lit = src_len - anchor;
    uint8_t tok = static_cast<uint8_t>((last_lit >= 15 ? 15 : last_lit) << 4);
    out.push_back(tok);
    if (last_lit >= 15) emit_len_ext(last_lit - 15);
    if (last_lit > 0) {
        size_t old_sz = out.size();
        out.resize(old_sz + last_lit);
        std::memcpy(out.data() + old_sz, src + anchor, last_lit);
    }
    return out.size();
}

inline bool lz4_decompress_block(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) {
    size_t ip = 0;
    size_t op = 0;
    while (ip < src_len) {
        uint8_t tok = src[ip++];
        size_t lit_len = static_cast<size_t>(tok >> 4);
        if (lit_len == 15) {
            uint8_t s = 0;
            do {
                if (ip >= src_len) return false;
                s = src[ip++];
                lit_len += s;
            } while (s == 255);
        }
        if (ip + lit_len > src_len || op + lit_len > dst_len) return false;
        if (lit_len > 0) {
            std::memcpy(dst + op, src + ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }
        if (ip >= src_len) break;
        if (ip + 2 > src_len) return false;
        uint16_t off = static_cast<uint16_t>(src[ip]) | (static_cast<uint16_t>(src[ip + 1]) << 8);
        ip += 2;
        if (off == 0 || off > op) return false;
        size_t match_len = static_cast<size_t>(tok & 0x0FU) + 4;
        if ((tok & 0x0FU) == 15) {
            uint8_t s = 0;
            do {
                if (ip >= src_len) return false;
                s = src[ip++];
                match_len += s;
            } while (s == 255);
        }
        if (op + match_len > dst_len) return false;
        size_t mpos = op - off;
        if (off >= match_len) {
            std::memcpy(dst + op, dst + mpos, match_len);
            op += match_len;
        } else {
            for (size_t k = 0; k < match_len; ++k) dst[op + k] = dst[mpos + k];
            op += match_len;
        }
    }
    return op == dst_len;
}

inline bool lz4_decompress_prefix(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_cap, size_t stop_bytes) {
    size_t ip = 0;
    size_t op = 0;
    while (ip < src_len && op < stop_bytes) {
        uint8_t tok = src[ip++];
        size_t lit_len = static_cast<size_t>(tok >> 4);
        if (lit_len == 15) {
            uint8_t s = 0;
            do {
                if (ip >= src_len) return false;
                s = src[ip++];
                lit_len += s;
            } while (s == 255);
        }
        if (ip + lit_len > src_len) return false;
        size_t take_lit = (op + lit_len <= dst_cap) ? lit_len : (dst_cap > op ? dst_cap - op : 0);
        if (take_lit > 0) std::memcpy(dst + op, src + ip, take_lit);
        ip += lit_len;
        op += take_lit;
        if (op >= stop_bytes || ip >= src_len) break;
        if (ip + 2 > src_len) return false;
        uint16_t off = static_cast<uint16_t>(src[ip]) | (static_cast<uint16_t>(src[ip + 1]) << 8);
        ip += 2;
        if (off == 0 || off > op) return false;
        size_t match_len = static_cast<size_t>(tok & 0x0FU) + 4;
        if ((tok & 0x0FU) == 15) {
            uint8_t s = 0;
            do {
                if (ip >= src_len) return false;
                s = src[ip++];
                match_len += s;
            } while (s == 255);
        }
        size_t take_m = (op + match_len <= dst_cap) ? match_len : (dst_cap > op ? dst_cap - op : 0);
        size_t mpos = op - off;
        if (off >= take_m) {
            if (take_m > 0) std::memcpy(dst + op, dst + mpos, take_m);
            op += take_m;
        } else {
            for (size_t k = 0; k < take_m; ++k) dst[op + k] = dst[mpos + k];
            op += take_m;
        }
    }
    return op >= stop_bytes;
}

}  // namespace warpdb
