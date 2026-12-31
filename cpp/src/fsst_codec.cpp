#include "warpdb/fsst_codec.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include "warpdb/german_string.hpp"
#include "warpdb/lz4_mini.hpp"

namespace warpdb {
namespace {

inline uint32_t fsst_hash_u64(uint64_t w) {
    uint64_t x = w * 2971215073ULL;
    x ^= (x >> 15);
    return static_cast<uint32_t>(x & (FsstSymbolTable::kHashSize - 1U));
}

inline uint64_t mask_for_len(uint8_t len) {
    return (len >= 8U) ? ~0ULL : ((1ULL << (static_cast<unsigned>(len) * 8U)) - 1ULL);
}

inline uint64_t pack_sym_key(uint64_t val, uint8_t len) {
    return (val & mask_for_len(len));
}

struct SymKey {
    uint64_t val;
    uint8_t  len;
    bool operator==(const SymKey& o) const { return len == o.len && val == o.val; }
};

struct SymKeyHash {
    size_t operator()(const SymKey& k) const noexcept {
        uint64_t h = (k.val ^ (static_cast<uint64_t>(k.len) << 56)) * 0x9E3779B97F4A7C15ULL;
        return static_cast<size_t>(h ^ (h >> 32));
    }
};

struct SampleSlice {
    const uint8_t* ptr;
    size_t len;
};

template <typename OffT>
std::vector<SampleSlice> build_training_sample(
    int64_t n_rows,
    const OffT* offsets,
    const char* bytes,
    const uint8_t* valid,
    std::vector<uint8_t>& owned_copy) {
    constexpr size_t kTargetSampleBytes = 32768U;
    std::vector<SampleSlice> slices;
    if (n_rows <= 0) return slices;
    owned_copy.clear();
    owned_copy.reserve(kTargetSampleBytes + 1024U);

    // Strided sampling across the entire column captures multi-RG skew cleanly
    int64_t stride = std::max<int64_t>(1, n_rows / 4096);
    std::vector<std::pair<size_t, size_t>> spans;
    spans.reserve(4096);
    for (int64_t i = 0; i < n_rows && owned_copy.size() < kTargetSampleBytes; i += stride) {
        if (valid && valid[i] == 0) continue;
        size_t o0 = static_cast<size_t>(offsets[i]);
        size_t o1 = static_cast<size_t>(offsets[i + 1]);
        size_t len = (o1 > o0) ? (o1 - o0) : 0U;
        if (len == 0U) continue;
        size_t take = std::min<size_t>(len, 512U);
        size_t pos = owned_copy.size();
        owned_copy.insert(owned_copy.end(),
                          reinterpret_cast<const uint8_t*>(bytes + o0),
                          reinterpret_cast<const uint8_t*>(bytes + o0 + take));
        spans.emplace_back(pos, take);
    }
    // Add 8 trailing zero bytes so 8-byte unaligned loads during training never read OOB
    owned_copy.resize(owned_copy.size() + 8U, 0U);
    slices.reserve(spans.size());
    for (const auto& sp : spans) {
        slices.push_back({owned_copy.data() + sp.first, sp.second});
    }
    return slices;
}

// Fast lookup matching exact greedy longest-match order of FsstSymbolTable::encode_one:
// 1) 3..8-byte hash table (longest match first via chain probe)
// 2) 2-byte direct table
// 3) 1-byte direct table
// 4) escape (code = 256 + byte, len = 1)
inline uint16_t find_longest_code(const FsstSymbolTable& tbl, const uint8_t* p, size_t rem, uint8_t& out_len) {
    if (rem >= 3U) {
        // Check 3-byte hash prefix in open-addressed table (entries sorted longest-first at insert)
        uint64_t w = 0;
        std::memcpy(&w, p, rem >= 8U ? 8U : rem);
        uint32_t h = fsst_hash_u64(w & 0xFFFFFFULL);
        uint16_t best_code = 0xFFFFU;
        uint8_t best_len = 0U;
        for (size_t probe = 0; probe < FsstSymbolTable::kHashSize; ++probe) {
            const auto& sl = tbl.htab[(h + probe) & (FsstSymbolTable::kHashSize - 1U)];
            if (sl.code == 0xFFFFU) break;
            if (sl.len <= rem && sl.len > best_len) {
                if ((w & mask_for_len(sl.len)) == sl.val) {
                    best_code = sl.code;
                    best_len = sl.len;
                    if (best_len == 8U || best_len == rem) break;
                }
            }
        }
        if (best_code != 0xFFFFU) {
            out_len = best_len;
            return best_code;
        }
    }
    if (rem >= 2U) {
        uint16_t k2 = static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
        uint16_t sc = tbl.short_code[k2];
        if (sc != 0xFFFFU) {
            out_len = 2U;
            return static_cast<uint16_t>(sc & 0xFFU);
        }
    }
    int16_t c1 = tbl.single_code[p[0]];
    if (c1 >= 0) {
        out_len = 1U;
        return static_cast<uint16_t>(c1);
    }
    out_len = 1U;
    return static_cast<uint16_t>(256U + p[0]);
}

FsstSymbolTable train_fsst_slices(const std::vector<SampleSlice>& slices) {
    FsstSymbolTable tbl;
    if (slices.empty()) return tbl;

    // 5-generation Boncz et al. iterative training
    // Codes 0..n_syms-1 are current table symbols; 256..511 are escaped single bytes.
    static constexpr uint32_t kMaxCodes = 512U;
    std::vector<uint32_t> count1(kMaxCodes, 0U);
    std::vector<uint32_t> count2(kMaxCodes * kMaxCodes, 0U);

    // Generation schedule (1..5): 40%, 60%, 80%, 100%, 100% of sample
    static constexpr size_t kGenPct[5] = {40U, 60U, 80U, 100U, 100U};
    for (int gen = 0; gen < 5; ++gen) {
        std::fill(count1.begin(), count1.end(), 0U);
        std::fill(count2.begin(), count2.end(), 0U);
        tbl.build_encoder();

        size_t limit = (slices.size() * kGenPct[gen] + 99U) / 100U;
        if (limit == 0) limit = slices.size();

        for (size_t si = 0; si < limit; ++si) {
            const uint8_t* p = slices[si].ptr;
            size_t len = slices[si].len;
            size_t pos = 0;
            uint16_t prev = 0xFFFFU;
            while (pos < len) {
                uint8_t clen = 1;
                uint16_t code = find_longest_code(tbl, p + pos, len - pos, clen);
                count1[code] += 1U;
                if (prev != 0xFFFFU) {
                    count2[static_cast<size_t>(prev) * kMaxCodes + code] += 1U;
                }
                // Also reward splitting first byte when prev is multi-byte escape opportunity
                if (gen < 4 && clen > 1U && pos + 1U < len) {
                    uint16_t b0 = static_cast<uint16_t>(256U + p[pos]);
                    count1[b0] += 1U;
                    if (prev != 0xFFFFU) {
                        count2[static_cast<size_t>(prev) * kMaxCodes + b0] += 1U;
                    }
                }
                prev = code;
                pos += clen;
            }
        }

        auto sym_of = [&](uint16_t code, uint64_t& val, uint8_t& len) -> bool {
            if (code < tbl.n_syms) {
                val = tbl.sym_val[code];
                len = tbl.sym_len[code];
                return len > 0U;
            }
            if (code >= 256U && code < 512U) {
                val = static_cast<uint64_t>(code - 256U);
                len = 1U;
                return true;
            }
            return false;
        };

        std::unordered_map<SymKey, uint64_t, SymKeyHash> cand_gain;
        cand_gain.reserve(4096U);
        auto add_cand = [&](uint64_t v, uint8_t l, uint64_t g) {
            if (l == 0U || l > 8U || g == 0ULL) return;
            SymKey k{pack_sym_key(v, l), l};
            auto it = cand_gain.find(k);
            if (it == cand_gain.end()) cand_gain.emplace(k, g);
            else if (g > it->second) it->second = g;
        };

        for (uint16_t c1 = 0; c1 < kMaxCodes; ++c1) {
            uint32_t f1 = count1[c1];
            if (f1 == 0U) continue;
            uint64_t v1 = 0; uint8_t l1 = 0;
            if (!sym_of(c1, v1, l1)) continue;
            // Gain of single symbol: f1 * l1 (single bytes get slight boost when frequent to avoid 2B escapes)
            uint64_t g1 = static_cast<uint64_t>(f1) * static_cast<uint64_t>(l1);
            if (l1 == 1U) g1 = static_cast<uint64_t>(f1) * 1ULL + (f1 >> 2);
            add_cand(v1, l1, g1);

            if (l1 < 8U) {
                const uint32_t* row2 = count2.data() + static_cast<size_t>(c1) * kMaxCodes;
                for (uint16_t c2 = 0; c2 < kMaxCodes; ++c2) {
                    uint32_t f2 = row2[c2];
                    if (f2 < 2U) continue;
                    uint64_t v2 = 0; uint8_t l2 = 0;
                    if (!sym_of(c2, v2, l2)) continue;
                    uint8_t comb_l = static_cast<uint8_t>(l1 + l2);
                    if (comb_l > 8U) comb_l = 8U;
                    uint64_t comb_v = v1 | (v2 << (static_cast<unsigned>(l1) * 8U));
                    comb_v = pack_sym_key(comb_v, comb_l);
                    uint64_t g2 = static_cast<uint64_t>(f2) * static_cast<uint64_t>(comb_l);
                    add_cand(comb_v, comb_l, g2);
                }
            }
        }

        struct RankedSym {
            uint64_t val;
            uint8_t  len;
            uint64_t gain;
        };
        std::vector<RankedSym> ranked;
        ranked.reserve(cand_gain.size());
        for (const auto& kv : cand_gain) {
            ranked.push_back({kv.first.val, kv.first.len, kv.second});
        }
        std::sort(ranked.begin(), ranked.end(), [](const RankedSym& a, const RankedSym& b) {
            if (a.gain != b.gain) return a.gain > b.gain;
            if (a.len != b.len) return a.len > b.len;
            return a.val < b.val;
        });

        FsstSymbolTable next_tbl;
        size_t take = std::min<size_t>(255U, ranked.size());
        // Sort selected symbols by descending length so 3..8-byte hash probes prefer longer matches
        std::sort(ranked.begin(), ranked.begin() + static_cast<ptrdiff_t>(take),
                  [](const RankedSym& a, const RankedSym& b) {
                      if (a.len != b.len) return a.len > b.len;
                      return a.gain > b.gain;
                  });
        next_tbl.n_syms = static_cast<uint32_t>(take);
        for (size_t i = 0; i < take; ++i) {
            next_tbl.sym_val[i] = ranked[i].val;
            next_tbl.sym_len[i] = ranked[i].len;
        }
        tbl = next_tbl;
    }

    tbl.build_encoder();
    return tbl;
}

template <typename OffT>
bool write_str_fsst_impl(
    int64_t n_rows,
    const OffT* offsets,
    const char* bytes,
    const uint8_t* valid,
    const std::string& data_path,
    int64_t row_group_size,
    std::vector<ZoneMap>& out_zones,
    uint64_t max_allowed_bytes) {
    if (n_rows < 0 || row_group_size <= 0) return false;
    std::vector<uint8_t> sample_copy;
    auto slices = build_training_sample(n_rows, offsets, bytes, valid, sample_copy);
    FsstSymbolTable tbl = train_fsst_slices(slices);
    if (tbl.n_syms == 0U && n_rows > 0) return false;

    // Quick sample check against max_allowed_bytes AND against LZ4 on sample
    if (!slices.empty() && max_allowed_bytes > 0ULL) {
        size_t sample_raw = 0;
        size_t sample_fsst = 0;
        std::vector<uint8_t> ctmp;
        ctmp.reserve(1024U);
        for (const auto& sl : slices) {
            sample_raw += sl.len;
            ctmp.clear();
            tbl.encode_one(sl.ptr, sl.len, ctmp);
            sample_fsst += ctmp.size();
        }
        if (sample_raw > 0) {
            // Check if LZ4 dramatically outperforms FSST (> 1.35x smaller) on long/monotonic repetitive strings
            double avg_s = static_cast<double>(sample_raw) / static_cast<double>(slices.size());
            if (n_rows >= 65536 && avg_s >= 14.5) {
                std::vector<uint8_t> lz_out;
                size_t raw_payload = sample_copy.size() > 8U ? (sample_copy.size() - 8U) : 0U;
                size_t lz_b = lz4_compress_block(sample_copy.data(), raw_payload, lz_out);
                if (lz_b > 0 && static_cast<double>(sample_fsst) > static_cast<double>(lz_b) * 1.35) {
                    return false;
                }
            }
        }
    }

    int64_t n_rg = (n_rows > 0) ? ((n_rows + row_group_size - 1) / row_group_size) : 0;
    out_zones.assign(static_cast<size_t>(n_rg), ZoneMap{});
    std::vector<std::vector<uint8_t>> rg_blocks(static_cast<size_t>(n_rg));

    std::atomic<bool> payload_overflowed{false};
    auto encode_rg = [&](int64_t g) {
        if (payload_overflowed.load(std::memory_order_relaxed)) return;
        int64_t lo = g * row_group_size;
        int64_t hi = std::min<int64_t>(n_rows, lo + row_group_size);
        size_t rcnt = static_cast<size_t>(hi - lo);

        ZoneMap zm;
        std::vector<uint32_t> comp_offs(rcnt + 1U, 0U);
        std::vector<uint8_t> payload;
        size_t est_in = (hi > lo) ? static_cast<size_t>(offsets[hi] - offsets[lo]) : 0U;
        payload.reserve(est_in / 2U + 64U);
        uint32_t max_clen = 0U;

        for (size_t j = 0; j < rcnt; ++j) {
            int64_t r = lo + static_cast<int64_t>(j);
            if (payload.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
                payload_overflowed.store(true, std::memory_order_relaxed);
                return;
            }
            comp_offs[j] = static_cast<uint32_t>(payload.size());
            if (valid && valid[r] == 0) {
                ++zm.null_count;
                continue;
            }
            size_t o0 = static_cast<size_t>(offsets[r]);
            size_t o1 = static_cast<size_t>(offsets[r + 1]);
            size_t len = (o1 > o0) ? (o1 - o0) : 0U;
            uint32_t pfx = gs_pack_prefix(bytes + o0, len);
            if (!zm.has_bounds) {
                zm.has_bounds = true;
                zm.min_prefix = zm.max_prefix = pfx;
            } else {
                if (pfx < zm.min_prefix) zm.min_prefix = pfx;
                if (pfx > zm.max_prefix) zm.max_prefix = pfx;
            }
            size_t before = payload.size();
            if (len > 0U) {
                tbl.encode_one(reinterpret_cast<const uint8_t*>(bytes + o0), len, payload);
            }
            if (payload.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
                payload_overflowed.store(true, std::memory_order_relaxed);
                return;
            }
            uint32_t clen = static_cast<uint32_t>(payload.size() - before);
            if (clen > max_clen) max_clen = clen;
        }
        comp_offs[rcnt] = static_cast<uint32_t>(payload.size());
        out_zones[static_cast<size_t>(g)] = zm;

        uint32_t payload_bytes = static_cast<uint32_t>(payload.size());
        bool use_u8 = (max_clen <= 255U);
        uint32_t rg_flags = use_u8 ? 1U : 0U;

        auto& blk = rg_blocks[static_cast<size_t>(g)];
        if (use_u8) {
            size_t n_chk = (rcnt + 63U) / 64U + 1U;
            blk.resize(8U + n_chk * 4U + rcnt + payload_bytes + 8U, 0U);
            std::memcpy(blk.data() + 0, &rg_flags, 4);
            std::memcpy(blk.data() + 4, &payload_bytes, 4);
            for (size_t k = 0; k < n_chk; ++k) {
                size_t ri = std::min(k * 64U, rcnt);
                uint32_t cv = comp_offs[ri];
                std::memcpy(blk.data() + 8U + k * 4U, &cv, 4U);
            }
            uint8_t* lens = blk.data() + 8U + n_chk * 4U;
            for (size_t j = 0; j < rcnt; ++j) {
                lens[j] = static_cast<uint8_t>(comp_offs[j + 1U] - comp_offs[j]);
            }
            if (payload_bytes > 0U) {
                std::memcpy(lens + rcnt, payload.data(), payload_bytes);
            }
        } else {
            blk.resize(8U + (rcnt + 1U) * 4U + payload_bytes + 8U, 0U);
            std::memcpy(blk.data() + 0, &rg_flags, 4);
            std::memcpy(blk.data() + 4, &payload_bytes, 4);
            std::memcpy(blk.data() + 8U, comp_offs.data(), (rcnt + 1U) * 4U);
            if (payload_bytes > 0U) {
                std::memcpy(blk.data() + 8U + (rcnt + 1U) * 4U, payload.data(), payload_bytes);
            }
        }
    };

    unsigned nth = std::min<unsigned>(
        static_cast<unsigned>(std::max<int64_t>(1, n_rg)),
        std::max<unsigned>(1U, std::min<unsigned>(16U, std::thread::hardware_concurrency())));
    if (nth <= 1U || n_rg < 4) {
        for (int64_t g = 0; g < n_rg; ++g) encode_rg(g);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(nth);
        for (unsigned t = 0; t < nth; ++t) {
            threads.emplace_back([&, t, nth]() {
                for (int64_t g = static_cast<int64_t>(t); g < n_rg; g += static_cast<int64_t>(nth)) {
                    encode_rg(g);
                }
            });
        }
        for (auto& th : threads) th.join();
    }

    if (payload_overflowed.load(std::memory_order_relaxed)) {
        out_zones.clear();
        return false;
    }

    uint64_t total_size = kWarpFsstHeaderSize + static_cast<uint64_t>(n_rg + 1) * 8ULL;
    for (int64_t g = 0; g < n_rg; ++g) total_size += static_cast<uint64_t>(rg_blocks[static_cast<size_t>(g)].size());

    if (max_allowed_bytes > 0ULL && total_size > max_allowed_bytes) {
        out_zones.clear();
        return false;
    }

    std::vector<uint64_t> rg_offs(static_cast<size_t>(n_rg + 1), 0ULL);
    uint64_t cur = kWarpFsstHeaderSize + static_cast<uint64_t>(n_rg + 1) * 8ULL;
    for (int64_t g = 0; g < n_rg; ++g) {
        rg_offs[static_cast<size_t>(g)] = cur;
        cur += static_cast<uint64_t>(rg_blocks[static_cast<size_t>(g)].size());
    }
    rg_offs[static_cast<size_t>(n_rg)] = cur;

    static std::atomic<uint64_t> s_fsst_tmp_seq{0};
    std::string tmp_path = data_path + ".tmp." + std::to_string(::getpid()) + "." +
                           std::to_string(s_fsst_tmp_seq.fetch_add(1, std::memory_order_relaxed));
    FILE* f = std::fopen(tmp_path.c_str(), "wb");
    if (!f) throw std::runtime_error("Failed to open temp STR_FSST file: " + tmp_path);

    auto write_all = [&](const void* p, size_t n) -> bool {
        return n == 0 || std::fwrite(p, 1, n, f) == n;
    };
    uint8_t hdr[40] = {};
    uint64_t magic = kWarpFsstMagic;
    uint64_t nr_u = static_cast<uint64_t>(n_rows);
    uint64_t rgs_u = static_cast<uint64_t>(row_group_size);
    uint64_t nrg_u = static_cast<uint64_t>(n_rg);
    uint32_t ns_u = tbl.n_syms;
    uint32_t fl_u = 0U;
    std::memcpy(hdr + 0,  &magic, 8);
    std::memcpy(hdr + 8,  &nr_u, 8);
    std::memcpy(hdr + 16, &rgs_u, 8);
    std::memcpy(hdr + 24, &nrg_u, 8);
    std::memcpy(hdr + 32, &ns_u, 4);
    std::memcpy(hdr + 36, &fl_u, 4);

    bool ok = write_all(hdr, 40) &&
              write_all(tbl.sym_val, sizeof(tbl.sym_val)) &&
              write_all(tbl.sym_len, sizeof(tbl.sym_len)) &&
              write_all(rg_offs.data(), rg_offs.size() * 8ULL);
    for (int64_t g = 0; ok && g < n_rg; ++g) {
        const auto& b = rg_blocks[static_cast<size_t>(g)];
        ok = write_all(b.data(), b.size());
    }
    if (!ok || std::fflush(f) != 0) {
        int e = errno;
        std::fclose(f);
        ::unlink(tmp_path.c_str());
        throw std::runtime_error("Failed writing STR_FSST file '" + data_path + "': " + std::strerror(e));
    }
    if (std::fclose(f) != 0) {
        int e = errno;
        ::unlink(tmp_path.c_str());
        throw std::runtime_error("Failed closing STR_FSST file '" + data_path + "': " + std::strerror(e));
    }
    if (::rename(tmp_path.c_str(), data_path.c_str()) != 0) {
        int e = errno;
        ::unlink(tmp_path.c_str());
        throw std::runtime_error("Atomic rename failed for STR_FSST file '" + data_path + "': " + std::strerror(e));
    }
    return true;
}

inline void fsst_decode_bytes_to_vec(
    const uint64_t sym_val[256],
    const uint8_t sym_len[256],
    const uint8_t* src,
    size_t clen,
    std::vector<char>& out) {
    size_t start = out.size();
    // Upper bound on decoded size is clen * 8 + 8 slack bytes for 8-byte unaligned stores
    size_t max_out = clen * 8ULL + 8ULL;
    if (out.capacity() < start + max_out) {
        out.reserve(std::max<size_t>(out.capacity() * 2U, start + max_out));
    }
    out.resize(start + max_out);
    uint8_t* dst = reinterpret_cast<uint8_t*>(out.data() + start);
    size_t pos = 0;
    size_t out_n = 0;
    while (pos < clen) {
        uint8_t c = src[pos++];
        if (c != kWarpFsstEscape) {
            uint64_t w = sym_val[c];
            std::memcpy(dst + out_n, &w, 8);
            out_n += sym_len[c];
        } else if (pos < clen) {
            dst[out_n++] = src[pos++];
        }
    }
    out.resize(start + out_n);
}

bool read_whole_file_fsst(const std::string& path, std::vector<uint8_t>& out) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < 0) { ::close(fd); return false; }
    size_t sz = static_cast<size_t>(st.st_size);
    out.resize(sz);
    size_t pos = 0;
    while (pos < sz) {
        ssize_t got = ::read(fd, out.data() + pos, sz - pos);
        if (got <= 0) { ::close(fd); return false; }
        pos += static_cast<size_t>(got);
    }
    ::close(fd);
    return true;
}

}  // namespace

