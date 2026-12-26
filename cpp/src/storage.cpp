#include "warpdb/storage.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "warpdb/json_mini.hpp"
#include "warpdb/lz4_mini.hpp"
#include "warpdb/v4_storage.hpp"

namespace warpdb {

void ensure_dir(const std::string& path) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
}

std::string read_file_text(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) throw std::runtime_error("Failed to open file: " + path);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void write_file_bytes_aligned(const std::string& path, const void* data, size_t nbytes) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) throw std::runtime_error("Failed to write file: " + path);
    static const uint8_t zeros[64] = {};
    if (nbytes > 0) {
        std::fwrite(data, 1, nbytes, f);
        size_t rem = nbytes & 63U;
        if (rem != 0) std::fwrite(zeros, 1, 64 - rem, f);
    } else {
        std::fwrite(zeros, 1, 64, f);
    }
    std::fclose(f);
}

template <typename OffT>
static std::vector<ZoneMap> write_str_lz4_impl(
    int64_t n_rows,
    const OffT* offsets,
    const char* bytes,
    const uint8_t* valid,
    const std::string& data_path,
    int64_t rg_size) {
    std::vector<ZoneMap> zones;
    if (n_rows <= 0) {
        uint64_t hdr[2] = {0ULL, 16ULL};
        write_file_bytes_aligned(data_path, hdr, sizeof(hdr));
        return zones;
    }
    int64_t n_rg = (n_rows + rg_size - 1) / rg_size;
    zones.resize(static_cast<size_t>(n_rg));
    std::vector<std::vector<uint8_t>> blocks(static_cast<size_t>(n_rg));

    unsigned nthreads = std::thread::hardware_concurrency();
    if (nthreads == 0) nthreads = 1;
    if (static_cast<int64_t>(nthreads) > n_rg) nthreads = static_cast<unsigned>(n_rg);

    std::atomic<int64_t> next_g{0};
    auto worker = [&]() {
        std::vector<uint8_t> raw_buf;
        std::vector<uint8_t> comp_buf;
        for (;;) {
            int64_t g = next_g.fetch_add(1, std::memory_order_relaxed);
            if (g >= n_rg) break;
            int64_t lo = g * rg_size;
            int64_t hi = std::min(n_rows, lo + rg_size);
            size_t rcnt = static_cast<size_t>(hi - lo);

            ZoneMap zm;
            size_t total_chars = 0;
            size_t max_len = 0;
            for (int64_t i = lo; i < hi; ++i) {
                if (valid && valid[i] == 0) {
                    ++zm.null_count;
                    continue;
                }
                OffT o0 = offsets[i];
                OffT o1 = offsets[i + 1];
                size_t len = (o1 > o0) ? static_cast<size_t>(o1 - o0) : 0;
                total_chars += len;
                if (len > max_len) max_len = len;
                uint32_t p = gs_pack_prefix(bytes + o0, static_cast<uint32_t>(len));
                if (!zm.has_bounds) {
                    zm.min_prefix = zm.max_prefix = p;
                    zm.has_bounds = true;
                } else {
                    if (p < zm.min_prefix) zm.min_prefix = p;
                    if (p > zm.max_prefix) zm.max_prefix = p;
                }
            }
            zones[static_cast<size_t>(g)] = zm;

            bool use_u8_lens = (max_len <= 255);
            size_t meta_bytes = use_u8_lens ? rcnt : ((rcnt + 1) * sizeof(uint32_t));
            size_t raw_bytes = meta_bytes + total_chars;
            raw_buf.resize(raw_bytes);
            uint8_t* rchars = raw_buf.data() + meta_bytes;
            uint32_t cur = 0;
            if (use_u8_lens) {
                uint8_t* rlens = raw_buf.data();
                for (size_t k = 0; k < rcnt; ++k) {
                    int64_t i = lo + static_cast<int64_t>(k);
                    if (valid && valid[i] == 0) { rlens[k] = 0; continue; }
                    OffT o0 = offsets[i];
                    OffT o1 = offsets[i + 1];
                    size_t len = (o1 > o0) ? static_cast<size_t>(o1 - o0) : 0;
                    rlens[k] = static_cast<uint8_t>(len);
                    if (len > 0) {
                        std::memcpy(rchars + cur, bytes + o0, len);
                        cur += static_cast<uint32_t>(len);
                    }
                }
            } else {
                auto* roffs = reinterpret_cast<uint32_t*>(raw_buf.data());
                for (size_t k = 0; k < rcnt; ++k) {
                    roffs[k] = cur;
                    int64_t i = lo + static_cast<int64_t>(k);
                    if (valid && valid[i] == 0) continue;
                    OffT o0 = offsets[i];
                    OffT o1 = offsets[i + 1];
                    size_t len = (o1 > o0) ? static_cast<size_t>(o1 - o0) : 0;
                    if (len > 0) {
                        std::memcpy(rchars + cur, bytes + o0, len);
                        cur += static_cast<uint32_t>(len);
                    }
                }
                roffs[rcnt] = cur;
            }

            lz4_compress_block(raw_buf.data(), raw_bytes, comp_buf);
            bool use_comp = (comp_buf.size() + 64 < raw_bytes);
            uint32_t hdr[2] = {
                static_cast<uint32_t>(raw_bytes) | (use_u8_lens ? 0x80000000U : 0U),
                use_comp ? static_cast<uint32_t>(comp_buf.size()) : 0U
            };
            auto& blk = blocks[static_cast<size_t>(g)];
            const uint8_t* payload = use_comp ? comp_buf.data() : raw_buf.data();
            size_t psz = use_comp ? comp_buf.size() : raw_bytes;
            blk.resize(8 + psz);
            std::memcpy(blk.data(), hdr, 8);
            if (psz > 0) std::memcpy(blk.data() + 8, payload, psz);
        }
    };

    if (nthreads <= 1) {
        worker();
    } else {
        std::vector<std::thread> ths;
        ths.reserve(nthreads - 1);
        for (unsigned t = 1; t < nthreads; ++t) ths.emplace_back(worker);
        worker();
        for (auto& th : ths) th.join();
    }

    FILE* f = std::fopen(data_path.c_str(), "wb");
    if (!f) throw std::runtime_error("Failed to write STR_LZ4 file: " + data_path);
    uint64_t n_rg_u64 = static_cast<uint64_t>(n_rg);
    std::vector<uint64_t> rg_offs(static_cast<size_t>(n_rg) + 1);
    uint64_t cur_off = 8ULL + static_cast<uint64_t>(n_rg + 1) * 8ULL;
    for (int64_t g = 0; g < n_rg; ++g) {
        rg_offs[static_cast<size_t>(g)] = cur_off;
        cur_off += blocks[static_cast<size_t>(g)].size();
    }
    rg_offs[static_cast<size_t>(n_rg)] = cur_off;

    std::fwrite(&n_rg_u64, sizeof(uint64_t), 1, f);
    std::fwrite(rg_offs.data(), sizeof(uint64_t), rg_offs.size(), f);
    for (int64_t g = 0; g < n_rg; ++g) {
        const auto& blk = blocks[static_cast<size_t>(g)];
        if (!blk.empty()) std::fwrite(blk.data(), 1, blk.size(), f);
    }
    static const uint8_t zeros[64] = {};
    size_t rem = static_cast<size_t>(cur_off) & 63U;
    if (rem != 0) std::fwrite(zeros, 1, 64 - rem, f);
    std::fclose(f);
    return zones;
}

