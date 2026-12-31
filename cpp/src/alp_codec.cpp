#include "warpdb/alp_codec.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace warpdb {
namespace {

constexpr double kAlpPow10F64[23] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
    1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
    1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

constexpr float kAlpPow10F32[11] = {
    1e0f, 1e1f, 1e2f, 1e3f, 1e4f, 1e5f, 1e6f, 1e7f, 1e8f, 1e9f, 1e10f
};

inline uint64_t f64_to_u64(double v) {
    uint64_t u = 0;
    std::memcpy(&u, &v, 8);
    return u;
}

inline double u64_to_f64(uint64_t u) {
    double v = 0.0;
    std::memcpy(&v, &u, 8);
    return v;
}

inline uint32_t f32_to_u32(float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, 4);
    return u;
}

inline float u32_to_f32(uint32_t u) {
    float v = 0.0f;
    std::memcpy(&v, &u, 4);
    return v;
}

inline uint8_t bit_width_u64(uint64_t span) {
    if (span == 0ULL) return 0U;
    return static_cast<uint8_t>(64 - __builtin_clzll(span));
}

inline double alp_dec_val_f64(int64_t encoded, uint8_t e, uint8_t f) {
    double d = static_cast<double>(encoded);
    if (f > 0U) d *= kAlpPow10F64[f];
    if (e > 0U) d /= kAlpPow10F64[e];
    return d;
}

inline float alp_dec_val_f32(int64_t encoded, uint8_t e, uint8_t f) {
    float d = static_cast<float>(encoded);
    if (f > 0U) d *= kAlpPow10F32[f];
    if (e > 0U) d /= kAlpPow10F32[e];
    return d;
}

inline bool alp_try_encode_one_f64(double v, uint8_t e, uint8_t f, int64_t& out_enc) {
    if (!std::isfinite(v)) return false;
    double scaled = v;
    if (e > 0U) scaled *= kAlpPow10F64[e];
    if (f > 0U) scaled /= kAlpPow10F64[f];
    if (!std::isfinite(scaled) || std::fabs(scaled) > 4503599627370495.0) return false; // 2^52 - 1 exact int double
    int64_t enc = static_cast<int64_t>(std::llrint(scaled));
    double dec = alp_dec_val_f64(enc, e, f);
    if (f64_to_u64(dec) != f64_to_u64(v)) return false;
    out_enc = enc;
    return true;
}

inline bool alp_try_encode_one_f32(float v, uint8_t e, uint8_t f, int64_t& out_enc) {
    if (!std::isfinite(v)) return false;
    float scaled = v;
    if (e > 0U) scaled *= kAlpPow10F32[e];
    if (f > 0U) scaled /= kAlpPow10F32[f];
    if (!std::isfinite(scaled) || std::fabs(scaled) > 8388607.0f) return false; // 2^23 - 1 exact int float
    int64_t enc = static_cast<int64_t>(std::llrint(static_cast<double>(scaled)));
    float dec = alp_dec_val_f32(enc, e, f);
    if (f32_to_u32(dec) != f32_to_u32(v)) return false;
    out_enc = enc;
    return true;
}

struct AlpCandidate {
    uint8_t e = 0;
    uint8_t f = 0;
    uint64_t est_bits = 0;
};

template <typename T>
uint64_t eval_candidate_bits(
    const T* vals,
    size_t n,
    uint8_t e,
    uint8_t f,
    bool is_f64) {
    int64_t mn = std::numeric_limits<int64_t>::max();
    int64_t mx = std::numeric_limits<int64_t>::min();
    size_t n_exc = 0;
    size_t n_ok = 0;
    for (size_t i = 0; i < n; ++i) {
        int64_t enc = 0;
        bool ok = is_f64
            ? alp_try_encode_one_f64(static_cast<double>(vals[i]), e, f, enc)
            : alp_try_encode_one_f32(static_cast<float>(vals[i]), e, f, enc);
        if (!ok) {
            ++n_exc;
        } else {
            ++n_ok;
            if (enc < mn) mn = enc;
            if (enc > mx) mx = enc;
        }
    }
    uint8_t bw = 0;
    if (n_ok > 0) {
        uint64_t span = static_cast<uint64_t>(mx) - static_cast<uint64_t>(mn);
        bw = bit_width_u64(span);
    }
    uint64_t exc_bits = static_cast<uint64_t>(n_exc) * (16ULL + (is_f64 ? 64ULL : 32ULL));
    return static_cast<uint64_t>(n) * static_cast<uint64_t>(bw) + exc_bits;
}

