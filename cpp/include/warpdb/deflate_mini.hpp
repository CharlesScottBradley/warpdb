#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace warpdb {
namespace deflate_mini {

constexpr size_t kDefaultMaxOutputBytes = 256ULL * 1024ULL * 1024ULL;

inline uint32_t crc32_ieee(const uint8_t* data, size_t len) {
    static constexpr auto kTable = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc = kTable[(crc ^ data[i]) & 0xFFU] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFU;
}

inline uint32_t adler32_calc(const uint8_t* data, size_t len) {
    constexpr uint32_t kMod = 65521U;
    uint32_t s1 = 1U;
    uint32_t s2 = 0U;
    for (size_t i = 0; i < len; ++i) {
        s1 = (s1 + data[i]) % kMod;
        s2 = (s2 + s1) % kMod;
    }
    return (s2 << 16) | s1;
}

struct BitReader {
    const uint8_t* src = nullptr;
    size_t len = 0;
    size_t pos = 0;
    uint64_t buf = 0;
    int bits = 0;

    inline void ensure(int n) {
        while (bits < n && pos < len) {
            buf |= static_cast<uint64_t>(src[pos++]) << bits;
            bits += 8;
        }
    }

    inline uint32_t read_bits(int n) {
        if (n == 0) return 0;
        if (n < 0 || n > 32) throw std::runtime_error("DEFLATE invalid bit count");
        ensure(n);
        if (bits < n) throw std::runtime_error("DEFLATE unexpected EOF");
        uint32_t v = static_cast<uint32_t>(buf & ((1ULL << n) - 1ULL));
        buf >>= n;
        bits -= n;
        return v;
    }

    inline void align_byte() {
        int drop = bits & 7;
        buf >>= drop;
        bits -= drop;
    }

    inline size_t remaining_aligned_bytes() const {
        return (len - pos) + static_cast<size_t>(bits / 8);
    }

    inline uint8_t read_aligned_u8() {
        if (bits >= 8) {
            uint8_t v = static_cast<uint8_t>(buf & 0xFFU);
            buf >>= 8;
            bits -= 8;
            return v;
        }
        if (pos >= len) throw std::runtime_error("DEFLATE stored EOF");
        return src[pos++];
    }

    inline uint16_t read_aligned_u16() {
        uint16_t lo = read_aligned_u8();
        uint16_t hi = read_aligned_u8();
        return static_cast<uint16_t>(lo | (hi << 8));
    }
};

struct HuffTable {
    static constexpr int kMaxBits = 15;
    std::array<uint16_t, kMaxBits + 1> count{};
    std::vector<uint16_t> symbols;

    void build(const uint8_t* lengths, size_t n, bool allow_empty = false) {
        count.fill(0);
        size_t total = 0;
        for (size_t i = 0; i < n; ++i) {
            if (lengths[i] > kMaxBits) throw std::runtime_error("DEFLATE invalid Huffman bit length");
            if (lengths[i] > 0) {
                ++count[lengths[i]];
                ++total;
            }
        }
        if (total == 0 && !allow_empty) {
            throw std::runtime_error("DEFLATE empty Huffman table");
        }
        // Reject oversubscribed canonical Huffman trees (Kraft sum > 1)
        int left = 1;
        for (int b = 1; b <= kMaxBits; ++b) {
            left = (left << 1) - static_cast<int>(count[b]);
            if (left < 0) throw std::runtime_error("DEFLATE oversubscribed Huffman table");
        }
        std::array<uint16_t, kMaxBits + 1> offs{};
        uint16_t cur = 0;
        for (int b = 1; b <= kMaxBits; ++b) {
            offs[b] = cur;
            cur = static_cast<uint16_t>(cur + count[b]);
        }
        symbols.assign(total, 0);
        for (size_t i = 0; i < n; ++i) {
            uint8_t l = lengths[i];
            if (l > 0) {
                symbols[offs[l]++] = static_cast<uint16_t>(i);
            }
        }
    }