std::vector<ZoneMap> write_str_lz4_from_offsets32(
    int64_t n_rows,
    const int32_t* offsets,
    const char* bytes,
    const uint8_t* valid,
    const std::string& data_path,
    int64_t row_group_size) {
    return write_str_lz4_impl<int32_t>(n_rows, offsets, bytes, valid, data_path, row_group_size);
}

std::vector<ZoneMap> write_str_lz4_from_offsets64(
    int64_t n_rows,
    const int64_t* offsets,
    const char* bytes,
    const uint8_t* valid,
    const std::string& data_path,
    int64_t row_group_size) {
    return write_str_lz4_impl<int64_t>(n_rows, offsets, bytes, valid, data_path, row_group_size);
}

void read_str_lz4_to_offsets64(
    const std::string& data_path,
    int64_t n_rows,
    int64_t row_group_size,
    std::vector<int64_t>& out_offsets,
    std::vector<char>& out_bytes) {
    out_offsets.assign(static_cast<size_t>(n_rows) + 1, 0);
    out_bytes.clear();
    if (n_rows <= 0) return;

    FILE* f = std::fopen(data_path.c_str(), "rb");
    if (!f) throw std::runtime_error("Failed to open STR_LZ4 file: " + data_path);
    std::fseek(f, 0, SEEK_END);
    long fsz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> fbuf(static_cast<size_t>(std::max<long>(0, fsz)));
    if (!fbuf.empty()) {
        if (std::fread(fbuf.data(), 1, fbuf.size(), f) != fbuf.size()) {
            std::fclose(f);
            throw std::runtime_error("Short read on STR_LZ4 file: " + data_path);
        }
    }
    std::fclose(f);
    if (fbuf.size() < 16) throw std::runtime_error("Corrupt STR_LZ4 header: " + data_path);

    uint64_t n_rg = 0;
    std::memcpy(&n_rg, fbuf.data(), 8);
    if (fbuf.size() < 8 + (n_rg + 1) * 8) throw std::runtime_error("Truncated STR_LZ4 rg table");
    std::vector<uint64_t> rg_offs(static_cast<size_t>(n_rg) + 1);
    std::memcpy(rg_offs.data(), fbuf.data() + 8, (static_cast<size_t>(n_rg) + 1) * 8);

    std::vector<uint8_t> raw_buf;
    int64_t cur_byte = 0;
    for (uint64_t g = 0; g < n_rg; ++g) {
        int64_t lo = static_cast<int64_t>(g) * row_group_size;
        int64_t hi = std::min(n_rows, lo + row_group_size);
        size_t rcnt = static_cast<size_t>(hi - lo);
        uint64_t bo = rg_offs[static_cast<size_t>(g)];
        uint64_t be = rg_offs[static_cast<size_t>(g) + 1];
        if (be < bo + 8 || be > fbuf.size()) throw std::runtime_error("Corrupt STR_LZ4 block range");
        uint32_t raw_hdr = 0, comp_bytes = 0;
        std::memcpy(&raw_hdr, fbuf.data() + bo, 4);
        std::memcpy(&comp_bytes, fbuf.data() + bo + 4, 4);
        bool is_u8 = (raw_hdr & 0x80000000U) != 0U;
        uint32_t raw_bytes = raw_hdr & 0x7FFFFFFFU;
        const uint8_t* payload = nullptr;
        if (comp_bytes == 0) {
            payload = fbuf.data() + bo + 8;
        } else {
            raw_buf.resize(raw_bytes);
            if (!lz4_decompress_block(fbuf.data() + bo + 8, comp_bytes, raw_buf.data(), raw_bytes)) {
                throw std::runtime_error("STR_LZ4 decompression failed");
            }
            payload = raw_buf.data();
        }
        if (is_u8) {
            if (raw_bytes < rcnt) throw std::runtime_error("Corrupt STR_LZ4 u8 block");
            const uint8_t* rlens = payload;
            const char* rchars = reinterpret_cast<const char*>(payload + rcnt);
            uint32_t rg_chars = raw_bytes - static_cast<uint32_t>(rcnt);
            out_bytes.insert(out_bytes.end(), rchars, rchars + rg_chars);
            int64_t lcur = cur_byte;
            for (size_t k = 0; k < rcnt; ++k) {
                out_offsets[static_cast<size_t>(lo) + k] = lcur;
                lcur += static_cast<int64_t>(rlens[k]);
            }
            cur_byte = lcur;
        } else {
            size_t offs_bytes = (rcnt + 1) * sizeof(uint32_t);
            if (raw_bytes < offs_bytes) throw std::runtime_error("Corrupt STR_LZ4 decoded block");
            const auto* roffs = reinterpret_cast<const uint32_t*>(payload);
            const char* rchars = reinterpret_cast<const char*>(payload + offs_bytes);
            uint32_t rg_chars = roffs[rcnt];
            out_bytes.insert(out_bytes.end(), rchars, rchars + rg_chars);
            for (size_t k = 0; k < rcnt; ++k) {
                out_offsets[static_cast<size_t>(lo) + k] = cur_byte + static_cast<int64_t>(roffs[k]);
            }
            cur_byte += static_cast<int64_t>(rg_chars);
        }
    }
    out_offsets[static_cast<size_t>(n_rows)] = cur_byte;
}