template <typename T>
std::vector<std::pair<uint8_t, uint8_t>> select_top_candidates(
    const T* data,
    const uint8_t* valid,
    int64_t n_rows,
    bool is_f64) {
    constexpr size_t kMaxSample = 1024;
    std::vector<T> sample;
    sample.reserve(kMaxSample);
    int64_t stride = std::max<int64_t>(1, n_rows / static_cast<int64_t>(kMaxSample));
    for (int64_t i = 0; i < n_rows && sample.size() < kMaxSample; i += stride) {
        if (valid && valid[i] == 0) continue;
        sample.push_back(data[i]);
    }
    if (sample.empty()) return {{0, 0}};

    uint8_t max_e = is_f64 ? 16U : 9U;
    std::vector<AlpCandidate> cands;
    cands.reserve(160);
    for (uint8_t e = 0; e <= max_e; ++e) {
        for (uint8_t f = 0; f <= e; ++f) {
            uint64_t bits = eval_candidate_bits(sample.data(), sample.size(), e, f, is_f64);
            cands.push_back({e, f, bits});
        }
    }
    std::sort(cands.begin(), cands.end(), [](const AlpCandidate& a, const AlpCandidate& b) {
        if (a.est_bits != b.est_bits) return a.est_bits < b.est_bits;
        if (a.f != b.f) return a.f < b.f;
        return a.e < b.e;
    });
    std::vector<std::pair<uint8_t, uint8_t>> top;
    for (size_t i = 0; i < cands.size() && top.size() < 4; ++i) {
        top.emplace_back(cands[i].e, cands[i].f);
    }
    return top;
}

void bitpack_u64(const uint64_t* deltas, size_t n, uint8_t bw, std::vector<uint8_t>& out) {
    if (bw == 0U || n == 0) return;
    size_t n_words = (n * static_cast<size_t>(bw) + 63ULL) / 64ULL;
    size_t base_off = out.size();
    out.resize(base_off + n_words * 8ULL, 0U);
    if (bw == 64U) {
        std::memcpy(out.data() + base_off, deltas, n * 8ULL);
        return;
    }
    uint64_t stack_words[kWarpAlpVecSize];
    std::vector<uint64_t> heap_words;
    uint64_t* words = stack_words;
    if (n_words > kWarpAlpVecSize) {
        heap_words.assign(n_words, 0ULL);
        words = heap_words.data();
    } else {
        std::memset(stack_words, 0, n_words * 8ULL);
    }
    size_t bit_pos = 0;
    for (size_t i = 0; i < n; ++i) {
        uint64_t v = deltas[i];
        size_t wi = bit_pos >> 6;
        unsigned sh = static_cast<unsigned>(bit_pos & 63U);
        words[wi] |= (v << sh);
        if (sh + bw > 64U) {
            words[wi + 1] |= (v >> (64U - sh));
        }
        bit_pos += bw;
    }
    std::memcpy(out.data() + base_off, words, n_words * 8ULL);
}

void bitunpack_u64(const uint8_t* src, size_t n, uint8_t bw, uint64_t* deltas) {
    if (bw == 0U) {
        std::memset(deltas, 0, n * sizeof(uint64_t));
        return;
    }
    if (bw == 64U) {
        std::memcpy(deltas, src, n * 8ULL);
        return;
    }
    const uint64_t mask = (1ULL << bw) - 1ULL;
    size_t bit_pos = 0;
    for (size_t i = 0; i < n; ++i) {
        size_t wi = bit_pos >> 6;
        unsigned sh = static_cast<unsigned>(bit_pos & 63U);
        uint64_t w0 = 0;
        std::memcpy(&w0, src + wi * 8ULL, 8ULL);
        uint64_t v = w0 >> sh;
        if (sh + bw > 64U) {
            uint64_t w1 = 0;
            std::memcpy(&w1, src + (wi + 1ULL) * 8ULL, 8ULL);
            v |= (w1 << (64U - sh));
        }
        deltas[i] = v & mask;
        bit_pos += bw;
    }
}

