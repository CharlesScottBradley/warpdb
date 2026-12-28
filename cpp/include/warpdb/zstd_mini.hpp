#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace warpdb {
namespace zstd_mini {

// Pure-C++23 RFC-8878 Zstandard frame decompressor (zero external dependencies, zero dlopen).
// Supports raw/RLE/compressed blocks, Huffman (direct + FSE weights, 1 & 4 streams, treeless),
// FSE predefined/RLE/compressed/repeat tables for LL/OF/ML, repeat offsets 1/2/3, and skippable frames.

struct FseEntry {
    uint16_t baseline = 0;
    uint8_t symbol = 0;
    uint8_t num_bits = 0;
};

struct FseTable {
    std::vector<FseEntry> entries;
    uint8_t accuracy_log = 0;
    bool valid = false;

    void build_rle(uint8_t sym) {
        accuracy_log = 0;
        entries.resize(1);
        entries[0] = FseEntry{0, sym, 0};
        valid = true;
    }

    void build_from_norm(const int16_t* norm, size_t num_syms, uint8_t alog) {
        if (alog > 9) throw std::runtime_error("ZSTD FSE accuracy_log > 9");
        if (num_syms == 0 || num_syms > 256) throw std::runtime_error("ZSTD FSE invalid symbol count");
        accuracy_log = alog;
        uint32_t table_size = 1U << alog;
        uint32_t table_mask = table_size - 1U;
        uint32_t step = (table_size >> 1) + (table_size >> 3) + 3U;

        uint32_t norm_sum = 0;
        for (size_t s = 0; s < num_syms; ++s) {
            if (norm[s] < -1) throw std::runtime_error("ZSTD FSE invalid negative probability");
            norm_sum += (norm[s] == -1) ? 1U : static_cast<uint32_t>(norm[s]);
        }
        if (norm_sum != table_size) throw std::runtime_error("ZSTD FSE normalized sum mismatch");

        entries.assign(table_size, FseEntry{});
        std::vector<uint16_t> sym_next(num_syms, 0);
        uint32_t high_threshold = table_size - 1U;

        for (size_t s = 0; s < num_syms; ++s) {
            if (norm[s] == -1) {
                entries[high_threshold].symbol = static_cast<uint8_t>(s);
                --high_threshold;
                sym_next[s] = 1;
            } else if (norm[s] > 0) {
                sym_next[s] = static_cast<uint16_t>(norm[s]);
            }
        }

        uint32_t pos = 0;
        for (size_t s = 0; s < num_syms; ++s) {
            if (norm[s] <= 0) continue;
            for (int i = 0; i < norm[s]; ++i) {
                entries[pos].symbol = static_cast<uint8_t>(s);
                do {
                    pos = (pos + step) & table_mask;
                } while (pos > high_threshold);
            }
        }
        if (pos != 0) throw std::runtime_error("ZSTD FSE table spread mismatch");

        for (uint32_t i = 0; i < table_size; ++i) {
            uint8_t sym = entries[i].symbol;
            uint16_t next_state = sym_next[sym]++;
            if (next_state == 0) throw std::runtime_error("ZSTD FSE zero next state");
            uint8_t high_bit = 0;
            uint16_t tmp = next_state;
            while (tmp > 1) { tmp >>= 1; ++high_bit; }
            if (high_bit > alog) throw std::runtime_error("ZSTD FSE state bit-width overflow");
            uint8_t nb = static_cast<uint8_t>(alog - high_bit);
            uint32_t shifted = static_cast<uint32_t>(next_state) << nb;
            if (shifted < table_size) throw std::runtime_error("ZSTD FSE baseline underflow");
            entries[i].num_bits = nb;
            entries[i].baseline = static_cast<uint16_t>(shifted - table_size);
        }
        valid = true;
    }
};

struct RevBitReader {
    const uint8_t* base = nullptr;
    size_t byte_pos = 0; // index of next unread byte (reading backwards)
    uint64_t bit_buf = 0;
    int bits_left = 0;

    void init(const uint8_t* data, size_t size) {
        if (size == 0) throw std::runtime_error("ZSTD empty reverse bitstream");
        uint8_t last = data[size - 1];
        if (last == 0) throw std::runtime_error("ZSTD missing sentinel bit");
        base = data;
        byte_pos = size - 1;
        int high = 7;
        while (((last >> high) & 1U) == 0) --high;
        // bits below sentinel bit (0 .. high-1) are valid
        bit_buf = static_cast<uint64_t>(last & ((1U << high) - 1U));
        bits_left = high;
        refill();
    }

    inline void refill() {
        while (bits_left <= 56 && byte_pos > 0) {
            --byte_pos;
            bit_buf = (bit_buf << 8) | static_cast<uint64_t>(base[byte_pos]);
            bits_left += 8;
        }
    }

    inline uint32_t read_bits(int n) {
        if (n == 0) return 0;
        if (n < 0 || n > 32) throw std::runtime_error("ZSTD invalid bit count");
        if (bits_left < n) refill();
        if (bits_left < n) {
            throw std::runtime_error("ZSTD reverse bitstream underflow");
        }
        bits_left -= n;
        uint64_t mask = (n == 32) ? 0xFFFFFFFFULL : ((1ULL << n) - 1ULL);
        return static_cast<uint32_t>((bit_buf >> bits_left) & mask);
    }