    inline uint16_t decode(BitReader& br) const {
        if (symbols.empty()) throw std::runtime_error("DEFLATE decode on empty Huffman table");
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            code |= static_cast<int>(br.read_bits(1));
            int cnt = static_cast<int>(count[len]);
            if (code - cnt < first) {
                int sym_idx = index + (code - first);
                if (sym_idx < 0 || static_cast<size_t>(sym_idx) >= symbols.size()) {
                    throw std::runtime_error("DEFLATE Huffman symbol index out of range");
                }
                return symbols[static_cast<size_t>(sym_idx)];
            }
            index += cnt;
            first = (first + cnt) << 1;
            code <<= 1;
        }
        throw std::runtime_error("DEFLATE invalid Huffman code");
    }
};

inline void inflate_raw_stream(
    BitReader& br,
    std::vector<uint8_t>& dst,
    size_t max_output_bytes = kDefaultMaxOutputBytes) {
    static constexpr uint16_t kLenBase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static constexpr uint8_t kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static constexpr uint16_t kDistBase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static constexpr uint8_t kDistExtra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    static constexpr uint8_t kCodeLenOrder[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };

    if (dst.size() > max_output_bytes) {
        throw std::runtime_error("DEFLATE output exceeds maximum size limit");
    }
    const size_t stream_start = dst.size();

    HuffTable fixed_lit, fixed_dist;
    bool fixed_init = false;
    auto init_fixed = [&]() {
        if (fixed_init) return;
        uint8_t ll[288];
        for (int i = 0; i <= 143; ++i) ll[i] = 8;
        for (int i = 144; i <= 255; ++i) ll[i] = 9;
        for (int i = 256; i <= 279; ++i) ll[i] = 7;
        for (int i = 280; i <= 287; ++i) ll[i] = 8;
        fixed_lit.build(ll, 288);
        uint8_t dl[32];
        for (int i = 0; i < 32; ++i) dl[i] = 5;
        fixed_dist.build(dl, 32);
        fixed_init = true;
    };

    bool bfinal = false;
    while (!bfinal) {
        bfinal = (br.read_bits(1) != 0);
        uint32_t btype = br.read_bits(2);
        if (btype == 0) {
            br.align_byte();
            uint16_t len = br.read_aligned_u16();
            uint16_t nlen = br.read_aligned_u16();
            if (static_cast<uint16_t>(~len) != nlen) {
                throw std::runtime_error("DEFLATE stored block NLEN mismatch");
            }
            if (len > br.remaining_aligned_bytes()) {
                throw std::runtime_error("DEFLATE stored block truncated");
            }
            if (len > max_output_bytes - dst.size()) {
                throw std::runtime_error("DEFLATE output exceeds maximum size limit");
            }
            for (uint16_t i = 0; i < len; ++i) {
                dst.push_back(br.read_aligned_u8());
            }
        } else if (btype == 1 || btype == 2) {
            HuffTable dyn_lit, dyn_dist;
            const HuffTable* lit_t = nullptr;
            const HuffTable* dist_t = nullptr;
            if (btype == 1) {
                init_fixed();
                lit_t = &fixed_lit;
                dist_t = &fixed_dist;
            } else {
                uint32_t hlit = br.read_bits(5) + 257;
                uint32_t hdist = br.read_bits(5) + 1;
                uint32_t hclen = br.read_bits(4) + 4;
                if (hlit > 286 || hdist > 30) throw std::runtime_error("DEFLATE invalid dynamic table sizes");
                uint8_t cl_lens[19] = {};
                for (uint32_t i = 0; i < hclen; ++i) {
                    cl_lens[kCodeLenOrder[i]] = static_cast<uint8_t>(br.read_bits(3));
                }
                HuffTable cl_t;
                cl_t.build(cl_lens, 19);

                const size_t total_lens = static_cast<size_t>(hlit) + static_cast<size_t>(hdist);
                std::vector<uint8_t> lengths;
                lengths.reserve(total_lens);
                while (lengths.size() < total_lens) {
                    uint16_t sym = cl_t.decode(br);
                    if (sym < 16) {
                        lengths.push_back(static_cast<uint8_t>(sym));
                    } else if (sym == 16) {
                        if (lengths.empty()) throw std::runtime_error("DEFLATE repeat with empty history");
                        uint32_t rep = br.read_bits(2) + 3;
                        if (rep > total_lens - lengths.size()) throw std::runtime_error("DEFLATE code-length overrun");
                        uint8_t prev = lengths.back();
                        lengths.insert(lengths.end(), rep, prev);
                    } else if (sym == 17) {
                        uint32_t rep = br.read_bits(3) + 3;
                        if (rep > total_lens - lengths.size()) throw std::runtime_error("DEFLATE code-length overrun");
                        lengths.insert(lengths.end(), rep, 0);
                    } else if (sym == 18) {
                        uint32_t rep = br.read_bits(7) + 11;
                        if (rep > total_lens - lengths.size()) throw std::runtime_error("DEFLATE code-length overrun");
                        lengths.insert(lengths.end(), rep, 0);
                    } else {
                        throw std::runtime_error("DEFLATE invalid code-length symbol");
                    }
                }
                if (lengths.size() != total_lens) throw std::runtime_error("DEFLATE code-length overrun");
                if (lengths[256] == 0) throw std::runtime_error("DEFLATE missing end-of-block symbol");
                dyn_lit.build(lengths.data(), hlit);
                // RFC 1951 permits an empty distance table for literal-only blocks
                dyn_dist.build(lengths.data() + hlit, hdist, /*allow_empty=*/true);
                lit_t = &dyn_lit;
                dist_t = &dyn_dist;
            }

            for (;;) {
                uint16_t sym = lit_t->decode(br);
                if (sym < 256) {
                    if (dst.size() >= max_output_bytes) {
                        throw std::runtime_error("DEFLATE output exceeds maximum size limit");
                    }
                    dst.push_back(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else {
                    if (sym > 285) throw std::runtime_error("DEFLATE invalid length symbol");
                    uint32_t li = sym - 257;
                    uint32_t length = kLenBase[li] + br.read_bits(kLenExtra[li]);
                    uint16_t dsym = dist_t->decode(br);
                    if (dsym >= 30) throw std::runtime_error("DEFLATE invalid distance symbol");
                    uint32_t dist = kDistBase[dsym] + br.read_bits(kDistExtra[dsym]);
                    size_t produced = dst.size() - stream_start;
                    if (dist == 0 || dist > produced) {
                        throw std::runtime_error("DEFLATE invalid back-reference");
                    }
                    if (length > max_output_bytes - dst.size()) {
                        throw std::runtime_error("DEFLATE output exceeds maximum size limit");
                    }
                    size_t base = dst.size() - dist;
                    for (uint32_t k = 0; k < length; ++k) {
                        uint8_t b = dst[base + k];
                        dst.push_back(b);
                    }
                }
            }
        } else {
            throw std::runtime_error("DEFLATE invalid block type 3");
        }
    }
}

inline void gzip_decompress(
    const uint8_t* src,
    size_t src_len,
    std::vector<uint8_t>& dst,
    size_t max_output_bytes = kDefaultMaxOutputBytes) {
    if (!src && src_len > 0) throw std::runtime_error("GZIP null input buffer");
    dst.clear();
    size_t pos = 0;
    while (pos < src_len) {
        if (src_len - pos < 18) throw std::runtime_error("GZIP truncated header");
        if (src[pos] != 0x1FU || src[pos + 1] != 0x8BU) throw std::runtime_error("GZIP invalid magic");
        if (src[pos + 2] != 8U) throw std::runtime_error("GZIP unsupported compression method");
        uint8_t flg = src[pos + 3];
        if ((flg & 0xE0U) != 0U) throw std::runtime_error("GZIP reserved header flags set");
        pos += 10;
        if (flg & 0x04U) {
            if (src_len - pos < 2) throw std::runtime_error("GZIP truncated FEXTRA");
            uint16_t xlen = static_cast<uint16_t>(src[pos] | (src[pos + 1] << 8));
            pos += 2;
            if (xlen > src_len - pos) throw std::runtime_error("GZIP FEXTRA overflow");
            pos += xlen;
        }
        if (flg & 0x08U) {
            while (pos < src_len && src[pos] != 0) ++pos;
            if (pos >= src_len) throw std::runtime_error("GZIP unterminated FNAME");
            ++pos;
        }
        if (flg & 0x10U) {
            while (pos < src_len && src[pos] != 0) ++pos;
            if (pos >= src_len) throw std::runtime_error("GZIP unterminated FCOMMENT");
            ++pos;
        }
        if (flg & 0x02U) {
            if (src_len - pos < 2) throw std::runtime_error("GZIP truncated FHCRC");
            pos += 2;
        }

        size_t member_start = dst.size();
        BitReader br{src, src_len, pos, 0, 0};
        inflate_raw_stream(br, dst, max_output_bytes);
        br.align_byte();
        size_t rewind_bytes = static_cast<size_t>(br.bits / 8);
        if (rewind_bytes > br.pos) throw std::runtime_error("GZIP stream position underflow");
        pos = br.pos - rewind_bytes;
        if (src_len - pos < 8) throw std::runtime_error("GZIP truncated trailer");
        uint32_t expect_crc = 0;
        uint32_t expect_isize = 0;
        std::memcpy(&expect_crc, src + pos, 4);
        std::memcpy(&expect_isize, src + pos + 4, 4);
        pos += 8;

        size_t member_len = dst.size() - member_start;
        if (static_cast<uint32_t>(member_len & 0xFFFFFFFFULL) != expect_isize) {
            throw std::runtime_error("GZIP trailer ISIZE mismatch");
        }
        uint32_t actual_crc = crc32_ieee(dst.data() + member_start, member_len);
        if (actual_crc != expect_crc) {
            throw std::runtime_error("GZIP trailer CRC32 mismatch");
        }
    }
}

inline void zlib_decompress(
    const uint8_t* src,
    size_t src_len,
    std::vector<uint8_t>& dst,
    size_t max_output_bytes = kDefaultMaxOutputBytes) {
    if (!src && src_len > 0) throw std::runtime_error("ZLIB null input buffer");
    dst.clear();
    if (src_len < 6) throw std::runtime_error("ZLIB truncated stream");
    uint8_t cmf = src[0];
    uint8_t flg = src[1];
    if ((cmf & 0x0FU) != 8U || (cmf >> 4) > 7U || (((static_cast<uint16_t>(cmf) << 8) | flg) % 31U) != 0U) {
        throw std::runtime_error("ZLIB invalid header");
    }
    if ((flg & 0x20U) != 0U) {
        throw std::runtime_error("ZLIB preset dictionary (FDICT) is not supported");
    }
    BitReader br{src, src_len, 2, 0, 0};
    inflate_raw_stream(br, dst, max_output_bytes);
    br.align_byte();
    size_t rewind_bytes = static_cast<size_t>(br.bits / 8);
    if (rewind_bytes > br.pos) throw std::runtime_error("ZLIB stream position underflow");
    size_t pos = br.pos - rewind_bytes;
    if (src_len - pos < 4) throw std::runtime_error("ZLIB truncated Adler-32 trailer");
    uint32_t expect_adler = (static_cast<uint32_t>(src[pos]) << 24) |
                            (static_cast<uint32_t>(src[pos + 1]) << 16) |
                            (static_cast<uint32_t>(src[pos + 2]) << 8) |
                            static_cast<uint32_t>(src[pos + 3]);
    uint32_t actual_adler = adler32_calc(dst.data(), dst.size());
    if (actual_adler != expect_adler) {
        throw std::runtime_error("ZLIB trailer Adler-32 mismatch");
    }
}

}  // namespace deflate_mini
}  // namespace warpdb