std::shared_ptr<TableMeta> open_table_meta(const std::string& dir_path, const std::string& name_override) {
    if (is_v4_table_dir(dir_path)) {
        return open_v4_table_meta(dir_path, name_override);
    }
    std::string meta_path = dir_path + "/table.meta.json";
    std::string txt = read_file_text(meta_path);
    JsonValue root = parse_json(txt);

    auto tm = std::make_shared<TableMeta>();
    tm->path = dir_path;
    tm->format_version = root.has("version") ? static_cast<int32_t>(root.at("version").as_int()) : 2;
    tm->name = name_override.empty() ? root.at("name").sval : name_override;
    tm->num_rows = root.at("num_rows").as_int();
    tm->row_group_size = root.has("row_group_size") ? root.at("row_group_size").as_int() : kDefaultRowGroupSize;

    const auto& cols = root.at("columns").arr;
    tm->columns.reserve(cols.size());
    for (const auto& cj : cols) {
        ColumnMeta cm;
        cm.index = static_cast<int32_t>(cj.at("index").as_int());
        cm.name = cj.at("name").sval;
        cm.dtype = parse_warp_type(cj.at("dtype").sval);
        cm.has_nulls = cj.has("has_nulls") ? cj.at("has_nulls").bval : false;
        if (cj.has("phys_encoding") && cj.at("phys_encoding").is_string()) {
            cm.phys_encoding = parse_phys_encoding(cj.at("phys_encoding").sval);
        }
        if (cj.has("phys_base") && !cj.at("phys_base").is_null()) {
            cm.phys_base = cj.at("phys_base").as_int();
        }
        if (cj.has("phys_base_d") && !cj.at("phys_base_d").is_null()) {
            cm.phys_base_d = cj.at("phys_base_d").as_double();
        }
        if (cj.has("phys_scale") && !cj.at("phys_scale").is_null()) {
            cm.phys_scale = static_cast<int32_t>(cj.at("phys_scale").as_int());
        }
        if (cj.has("decimal_precision") && !cj.at("decimal_precision").is_null()) {
            cm.decimal_precision = static_cast<int32_t>(cj.at("decimal_precision").as_int());
        }
        if (cj.has("decimal_scale") && !cj.at("decimal_scale").is_null()) {
            cm.decimal_scale = static_cast<int32_t>(cj.at("decimal_scale").as_int());
        }
        if (cj.has("is_sorted") && !cj.at("is_sorted").is_null()) {
            cm.is_sorted = cj.at("is_sorted").bval;
        }
        if (cj.has("is_unique") && !cj.at("is_unique").is_null()) {
            cm.is_unique = cj.at("is_unique").bval;
        }
        cm.data_file = cj.at("data_file").sval;
        if (cj.has("valid_file") && cj.at("valid_file").is_string()) {
            cm.valid_file = cj.at("valid_file").sval;
        }
        if (cj.has("blob_file") && cj.at("blob_file").is_string()) {
            cm.blob_file = cj.at("blob_file").sval;
        }
        if (cj.has("dict_values") && cj.at("dict_values").is_array()) {
            for (const auto& dv : cj.at("dict_values").arr) {
                cm.dict_values.push_back(dv.sval);
            }
        }
        if (cj.has("zone_maps") && cj.at("zone_maps").is_array()) {
            for (const auto& zmj : cj.at("zone_maps").arr) {
                ZoneMap zm;
                if (zmj.is_array() && zmj.arr.size() >= 3) {
                    zm.null_count = zmj.arr[2].as_int();
                    if (!zmj.arr[0].is_null() && !zmj.arr[1].is_null()) {
                        zm.has_bounds = true;
                        if (cm.dtype == WarpType::GERMAN_STRING) {
                            zm.min_prefix = static_cast<uint32_t>(zmj.arr[0].as_int());
                            zm.max_prefix = static_cast<uint32_t>(zmj.arr[1].as_int());
                        } else if (is_float(cm.dtype)) {
                            zm.is_float = true;
                            zm.min_d = zmj.arr[0].as_double();
                            zm.max_d = zmj.arr[1].as_double();
                        } else {
                            zm.min_i = zmj.arr[0].as_int();
                            zm.max_i = zmj.arr[1].as_int();
                        }
                    }
                }
                cm.zone_maps.push_back(zm);
            }
        }
        tm->col_index_by_lower[to_lower(cm.name)] = static_cast<int32_t>(tm->columns.size());
        tm->columns.push_back(std::move(cm));
    }
    return tm;
}