    inline uint32_t peek_bits(int n) {
        if (n == 0) return 0;
        if (n < 0 || n > 16) throw std::runtime_error("ZSTD invalid peek bit count");
        if (bits_left < n) refill();
        uint64_t mask = (1ULL << n) - 1ULL;
        if (bits_left >= n) {
            return static_cast<uint32_t>((bit_buf >> (bits_left - n)) & mask);
        }
        int missing = n - bits_left;
        uint64_t v = (bits_left > 0) ? (bit_buf << missing) : 0ULL;
        return static_cast<uint32_t>(v & mask);
    }

    inline void consume_bits(int n) {
        if (n == 0) return;
        if (n < 0 || n > 32) throw std::runtime_error("ZSTD invalid consume bit count");
        if (bits_left < n) refill();
        if (bits_left < n) {
            throw std::runtime_error("ZSTD Huffman bitstream underflow");
        }
        bits_left -= n;
    }

    inline bool empty() const {
        return byte_pos == 0 && bits_left == 0;
    }
};

struct HuffEntry {
    uint8_t symbol = 0;
    uint8_t num_bits = 0;
};

struct HuffTable {
    std::vector<HuffEntry> entries;
    uint8_t max_bits = 0;
    bool valid = false;

    void build_from_weights(const uint8_t* weights, size_t n_syms) {
        if (n_syms == 0 || n_syms > 255) throw std::runtime_error("ZSTD invalid Huffman symbol count");
        uint32_t weight_sum = 0;
        uint8_t max_w = 0;
        for (size_t i = 0; i < n_syms; ++i) {
            if (weights[i] > 11) throw std::runtime_error("ZSTD Huffman weight > 11");
            if (weights[i] > 0) {
                weight_sum += 1U << (weights[i] - 1U);
                if (weights[i] > max_w) max_w = weights[i];
            }
        }
        if (weight_sum == 0) throw std::runtime_error("ZSTD empty Huffman weights");
        uint8_t mb = 0;
        while ((1U << mb) <= weight_sum) ++mb;
        if (mb > 11) throw std::runtime_error("ZSTD Huffman max_bits > 11");
        uint32_t rem = (1U << mb) - weight_sum;
        if (rem == 0 || (rem & (rem - 1U)) != 0U) throw std::runtime_error("ZSTD Huffman last weight not power of 2");
        uint8_t last_w = 1;
        while ((1U << (last_w - 1U)) < rem) ++last_w;
        if (last_w > mb || last_w > 11) throw std::runtime_error("ZSTD Huffman invalid last weight");

        std::vector<uint8_t> all_w(n_syms + 1);
        std::memcpy(all_w.data(), weights, n_syms);
        all_w[n_syms] = last_w;

        max_bits = mb;
        uint32_t tsize = 1U << mb;
        entries.assign(tsize, HuffEntry{});

        std::array<uint32_t, 13> rank_cnt{};
        for (uint8_t w : all_w) ++rank_cnt[w];

        std::array<uint32_t, 13> rank_idx{};
        uint32_t cur = 0;
        for (int w = 1; w <= mb; ++w) {
            rank_idx[w] = cur;
            cur += rank_cnt[w] * (1U << (w - 1));
        }
        if (cur != tsize) throw std::runtime_error("ZSTD Huffman table fill mismatch");

        for (size_t sym = 0; sym < all_w.size(); ++sym) {
            uint8_t w = all_w[sym];
            if (w == 0) continue;
            uint8_t nb = static_cast<uint8_t>(mb + 1 - w);
            uint32_t span = 1U << (w - 1);
            uint32_t base = rank_idx[w];
            rank_idx[w] += span;
            for (uint32_t k = 0; k < span; ++k) {
                entries[base + k] = HuffEntry{static_cast<uint8_t>(sym), nb};
            }
        }
        valid = true;
    }