FsstSymbolTable::FsstSymbolTable() {
    std::memset(sym_val, 0, sizeof(sym_val));
    std::memset(sym_len, 0, sizeof(sym_len));
    std::fill(std::begin(single_code), std::end(single_code), int16_t(-1));
    std::fill(std::begin(short_code), std::end(short_code), uint16_t(0xFFFFU));
    for (auto& sl : htab) { sl.val = 0; sl.code = 0xFFFFU; sl.len = 0; }
}

void FsstSymbolTable::build_encoder() {
    std::fill(std::begin(single_code), std::end(single_code), int16_t(-1));
    std::fill(std::begin(short_code), std::end(short_code), uint16_t(0xFFFFU));
    for (auto& sl : htab) { sl.val = 0; sl.code = 0xFFFFU; sl.len = 0; }

    // Insert longest symbols first so linear-probe table visits longest matches first
    std::vector<uint32_t> order;
    order.reserve(n_syms);
    for (uint32_t i = 0; i < n_syms && i < 255U; ++i) order.push_back(i);
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        if (sym_len[a] != sym_len[b]) return sym_len[a] > sym_len[b];
        return a < b;
    });

    for (uint32_t idx : order) {
        uint8_t l = sym_len[idx];
        uint64_t v = pack_sym_key(sym_val[idx], l);
        if (l == 1U) {
            uint8_t b = static_cast<uint8_t>(v & 0xFFU);
            if (single_code[b] < 0) single_code[b] = static_cast<int16_t>(idx);
        } else if (l == 2U) {
            uint16_t k2 = static_cast<uint16_t>(v & 0xFFFFU);
            if (short_code[k2] == 0xFFFFU) short_code[k2] = static_cast<uint16_t>(idx);
        } else if (l >= 3U && l <= 8U) {
            uint32_t h = fsst_hash_u64(v & 0xFFFFFFULL);
            bool inserted = false;
            for (size_t probe = 0; probe < kHashSize; ++probe) {
                auto& sl = htab[(h + probe) & (kHashSize - 1U)];
                if (sl.code == 0xFFFFU) {
                    sl.val = v;
                    sl.code = static_cast<uint16_t>(idx);
                    sl.len = l;
                    inserted = true;
                    break;
                }
            }
            if (!inserted) {
                throw std::runtime_error("FSST encoder hash table unexpectedly full");
            }
        }
    }
}