template <typename T>
static std::vector<ZoneMap> compute_numeric_zones(const T* data, const uint8_t* valid, int64_t n, int64_t rg_size, bool flt, bool& is_sorted_out, bool& is_unique_out) {
    std::vector<ZoneMap> out;
    is_sorted_out = false;
    is_unique_out = false;
    if (n <= 0) return out;
    bool sorted = (valid == nullptr);
    bool strict_inc = (valid == nullptr && !flt);
    int64_t n_rg = (n + rg_size - 1) / rg_size;
    out.reserve(static_cast<size_t>(n_rg));
    for (int64_t g = 0; g < n_rg; ++g) {
        int64_t lo = g * rg_size;
        int64_t hi = std::min(n, lo + rg_size);
        ZoneMap zm;
        zm.is_float = flt;
        bool has_nan = false;
        for (int64_t i = lo; i < hi; ++i) {
            if (valid && valid[i] == 0) {
                ++zm.null_count;
                sorted = false;
                strict_inc = false;
                continue;
            }
            if ((sorted || strict_inc) && i > 0) {
                if (flt) {
                    if (std::isnan(static_cast<double>(data[i])) || static_cast<double>(data[i]) < static_cast<double>(data[i - 1])) sorted = false;
                } else {
                    if (data[i] < data[i - 1]) { sorted = false; strict_inc = false; }
                    else if (data[i] == data[i - 1]) { strict_inc = false; }
                }
            }
            if (flt) {
                double v = static_cast<double>(data[i]);
                if (std::isnan(v)) { has_nan = true; sorted = false; continue; }
                if (!zm.has_bounds) { zm.min_d = zm.max_d = v; zm.has_bounds = true; }
                else { if (v < zm.min_d) zm.min_d = v; if (v > zm.max_d) zm.max_d = v; }
            } else {
                int64_t v = static_cast<int64_t>(data[i]);
                if (!zm.has_bounds) { zm.min_i = zm.max_i = v; zm.has_bounds = true; }
                else { if (v < zm.min_i) zm.min_i = v; if (v > zm.max_i) zm.max_i = v; }
            }
        }
        if (has_nan) zm.has_bounds = false;
        out.push_back(zm);
    }
    is_sorted_out = sorted;
    is_unique_out = strict_inc;
    return out;
}

static std::vector<ZoneMap> compute_gs_zones(const GermanString* data, const uint8_t* valid, int64_t n, int64_t rg_size) {
    std::vector<ZoneMap> out;
    if (n <= 0) return out;
    int64_t n_rg = (n + rg_size - 1) / rg_size;
    out.reserve(static_cast<size_t>(n_rg));
    for (int64_t g = 0; g < n_rg; ++g) {
        int64_t lo = g * rg_size;
        int64_t hi = std::min(n, lo + rg_size);
        ZoneMap zm;
        for (int64_t i = lo; i < hi; ++i) {
            if (valid && valid[i] == 0) {
                ++zm.null_count;
                continue;
            }
            uint32_t p = data[i].prefix;
            if (!zm.has_bounds) { zm.min_prefix = zm.max_prefix = p; zm.has_bounds = true; }
            else { if (p < zm.min_prefix) zm.min_prefix = p; if (p > zm.max_prefix) zm.max_prefix = p; }
        }
        out.push_back(zm);
    }
    return out;
}