    void decode_stream(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out, size_t expected_out) const {
        if (expected_out == 0) {
            if (src_len != 0) throw std::runtime_error("ZSTD non-empty Huffman stream for zero output");
            return;
        }
        RevBitReader br;
        br.init(src, src_len);
        size_t start_sz = out.size();
        while (out.size() - start_sz < expected_out) {
            if (br.empty()) throw std::runtime_error("ZSTD Huffman stream truncated");
            uint32_t code = br.peek_bits(max_bits);
            const auto& e = entries[code];
            if (e.num_bits == 0) throw std::runtime_error("ZSTD corrupt Huffman table entry");
            br.consume_bits(e.num_bits);
            out.push_back(e.symbol);
        }
        if (!br.empty()) {
            throw std::runtime_error("ZSTD Huffman stream trailing bits");
        }
    }
};

// Decode RFC-8878 FSE distribution table header (forward LSB bitstream)
inline size_t read_fse_table_header(
    const uint8_t* src,
    size_t src_len,
    uint8_t max_log,
    size_t max_sym,
    FseTable& out_table) {
    if (src_len == 0) throw std::runtime_error("ZSTD empty FSE header");
    size_t pos = 0;
    uint64_t bitbuf = 0;
    int bits = 0;
    auto refill = [&]() {
        while (bits <= 56 && pos < src_len) {
            bitbuf |= static_cast<uint64_t>(src[pos++]) << bits;
            bits += 8;
        }
    };
    auto read_b = [&](int n) -> uint32_t {
        if (bits < n) refill();
        if (bits < n) throw std::runtime_error("ZSTD FSE header EOF");
        uint32_t v = static_cast<uint32_t>(bitbuf & ((1ULL << n) - 1ULL));
        bitbuf >>= n;
        bits -= n;
        return v;
    };

    uint8_t alog = static_cast<uint8_t>(read_b(4) + 5);
    if (alog > max_log) throw std::runtime_error("ZSTD FSE accuracy_log exceeds max");

    int32_t remaining = (1 << alog) + 1;
    int32_t threshold = 1 << alog;
    int nb_bits = alog + 1;
    std::vector<int16_t> norm(max_sym + 1, 0);
    size_t sym = 0;
    bool prev_zero = false;

    while (remaining > 1 && sym <= max_sym) {
        if (prev_zero) {
            size_t n0 = sym;
            for (;;) {
                uint32_t rep = read_b(2);
                n0 += rep;
                if (rep < 3) break;
            }
            sym = n0;
            if (sym > max_sym) break;
        }
        int32_t max_v = (2 * threshold - 1) - remaining;
        if (nb_bits <= 0 || threshold <= 0) throw std::runtime_error("ZSTD corrupt FSE header state");
        if (bits < nb_bits) refill();
        if (bits < nb_bits - 1) throw std::runtime_error("ZSTD FSE header EOF");
        uint32_t small_mask = (1U << (nb_bits - 1)) - 1U;
        int32_t count_val = 0;
        uint32_t low = static_cast<uint32_t>(bitbuf & small_mask);
        if (static_cast<int32_t>(low) < max_v) {
            count_val = static_cast<int32_t>(low);
            bitbuf >>= (nb_bits - 1);
            bits -= (nb_bits - 1);
        } else {
            if (bits < nb_bits) throw std::runtime_error("ZSTD FSE header EOF");
            uint32_t full = static_cast<uint32_t>(bitbuf & ((1U << nb_bits) - 1U));
            bitbuf >>= nb_bits;
            bits -= nb_bits;
            count_val = static_cast<int32_t>(full);
            if (count_val >= threshold) count_val -= max_v;
        }
        count_val -= 1;
        int32_t mag = (count_val < 0) ? -count_val : count_val;
        if (mag > remaining) throw std::runtime_error("ZSTD FSE distribution underflow");
        remaining -= mag;
        norm[sym++] = static_cast<int16_t>(count_val);
        prev_zero = (count_val == 0);
        while (remaining < threshold && threshold > 1) {
            --nb_bits;
            threshold >>= 1;
        }
    }
    if (remaining != 1) throw std::runtime_error("ZSTD FSE distribution sum mismatch");

    out_table.build_from_norm(norm.data(), sym, alog);
    // Align to next whole byte boundary
    size_t unused_bytes = static_cast<size_t>(bits / 8);
    return pos - unused_bytes;
}

inline void build_predefined_ll(FseTable& t) {
    static constexpr int16_t kLL[36] = {
        4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1,
        2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1,
        -1, -1, -1, -1
    };
    t.build_from_norm(kLL, 36, 6);
}

inline void build_predefined_of(FseTable& t) {
    static constexpr int16_t kOF[29] = {
        1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1,
        1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1
    };
    t.build_from_norm(kOF, 29, 5);
}

inline void build_predefined_ml(FseTable& t) {
    static constexpr int16_t kML[53] = {
        1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1,
        1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
        1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1,
        -1, -1, -1, -1, -1
    };
    t.build_from_norm(kML, 53, 6);
}

inline size_t decode_huff_tree_desc(const uint8_t* src, size_t src_len, HuffTable& huff) {
    if (src_len == 0) throw std::runtime_error("ZSTD empty Huffman tree description");
    uint8_t hb = src[0];
    std::vector<uint8_t> weights;
    size_t consumed = 1;

    if (hb >= 128) {
        size_t nw = static_cast<size_t>(hb) - 127U;
        size_t nbytes = (nw + 1) / 2;
        if (1 + nbytes > src_len) throw std::runtime_error("ZSTD direct Huffman weights EOF");
        weights.resize(nw);
        for (size_t i = 0; i < nw; ++i) {
            uint8_t b = src[1 + (i >> 1)];
            weights[i] = ((i & 1U) == 0) ? static_cast<uint8_t>(b >> 4) : static_cast<uint8_t>(b & 0x0FU);
        }
        consumed = 1 + nbytes;
    } else {
        size_t comp_sz = hb;
        if (1 + comp_sz > src_len) throw std::runtime_error("ZSTD FSE Huffman weights EOF");
        FseTable wt_fse;
        size_t hdr_sz = read_fse_table_header(src + 1, comp_sz, 6, 12, wt_fse);
        if (hdr_sz >= comp_sz) throw std::runtime_error("ZSTD FSE Huffman weights stream empty");
        RevBitReader br;
        br.init(src + 1 + hdr_sz, comp_sz - hdr_sz);
        uint32_t st1 = br.read_bits(wt_fse.accuracy_log);
        uint32_t st2 = br.read_bits(wt_fse.accuracy_log);
        weights.reserve(256);
        for (;;) {
            if (st1 >= wt_fse.entries.size() || st2 >= wt_fse.entries.size()) {
                throw std::runtime_error("ZSTD Huffman weights FSE state out of range");
            }
            const auto& e1 = wt_fse.entries[st1];
            if (weights.size() >= 255) throw std::runtime_error("ZSTD too many Huffman weights");
            weights.push_back(e1.symbol);
            br.refill();
            if (br.byte_pos == 0 && br.bits_left < e1.num_bits) {
                if (weights.size() >= 255) throw std::runtime_error("ZSTD too many Huffman weights");
                weights.push_back(wt_fse.entries[st2].symbol);
                break;
            }
            st1 = e1.baseline + br.read_bits(e1.num_bits);
            if (st1 >= wt_fse.entries.size()) {
                throw std::runtime_error("ZSTD Huffman weights FSE state out of range");
            }

            const auto& e2 = wt_fse.entries[st2];
            if (weights.size() >= 255) throw std::runtime_error("ZSTD too many Huffman weights");
            weights.push_back(e2.symbol);
            br.refill();
            if (br.byte_pos == 0 && br.bits_left < e2.num_bits) {
                if (weights.size() >= 255) throw std::runtime_error("ZSTD too many Huffman weights");
                weights.push_back(wt_fse.entries[st1].symbol);
                break;
            }
            st2 = e2.baseline + br.read_bits(e2.num_bits);
        }
        consumed = 1 + comp_sz;
    }

    huff.build_from_weights(weights.data(), weights.size());
    return consumed;
}

inline uint64_t rotl64(uint64_t x, int r) {
    return (x << r) | (x >> (64 - r));
}

inline uint64_t xxh64_round(uint64_t acc, uint64_t input) {
    constexpr uint64_t kP1 = 0x9E3779B185EBCA87ULL;
    constexpr uint64_t kP2 = 0xC2B2AE3D27D4EB4FULL;
    acc += input * kP2;
    acc = rotl64(acc, 31);
    acc *= kP1;
    return acc;
}

inline uint64_t xxh64_merge_round(uint64_t acc, uint64_t val) {
    constexpr uint64_t kP1 = 0x9E3779B185EBCA87ULL;
    constexpr uint64_t kP4 = 0x85EBCA77C2B2AE63ULL;
    val = xxh64_round(0, val);
    acc ^= val;
    acc = acc * kP1 + kP4;
    return acc;
}

inline uint64_t xxh64(const uint8_t* data, size_t len, uint64_t seed = 0) {
    constexpr uint64_t kP1 = 0x9E3779B185EBCA87ULL;
    constexpr uint64_t kP2 = 0xC2B2AE3D27D4EB4FULL;
    constexpr uint64_t kP3 = 0x165667B19E3779F9ULL;
    constexpr uint64_t kP4 = 0x85EBCA77C2B2AE63ULL;
    constexpr uint64_t kP5 = 0x27D4EB2F165667C5ULL;

    uint64_t h64 = 0;
    size_t pos = 0;
    if (len >= 32) {
        uint64_t v1 = seed + kP1 + kP2;
        uint64_t v2 = seed + kP2;
        uint64_t v3 = seed;
        uint64_t v4 = seed - kP1;
        while (pos + 32 <= len) {
            uint64_t k1 = 0, k2 = 0, k3 = 0, k4 = 0;
            std::memcpy(&k1, data + pos, 8);
            std::memcpy(&k2, data + pos + 8, 8);
            std::memcpy(&k3, data + pos + 16, 8);
            std::memcpy(&k4, data + pos + 24, 8);
            v1 = xxh64_round(v1, k1);
            v2 = xxh64_round(v2, k2);
            v3 = xxh64_round(v3, k3);
            v4 = xxh64_round(v4, k4);
            pos += 32;
        }
        h64 = rotl64(v1, 1) + rotl64(v2, 7) + rotl64(v3, 12) + rotl64(v4, 18);
        h64 = xxh64_merge_round(h64, v1);
        h64 = xxh64_merge_round(h64, v2);
        h64 = xxh64_merge_round(h64, v3);
        h64 = xxh64_merge_round(h64, v4);
    } else {
        h64 = seed + kP5;
    }
    h64 += static_cast<uint64_t>(len);
    while (pos + 8 <= len) {
        uint64_t k1 = 0;
        std::memcpy(&k1, data + pos, 8);
        k1 = xxh64_round(0, k1);
        h64 ^= k1;
        h64 = rotl64(h64, 27) * kP1 + kP4;
        pos += 8;
    }
    if (pos + 4 <= len) {
        uint32_t k1 = 0;
        std::memcpy(&k1, data + pos, 4);
        h64 ^= static_cast<uint64_t>(k1) * kP1;
        h64 = rotl64(h64, 23) * kP2 + kP3;
        pos += 4;
    }
    while (pos < len) {
        h64 ^= static_cast<uint64_t>(data[pos]) * kP5;
        h64 = rotl64(h64, 11) * kP1;
        ++pos;
    }
    h64 ^= h64 >> 33;
    h64 *= kP2;
    h64 ^= h64 >> 29;
    h64 *= kP3;
    h64 ^= h64 >> 32;
    return h64;
}

inline void decompress(
    const uint8_t* src,
    size_t src_len,
    std::vector<uint8_t>& dst,
    size_t max_output_bytes = 256ULL * 1024ULL * 1024ULL) {
    static constexpr uint32_t kLLBase[36] = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
        16, 18, 20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024, 2048, 4096,
        8192, 16384, 32768, 65536
    };
    static constexpr uint8_t kLLBits[36] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        1, 1, 1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12,
        13, 14, 15, 16
    };
    static constexpr uint32_t kMLBase[53] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18,
        19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34,
        35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051,
        4099, 8195, 16387, 32771, 65539
    };
    static constexpr uint8_t kMLBits[53] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11,
        12, 13, 14, 15, 16
    };

    if (!src && src_len > 0) throw std::runtime_error("ZSTD null input buffer");
    dst.clear();
    size_t pos = 0;

    while (pos < src_len) {
        if (src_len - pos < 4) throw std::runtime_error("ZSTD truncated magic");
        uint32_t magic = 0;
        std::memcpy(&magic, src + pos, 4);
        pos += 4;

        // Skippable frame
        if ((magic & 0xFFFFFFF0U) == 0x184D2A50U) {
            if (src_len - pos < 4) throw std::runtime_error("ZSTD truncated skippable frame");
            uint32_t fsz = 0;
            std::memcpy(&fsz, src + pos, 4);
            pos += 4;
            if (fsz > src_len - pos) throw std::runtime_error("ZSTD skippable frame overflow");
            pos += fsz;
            continue;
        }
        if (magic != 0xFD2FB528U) throw std::runtime_error("ZSTD invalid frame magic");
        if (pos >= src_len) throw std::runtime_error("ZSTD truncated frame header");

        uint8_t fhd = src[pos++];
        if (((fhd >> 3) & 1U) != 0U) throw std::runtime_error("ZSTD reserved frame header bit set");
        uint8_t fcs_flag = (fhd >> 6) & 3U;
        bool single_seg = ((fhd >> 5) & 1U) != 0U;
        bool has_checksum = ((fhd >> 2) & 1U) != 0U;
        uint8_t dict_id_flag = fhd & 3U;

        uint64_t window_size = 0;
        if (!single_seg) {
            if (pos >= src_len) throw std::runtime_error("ZSTD truncated window descriptor");
            uint8_t wd = src[pos++];
            uint32_t exp = wd >> 3;
            uint32_t mant = wd & 7U;
            uint64_t wbase = 1ULL << (10U + exp);
            window_size = wbase + (wbase >> 3) * mant;
            constexpr uint64_t kMaxWindowBytes = 512ULL * 1024ULL * 1024ULL;
            if (window_size > kMaxWindowBytes) {
                throw std::runtime_error("ZSTD window size exceeds safety limit");
            }
        }
        static constexpr size_t kDictBytes[4] = {0, 1, 2, 4};
        if (dict_id_flag != 0) {
            size_t db = kDictBytes[dict_id_flag];
            if (src_len - pos < db) throw std::runtime_error("ZSTD truncated dict_id");
            uint32_t did = 0;
            for (size_t k = 0; k < db; ++k) did |= static_cast<uint32_t>(src[pos++]) << (8U * k);
            if (did != 0) throw std::runtime_error("ZSTD custom dictionaries are not supported");
        }

        bool has_fcs = false;
        uint64_t expected_fcs = 0;
        if (fcs_flag == 0 && single_seg) {
            if (src_len - pos < 1) throw std::runtime_error("ZSTD truncated FCS1");
            expected_fcs = src[pos++];
            has_fcs = true;
        } else if (fcs_flag == 1) {
            if (src_len - pos < 2) throw std::runtime_error("ZSTD truncated FCS2");
            uint16_t fcs = 0; std::memcpy(&fcs, src + pos, 2); pos += 2;
            expected_fcs = static_cast<uint64_t>(fcs) + 256ULL;
            has_fcs = true;
        } else if (fcs_flag == 2) {
            if (src_len - pos < 4) throw std::runtime_error("ZSTD truncated FCS4");
            uint32_t fcs = 0; std::memcpy(&fcs, src + pos, 4); pos += 4;
            expected_fcs = fcs;
            has_fcs = true;
        } else if (fcs_flag == 3) {
            if (src_len - pos < 8) throw std::runtime_error("ZSTD truncated FCS8");
            uint64_t fcs = 0; std::memcpy(&fcs, src + pos, 8); pos += 8;
            expected_fcs = fcs;
            has_fcs = true;
        }
        if (single_seg) {
            window_size = expected_fcs;
        }
        if (has_fcs) {
            if (expected_fcs > max_output_bytes - dst.size()) {
                throw std::runtime_error("ZSTD output exceeds safety limit");
            }
            // Cap initial pre-reserve against input size to prevent tiny-input OOM DoS
            size_t scaled_cap = (src_len <= (max_output_bytes / 16ULL)) ? (src_len * 16ULL) : max_output_bytes;
            size_t init_res = std::min<size_t>(static_cast<size_t>(expected_fcs), std::max<size_t>(scaled_cap, 4096ULL));
            dst.reserve(dst.size() + init_res);
        }
        const size_t block_max_size = static_cast<size_t>(std::min<uint64_t>(131072ULL, window_size));
        const size_t frame_start = dst.size();

        HuffTable huff;
        FseTable ll_tab, of_tab, ml_tab;
        uint32_t rep[3] = {1, 4, 8};
        std::vector<uint8_t> lits;

        bool last_block = false;
        while (!last_block) {
            if (src_len - pos < 3) throw std::runtime_error("ZSTD truncated block header");
            uint32_t bh = static_cast<uint32_t>(src[pos]) |
                          (static_cast<uint32_t>(src[pos + 1]) << 8) |
                          (static_cast<uint32_t>(src[pos + 2]) << 16);
            pos += 3;
            last_block = (bh & 1U) != 0U;
            uint32_t btype = (bh >> 1) & 3U;
            uint32_t bsize = bh >> 3;

            if (btype == 0) {
                if (bsize > block_max_size) throw std::runtime_error("ZSTD raw block exceeds block maximum size");
                if (bsize > src_len - pos) throw std::runtime_error("ZSTD raw block EOF");
                if (bsize > max_output_bytes - dst.size()) throw std::runtime_error("ZSTD raw block exceeds output limit");
                dst.insert(dst.end(), src + pos, src + pos + bsize);
                pos += bsize;
            } else if (btype == 1) {
                if (bsize > block_max_size) throw std::runtime_error("ZSTD RLE block exceeds block maximum size");
                if (pos >= src_len) throw std::runtime_error("ZSTD RLE block EOF");
                if (bsize > max_output_bytes - dst.size()) throw std::runtime_error("ZSTD RLE block exceeds output limit");
                uint8_t v = src[pos++];
                dst.insert(dst.end(), bsize, v);
            } else if (btype == 2) {
                if (bsize > 131072U) throw std::runtime_error("ZSTD compressed block exceeds 128 KiB limit");
                if (bsize > src_len - pos) throw std::runtime_error("ZSTD compressed block EOF");
                const uint8_t* blk = src + pos;
                const uint8_t* blk_end = blk + bsize;
                pos += bsize;
                const uint8_t* p = blk;
                const size_t block_start = dst.size();

                // 1. Literals section
                if (p >= blk_end) throw std::runtime_error("ZSTD empty compressed block");
                uint8_t lhdr = p[0];
                uint8_t ltype = lhdr & 3U;
                uint8_t sfmt = (lhdr >> 2) & 3U;
                lits.clear();

                if (ltype == 0 || ltype == 1) {
                    size_t rsz = 0;
                    if (sfmt == 0 || sfmt == 2) {
                        rsz = lhdr >> 3;
                        p += 1;
                    } else if (sfmt == 1) {
                        if (blk_end - p < 2) throw std::runtime_error("ZSTD lit hdr2 EOF");
                        uint16_t u = static_cast<uint16_t>(p[0] | (p[1] << 8));
                        rsz = u >> 4;
                        p += 2;
                    } else {
                        if (blk_end - p < 3) throw std::runtime_error("ZSTD lit hdr3 EOF");
                        uint32_t u = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16);
                        rsz = u >> 4;
                        p += 3;
                    }
                    if (rsz > block_max_size) throw std::runtime_error("ZSTD literals exceed block maximum size");
                    if (ltype == 0) {
                        if (rsz > static_cast<size_t>(blk_end - p)) throw std::runtime_error("ZSTD raw literals EOF");
                        if (rsz > max_output_bytes) throw std::runtime_error("ZSTD raw literals exceed output limit");
                        lits.assign(p, p + rsz);
                        p += rsz;
                    } else {
                        if (p >= blk_end) throw std::runtime_error("ZSTD RLE literal EOF");
                        if (rsz > max_output_bytes) throw std::runtime_error("ZSTD RLE literals exceed output limit");
                        lits.assign(rsz, *p++);
                    }
                } else {
                    // Compressed (2) or Treeless (3) Huffman literals
                    bool four_streams = (sfmt != 0);
                    size_t rsz = 0, csz = 0;
                    if (sfmt == 0 || sfmt == 1) {
                        if (blk_end - p < 3) throw std::runtime_error("ZSTD huff lit hdr3 EOF");
                        uint32_t u = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16);
                        rsz = (u >> 4) & 0x3FFU;
                        csz = (u >> 14) & 0x3FFU;
                        p += 3;
                    } else if (sfmt == 2) {
                        if (blk_end - p < 4) throw std::runtime_error("ZSTD huff lit hdr4 EOF");
                        uint32_t u = 0; std::memcpy(&u, p, 4);
                        rsz = (u >> 4) & 0x3FFFU;
                        csz = (u >> 18) & 0x3FFFU;
                        p += 4;
                    } else {
                        if (blk_end - p < 5) throw std::runtime_error("ZSTD huff lit hdr5 EOF");
                        uint64_t u = static_cast<uint64_t>(p[0]) | (static_cast<uint64_t>(p[1]) << 8) |
                                     (static_cast<uint64_t>(p[2]) << 16) | (static_cast<uint64_t>(p[3]) << 24) |
                                     (static_cast<uint64_t>(p[4]) << 32);
                        rsz = static_cast<size_t>((u >> 4) & 0x3FFFFULL);
                        csz = static_cast<size_t>((u >> 22) & 0x3FFFFULL);
                        p += 5;
                    }
                    if (rsz > block_max_size) throw std::runtime_error("ZSTD Huffman literals exceed block maximum size");
                    if (csz > static_cast<size_t>(blk_end - p)) throw std::runtime_error("ZSTD huff literals body EOF");
                    const uint8_t* stream_start = p;
                    size_t stream_rem = csz;
                    p += csz;

                    if (ltype == 2) {
                        size_t tree_sz = decode_huff_tree_desc(stream_start, stream_rem, huff);
                        stream_start += tree_sz;
                        stream_rem -= tree_sz;
                    } else if (!huff.valid) {
                        throw std::runtime_error("ZSTD treeless literals without prior Huffman table");
                    }

                    if (rsz > max_output_bytes) throw std::runtime_error("ZSTD Huffman literals exceed output limit");
                    lits.reserve(rsz);
                    if (!four_streams) {
                        huff.decode_stream(stream_start, stream_rem, lits, rsz);
                    } else {
                        if (stream_rem < 6) throw std::runtime_error("ZSTD 4-stream jump table EOF");
                        uint16_t s1 = 0, s2 = 0, s3 = 0;
                        std::memcpy(&s1, stream_start, 2);
                        std::memcpy(&s2, stream_start + 2, 2);
                        std::memcpy(&s3, stream_start + 4, 2);
                        size_t total_s = static_cast<size_t>(s1) + s2 + s3;
                        if (6 + total_s > stream_rem) throw std::runtime_error("ZSTD 4-stream sizes overflow");
                        size_t s4 = stream_rem - 6 - total_s;
                        size_t seg = (rsz + 3) / 4;
                        if (rsz < 4 || 3 * seg > rsz) {
                            throw std::runtime_error("ZSTD invalid 4-stream Huffman regenerated size");
                        }
                        const uint8_t* sp = stream_start + 6;
                        huff.decode_stream(sp, s1, lits, seg); sp += s1;
                        huff.decode_stream(sp, s2, lits, seg); sp += s2;
                        huff.decode_stream(sp, s3, lits, seg); sp += s3;
                        huff.decode_stream(sp, s4, lits, rsz - 3 * seg);
                    }
                }

                // 2. Sequences section
                if (p >= blk_end) throw std::runtime_error("ZSTD missing sequences header");
                uint32_t num_seq = 0;
                uint8_t b0 = *p++;
                if (b0 == 0) {
                    num_seq = 0;
                } else if (b0 < 128) {
                    num_seq = b0;
                } else if (b0 < 255) {
                    if (p >= blk_end) throw std::runtime_error("ZSTD seq count2 EOF");
                    num_seq = (static_cast<uint32_t>(b0 - 128) << 8) + (*p++);
                } else {
                    if (blk_end - p < 2) throw std::runtime_error("ZSTD seq count3 EOF");
                    num_seq = static_cast<uint32_t>(p[0]) + (static_cast<uint32_t>(p[1]) << 8) + 0x7F00U;
                    p += 2;
                }

                if (num_seq == 0) {
                    if (p != blk_end) throw std::runtime_error("ZSTD trailing bytes after 0-sequence block");
                    if (lits.size() > max_output_bytes - dst.size()) {
                        throw std::runtime_error("ZSTD literal block exceeds output limit");
                    }
                    dst.insert(dst.end(), lits.begin(), lits.end());
                    if (dst.size() - block_start > block_max_size) {
                        throw std::runtime_error("ZSTD block output exceeds maximum block size");
                    }
                    continue;
                }

                if (p >= blk_end) throw std::runtime_error("ZSTD missing symbol modes byte");
                uint8_t modes = *p++;
                if ((modes & 3U) != 0U) throw std::runtime_error("ZSTD reserved sequence mode bits set");
                uint8_t ll_m = (modes >> 6) & 3U;
                uint8_t of_m = (modes >> 4) & 3U;
                uint8_t ml_m = (modes >> 2) & 3U;

                auto load_fse = [&](uint8_t mode, FseTable& tab, void (*predef)(FseTable&), uint8_t mlog, size_t msym) {
                    if (mode == 0) {
                        predef(tab);
                    } else if (mode == 1) {
                        if (p >= blk_end) throw std::runtime_error("ZSTD RLE FSE EOF");
                        uint8_t sym = *p++;
                        if (sym > msym) throw std::runtime_error("ZSTD RLE FSE symbol out of range");
                        tab.build_rle(sym);
                    } else if (mode == 2) {
                        size_t used = read_fse_table_header(p, static_cast<size_t>(blk_end - p), mlog, msym, tab);
                        p += used;
                    } else {
                        if (!tab.valid) throw std::runtime_error("ZSTD repeat FSE table without prior table");
                    }
                };
                load_fse(ll_m, ll_tab, build_predefined_ll, 9, 35);
                load_fse(of_m, of_tab, build_predefined_of, 8, 31);
                load_fse(ml_m, ml_tab, build_predefined_ml, 9, 52);

                RevBitReader sbr;
                sbr.init(p, static_cast<size_t>(blk_end - p));
                uint32_t ll_st = sbr.read_bits(ll_tab.accuracy_log);
                uint32_t of_st = sbr.read_bits(of_tab.accuracy_log);
                uint32_t ml_st = sbr.read_bits(ml_tab.accuracy_log);

                size_t lit_pos = 0;
                for (uint32_t si = 0; si < num_seq; ++si) {
                    if (of_st >= of_tab.entries.size() || ml_st >= ml_tab.entries.size() || ll_st >= ll_tab.entries.size()) {
                        throw std::runtime_error("ZSTD FSE state out of range");
                    }
                    const auto& of_e = of_tab.entries[of_st];
                    const auto& ml_e = ml_tab.entries[ml_st];
                    const auto& ll_e = ll_tab.entries[ll_st];

                    uint8_t of_code = of_e.symbol;
                    uint8_t ml_code = ml_e.symbol;
                    uint8_t ll_code = ll_e.symbol;
                    if (ll_code >= 36 || ml_code >= 53 || of_code >= 32) {
                        throw std::runtime_error("ZSTD invalid sequence symbol");
                    }

                    uint64_t of_val = (1ULL << of_code) + static_cast<uint64_t>(sbr.read_bits(of_code));
                    uint32_t match_len = kMLBase[ml_code] + sbr.read_bits(kMLBits[ml_code]);
                    uint32_t lit_len = kLLBase[ll_code] + sbr.read_bits(kLLBits[ll_code]);

                    uint64_t offset = 0;
                    if (of_val > 3ULL) {
                        offset = of_val - 3ULL;
                        if (offset > window_size) throw std::runtime_error("ZSTD match offset exceeds window size");
                        rep[2] = rep[1];
                        rep[1] = rep[0];
                        rep[0] = static_cast<uint32_t>(offset);
                    } else {
                        uint32_t idx = static_cast<uint32_t>(of_val - 1ULL) + (lit_len == 0 ? 1U : 0U);
                        if (idx == 0) {
                            offset = rep[0];
                        } else if (idx == 1) {
                            offset = rep[1];
                            rep[1] = rep[0];
                            rep[0] = static_cast<uint32_t>(offset);
                        } else if (idx == 2) {
                            offset = rep[2];
                            rep[2] = rep[1];
                            rep[1] = rep[0];
                            rep[0] = static_cast<uint32_t>(offset);
                        } else {
                            offset = static_cast<uint64_t>(rep[0]) - 1ULL;
                            if (offset == 0) throw std::runtime_error("ZSTD invalid zero repeat offset");
                            rep[2] = rep[1];
                            rep[1] = rep[0];
                            rep[0] = static_cast<uint32_t>(offset);
                        }
                    }

                    if (lit_len > lits.size() - lit_pos) throw std::runtime_error("ZSTD literal overrun");
                    if (lit_len > max_output_bytes - dst.size()) throw std::runtime_error("ZSTD literals exceed output limit");
                    if (lit_len > 0) {
                        dst.insert(dst.end(), lits.begin() + static_cast<ptrdiff_t>(lit_pos),
                                   lits.begin() + static_cast<ptrdiff_t>(lit_pos + lit_len));
                        lit_pos += lit_len;
                    }
                    const size_t frame_written = dst.size() - frame_start;
                    if (offset == 0 || offset > frame_written || offset > window_size) {
                        throw std::runtime_error("ZSTD invalid match offset");
                    }
                    if (match_len > max_output_bytes - dst.size()) throw std::runtime_error("ZSTD match exceeds output limit");
                    if ((dst.size() - block_start) + match_len > block_max_size) {
                        throw std::runtime_error("ZSTD block output exceeds maximum block size");
                    }
                    size_t mbase = dst.size() - static_cast<size_t>(offset);
                    for (uint32_t k = 0; k < match_len; ++k) {
                        uint8_t b = dst[mbase + k];
                        dst.push_back(b);
                    }

                    if (si + 1 < num_seq) {
                        ll_st = ll_e.baseline + sbr.read_bits(ll_e.num_bits);
                        ml_st = ml_e.baseline + sbr.read_bits(ml_e.num_bits);
                        of_st = of_e.baseline + sbr.read_bits(of_e.num_bits);
                    }
                }
                if (!sbr.empty()) {
                    throw std::runtime_error("ZSTD sequence bitstream trailing bits");
                }
                if (lit_pos < lits.size()) {
                    size_t tail = lits.size() - lit_pos;
                    if (tail > max_output_bytes - dst.size()) throw std::runtime_error("ZSTD trailing literals exceed output limit");
                    if ((dst.size() - block_start) + tail > block_max_size) {
                        throw std::runtime_error("ZSTD block output exceeds maximum block size");
                    }
                    dst.insert(dst.end(), lits.begin() + static_cast<ptrdiff_t>(lit_pos), lits.end());
                }
            } else {
                throw std::runtime_error("ZSTD reserved block type 3");
            }
        }

        if (has_fcs && (dst.size() - frame_start) != expected_fcs) {
            throw std::runtime_error("ZSTD frame content size mismatch");
        }
        if (has_checksum) {
            if (src_len - pos < 4) throw std::runtime_error("ZSTD truncated checksum");
            uint32_t expect_ck = 0;
            std::memcpy(&expect_ck, src + pos, 4);
            pos += 4;
            uint32_t actual_ck = static_cast<uint32_t>(xxh64(dst.data() + frame_start, dst.size() - frame_start, 0) & 0xFFFFFFFFULL);
            if (actual_ck != expect_ck) {
                throw std::runtime_error("ZSTD content checksum mismatch");
            }
        }
    }
}

}  // namespace zstd_mini
}  // namespace warpdb