void FsstSymbolTable::encode_one(const uint8_t* src, size_t len, std::vector<uint8_t>& out) const {
    size_t pos = 0;
    while (pos < len) {
        uint8_t clen = 1;
        uint16_t code = find_longest_code(*this, src + pos, len - pos, clen);
        if (code < 255U) {
            out.push_back(static_cast<uint8_t>(code));
            pos += clen;
        } else {
            out.push_back(kWarpFsstEscape);
            out.push_back(src[pos]);
            pos += 1U;
        }
    }
}

size_t FsstSymbolTable::encode_one_buf(const uint8_t* src, size_t len, uint8_t* dst) const {
    size_t pos = 0;
    size_t out_n = 0;
    while (pos < len) {
        uint8_t clen = 1;
        uint16_t code = find_longest_code(*this, src + pos, len - pos, clen);
        if (code < 255U) {
            dst[out_n++] = static_cast<uint8_t>(code);
            pos += clen;
        } else {
            dst[out_n++] = kWarpFsstEscape;
            dst[out_n++] = src[pos];
            pos += 1U;
        }
    }
    return out_n;
}

FsstSymbolTable fsst_train_from_offsets64(
    int64_t n_rows, const int64_t* offsets, const char* bytes, const uint8_t* valid) {
    std::vector<uint8_t> copy;
    auto slices = build_training_sample(n_rows, offsets, bytes, valid, copy);
    return train_fsst_slices(slices);
}