template <typename T>
static bool try_write_for_int(
    const T* data,
    const uint8_t* valid,
    int64_t n,
    int64_t gmin,
    int64_t gmax,
    bool has_nulls,
    const std::string& path,
    ColumnMeta& cm) {
    if (n <= 0) return false;
    if (!has_nulls && gmin == gmax) {
        cm.phys_encoding = PhysEncoding::CONSTANT;
        cm.phys_base = gmin;
        write_file_bytes_aligned(path, nullptr, 0);
        return true;
    }
    uint64_t span = static_cast<uint64_t>(gmax - gmin);
    size_t orig_w = sizeof(T);
    if (span <= 255ULL && orig_w > 1) {
        std::vector<uint8_t> buf(static_cast<size_t>(n));
        for (int64_t i = 0; i < n; ++i) {
            buf[static_cast<size_t>(i)] = (valid && valid[i] == 0) ? 0 : static_cast<uint8_t>(static_cast<int64_t>(data[i]) - gmin);
        }
        cm.phys_encoding = PhysEncoding::FOR_U8;
        cm.phys_base = gmin;
        write_file_bytes_aligned(path, buf.data(), buf.size());
        return true;
    }
    if (span <= 65535ULL && orig_w > 2) {
        std::vector<uint16_t> buf(static_cast<size_t>(n));
        for (int64_t i = 0; i < n; ++i) {
            buf[static_cast<size_t>(i)] = (valid && valid[i] == 0) ? 0 : static_cast<uint16_t>(static_cast<int64_t>(data[i]) - gmin);
        }
        cm.phys_encoding = PhysEncoding::FOR_U16;
        cm.phys_base = gmin;
        write_file_bytes_aligned(path, buf.data(), buf.size() * sizeof(uint16_t));
        return true;
    }
    if (span <= 4294967295ULL && orig_w > 4) {
        std::vector<uint32_t> buf(static_cast<size_t>(n));
        for (int64_t i = 0; i < n; ++i) {
            buf[static_cast<size_t>(i)] = (valid && valid[i] == 0) ? 0 : static_cast<uint32_t>(static_cast<int64_t>(data[i]) - gmin);
        }
        cm.phys_encoding = PhysEncoding::FOR_U32;
        cm.phys_base = gmin;
        write_file_bytes_aligned(path, buf.data(), buf.size() * sizeof(uint32_t));
        return true;
    }
    return false;
}

static bool try_write_scaled_f64(
    const double* data,
    const uint8_t* valid,
    int64_t n,
    double gmin,
    double gmax,
    bool has_nulls,
    const std::string& path,
    ColumnMeta& cm) {
    if (n <= 0 || !std::isfinite(gmin) || !std::isfinite(gmax)) return false;
    if (!has_nulls && gmin == gmax) {
        cm.phys_encoding = PhysEncoding::CONSTANT;
        cm.phys_base_d = gmin;
        write_file_bytes_aligned(path, nullptr, 0);
        return true;
    }
    static constexpr double kPow10[5] = {1.0, 10.0, 100.0, 1000.0, 10000.0};
    for (int scale = 0; scale <= 4; ++scale) {
        double p10 = kPow10[scale];
        double lo_s = std::floor(gmin * p10) - 1.0;
        double hi_s = std::ceil(gmax * p10) + 1.0;
        if (hi_s > 2147483647.0 || lo_s < -2147483648.0) continue;

        bool ok = true;
        int64_t rmin = std::numeric_limits<int64_t>::max();
        int64_t rmax = std::numeric_limits<int64_t>::min();
        for (int64_t i = 0; i < n; ++i) {
            if (valid && valid[i] == 0) continue;
            double v = data[i];
            if (!std::isfinite(v)) { ok = false; break; }
            double sv = v * p10;
            if (sv < -2147483648.0 || sv > 2147483647.0) { ok = false; break; }
            int64_t r = static_cast<int64_t>(std::llround(sv));
            double rec = static_cast<double>(r) / p10;
            double tol = 1e-12 * std::max(1.0, std::abs(v));
            if (std::abs(rec - v) > tol) { ok = false; break; }
            if (r < rmin) rmin = r;
            if (r > rmax) rmax = r;
        }
        if (!ok) continue;

        cm.phys_scale = scale;
        if (rmin >= 0 && rmax <= 255) {
            std::vector<uint8_t> buf(static_cast<size_t>(n));
            for (int64_t i = 0; i < n; ++i) {
                buf[static_cast<size_t>(i)] = (valid && valid[i] == 0) ? 0 : static_cast<uint8_t>(std::llround(data[i] * p10));
            }
            cm.phys_encoding = PhysEncoding::SCALED_U8;
            write_file_bytes_aligned(path, buf.data(), buf.size());
            return true;
        }
        if (rmin >= -32768 && rmax <= 32767) {
            std::vector<int16_t> buf(static_cast<size_t>(n));
            for (int64_t i = 0; i < n; ++i) {
                buf[static_cast<size_t>(i)] = (valid && valid[i] == 0) ? 0 : static_cast<int16_t>(std::llround(data[i] * p10));
            }
            cm.phys_encoding = PhysEncoding::SCALED_I16;
            write_file_bytes_aligned(path, buf.data(), buf.size() * sizeof(int16_t));
            return true;
        }
        if (rmin >= -2147483648LL && rmax <= 2147483647LL) {
            std::vector<int32_t> buf(static_cast<size_t>(n));
            for (int64_t i = 0; i < n; ++i) {
                buf[static_cast<size_t>(i)] = (valid && valid[i] == 0) ? 0 : static_cast<int32_t>(std::llround(data[i] * p10));
            }
            cm.phys_encoding = PhysEncoding::SCALED_I32;
            write_file_bytes_aligned(path, buf.data(), buf.size() * sizeof(int32_t));
            return true;
        }
    }
    return false;
}