template <typename T>
bool alp_encode_impl(
    const T* data,
    const uint8_t* valid,
    int64_t n_rows,
    bool is_f64,
    std::vector<uint8_t>& out_buf,
    double min_ratio,
    uint64_t baseline_bytes) {
    if (n_rows <= 0) return false;
    const uint32_t elem_sz = is_f64 ? 8U : 4U;
    const uint64_t raw_bytes = static_cast<uint64_t>(n_rows) * static_cast<uint64_t>(elem_sz);
    const uint64_t base_cmp = (baseline_bytes > 0ULL) ? baseline_bytes : raw_bytes;

    auto top_cands = select_top_candidates(data, valid, n_rows, is_f64);
    const uint64_t n_vecs = (static_cast<uint64_t>(n_rows) + kWarpAlpVecSize - 1ULL) / kWarpAlpVecSize;

    const size_t hdr_bytes = 24ULL + (static_cast<size_t>(n_vecs) + 1ULL) * 8ULL;
    out_buf.clear();
    out_buf.reserve(hdr_bytes + static_cast<size_t>(raw_bytes / 2ULL));
    out_buf.resize(hdr_bytes, 0U);

    std::vector<uint64_t> vec_offs(static_cast<size_t>(n_vecs) + 1ULL, 0ULL);
    int64_t enc_buf[kWarpAlpVecSize];
    uint64_t delta_buf[kWarpAlpVecSize];
    uint16_t exc_pos[kWarpAlpVecSize];
    uint64_t exc_bits64[kWarpAlpVecSize];
    uint32_t exc_bits32[kWarpAlpVecSize];
    uint8_t is_exc[kWarpAlpVecSize];

    for (uint64_t v = 0; v < n_vecs; ++v) {
        vec_offs[static_cast<size_t>(v)] = static_cast<uint64_t>(out_buf.size());
        int64_t lo = static_cast<int64_t>(v * kWarpAlpVecSize);
        size_t cnt = static_cast<size_t>(std::min<int64_t>(kWarpAlpVecSize, n_rows - lo));

        // Pick best (e, f) among top candidates for this mini-vector
        uint8_t best_e = top_cands[0].first;
        uint8_t best_f = top_cands[0].second;
        uint64_t best_bytes = UINT64_MAX;
        for (const auto& ef : top_cands) {
            int64_t mn = std::numeric_limits<int64_t>::max();
            int64_t mx = std::numeric_limits<int64_t>::min();
            size_t n_exc = 0;
            size_t n_ok = 0;
            for (size_t j = 0; j < cnt; ++j) {
                if (valid && valid[lo + static_cast<int64_t>(j)] == 0) continue;
                int64_t enc = 0;
                bool ok = is_f64
                    ? alp_try_encode_one_f64(static_cast<double>(data[lo + static_cast<int64_t>(j)]), ef.first, ef.second, enc)
                    : alp_try_encode_one_f32(static_cast<float>(data[lo + static_cast<int64_t>(j)]), ef.first, ef.second, enc);
                if (!ok) ++n_exc;
                else { ++n_ok; if (enc < mn) mn = enc; if (enc > mx) mx = enc; }
            }
            uint8_t bw = n_ok > 0 ? bit_width_u64(static_cast<uint64_t>(mx) - static_cast<uint64_t>(mn)) : 0U;
            uint64_t pack_b = ((cnt * static_cast<size_t>(bw) + 63ULL) / 64ULL) * 8ULL;
            uint64_t tot_b = 16ULL + pack_b + static_cast<uint64_t>(n_exc) * (2ULL + elem_sz);
            if (tot_b < best_bytes) {
                best_bytes = tot_b;
                best_e = ef.first;
                best_f = ef.second;
            }
        }

        const uint64_t raw_vec_bytes = 1ULL + static_cast<uint64_t>(cnt) * static_cast<uint64_t>(elem_sz);
        if (best_bytes >= raw_vec_bytes) {
            out_buf.push_back(0U); // mode 0: RAW
            size_t pos = out_buf.size();
            out_buf.resize(pos + cnt * elem_sz);
            std::memcpy(out_buf.data() + pos, data + lo, cnt * elem_sz);
            continue;
        }

        int64_t mn = std::numeric_limits<int64_t>::max();
        int64_t mx = std::numeric_limits<int64_t>::min();
        uint16_t n_exc = 0;
        size_t n_ok = 0;
        for (size_t j = 0; j < cnt; ++j) {
            if (valid && valid[lo + static_cast<int64_t>(j)] == 0) {
                is_exc[j] = 2U; // null placeholder
                continue;
            }
            int64_t enc = 0;
            bool ok = is_f64
                ? alp_try_encode_one_f64(static_cast<double>(data[lo + static_cast<int64_t>(j)]), best_e, best_f, enc)
                : alp_try_encode_one_f32(static_cast<float>(data[lo + static_cast<int64_t>(j)]), best_e, best_f, enc);
            if (ok) {
                is_exc[j] = 0U;
                enc_buf[j] = enc;
                ++n_ok;
                if (enc < mn) mn = enc;
                if (enc > mx) mx = enc;
            } else {
                is_exc[j] = 1U;
                exc_pos[n_exc] = static_cast<uint16_t>(j);
                if (is_f64) exc_bits64[n_exc] = f64_to_u64(static_cast<double>(data[lo + static_cast<int64_t>(j)]));
                else exc_bits32[n_exc] = f32_to_u32(static_cast<float>(data[lo + static_cast<int64_t>(j)]));
                ++n_exc;
            }
        }
        int64_t for_base = (n_ok > 0) ? mn : 0LL;
        uint8_t bw = (n_ok > 0) ? bit_width_u64(static_cast<uint64_t>(mx) - static_cast<uint64_t>(mn)) : 0U;
        for (size_t j = 0; j < cnt; ++j) {
            delta_buf[j] = (is_exc[j] == 0U)
                ? (static_cast<uint64_t>(enc_buf[j]) - static_cast<uint64_t>(for_base))
                : 0ULL;
        }

        // Write 16-byte mini-vector header:
        // [0]: mode=1, [1]: e, [2]: f, [3]: bw, [4..5]: n_exc, [6..7]: 0, [8..15]: for_base
        uint8_t mhdr[16] = {};
        mhdr[0] = 1U;
        mhdr[1] = best_e;
        mhdr[2] = best_f;
        mhdr[3] = bw;
        std::memcpy(mhdr + 4, &n_exc, 2);
        std::memcpy(mhdr + 8, &for_base, 8);
        out_buf.insert(out_buf.end(), mhdr, mhdr + 16);

        bitpack_u64(delta_buf, cnt, bw, out_buf);
        if (n_exc > 0) {
            size_t ppos = out_buf.size();
            out_buf.resize(ppos + static_cast<size_t>(n_exc) * (2ULL + elem_sz));
            std::memcpy(out_buf.data() + ppos, exc_pos, static_cast<size_t>(n_exc) * 2ULL);
            if (is_f64) {
                std::memcpy(out_buf.data() + ppos + static_cast<size_t>(n_exc) * 2ULL, exc_bits64, static_cast<size_t>(n_exc) * 8ULL);
            } else {
                std::memcpy(out_buf.data() + ppos + static_cast<size_t>(n_exc) * 2ULL, exc_bits32, static_cast<size_t>(n_exc) * 4ULL);
            }
        }
    }
    vec_offs[static_cast<size_t>(n_vecs)] = static_cast<uint64_t>(out_buf.size());

    if (static_cast<double>(out_buf.size()) * min_ratio > static_cast<double>(base_cmp)) {
        out_buf.clear();
        return false;
    }

    uint64_t magic = kWarpAlpMagic;
    uint32_t vsz = kWarpAlpVecSize;
    uint64_t nr = static_cast<uint64_t>(n_rows);
    std::memcpy(out_buf.data() + 0, &magic, 8);
    std::memcpy(out_buf.data() + 8, &elem_sz, 4);
    std::memcpy(out_buf.data() + 12, &vsz, 4);
    std::memcpy(out_buf.data() + 16, &nr, 8);
    std::memcpy(out_buf.data() + 24, vec_offs.data(), vec_offs.size() * 8ULL);
    return true;
}