FsstSymbolTable fsst_train_from_offsets32(
    int64_t n_rows, const int32_t* offsets, const char* bytes, const uint8_t* valid) {
    std::vector<uint8_t> copy;
    auto slices = build_training_sample(n_rows, offsets, bytes, valid, copy);
    return train_fsst_slices(slices);
}

bool write_str_fsst_from_offsets64(
    int64_t n_rows, const int64_t* offsets, const char* bytes, const uint8_t* valid,
    const std::string& data_path, int64_t row_group_size,
    std::vector<ZoneMap>& out_zones, uint64_t max_allowed_bytes) {
    return write_str_fsst_impl<int64_t>(n_rows, offsets, bytes, valid, data_path, row_group_size, out_zones, max_allowed_bytes);
}

bool write_str_fsst_from_offsets32(
    int64_t n_rows, const int32_t* offsets, const char* bytes, const uint8_t* valid,
    const std::string& data_path, int64_t row_group_size,
    std::vector<ZoneMap>& out_zones, uint64_t max_allowed_bytes) {
    return write_str_fsst_impl<int32_t>(n_rows, offsets, bytes, valid, data_path, row_group_size, out_zones, max_allowed_bytes);
}

bool fsst_validate_buffer(
    const uint8_t* raw,
    size_t raw_bytes,
    int64_t expected_rows) {
    if (expected_rows < 0) return false;
    if (!raw || raw_bytes < kWarpFsstHeaderSize) return false;
    uint64_t magic = 0, file_rows = 0, file_rgs = 0, n_rg = 0;
    uint32_t n_syms = 0;
    std::memcpy(&magic, raw + 0, 8);
    std::memcpy(&file_rows, raw + 8, 8);
    std::memcpy(&file_rgs, raw + 16, 8);
    std::memcpy(&n_rg, raw + 24, 8);
    std::memcpy(&n_syms, raw + 32, 4);
    const uint64_t kMaxI64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    if (magic != kWarpFsstMagic || n_syms > 255U || file_rgs == 0ULL ||
        file_rgs > kMaxI64 || file_rows > kMaxI64) {
        return false;
    }
    if (file_rows < static_cast<uint64_t>(expected_rows)) return false;
    uint64_t want_n_rg = (file_rows == 0ULL) ? 0ULL : (1ULL + (file_rows - 1ULL) / file_rgs);
    if (n_rg != want_n_rg) return false;
    if (n_rg > (raw_bytes - kWarpFsstHeaderSize) / 8ULL) return false;
    if (n_rg + 1ULL > (raw_bytes - kWarpFsstHeaderSize) / 8ULL) return false;
    const size_t table_end = kWarpFsstHeaderSize + static_cast<size_t>(n_rg + 1ULL) * 8ULL;
    if (table_end > raw_bytes) return false;

    const uint8_t* sym_len = raw + 40ULL + 256ULL * 8ULL;
    for (size_t c = 0; c < 256U; ++c) {
        if (sym_len[c] > 8U) return false;
        if (c >= n_syms && sym_len[c] != 0U) return false;
    }

    for (uint64_t g = 0; g < n_rg; ++g) {
        uint64_t bo = 0, be = 0;
        std::memcpy(&bo, raw + kWarpFsstHeaderSize + static_cast<size_t>(g) * 8ULL, 8);
        std::memcpy(&be, raw + kWarpFsstHeaderSize + static_cast<size_t>(g + 1ULL) * 8ULL, 8);
        if (bo < table_end || be > raw_bytes || be < bo + 8ULL) return false;
        uint64_t rg_lo = g * file_rgs;
        uint64_t rcnt_u = std::min<uint64_t>(file_rgs, file_rows - rg_lo);
        size_t bsz = static_cast<size_t>(be - bo);
        if (rcnt_u > bsz) return false;
        size_t rcnt_file = static_cast<size_t>(rcnt_u);
        const uint8_t* blk = raw + bo;
        uint32_t rg_flags = 0, payload_bytes = 0;
        std::memcpy(&rg_flags, blk + 0, 4);
        std::memcpy(&payload_bytes, blk + 4, 4);
        if ((rg_flags & 1U) != 0U) {
            size_t n_chk = (rcnt_file + 63U) / 64U + 1U;
            if (n_chk > (bsz - 8U) / 4U) return false;
            size_t hdr_sz = 8U + n_chk * 4U + rcnt_file;
            if (hdr_sz > bsz || static_cast<size_t>(payload_bytes) > bsz - hdr_sz) return false;
            const uint8_t* chk_p = blk + 8U;
            const uint8_t* lens = chk_p + n_chk * 4U;
            uint32_t coff = 0;
            for (size_t j = 0; j < rcnt_file; ++j) {
                if ((j & 63U) == 0U) {
                    uint32_t cv = 0;
                    std::memcpy(&cv, chk_p + (j >> 6) * 4U, 4);
                    if (cv != coff) return false;
                }
                if (static_cast<uint64_t>(coff) + lens[j] > payload_bytes) return false;
                coff += lens[j];
            }
            if (coff > payload_bytes) return false;
        } else {
            if (rcnt_file + 1U > (bsz - 8U) / 4U) return false;
            size_t hdr_sz = 8U + (rcnt_file + 1U) * 4U;
            if (hdr_sz > bsz || static_cast<size_t>(payload_bytes) > bsz - hdr_sz) return false;
            const uint8_t* offs_p = blk + 8U;
            uint32_t prev = 0;
            for (size_t j = 0; j <= rcnt_file; ++j) {
                uint32_t cv = 0;
                std::memcpy(&cv, offs_p + j * 4U, 4);
                if (cv < prev || cv > payload_bytes) return false;
                prev = cv;
            }
        }
    }
    return true;
}

