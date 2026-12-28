#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace warpdb {
namespace snappy_mini {

constexpr size_t kMaxSnappyBytes = 256ULL * 1024ULL * 1024ULL;

inline void decompress(const uint8_t* src, size_t src_len, std::vector<uint8_t>& dst, size_t max_bytes = kMaxSnappyBytes) {
    if (!src && src_len > 0) throw std::runtime_error("Snappy null input buffer");
    size_t pos = 0;
    uint64_t uncomp_len = 0;
    int shift = 0;
    bool got_len = false;
    while (pos < src_len) {
        uint8_t b = src[pos++];
        if (shift == 63 && (b & 0xFEU) != 0U) {
            throw std::runtime_error("Snappy varint overflow");
        }
        uncomp_len |= static_cast<uint64_t>(b & 0x7FU) << shift;
        if ((b & 0x80U) == 0) {
            got_len = true;
            break;
        }
        shift += 7;
        if (shift > 63) throw std::runtime_error("Snappy varint overflow");
    }
    if (!got_len) throw std::runtime_error("Snappy truncated uncompressed length");
    if (uncomp_len > max_bytes) {
        throw std::runtime_error("Snappy uncompressed length exceeds safety limit");
    }
    const size_t target_len = static_cast<size_t>(uncomp_len);
    dst.clear();
    // Cap initial reserve against input size to prevent tiny-input pre-allocation DoS
    size_t scaled_cap = (src_len <= (max_bytes / 16ULL)) ? (src_len * 16ULL) : max_bytes;
    size_t init_reserve = std::min<size_t>(target_len, std::max<size_t>(scaled_cap, 4096ULL));
    dst.reserve(init_reserve);

    while (pos < src_len) {
        uint8_t tag = src[pos++];
        uint8_t typ = tag & 0x03U;
        if (typ == 0) {
            uint64_t len = (tag >> 2) & 0x3FU;
            if (len < 60) {
                len += 1;
            } else {
                uint32_t extra = static_cast<uint32_t>(len - 59);
                if (extra > src_len - pos) throw std::runtime_error("Snappy literal EOF");
                len = 0;
                for (uint32_t k = 0; k < extra; ++k) {
                    len |= static_cast<uint64_t>(src[pos++]) << (8U * k);
                }
                len += 1;
            }
            if (len > src_len - pos || len > target_len - dst.size()) {
                throw std::runtime_error("Snappy literal copy EOF or size limit exceeded");
            }
            dst.insert(dst.end(), src + pos, src + pos + static_cast<size_t>(len));
            pos += static_cast<size_t>(len);
        } else {
            uint32_t len = 0;
            uint32_t off = 0;
            if (typ == 1) {
                if (pos >= src_len) throw std::runtime_error("Snappy copy1 EOF");
                len = ((tag >> 2) & 0x07U) + 4;
                off = (static_cast<uint32_t>(tag & 0xE0U) << 3) | src[pos++];
            } else if (typ == 2) {
                if (src_len - pos < 2) throw std::runtime_error("Snappy copy2 EOF");
                len = ((tag >> 2) & 0x3FU) + 1;
                off = static_cast<uint32_t>(src[pos]) | (static_cast<uint32_t>(src[pos + 1]) << 8);
                pos += 2;
            } else {
                if (src_len - pos < 4) throw std::runtime_error("Snappy copy4 EOF");
                len = ((tag >> 2) & 0x3FU) + 1;
                off = static_cast<uint32_t>(src[pos]) | (static_cast<uint32_t>(src[pos + 1]) << 8) |
                      (static_cast<uint32_t>(src[pos + 2]) << 16) | (static_cast<uint32_t>(src[pos + 3]) << 24);
                pos += 4;
            }
            if (off == 0 || off > dst.size()) throw std::runtime_error("Snappy invalid back-reference");
            if (len > target_len - dst.size()) throw std::runtime_error("Snappy output exceeds declared uncompressed length");
            size_t base = dst.size() - off;
            for (uint32_t k = 0; k < len; ++k) {
                uint8_t b = dst[base + k];
                dst.push_back(b);
            }
        }
    }
    if (dst.size() != target_len) {
        throw std::runtime_error("Snappy truncated stream (decoded size does not match header)");
    }
}

}  // namespace snappy_mini
}  // namespace warpdb