template <typename T>
bool alp_decode_range_impl(
    const uint8_t* raw,
    size_t raw_bytes,
    int64_t start_row,
    int64_t count,
    bool is_f64,
    T* out) {
    if (count == 0) return start_row >= 0;
    if (!raw || raw_bytes < 24ULL || start_row < 0 || count < 0) return false;
    uint64_t magic = 0, n_rows = 0;
    uint32_t elem_sz = 0, vsz = 0;
    std::memcpy(&magic, raw + 0, 8);
    std::memcpy(&elem_sz, raw + 8, 4);
    std::memcpy(&vsz, raw + 12, 4);
    std::memcpy(&n_rows, raw + 16, 8);
    if (magic != kWarpAlpMagic || elem_sz != (is_f64 ? 8U : 4U) || vsz != kWarpAlpVecSize) return false;
    if (n_rows > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return false;
    uint64_t ustart = static_cast<uint64_t>(start_row);
    uint64_t ucount = static_cast<uint64_t>(count);
    if (ustart > n_rows || ucount > n_rows - ustart) return false;
    uint64_t uend = ustart + ucount;
    uint64_t n_vecs = (n_rows == 0ULL) ? 0ULL : (1ULL + (n_rows - 1ULL) / vsz);
    if (n_vecs > (raw_bytes - 24ULL) / 8ULL) return false;
    if (n_vecs == (raw_bytes - 24ULL) / 8ULL) return false; // need n_vecs + 1 offsets
    const size_t table_end = 24ULL + (static_cast<size_t>(n_vecs) + 1ULL) * 8ULL;
    if (table_end > raw_bytes) return false;

    uint64_t v_first = ustart / vsz;
    uint64_t v_last = (uend - 1ULL) / vsz;
    if (v_last >= n_vecs) return false;
    uint64_t deltas[kWarpAlpVecSize];
    T tmp[kWarpAlpVecSize];

    for (uint64_t v = v_first; v <= v_last; ++v) {
        uint64_t bo = 0, be = 0;
        std::memcpy(&bo, raw + 24ULL + static_cast<size_t>(v) * 8ULL, 8);
        std::memcpy(&be, raw + 24ULL + static_cast<size_t>(v + 1ULL) * 8ULL, 8);
        if (bo < table_end || be > raw_bytes || be <= bo) return false;
        uint64_t v_lo = v * vsz;
        size_t cnt = static_cast<size_t>(std::min<uint64_t>(vsz, n_rows - v_lo));
        size_t bsz = static_cast<size_t>(be - bo);
        const uint8_t* blk = raw + bo;
        uint8_t mode = blk[0];
        if (mode == 0U) {
            if (bsz < 1ULL + cnt * elem_sz) return false;
            std::memcpy(tmp, blk + 1, cnt * elem_sz);
        } else if (mode == 1U) {
            if (bsz < 16ULL) return false;
            uint8_t e = blk[1];
            uint8_t f = blk[2];
            uint8_t bw = blk[3];
            uint16_t n_exc = 0;
            int64_t for_base = 0;
            std::memcpy(&n_exc, blk + 4, 2);
            std::memcpy(&for_base, blk + 8, 8);
            if ((is_f64 && (e > 22U || f > 22U || bw > 64U)) ||
                (!is_f64 && (e > 10U || f > 10U || bw > 32U)) ||
                n_exc > cnt) {
                return false;
            }
            size_t pack_b = ((cnt * static_cast<size_t>(bw) + 63ULL) / 64ULL) * 8ULL;
            size_t exc_b = static_cast<size_t>(n_exc) * (2ULL + elem_sz);
            if (16ULL + pack_b + exc_b > bsz) return false;
            bitunpack_u64(blk + 16, cnt, bw, deltas);
            if (is_f64) {
                double p10_f = kAlpPow10F64[f];
                double p10_e = kAlpPow10F64[e];
                for (size_t j = 0; j < cnt; ++j) {
                    int64_t sv = static_cast<int64_t>(static_cast<uint64_t>(for_base) + deltas[j]);
                    double d = static_cast<double>(sv);
                    if (f > 0U) d *= p10_f;
                    if (e > 0U) d /= p10_e;
                    tmp[j] = static_cast<T>(d);
                }
            } else {
                float p10_f = kAlpPow10F32[f];
                float p10_e = kAlpPow10F32[e];
                for (size_t j = 0; j < cnt; ++j) {
                    int64_t sv = static_cast<int64_t>(static_cast<uint64_t>(for_base) + deltas[j]);
                    float d = static_cast<float>(sv);
                    if (f > 0U) d *= p10_f;
                    if (e > 0U) d /= p10_e;
                    tmp[j] = static_cast<T>(d);
                }
            }
            const uint8_t* ep_ptr = blk + 16ULL + pack_b;
            const uint8_t* ev_ptr = ep_ptr + static_cast<size_t>(n_exc) * 2ULL;
            for (uint16_t k = 0; k < n_exc; ++k) {
                uint16_t pos = 0;
                std::memcpy(&pos, ep_ptr + static_cast<size_t>(k) * 2ULL, 2);
                if (pos >= cnt) return false;
                if (is_f64) {
                    uint64_t bits = 0;
                    std::memcpy(&bits, ev_ptr + static_cast<size_t>(k) * 8ULL, 8);
                    double dv = u64_to_f64(bits);
                    tmp[pos] = static_cast<T>(dv);
                } else {
                    uint32_t bits = 0;
                    std::memcpy(&bits, ev_ptr + static_cast<size_t>(k) * 4ULL, 4);
                    float fv = u32_to_f32(bits);
                    tmp[pos] = static_cast<T>(fv);
                }
            }
        } else {
            return false;
        }
        uint64_t copy_lo = std::max<uint64_t>(ustart, v_lo);
        uint64_t copy_hi = std::min<uint64_t>(uend, v_lo + cnt);
        size_t dst_off = static_cast<size_t>(copy_lo - ustart);
        size_t src_off = static_cast<size_t>(copy_lo - v_lo);
        size_t ncopy = static_cast<size_t>(copy_hi - copy_lo);
        std::memcpy(out + dst_off, tmp + src_off, ncopy * sizeof(T));
    }
    return true;
}

bool read_whole_file_alp(const std::string& path, std::vector<uint8_t>& out) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < 0) {
        ::close(fd);
        return false;
    }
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