void read_str_fsst_to_offsets64(
    const std::string& data_path,
    int64_t n_rows,
    int64_t row_group_size,
    std::vector<int64_t>& out_offsets,
    std::vector<char>& out_bytes) {
    if (n_rows < 0) throw std::runtime_error("Negative row count in STR_FSST reader");
    out_offsets.assign(static_cast<size_t>(n_rows) + 1U, 0LL);
    out_bytes.clear();
    if (n_rows == 0) return;

    std::vector<uint8_t> fbuf;
    if (!read_whole_file_fsst(data_path, fbuf)) {
        throw std::runtime_error("Failed to read STR_FSST file: " + data_path);
    }
    if (!fsst_validate_buffer(fbuf.data(), fbuf.size(), n_rows)) {
        throw std::runtime_error("Corrupt STR_FSST file: " + data_path);
    }
    uint64_t file_rows = 0, file_rgs = 0, n_rg = 0;
    std::memcpy(&file_rows, fbuf.data() + 8, 8);
    std::memcpy(&file_rgs, fbuf.data() + 16, 8);
    std::memcpy(&n_rg, fbuf.data() + 24, 8);
    (void)row_group_size;

    uint64_t sym_val[256];
    uint8_t sym_len[256];
    std::memcpy(sym_val, fbuf.data() + 40, sizeof(sym_val));
    std::memcpy(sym_len, fbuf.data() + 40 + sizeof(sym_val), sizeof(sym_len));

    for (uint64_t g = 0; g < n_rg; ++g) {
        uint64_t rg_lo = g * file_rgs;
        if (rg_lo >= static_cast<uint64_t>(n_rows)) break;
        int64_t lo = static_cast<int64_t>(rg_lo);
        int64_t hi = std::min<int64_t>(n_rows, static_cast<int64_t>(std::min<uint64_t>(file_rows, rg_lo + file_rgs)));
        size_t rcnt_file = static_cast<size_t>(std::min<uint64_t>(file_rgs, file_rows - rg_lo));
        size_t rcnt_want = static_cast<size_t>(hi - lo);

        uint64_t bo = 0;
        std::memcpy(&bo, fbuf.data() + kWarpFsstHeaderSize + static_cast<size_t>(g) * 8ULL, 8);
        const uint8_t* blk = fbuf.data() + bo;
        uint32_t rg_flags = 0, payload_bytes = 0;
        std::memcpy(&rg_flags, blk + 0, 4);
        std::memcpy(&payload_bytes, blk + 4, 4);

        if ((rg_flags & 1U) != 0U) {
            size_t n_chk = (rcnt_file + 63U) / 64U + 1U;
            const uint8_t* lens = blk + 8U + n_chk * 4U;
            const uint8_t* pay = lens + rcnt_file;
            size_t coff = 0;
            for (size_t j = 0; j < rcnt_want; ++j) {
                out_offsets[static_cast<size_t>(lo) + j] = static_cast<int64_t>(out_bytes.size());
                uint8_t clen = lens[j];
                if (clen > 0U) fsst_decode_bytes_to_vec(sym_val, sym_len, pay + coff, clen, out_bytes);
                coff += clen;
            }
        } else {
            size_t hdr_sz = 8U + (rcnt_file + 1U) * 4U;
            const uint8_t* offs_p = blk + 8U;
            const uint8_t* pay = blk + hdr_sz;
            for (size_t j = 0; j < rcnt_want; ++j) {
                out_offsets[static_cast<size_t>(lo) + j] = static_cast<int64_t>(out_bytes.size());
                uint32_t c0 = 0, c1 = 0;
                std::memcpy(&c0, offs_p + j * 4U, 4);
                std::memcpy(&c1, offs_p + (j + 1U) * 4U, 4);
                if (c1 > c0) fsst_decode_bytes_to_vec(sym_val, sym_len, pay + c0, c1 - c0, out_bytes);
            }
        }
    }
    out_offsets[static_cast<size_t>(n_rows)] = static_cast<int64_t>(out_bytes.size());
}

