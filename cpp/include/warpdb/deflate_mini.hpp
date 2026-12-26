#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace warpdb {
namespace deflate_mini {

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

    void build(const uint8_t* lengths, size_t n) {
        count.fill(0);
        size_t total = 0;
        for (size_t i = 0; i < n; ++i) {
            if (lengths[i] > kMaxBits) throw std::runtime_error("DEFLATE invalid Huffman bit length");
            if (lengths[i] > 0) {
                ++count[lengths[i]];
                ++total;
            }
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
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            code |= static_cast<int>(br.read_bits(1));
            int cnt = count[len];
            if (code - cnt < first) {
                return symbols[static_cast<size_t>(index + (code - first))];
            }
            index += cnt;
            first = (first + cnt) << 1;
            code <<= 1;
        }
        throw std::runtime_error("DEFLATE invalid Huffman code");
    }
};

inline void inflate_raw_stream(BitReader& br, std::vector<uint8_t>& dst) {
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

                std::vector<uint8_t> lengths;
                lengths.reserve(hlit + hdist);
                while (lengths.size() < hlit + hdist) {
                    uint16_t sym = cl_t.decode(br);
                    if (sym < 16) {
                        lengths.push_back(static_cast<uint8_t>(sym));
                    } else if (sym == 16) {
                        if (lengths.empty()) throw std::runtime_error("DEFLATE repeat with empty history");
                        uint32_t rep = br.read_bits(2) + 3;
                        uint8_t prev = lengths.back();
                        for (uint32_t k = 0; k < rep; ++k) lengths.push_back(prev);
                    } else if (sym == 17) {
                        uint32_t rep = br.read_bits(3) + 3;
                        lengths.insert(lengths.end(), rep, 0);
                    } else if (sym == 18) {
                        uint32_t rep = br.read_bits(7) + 11;
                        lengths.insert(lengths.end(), rep, 0);
                    } else {
                        throw std::runtime_error("DEFLATE invalid code-length symbol");
                    }
                }
                if (lengths.size() != hlit + hdist) throw std::runtime_error("DEFLATE code-length overrun");
                dyn_lit.build(lengths.data(), hlit);
                dyn_dist.build(lengths.data() + hlit, hdist);
                lit_t = &dyn_lit;
                dist_t = &dyn_dist;
            }

            for (;;) {
                uint16_t sym = lit_t->decode(br);
                if (sym < 256) {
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
                    if (dist == 0 || dist > dst.size()) throw std::runtime_error("DEFLATE invalid back-reference");
                    size_t base = dst.size() - dist;
                    dst.reserve(dst.size() + length);
                    for (uint32_t k = 0; k < length; ++k) {
                        dst.push_back(dst[base + k]);
                    }
                }
            }
        } else {
            throw std::runtime_error("DEFLATE invalid block type 3");
        }
    }
}

inline void gzip_decompress(const uint8_t* src, size_t src_len, std::vector<uint8_t>& dst) {
    dst.clear();
    size_t pos = 0;
    while (pos < src_len) {
        if (pos + 18 > src_len) throw std::runtime_error("GZIP truncated header");
        if (src[pos] != 0x1FU || src[pos + 1] != 0x8BU) throw std::runtime_error("GZIP invalid magic");
        if (src[pos + 2] != 8U) throw std::runtime_error("GZIP unsupported compression method");
        uint8_t flg = src[pos + 3];
        pos += 10;
        if (flg & 0x04U) {
            if (pos + 2 > src_len) throw std::runtime_error("GZIP truncated FEXTRA");
            uint16_t xlen = static_cast<uint16_t>(src[pos] | (src[pos + 1] << 8));
            pos += 2 + xlen;
        }
        if (flg & 0x08U) {
            while (pos < src_len && src[pos] != 0) ++pos;
            ++pos;
        }
        if (flg & 0x10U) {
            while (pos < src_len && src[pos] != 0) ++pos;
            ++pos;
        }
        if (flg & 0x02U) pos += 2;
        if (pos > src_len) throw std::runtime_error("GZIP header overflow");

        BitReader br{src, src_len, pos, 0, 0};
        inflate_raw_stream(br, dst);
        br.align_byte();
        // Rewind unused whole bytes still buffered inside br.buf
        size_t rewind_bytes = static_cast<size_t>(br.bits / 8);
        pos = br.pos - rewind_bytes;
        if (pos + 8 > src_len) throw std::runtime_error("GZIP truncated trailer");
        pos += 8; // skip CRC32 + ISIZE
    }
}

inline void zlib_decompress(const uint8_t* src, size_t src_len, std::vector<uint8_t>& dst) {
    dst.clear();
    if (src_len < 6) throw std::runtime_error("ZLIB truncated stream");
    uint8_t cmf = src[0];
    uint8_t flg = src[1];
    if ((cmf & 0x0FU) != 8U || (((static_cast<uint16_t>(cmf) << 8) | flg) % 31U) != 0U) {
        throw std::runtime_error("ZLIB invalid header");
    }
    size_t pos = 2;
    if (flg & 0x20U) pos += 4;
    if (pos > src_len) throw std::runtime_error("ZLIB header overflow");
    BitReader br{src, src_len, pos, 0, 0};
    inflate_raw_stream(br, dst);
}

}  // namespace deflate_mini
}  // namespace warpdb