std::shared_ptr<TableMeta> write_result_as_table(
    const ResultTable& res,
    const std::string& dest_dir,
    const std::string& table_name,
    int64_t row_group_size,
    bool compress) {
    ensure_dir(dest_dir);
    auto tm = std::make_shared<TableMeta>();
    tm->name = table_name;
    tm->path = dest_dir;
    tm->format_version = compress ? 3 : 2;
    tm->num_rows = res.num_rows;
    tm->row_group_size = row_group_size;

    std::ostringstream meta_json;
    meta_json << "{\"version\":" << tm->format_version
              << ",\"name\":" << json_escape(table_name)
              << ",\"num_rows\":" << res.num_rows
              << ",\"row_group_size\":" << row_group_size
              << ",\"columns\":[";

    for (size_t ci = 0; ci < res.columns.size(); ++ci) {
        const auto& rc = res.columns[ci];
        ColumnMeta cm;
        cm.index = static_cast<int32_t>(ci);
        cm.name = rc.name;
        cm.dtype = rc.dtype;
        cm.decimal_precision = rc.decimal_precision;
        cm.decimal_scale = rc.decimal_scale;
        cm.data_file = "col_" + std::to_string(ci) + ".data.bin";
        std::string full_data_path = dest_dir + "/" + cm.data_file;

        const uint8_t* vptr = nullptr;
        if (rc.nullable && !rc.valid.empty()) {
            bool any_null = false;
            for (uint8_t b : rc.valid) { if (b == 0) { any_null = true; break; } }
            if (any_null) {
                cm.has_nulls = true;
                cm.valid_file = "col_" + std::to_string(ci) + ".valid.bin";
                write_file_bytes_aligned(dest_dir + "/" + cm.valid_file, rc.valid.data(), rc.valid.size());
                vptr = rc.valid.data();
            }
        }

        bool wrote_compressed = false;
        if (rc.dtype == WarpType::GERMAN_STRING) {
            const auto* gs_ptr = reinterpret_cast<const GermanString*>(rc.data.data());
            uint64_t total_len = 0;
            for (int64_t i = 0; i < res.num_rows; ++i) {
                if (vptr && vptr[i] == 0) continue;
                total_len += gs_ptr[i].len;
            }
            double avg_len = (res.num_rows > 0) ? (static_cast<double>(total_len) / static_cast<double>(res.num_rows)) : 0.0;
            if (compress && res.num_rows >= 65536 && avg_len >= 14.5) {
                std::vector<int64_t> offs(static_cast<size_t>(res.num_rows) + 1);
                std::vector<char> chars;
                chars.reserve(static_cast<size_t>(total_len));
                for (int64_t i = 0; i < res.num_rows; ++i) {
                    offs[static_cast<size_t>(i)] = static_cast<int64_t>(chars.size());
                    if (vptr && vptr[i] == 0) continue;
                    std::string sv = gs_decode(gs_ptr[i], rc.blob.data());
                    chars.insert(chars.end(), sv.data(), sv.data() + sv.size());
                }
                offs[static_cast<size_t>(res.num_rows)] = static_cast<int64_t>(chars.size());
                cm.phys_encoding = PhysEncoding::STR_LZ4;
                cm.zone_maps = write_str_lz4_from_offsets64(res.num_rows, offs.data(), chars.data(), vptr, full_data_path, row_group_size);
                wrote_compressed = true;
            } else {
                write_file_bytes_aligned(full_data_path, rc.data.data(), rc.data.size());
                cm.blob_file = "col_" + std::to_string(ci) + ".blob.bin";
                write_file_bytes_aligned(dest_dir + "/" + cm.blob_file, rc.blob.data(), rc.blob.size());
                cm.zone_maps = compute_gs_zones(gs_ptr, vptr, res.num_rows, row_group_size);
                wrote_compressed = true;
            }
        } else {
            cm.dict_values = rc.dict_values;
            switch (rc.dtype) {
                case WarpType::INT32:
                case WarpType::DATE32:
                case WarpType::DICT_STRING:
                    cm.zone_maps = compute_numeric_zones(reinterpret_cast<const int32_t*>(rc.data.data()), vptr, res.num_rows, row_group_size, false, cm.is_sorted, cm.is_unique);
                    break;
                case WarpType::INT64:
                case WarpType::TIMESTAMP:
                case WarpType::TIMESTAMPTZ:
                case WarpType::TIME:
                case WarpType::DECIMAL64:
                    cm.zone_maps = compute_numeric_zones(reinterpret_cast<const int64_t*>(rc.data.data()), vptr, res.num_rows, row_group_size, false, cm.is_sorted, cm.is_unique);
                    break;
                case WarpType::DECIMAL128: {
                    int64_t n_rg = (res.num_rows > 0) ? ((res.num_rows + row_group_size - 1) / row_group_size) : 0;
                    cm.zone_maps.resize(static_cast<size_t>(n_rg));
                    const auto* d128 = reinterpret_cast<const __int128*>(rc.data.data());
                    bool sorted = (vptr == nullptr);
                    for (int64_t g = 0; g < n_rg; ++g) {
                        int64_t lo = g * row_group_size;
                        int64_t hi = std::min(res.num_rows, lo + row_group_size);
                        ZoneMap zm;
                        for (int64_t i = lo; i < hi; ++i) {
                            if (vptr && vptr[i] == 0) { ++zm.null_count; sorted = false; continue; }
                            if (sorted && i > 0 && d128[i] < d128[i - 1]) sorted = false;
                        }
                        cm.zone_maps[static_cast<size_t>(g)] = zm;
                    }
                    cm.is_sorted = sorted;
                    break;
                }
                case WarpType::FLOAT32:
                    cm.zone_maps = compute_numeric_zones(reinterpret_cast<const float*>(rc.data.data()), vptr, res.num_rows, row_group_size, true, cm.is_sorted, cm.is_unique);
                    break;
                case WarpType::FLOAT64:
                    cm.zone_maps = compute_numeric_zones(reinterpret_cast<const double*>(rc.data.data()), vptr, res.num_rows, row_group_size, true, cm.is_sorted, cm.is_unique);
                    break;
                case WarpType::BOOL:
                    cm.zone_maps = compute_numeric_zones(rc.data.data(), vptr, res.num_rows, row_group_size, false, cm.is_sorted, cm.is_unique);
                    break;
                case WarpType::GERMAN_STRING:
                    break;
            }

            if (compress && res.num_rows > 0) {
                bool any_b = false;
                bool all_b = true;
                int64_t gmin_i = 0, gmax_i = 0;
                double gmin_d = 0.0, gmax_d = 0.0;
                for (const auto& z : cm.zone_maps) {
                    if (!z.has_bounds) {
                        if (z.null_count < row_group_size) all_b = false;
                        continue;
                    }
                    if (z.is_float) {
                        if (!any_b) { gmin_d = z.min_d; gmax_d = z.max_d; any_b = true; }
                        else { if (z.min_d < gmin_d) gmin_d = z.min_d; if (z.max_d > gmax_d) gmax_d = z.max_d; }
                    } else {
                        if (!any_b) { gmin_i = z.min_i; gmax_i = z.max_i; any_b = true; }
                        else { if (z.min_i < gmin_i) gmin_i = z.min_i; if (z.max_i > gmax_i) gmax_i = z.max_i; }
                    }
                }
                if (any_b && all_b) {
                    if (rc.dtype == WarpType::DICT_STRING) {
                        const auto* d32 = reinterpret_cast<const int32_t*>(rc.data.data());
                        if (!cm.has_nulls && gmin_i == gmax_i) {
                            cm.phys_encoding = PhysEncoding::CONSTANT;
                            cm.phys_base = gmin_i;
                            write_file_bytes_aligned(full_data_path, nullptr, 0);
                            wrote_compressed = true;
                        } else if (cm.dict_values.size() <= 255) {
                            std::vector<uint8_t> buf(static_cast<size_t>(res.num_rows));
                            for (int64_t i = 0; i < res.num_rows; ++i) buf[static_cast<size_t>(i)] = static_cast<uint8_t>(d32[i]);
                            cm.phys_encoding = PhysEncoding::DICT_U8;
                            write_file_bytes_aligned(full_data_path, buf.data(), buf.size());
                            wrote_compressed = true;
                        } else if (cm.dict_values.size() <= 65535) {
                            std::vector<uint16_t> buf(static_cast<size_t>(res.num_rows));
                            for (int64_t i = 0; i < res.num_rows; ++i) buf[static_cast<size_t>(i)] = static_cast<uint16_t>(d32[i]);
                            cm.phys_encoding = PhysEncoding::DICT_U16;
                            write_file_bytes_aligned(full_data_path, buf.data(), buf.size() * sizeof(uint16_t));
                            wrote_compressed = true;
                        }
                    } else if (rc.dtype == WarpType::INT32 || rc.dtype == WarpType::DATE32) {
                        wrote_compressed = try_write_for_int(reinterpret_cast<const int32_t*>(rc.data.data()), vptr, res.num_rows, gmin_i, gmax_i, cm.has_nulls, full_data_path, cm);
                    } else if (rc.dtype == WarpType::INT64 || rc.dtype == WarpType::TIMESTAMP ||
                               rc.dtype == WarpType::TIMESTAMPTZ || rc.dtype == WarpType::TIME ||
                               rc.dtype == WarpType::DECIMAL64) {
                        wrote_compressed = try_write_for_int(reinterpret_cast<const int64_t*>(rc.data.data()), vptr, res.num_rows, gmin_i, gmax_i, cm.has_nulls, full_data_path, cm);
                    } else if (rc.dtype == WarpType::BOOL && !cm.has_nulls && gmin_i == gmax_i) {
                        cm.phys_encoding = PhysEncoding::CONSTANT;
                        cm.phys_base = gmin_i;
                        write_file_bytes_aligned(full_data_path, nullptr, 0);
                        wrote_compressed = true;
                    } else if (rc.dtype == WarpType::FLOAT64) {
                        wrote_compressed = try_write_scaled_f64(reinterpret_cast<const double*>(rc.data.data()), vptr, res.num_rows, gmin_d, gmax_d, cm.has_nulls, full_data_path, cm);
                    } else if (rc.dtype == WarpType::FLOAT32 && !cm.has_nulls && std::isfinite(gmin_d) && gmin_d == gmax_d) {
                        cm.phys_encoding = PhysEncoding::CONSTANT;
                        cm.phys_base_d = gmin_d;
                        write_file_bytes_aligned(full_data_path, nullptr, 0);
                        wrote_compressed = true;
                    }
                }
            }
            if (!wrote_compressed) {
                write_file_bytes_aligned(full_data_path, rc.data.data(), rc.data.size());
            }
        }

        if (ci > 0) meta_json << ",";
        meta_json << "{\"index\":" << cm.index
                  << ",\"name\":" << json_escape(cm.name)
                  << ",\"dtype\":" << json_escape(warp_type_name(cm.dtype))
                  << ",\"has_nulls\":" << (cm.has_nulls ? "true" : "false")
                  << ",\"phys_encoding\":" << json_escape(phys_encoding_name(cm.phys_encoding))
                  << ",\"phys_base\":" << cm.phys_base;
        {
            char bd[64];
            std::snprintf(bd, sizeof(bd), "%.17g", std::isfinite(cm.phys_base_d) ? cm.phys_base_d : 0.0);
            meta_json << ",\"phys_base_d\":" << bd;
        }
        meta_json << ",\"phys_scale\":" << cm.phys_scale
                  << ",\"decimal_precision\":" << cm.decimal_precision
                  << ",\"decimal_scale\":" << cm.decimal_scale
                  << ",\"is_sorted\":" << (cm.is_sorted ? "true" : "false")
                  << ",\"is_unique\":" << (cm.is_unique ? "true" : "false")
                  << ",\"data_file\":" << json_escape(cm.data_file)
                  << ",\"valid_file\":" << (cm.valid_file.empty() ? "null" : json_escape(cm.valid_file))
                  << ",\"blob_file\":" << (cm.blob_file.empty() ? "null" : json_escape(cm.blob_file))
                  << ",\"dict_values\":[";
        for (size_t di = 0; di < cm.dict_values.size(); ++di) {
            if (di > 0) meta_json << ",";
            meta_json << json_escape(cm.dict_values[di]);
        }
        meta_json << "],\"zone_maps\":[";
        for (size_t zi = 0; zi < cm.zone_maps.size(); ++zi) {
            if (zi > 0) meta_json << ",";
            const auto& z = cm.zone_maps[zi];
            meta_json << "[";
            if (!z.has_bounds) {
                meta_json << "null,null";
            } else if (cm.dtype == WarpType::GERMAN_STRING) {
                meta_json << z.min_prefix << "," << z.max_prefix;
            } else if (z.is_float) {
                char b1[64], b2[64];
                std::snprintf(b1, sizeof(b1), "%.17g", z.min_d);
                std::snprintf(b2, sizeof(b2), "%.17g", z.max_d);
                meta_json << b1 << "," << b2;
            } else {
                meta_json << z.min_i << "," << z.max_i;
            }
            meta_json << "," << z.null_count << "]";
        }
        meta_json << "]}";

        tm->col_index_by_lower[to_lower(cm.name)] = static_cast<int32_t>(tm->columns.size());
        tm->columns.push_back(std::move(cm));
    }
    meta_json << "]}";

    std::ofstream ofs(dest_dir + "/table.meta.json", std::ios::binary);
    ofs << meta_json.str();
    return tm;
}

}  // namespace warpdb