bool fsst_decode_single_from_mem(
    const uint8_t* raw,
    size_t raw_bytes,
    int64_t row_idx,
    std::string& out_str) {
    out_str.clear();
    if (!raw || raw_bytes < kWarpFsstHeaderSize || row_idx < 0) return false;
    uint64_t magic = 0, file_rows = 0, file_rgs = 0, n_rg = 0;
    uint32_t n_syms = 0;
    std::memcpy(&magic, raw + 0, 8);
    std::memcpy(&file_rows, raw + 8, 8);
    std::memcpy(&file_rgs, raw + 16, 8);
    std::memcpy(&n_rg, raw + 24, 8);
    std::memcpy(&n_syms, raw + 32, 4);
    const uint64_t kMaxI64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    if (magic != kWarpFsstMagic || n_syms > 255U || file_rgs == 0ULL ||
        file_rgs > kMaxI64 || file_rows > kMaxI64) return false;
    if (static_cast<uint64_t>(row_idx) >= file_rows) return false;
    uint64_t want_n_rg = 1ULL + (file_rows - 1ULL) / file_rgs;
    if (n_rg != want_n_rg || n_rg + 1ULL > (raw_bytes - kWarpFsstHeaderSize) / 8ULL) return false;
    const size_t table_end = kWarpFsstHeaderSize + static_cast<size_t>(n_rg + 1ULL) * 8ULL;
    if (table_end > raw_bytes) return false;

    uint64_t g = static_cast<uint64_t>(row_idx) / file_rgs;
    size_t k = static_cast<size_t>(static_cast<uint64_t>(row_idx) % file_rgs);
    if (g >= n_rg) return false;

    uint64_t bo = 0, be = 0;
    std::memcpy(&bo, raw + kWarpFsstHeaderSize + static_cast<size_t>(g) * 8ULL, 8);
    std::memcpy(&be, raw + kWarpFsstHeaderSize + static_cast<size_t>(g + 1ULL) * 8ULL, 8);
    if (bo < table_end || be > raw_bytes || be < bo + 8ULL) return false;

    uint64_t rcnt_u = std::min<uint64_t>(file_rgs, file_rows - g * file_rgs);
    size_t bsz = static_cast<size_t>(be - bo);
    if (rcnt_u > bsz || k >= static_cast<size_t>(rcnt_u)) return false;
    size_t rcnt_file = static_cast<size_t>(rcnt_u);

    const uint8_t* blk = raw + bo;
    uint32_t rg_flags = 0, payload_bytes = 0;
    std::memcpy(&rg_flags, blk + 0, 4);
    std::memcpy(&payload_bytes, blk + 4, 4);

    const uint8_t* cptr = nullptr;
    size_t clen = 0;
    if ((rg_flags & 1U) != 0U) {
        size_t n_chk = (rcnt_file + 63U) / 64U + 1U;
        if (n_chk > (bsz - 8U) / 4U) return false;
        size_t hdr_sz = 8U + n_chk * 4U + rcnt_file;
        if (hdr_sz > bsz || static_cast<size_t>(payload_bytes) > bsz - hdr_sz) return false;
        const uint8_t* chk_p = blk + 8U;
        const uint8_t* lens = chk_p + n_chk * 4U;
        const uint8_t* pay = lens + rcnt_file;
        uint32_t off = 0;
        std::memcpy(&off, chk_p + (k >> 6) * 4U, 4);
        for (size_t j = (k & ~size_t(63U)); j < k; ++j) {
            if (static_cast<uint64_t>(off) + lens[j] > payload_bytes) return false;
            off += lens[j];
        }
        clen = lens[k];
        if (static_cast<uint64_t>(off) + clen > payload_bytes) return false;
        cptr = pay + off;
    } else {
        if (rcnt_file + 1U > (bsz - 8U) / 4U) return false;
        size_t hdr_sz = 8U + (rcnt_file + 1U) * 4U;
        if (hdr_sz > bsz || static_cast<size_t>(payload_bytes) > bsz - hdr_sz) return false;
        const uint8_t* offs_p = blk + 8U;
        const uint8_t* pay = blk + hdr_sz;
        uint32_t c0 = 0, c1 = 0;
        std::memcpy(&c0, offs_p + k * 4U, 4);
        std::memcpy(&c1, offs_p + (k + 1U) * 4U, 4);
        if (c1 < c0 || c1 > payload_bytes) return false;
        cptr = pay + c0;
        clen = c1 - c0;
    }

    if (clen == 0U) return true;
    uint64_t sym_val[256];
    uint8_t sym_len[256];
    std::memcpy(sym_val, raw + 40, sizeof(sym_val));
    std::memcpy(sym_len, raw + 40 + sizeof(sym_val), sizeof(sym_len));
    for (size_t c = 0; c < 256U; ++c) {
        if (sym_len[c] > 8U) return false;
    }

    out_str.resize(clen * 8ULL + 8ULL);
    uint8_t* dst = reinterpret_cast<uint8_t*>(out_str.data());
    size_t pos = 0, out_n = 0;
    while (pos < clen) {
        uint8_t c = cptr[pos++];
        if (c != kWarpFsstEscape) {
            uint64_t w = sym_val[c];
            std::memcpy(dst + out_n, &w, 8);
            out_n += sym_len[c];
        } else if (pos < clen) {
            dst[out_n++] = cptr[pos++];
        }
    }
    out_str.resize(out_n);
    return true;
}

