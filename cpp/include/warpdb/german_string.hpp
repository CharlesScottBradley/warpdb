#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace warpdb {

// Umbra 16-byte German String (on-disk / mmap layout):
//   - len <= 12: all bytes live inline (first 4 bytes packed big-endian in `prefix`, bytes 4..len-1 in `inline_tail`)
//   - len > 12:  first 4 bytes packed big-endian in `prefix`, `offset` points into contiguous `col_X.blob.bin`
struct GermanString {
    uint32_t len = 0;
    uint32_t prefix = 0;
    union {
        char inline_tail[8];
        uint64_t offset;
    };

    GermanString() : len(0), prefix(0), offset(0) {}
};

static_assert(sizeof(GermanString) == 16, "GermanString must be exactly 16 bytes");

inline uint32_t gs_pack_prefix(const char* data, size_t len) {
    uint32_t p = 0;
    if (len >= 1) p |= static_cast<uint32_t>(static_cast<uint8_t>(data[0])) << 24;
    if (len >= 2) p |= static_cast<uint32_t>(static_cast<uint8_t>(data[1])) << 16;
    if (len >= 3) p |= static_cast<uint32_t>(static_cast<uint8_t>(data[2])) << 8;
    if (len >= 4) p |= static_cast<uint32_t>(static_cast<uint8_t>(data[3]));
    return p;
}

inline GermanString gs_encode(std::string_view sv, std::vector<char>& blob_out) {
    GermanString gs;
    gs.len = static_cast<uint32_t>(sv.size());
    gs.prefix = gs_pack_prefix(sv.data(), sv.size());
    if (sv.size() <= 12) {
        gs.offset = 0;
        if (sv.size() > 4) {
            std::memcpy(gs.inline_tail, sv.data() + 4, sv.size() - 4);
        }
    } else {
        gs.offset = static_cast<uint64_t>(blob_out.size());
        blob_out.insert(blob_out.end(), sv.data(), sv.data() + sv.size());
    }
    return gs;
}

inline std::string gs_decode(const GermanString& gs, const char* blob) {
    if (gs.len == 0) return {};
    if (gs.len <= 12) {
        std::string s(gs.len, '\0');
        uint32_t p = gs.prefix;
        if (gs.len >= 1) s[0] = static_cast<char>((p >> 24) & 0xFFU);
        if (gs.len >= 2) s[1] = static_cast<char>((p >> 16) & 0xFFU);
        if (gs.len >= 3) s[2] = static_cast<char>((p >> 8) & 0xFFU);
        if (gs.len >= 4) s[3] = static_cast<char>(p & 0xFFU);
        if (gs.len > 4) std::memcpy(&s[4], gs.inline_tail, gs.len - 4);
        return s;
    }
    return std::string(blob + gs.offset, gs.len);
}

// Compute [min_prefix, max_prefix] range for a LIKE prefix pattern (e.g., "prod_%").
// Returns false if pattern has leading wildcard or is empty.
inline bool gs_like_prefix_bounds(std::string_view pat, uint32_t& out_lo, uint32_t& out_hi) {
    size_t lit_len = 0;
    while (lit_len < pat.size() && pat[lit_len] != '%' && pat[lit_len] != '_') {
        ++lit_len;
    }
    if (lit_len == 0) return false;
    size_t k = (lit_len < 4) ? lit_len : 4;
    uint32_t lo = gs_pack_prefix(pat.data(), k);
    uint32_t hi = lo;
    if (k < 4) {
        uint32_t mask = (1U << ((4 - k) * 8)) - 1U;
        hi = lo | mask;
    }
    out_lo = lo;
    out_hi = hi;
    return true;
}

}  // namespace warpdb