bool alp_encode_f64(
    const double* data,
    const uint8_t* valid,
    int64_t n_rows,
    std::vector<uint8_t>& out_buf,
    double min_ratio,
    uint64_t baseline_bytes) {
    return alp_encode_impl<double>(data, valid, n_rows, true, out_buf, min_ratio, baseline_bytes);
}

bool alp_encode_f32(
    const float* data,
    const uint8_t* valid,
    int64_t n_rows,
    std::vector<uint8_t>& out_buf,
    double min_ratio,
    uint64_t baseline_bytes) {
    return alp_encode_impl<float>(data, valid, n_rows, false, out_buf, min_ratio, baseline_bytes);
}

bool alp_decode_range_f64(
    const uint8_t* raw,
    size_t raw_bytes,
    int64_t start_row,
    int64_t count,
    double* out) {
    return alp_decode_range_impl<double>(raw, raw_bytes, start_row, count, true, out);
}

bool alp_decode_range_f32(
    const uint8_t* raw,
    size_t raw_bytes,
    int64_t start_row,
    int64_t count,
    float* out) {
    return alp_decode_range_impl<float>(raw, raw_bytes, start_row, count, false, out);
}

bool alp_validate_buffer(
    const uint8_t* raw,
    size_t raw_bytes,
    int64_t expected_rows,
    bool is_f64) {
    if (expected_rows < 0) return false;
    if (!raw || raw_bytes < 24ULL) return false;
    uint64_t magic = 0, n_rows = 0;
    uint32_t elem_sz = 0, vsz = 0;
    std::memcpy(&magic, raw + 0, 8);
    std::memcpy(&elem_sz, raw + 8, 4);
    std::memcpy(&vsz, raw + 12, 4);
    std::memcpy(&n_rows, raw + 16, 8);
    const uint32_t want_elem = is_f64 ? 8U : 4U;
    if (magic != kWarpAlpMagic || elem_sz != want_elem || vsz != kWarpAlpVecSize) return false;
    if (n_rows > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return false;
    if (n_rows < static_cast<uint64_t>(expected_rows)) return false;
    uint64_t n_vecs = (n_rows == 0ULL) ? 0ULL : (1ULL + (n_rows - 1ULL) / vsz);
    if (n_vecs >= (raw_bytes - 24ULL) / 8ULL) {
        if (n_vecs == 0ULL && raw_bytes >= 32ULL) {
            // ok
        } else if (n_vecs + 1ULL > (raw_bytes - 24ULL) / 8ULL) {
            return false;
        }
    }
    const size_t table_end = 24ULL + (static_cast<size_t>(n_vecs) + 1ULL) * 8ULL;
    if (table_end > raw_bytes) return false;

    for (uint64_t v = 0; v < n_vecs; ++v) {
        uint64_t bo = 0, be = 0;
        std::memcpy(&bo, raw + 24ULL + static_cast<size_t>(v) * 8ULL, 8);
        std::memcpy(&be, raw + 24ULL + static_cast<size_t>(v + 1ULL) * 8ULL, 8);
        if (bo < table_end || be > raw_bytes || be <= bo) return false;
        uint64_t v_lo = v * vsz;
        size_t cnt = static_cast<size_t>(std::min<uint64_t>(vsz, n_rows - v_lo));
        size_t bsz = static_cast<size_t>(be - bo);
        const uint8_t* blk = raw + bo;
        uint8_t mode = blk[0];
        if (mode == 0U) {
            if (bsz < 1ULL + cnt * elem_sz) return false;
        } else if (mode == 1U) {
            if (bsz < 16ULL) return false;
            uint8_t e = blk[1], f = blk[2], bw = blk[3];
            uint16_t n_exc = 0;
            std::memcpy(&n_exc, blk + 4, 2);
            if ((is_f64 && (e > 22U || f > 22U || bw > 64U)) ||
                (!is_f64 && (e > 10U || f > 10U || bw > 32U)) ||
                n_exc > cnt) {
                return false;
            }
            size_t pack_b = ((cnt * static_cast<size_t>(bw) + 63ULL) / 64ULL) * 8ULL;
            size_t exc_b = static_cast<size_t>(n_exc) * (2ULL + elem_sz);
            if (16ULL + pack_b + exc_b > bsz) return false;
            const uint8_t* ep = blk + 16ULL + pack_b;
            int32_t prev_pos = -1;
            for (uint16_t k = 0; k < n_exc; ++k) {
                uint16_t pos = 0;
                std::memcpy(&pos, ep + static_cast<size_t>(k) * 2ULL, 2);
                if (pos >= cnt || static_cast<int32_t>(pos) <= prev_pos) return false;
                prev_pos = static_cast<int32_t>(pos);
            }
        } else {
            return false;
        }
    }
    return true;
}

bool alp_read_file_f64(
    const std::string& path,
    int64_t start_row,
    int64_t count,
    std::vector<double>& out_vals) {
    if (start_row < 0 || count < 0) return false;
    std::vector<uint8_t> raw;
    if (!read_whole_file_alp(path, raw)) return false;
    out_vals.resize(static_cast<size_t>(count));
    return alp_decode_range_f64(raw.data(), raw.size(), start_row, count, out_vals.data());
}

bool alp_read_file_f32(
    const std::string& path,
    int64_t start_row,
    int64_t count,
    std::vector<float>& out_vals) {
    if (start_row < 0 || count < 0) return false;
    std::vector<uint8_t> raw;
    if (!read_whole_file_alp(path, raw)) return false;
    out_vals.resize(static_cast<size_t>(count));
    return alp_decode_range_f32(raw.data(), raw.size(), start_row, count, out_vals.data());
}

}  // namespace warpdb