bool fsst_slice_file_to_gs(
    const std::string& data_path,
    int64_t n_rows,
    int64_t row_group_size,
    int64_t start_row,
    int64_t count,
    const uint8_t* valid_slice,
    std::vector<uint8_t>& out_gs_bytes,
    std::vector<char>& out_blob) {
    if (count == 0) return start_row >= 0;
    if (start_row < 0 || count < 0 || start_row > n_rows || count > n_rows - start_row) return false;
    (void)row_group_size;

    std::vector<uint8_t> fbuf;
    if (!read_whole_file_fsst(data_path, fbuf)) return false;
    if (!fsst_validate_buffer(fbuf.data(), fbuf.size(), start_row + count)) return false;

    uint64_t file_rows = 0, file_rgs = 0;
    std::memcpy(&file_rows, fbuf.data() + 8, 8);
    std::memcpy(&file_rgs, fbuf.data() + 16, 8);

    uint64_t sym_val[256];
    uint8_t sym_len[256];
    std::memcpy(sym_val, fbuf.data() + 40, sizeof(sym_val));
    std::memcpy(sym_len, fbuf.data() + 40 + sizeof(sym_val), sizeof(sym_len));

    out_gs_bytes.reserve(static_cast<size_t>(count) * sizeof(GermanString));
    std::vector<char> dec_tmp;
    uint64_t ustart = static_cast<uint64_t>(start_row);
    uint64_t uend = ustart + static_cast<uint64_t>(count);
    uint64_t g_first = ustart / file_rgs;
    uint64_t g_last = (uend - 1ULL) / file_rgs;

    for (uint64_t g = g_first; g <= g_last; ++g) {
        uint64_t rg_lo = g * file_rgs;
        size_t rcnt_file = static_cast<size_t>(std::min<uint64_t>(file_rgs, file_rows - rg_lo));
        size_t k_lo = static_cast<size_t>(std::max<uint64_t>(ustart, rg_lo) - rg_lo);
        size_t k_hi = static_cast<size_t>(std::min<uint64_t>(uend, rg_lo + rcnt_file) - rg_lo);

        uint64_t bo = 0;
        std::memcpy(&bo, fbuf.data() + kWarpFsstHeaderSize + static_cast<size_t>(g) * 8ULL, 8);
        const uint8_t* blk = fbuf.data() + bo;
        uint32_t rg_flags = 0, payload_bytes = 0;
        std::memcpy(&rg_flags, blk + 0, 4);
        std::memcpy(&payload_bytes, blk + 4, 4);

        if ((rg_flags & 1U) != 0U) {
            size_t n_chk = (rcnt_file + 63U) / 64U + 1U;
            const uint8_t* chk_p = blk + 8U;
            const uint8_t* lens = chk_p + n_chk * 4U;
            const uint8_t* pay = lens + rcnt_file;
            uint32_t coff = 0;
            std::memcpy(&coff, chk_p + (k_lo >> 6) * 4U, 4);
            for (size_t j = (k_lo & ~size_t(63U)); j < k_lo; ++j) coff += lens[j];
            for (size_t k = k_lo; k < k_hi; ++k) {
                size_t out_i = static_cast<size_t>(rg_lo + k - ustart);
                uint8_t clen = lens[k];
                if (valid_slice && valid_slice[out_i] == 0) {
                    GermanString z{};
                    out_gs_bytes.insert(out_gs_bytes.end(), reinterpret_cast<const uint8_t*>(&z), reinterpret_cast<const uint8_t*>(&z) + sizeof(GermanString));
                } else {
                    dec_tmp.clear();
                    if (clen > 0U) fsst_decode_bytes_to_vec(sym_val, sym_len, pay + coff, clen, dec_tmp);
                    GermanString ng = gs_encode(std::string_view(dec_tmp.data(), dec_tmp.size()), out_blob);
                    out_gs_bytes.insert(out_gs_bytes.end(), reinterpret_cast<const uint8_t*>(&ng), reinterpret_cast<const uint8_t*>(&ng) + sizeof(GermanString));
                }
                coff += clen;
            }
        } else {
            size_t hdr_sz = 8U + (rcnt_file + 1U) * 4U;
            const uint8_t* offs_p = blk + 8U;
            const uint8_t* pay = blk + hdr_sz;
            for (size_t k = k_lo; k < k_hi; ++k) {
                size_t out_i = static_cast<size_t>(rg_lo + k - ustart);
                uint32_t c0 = 0, c1 = 0;
                std::memcpy(&c0, offs_p + k * 4U, 4);
                std::memcpy(&c1, offs_p + (k + 1U) * 4U, 4);
                if (valid_slice && valid_slice[out_i] == 0) {
                    GermanString z{};
                    out_gs_bytes.insert(out_gs_bytes.end(), reinterpret_cast<const uint8_t*>(&z), reinterpret_cast<const uint8_t*>(&z) + sizeof(GermanString));
                } else {
                    dec_tmp.clear();
                    if (c1 > c0) fsst_decode_bytes_to_vec(sym_val, sym_len, pay + c0, c1 - c0, dec_tmp);
                    GermanString ng = gs_encode(std::string_view(dec_tmp.data(), dec_tmp.size()), out_blob);
                    out_gs_bytes.insert(out_gs_bytes.end(), reinterpret_cast<const uint8_t*>(&ng), reinterpret_cast<const uint8_t*>(&ng) + sizeof(GermanString));
                }
            }
        }
    }
    return true;
}

}  // namespace warpdb
