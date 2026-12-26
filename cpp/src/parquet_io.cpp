#include "warpdb/parquet_io.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fnmatch.h>
#include <glob.h>
#include <map>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "warpdb/deflate_mini.hpp"
#include "warpdb/german_string.hpp"
#include "warpdb/types.hpp"
#include "warpdb/zstd_mini.hpp"

namespace warpdb {

std::vector<std::string> expand_file_glob(const std::string& pattern) {
    if (is_remote_url(pattern)) {
        return {pattern};
    }
    bool has_glob = pattern.contains('*') || pattern.contains('?') || pattern.contains('[');
    if (!has_glob) {
        struct stat st{};
        if (::stat(pattern.c_str(), &st) != 0) {
            throw std::runtime_error("File not found: " + pattern);
        }
        return {pattern};
    }

    std::vector<std::string> out;
    size_t dstar = pattern.find("**");
    if (dstar != std::string::npos) {
        // Recursive glob: split base dir before "**" and match relative path or filename against suffix
        std::string base = pattern.substr(0, dstar);
        while (!base.empty() && base.back() == '/') base.pop_back();
        if (base.empty()) base = ".";
        std::string rest = pattern.substr(dstar + 2);
        while (!rest.empty() && rest.front() == '/') rest.erase(rest.begin());

        std::error_code ec;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(base, ec)) {
            if (!entry.is_regular_file()) continue;
            std::string p = entry.path().string();
            std::string fname = entry.path().filename().string();
            std::string rel = p;
            if (base != "." && rel.rfind(base + "/", 0) == 0) rel = rel.substr(base.size() + 1);
            if (rest.empty() ||
                ::fnmatch(rest.c_str(), rel.c_str(), 0) == 0 ||
                (!rest.contains('/') && ::fnmatch(rest.c_str(), fname.c_str(), 0) == 0)) {
                out.push_back(p);
            }
        }
    } else {
        glob_t g{};
        int rc = ::glob(pattern.c_str(), GLOB_TILDE, nullptr, &g);
        if (rc == 0) {
            for (size_t i = 0; i < g.gl_pathc; ++i) {
                struct stat st{};
                if (::stat(g.gl_pathv[i], &st) == 0 && S_ISREG(st.st_mode)) {
                    out.emplace_back(g.gl_pathv[i]);
                }
            }
        }
        ::globfree(&g);
    }

    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    if (out.empty()) {
        throw std::runtime_error("No files matched glob pattern: " + pattern);
    }
    return out;
}

namespace {

// =========================================================================
// Hive Partition Parsing & Pruning
// =========================================================================
bool is_valid_hive_key(std::string_view k) {
    if (k.empty()) return false;
    if (!(std::isalpha(static_cast<unsigned char>(k[0])) || k[0] == '_')) return false;
    for (char c : k) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return false;
    }
    return true;
}

std::map<std::string, std::string> parse_hive_partitions(const std::string& path) {
    std::map<std::string, std::string> kv;
    std::filesystem::path p(path);
    std::filesystem::path parent = p.parent_path();
    for (const auto& part : parent) {
        std::string s = part.string();
        size_t eq = s.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 >= s.size()) continue;
        std::string k = s.substr(0, eq);
        std::string v = s.substr(eq + 1);
        if (is_valid_hive_key(k)) {
            kv[to_lower(k)] = v;
        }
    }
    return kv;
}

bool str_is_int64(std::string_view s, int64_t& out) {
    if (s.empty()) return false;
    size_t i = 0;
    bool neg = false;
    if (s[0] == '-' || s[0] == '+') { neg = (s[0] == '-'); i = 1; }
    if (i >= s.size()) return false;
    uint64_t acc = 0;
    for (; i < s.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
        acc = acc * 10 + static_cast<uint64_t>(s[i] - '0');
    }
    out = neg ? -static_cast<int64_t>(acc) : static_cast<int64_t>(acc);
    return true;
}

bool str_is_date32(std::string_view s, int32_t& out) {
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
    for (size_t i : {0U, 1U, 2U, 3U, 5U, 6U, 8U, 9U}) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    try {
        out = parse_date_literal(s);
        return true;
    } catch (...) {
        return false;
    }
}

struct HiveColSpec {
    std::string name;
    WarpType dtype = WarpType::GERMAN_STRING;
};

bool range_can_match_i64(int64_t lo, int64_t hi, const PqFilterPred& pr) {
    if (pr.is_string) return true;
    if (pr.op == "IN") {
        if (pr.in_ints.empty()) return false;
        for (int64_t v : pr.in_ints) {
            if (v >= lo && v <= hi) return true;
        }
        return false;
    }
    if (pr.is_float) {
        double dlo = static_cast<double>(lo), dhi = static_cast<double>(hi), dv = pr.dval;
        if (pr.op == "=") return dv >= dlo && dv <= dhi;
        if (pr.op == "!=") return !(dlo == dhi && dlo == dv);
        if (pr.op == "<") return dlo < dv;
        if (pr.op == "<=") return dlo <= dv;
        if (pr.op == ">") return dhi > dv;
        if (pr.op == ">=") return dhi >= dv;
        return true;
    }
    int64_t v = pr.ival;
    if (pr.op == "=") return v >= lo && v <= hi;
    if (pr.op == "!=") return !(lo == hi && lo == v);
    if (pr.op == "<") return lo < v;
    if (pr.op == "<=") return lo <= v;
    if (pr.op == ">") return hi > v;
    if (pr.op == ">=") return hi >= v;
    return true;
}

bool range_can_match_f64(double lo, double hi, const PqFilterPred& pr) {
    if (!std::isfinite(lo) || !std::isfinite(hi) || pr.is_string) return true;
    double dv = pr.is_float ? pr.dval : static_cast<double>(pr.ival);
    if (pr.op == "=") return dv >= lo && dv <= hi;
    if (pr.op == "!=") return !(lo == hi && lo == dv);
    if (pr.op == "<") return lo < dv;
    if (pr.op == "<=") return lo <= dv;
    if (pr.op == ">") return hi > dv;
    if (pr.op == ">=") return hi >= dv;
    return true;
}

bool range_can_match_str(std::string_view lo, std::string_view hi, const PqFilterPred& pr) {
    if (!pr.is_string) return true;
    if (pr.op == "IN") {
        if (pr.in_strs.empty()) return false;
        for (const auto& s : pr.in_strs) {
            if (s >= lo && s <= hi) return true;
        }
        return false;
    }
    std::string_view sv = pr.sval;
    if (pr.op == "=") return sv >= lo && sv <= hi;
    if (pr.op == "!=") return !(lo == hi && lo == sv);
    if (pr.op == "<") return lo < sv;
    if (pr.op == "<=") return lo <= sv;
    if (pr.op == ">") return hi > sv;
    if (pr.op == ">=") return hi >= sv;
    return true;
}

bool hive_file_matches_preds(
    const std::map<std::string, std::string>& hive_vals,
    const std::vector<HiveColSpec>& hive_specs,
    const std::vector<PqFilterPred>& preds) {
    for (const auto& pr : preds) {
        auto it = hive_vals.find(pr.col_lower);
        if (it == hive_vals.end()) continue;
        WarpType dt = WarpType::GERMAN_STRING;
        for (const auto& hs : hive_specs) {
            if (hs.name == pr.col_lower) { dt = hs.dtype; break; }
        }
        if (dt == WarpType::INT64) {
            int64_t v = 0;
            if (str_is_int64(it->second, v) && !range_can_match_i64(v, v, pr)) return false;
        } else if (dt == WarpType::DATE32) {
            int32_t d = 0;
            if (str_is_date32(it->second, d) && !range_can_match_i64(d, d, pr)) return false;
        } else {
            if (!range_can_match_str(it->second, it->second, pr)) return false;
        }
    }
    return true;
}

// =========================================================================
// Thrift Compact Protocol Reader & Writer (Zero-Dependency)
// =========================================================================
enum ThriftType : uint8_t {
    T_STOP = 0,
    T_BOOL_TRUE = 1,
    T_BOOL_FALSE = 2,
    T_BYTE = 3,
    T_I16 = 4,
    T_I32 = 5,
    T_I64 = 6,
    T_DOUBLE = 7,
    T_BINARY = 8,
    T_LIST = 9,
    T_SET = 10,
    T_MAP = 11,
    T_STRUCT = 12,
};

struct ThriftReader {
    const uint8_t* data = nullptr;
    size_t len = 0;
    size_t pos = 0;

    uint8_t read_u8() {
        if (pos >= len) throw std::runtime_error("Parquet Thrift EOF");
        return data[pos++];
    }

    uint64_t read_varint() {
        uint64_t res = 0;
        int shift = 0;
        for (;;) {
            uint8_t b = read_u8();
            res |= static_cast<uint64_t>(b & 0x7FU) << shift;
            if ((b & 0x80U) == 0) break;
            shift += 7;
            if (shift > 63) throw std::runtime_error("Parquet varint overflow");
        }
        return res;
    }

    int64_t read_zigzag() {
        uint64_t u = read_varint();
        return static_cast<int64_t>((u >> 1) ^ (~(u & 1ULL) + 1ULL));
    }

    int32_t read_i32() { return static_cast<int32_t>(read_zigzag()); }
    int64_t read_i64() { return read_zigzag(); }

    std::string read_binary() {
        size_t n = static_cast<size_t>(read_varint());
        if (pos + n > len) throw std::runtime_error("Parquet binary EOF");
        std::string s(reinterpret_cast<const char*>(data + pos), n);
        pos += n;
        return s;
    }

    bool read_field_header(int16_t& last_id, int16_t& field_id, uint8_t& ftype) {
        uint8_t b = read_u8();
        if (b == 0) return false;
        uint8_t delta = (b >> 4) & 0x0FU;
        ftype = b & 0x0FU;
        if (delta == 0) field_id = static_cast<int16_t>(read_zigzag());
        else field_id = static_cast<int16_t>(last_id + delta);
        last_id = field_id;
        return true;
    }

    void read_list_header(uint8_t& elem_type, uint32_t& count) {
        uint8_t b = read_u8();
        elem_type = b & 0x0FU;
        uint8_t sz = (b >> 4) & 0x0FU;
        count = (sz == 15) ? static_cast<uint32_t>(read_varint()) : static_cast<uint32_t>(sz);
    }

    void skip(uint8_t ftype) {
        switch (ftype) {
            case T_BOOL_TRUE:
            case T_BOOL_FALSE:
                return;
            case T_BYTE:
                read_u8();
                return;
            case T_I16:
            case T_I32:
            case T_I64:
                read_varint();
                return;
            case T_DOUBLE:
                if (pos + 8 > len) throw std::runtime_error("Parquet double EOF");
                pos += 8;
                return;
            case T_BINARY: {
                size_t n = static_cast<size_t>(read_varint());
                if (pos + n > len) throw std::runtime_error("Parquet skip binary EOF");
                pos += n;
                return;
            }
            case T_LIST:
            case T_SET: {
                uint8_t et = 0; uint32_t cnt = 0;
                read_list_header(et, cnt);
                for (uint32_t i = 0; i < cnt; ++i) skip(et);
                return;
            }
            case T_MAP: {
                uint32_t cnt = static_cast<uint32_t>(read_varint());
                if (cnt == 0) return;
                uint8_t kt_vt = read_u8();
                uint8_t kt = (kt_vt >> 4) & 0x0FU;
                uint8_t vt = kt_vt & 0x0FU;
                for (uint32_t i = 0; i < cnt; ++i) { skip(kt); skip(vt); }
                return;
            }
            case T_STRUCT: {
                int16_t last = 0, fid = 0; uint8_t ft = 0;
                while (read_field_header(last, fid, ft)) skip(ft);
                return;
            }
            default:
                throw std::runtime_error("Unknown Thrift compact type: " + std::to_string(ftype));
        }
    }
};

struct ThriftWriter {
    std::vector<uint8_t> buf;

    void write_u8(uint8_t b) { buf.push_back(b); }

    void write_varint(uint64_t v) {
        while (v >= 0x80ULL) {
            buf.push_back(static_cast<uint8_t>((v & 0x7FU) | 0x80U));
            v >>= 7;
        }
        buf.push_back(static_cast<uint8_t>(v));
    }

    void write_zigzag(int64_t v) {
        uint64_t u = (static_cast<uint64_t>(v) << 1) ^ static_cast<uint64_t>(v >> 63);
        write_varint(u);
    }

    void write_field_header(int16_t& last_id, int16_t fid, uint8_t ftype) {
        int32_t delta = static_cast<int32_t>(fid) - static_cast<int32_t>(last_id);
        if (delta > 0 && delta <= 15) {
            write_u8(static_cast<uint8_t>((delta << 4) | (ftype & 0x0FU)));
        } else {
            write_u8(ftype & 0x0FU);
            write_zigzag(fid);
        }
        last_id = fid;
    }

    void write_i32_field(int16_t& last, int16_t fid, int32_t v) {
        write_field_header(last, fid, T_I32);
        write_zigzag(v);
    }

    void write_i64_field(int16_t& last, int16_t fid, int64_t v) {
        write_field_header(last, fid, T_I64);
        write_zigzag(v);
    }

    void write_binary(std::string_view s) {
        write_varint(s.size());
        buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(s.data()), reinterpret_cast<const uint8_t*>(s.data()) + s.size());
    }

    void write_string_field(int16_t& last, int16_t fid, std::string_view s) {
        write_field_header(last, fid, T_BINARY);
        write_binary(s);
    }

    void write_list_header(uint8_t elem_type, uint32_t count) {
        if (count < 15) {
            write_u8(static_cast<uint8_t>((count << 4) | (elem_type & 0x0FU)));
        } else {
            write_u8(static_cast<uint8_t>(0xF0U | (elem_type & 0x0FU)));
            write_varint(count);
        }
    }

    void write_stop() { write_u8(0); }
};

// =========================================================================
// Compression Codecs (UNCOMPRESSED, SNAPPY, pure-C++23 GZIP & ZSTD)
// =========================================================================
void snappy_decompress(const uint8_t* src, size_t src_len, std::vector<uint8_t>& dst) {
    size_t pos = 0;
    uint64_t uncomp_len = 0;
    int shift = 0;
    while (pos < src_len) {
        uint8_t b = src[pos++];
        uncomp_len |= static_cast<uint64_t>(b & 0x7FU) << shift;
        if ((b & 0x80U) == 0) break;
        shift += 7;
    }
    dst.clear();
    dst.reserve(static_cast<size_t>(uncomp_len));
    while (pos < src_len) {
        uint8_t tag = src[pos++];
        uint8_t typ = tag & 0x03U;
        if (typ == 0) {
            uint32_t len = (tag >> 2) & 0x3FU;
            if (len < 60) {
                len += 1;
            } else {
                uint32_t extra = len - 59;
                if (pos + extra > src_len) throw std::runtime_error("Snappy literal EOF");
                len = 0;
                for (uint32_t k = 0; k < extra; ++k) len |= static_cast<uint32_t>(src[pos++]) << (8 * k);
                len += 1;
            }
            if (pos + len > src_len) throw std::runtime_error("Snappy literal copy EOF");
            dst.insert(dst.end(), src + pos, src + pos + len);
            pos += len;
        } else {
            uint32_t len = 0;
            uint32_t off = 0;
            if (typ == 1) {
                if (pos >= src_len) throw std::runtime_error("Snappy copy1 EOF");
                len = ((tag >> 2) & 0x07U) + 4;
                off = (static_cast<uint32_t>(tag & 0xE0U) << 3) | src[pos++];
            } else if (typ == 2) {
                if (pos + 2 > src_len) throw std::runtime_error("Snappy copy2 EOF");
                len = ((tag >> 2) & 0x3FU) + 1;
                off = static_cast<uint32_t>(src[pos]) | (static_cast<uint32_t>(src[pos + 1]) << 8);
                pos += 2;
            } else {
                if (pos + 4 > src_len) throw std::runtime_error("Snappy copy4 EOF");
                len = ((tag >> 2) & 0x3FU) + 1;
                off = static_cast<uint32_t>(src[pos]) | (static_cast<uint32_t>(src[pos + 1]) << 8) |
                      (static_cast<uint32_t>(src[pos + 2]) << 16) | (static_cast<uint32_t>(src[pos + 3]) << 24);
                pos += 4;
            }
            if (off == 0 || off > dst.size()) throw std::runtime_error("Snappy invalid back-reference");
            size_t base = dst.size() - off;
            for (uint32_t k = 0; k < len; ++k) dst.push_back(dst[base + k]);
        }
    }
}

void zstd_decompress_any(const uint8_t* src, size_t src_len, size_t uncomp_len, std::vector<uint8_t>& dst) {
    bool force_pure = (std::getenv("WARPDB_PURE_ZSTD") != nullptr);
    if (!force_pure) {
        using ZstdFn = size_t (*)(void*, size_t, const void*, size_t);
        using ZstdIsErr = unsigned (*)(size_t);
        static ZstdFn fn_dec = nullptr;
        static ZstdIsErr fn_err = nullptr;
        static bool tried = false;
        if (!tried) {
            tried = true;
            const char* cands[] = {
                "libzstd.so.1", "libzstd.so",
                "/opt/homebrew/lib/libzstd.dylib", "/usr/local/lib/libzstd.dylib", "libzstd.dylib"
            };
            for (const char* p : cands) {
                void* h = ::dlopen(p, RTLD_LAZY);
                if (!h) continue;
                fn_dec = reinterpret_cast<ZstdFn>(::dlsym(h, "ZSTD_decompress"));
                fn_err = reinterpret_cast<ZstdIsErr>(::dlsym(h, "ZSTD_isError"));
                if (fn_dec) break;
            }
        }
        if (fn_dec) {
            dst.resize(uncomp_len);
            size_t rc = fn_dec(dst.data(), dst.size(), src, src_len);
            if (fn_err && fn_err(rc)) throw std::runtime_error("ZSTD_decompress failed");
            dst.resize(rc);
            return;
        }
    }
    // Pure-C++23 fallback (zero dlopen, works natively inside FTLC standalone build/warpdb!)
    zstd_mini::decompress(src, src_len, dst);
}

void decompress_page(int32_t codec, const uint8_t* src, size_t src_len, size_t uncomp_len, std::vector<uint8_t>& dst) {
    if (codec == 0) {
        dst.assign(src, src + src_len);
    } else if (codec == 1) {
        snappy_decompress(src, src_len, dst);
    } else if (codec == 2) {
        deflate_mini::gzip_decompress(src, src_len, dst);
    } else if (codec == 6) {
        zstd_decompress_any(src, src_len, uncomp_len, dst);
    } else {
        throw std::runtime_error("Unsupported Parquet compression codec id: " + std::to_string(codec));
    }
}

// =========================================================================
// Parquet Metadata Structures (including ColumnMetaData::statistics)
// =========================================================================
struct PqSchemaElem {
    std::string name;
    int32_t phys_type = -1;
    int32_t type_length = 0;
    int32_t repetition = 1; // 0=REQ, 1=OPT, 2=REP
    int32_t num_children = 0;
    int32_t converted_type = -1;
    int32_t scale = 0;
    int32_t precision = 0;
    int32_t time_unit = 0; // 1=MILLIS, 2=MICROS, 3=NANOS
    bool logical_is_string = false;
    bool logical_is_date = false;
    bool logical_is_decimal = false;
    bool logical_is_time = false;
    bool logical_is_timestamp = false;
    bool logical_is_utc = false;
};

struct PqStats {
    std::string min_val;
    std::string max_val;
    int64_t null_count = 0;
    bool has_min = false;
    bool has_max = false;
    bool has_null_count = false;
};

struct PqColMeta {
    std::vector<std::string> path;
    PqStats stats;
    int64_t num_values = 0;
    int64_t data_page_offset = 0;
    int64_t dict_page_offset = -1;
    int64_t total_compressed_size = 0;
    int32_t phys_type = -1;
    int32_t codec = 0;
};

struct PqRowGroup {
    std::vector<PqColMeta> cols;
    int64_t num_rows = 0;
};

struct PqFileMeta {
    std::vector<PqSchemaElem> schema;
    std::vector<PqRowGroup> row_groups;
    int64_t num_rows = 0;
};

PqSchemaElem parse_schema_elem(ThriftReader& tr) {
    PqSchemaElem se;
    int16_t last = 0, fid = 0; uint8_t ft = 0;
    while (tr.read_field_header(last, fid, ft)) {
        if (fid == 1 && ft == T_I32) se.phys_type = tr.read_i32();
        else if (fid == 2 && ft == T_I32) se.type_length = tr.read_i32();
        else if (fid == 3 && ft == T_I32) se.repetition = tr.read_i32();
        else if (fid == 4 && ft == T_BINARY) se.name = tr.read_binary();
        else if (fid == 5 && ft == T_I32) se.num_children = tr.read_i32();
        else if (fid == 6 && ft == T_I32) se.converted_type = tr.read_i32();
        else if (fid == 7 && ft == T_I32) se.scale = tr.read_i32();
        else if (fid == 8 && ft == T_I32) se.precision = tr.read_i32();
        else if (fid == 10 && ft == T_STRUCT) {
            int16_t llast = 0, lfid = 0; uint8_t lft = 0;
            while (tr.read_field_header(llast, lfid, lft)) {
                if (lfid == 1) { se.logical_is_string = true; tr.skip(lft); }
                else if (lfid == 6) { se.logical_is_date = true; tr.skip(lft); }
                else if (lfid == 5 && lft == T_STRUCT) {
                    se.logical_is_decimal = true;
                    int16_t dlast = 0, dfid = 0; uint8_t dft = 0;
                    while (tr.read_field_header(dlast, dfid, dft)) {
                        if (dfid == 1 && dft == T_I32) se.scale = tr.read_i32();
                        else if (dfid == 2 && dft == T_I32) se.precision = tr.read_i32();
                        else tr.skip(dft);
                    }
                } else if ((lfid == 7 || lfid == 8) && lft == T_STRUCT) {
                    if (lfid == 7) se.logical_is_time = true;
                    else se.logical_is_timestamp = true;
                    int16_t tlast = 0, tfid = 0; uint8_t tft = 0;
                    while (tr.read_field_header(tlast, tfid, tft)) {
                        if (tfid == 1 && (tft == T_BOOL_TRUE || tft == T_BOOL_FALSE)) {
                            se.logical_is_utc = (tft == T_BOOL_TRUE);
                        } else if (tfid == 2 && tft == T_STRUCT) {
                            int16_t ulast = 0, ufid = 0; uint8_t uft = 0;
                            while (tr.read_field_header(ulast, ufid, uft)) {
                                if (ufid == 1) se.time_unit = 1;
                                else if (ufid == 2) se.time_unit = 2;
                                else if (ufid == 3) se.time_unit = 3;
                                tr.skip(uft);
                            }
                        } else {
                            tr.skip(tft);
                        }
                    }
                } else {
                    tr.skip(lft);
                }
            }
        } else {
            tr.skip(ft);
        }
    }
    return se;
}

PqStats parse_stats(ThriftReader& tr) {
    PqStats st;
    std::string leg_min, leg_max;
    bool has_leg_min = false, has_leg_max = false;
    int16_t last = 0, fid = 0; uint8_t ft = 0;
    while (tr.read_field_header(last, fid, ft)) {
        if (fid == 1 && ft == T_BINARY) { leg_max = tr.read_binary(); has_leg_max = true; }
        else if (fid == 2 && ft == T_BINARY) { leg_min = tr.read_binary(); has_leg_min = true; }
        else if (fid == 3 && ft == T_I64) { st.null_count = tr.read_i64(); st.has_null_count = true; }
        else if (fid == 5 && ft == T_BINARY) { st.max_val = tr.read_binary(); st.has_max = true; }
        else if (fid == 6 && ft == T_BINARY) { st.min_val = tr.read_binary(); st.has_min = true; }
        else tr.skip(ft);
    }
    if (!st.has_min && has_leg_min) { st.min_val = std::move(leg_min); st.has_min = true; }
    if (!st.has_max && has_leg_max) { st.max_val = std::move(leg_max); st.has_max = true; }
    return st;
}

PqColMeta parse_col_meta(ThriftReader& tr) {
    PqColMeta cm;
    int16_t last = 0, fid = 0; uint8_t ft = 0;
    while (tr.read_field_header(last, fid, ft)) {
        if (fid == 1 && ft == T_I32) cm.phys_type = tr.read_i32();
        else if (fid == 3 && ft == T_LIST) {
            uint8_t et = 0; uint32_t cnt = 0;
            tr.read_list_header(et, cnt);
            for (uint32_t i = 0; i < cnt; ++i) cm.path.push_back(tr.read_binary());
        } else if (fid == 4 && ft == T_I32) cm.codec = tr.read_i32();
        else if (fid == 5 && ft == T_I64) cm.num_values = tr.read_i64();
        else if (fid == 7 && ft == T_I64) cm.total_compressed_size = tr.read_i64();
        else if (fid == 9 && ft == T_I64) cm.data_page_offset = tr.read_i64();
        else if (fid == 11 && ft == T_I64) cm.dict_page_offset = tr.read_i64();
        else if (fid == 12 && ft == T_STRUCT) cm.stats = parse_stats(tr);
        else tr.skip(ft);
    }
    return cm;
}

PqColMeta parse_col_chunk(ThriftReader& tr) {
    PqColMeta cm;
    int16_t last = 0, fid = 0; uint8_t ft = 0;
    while (tr.read_field_header(last, fid, ft)) {
        if (fid == 3 && ft == T_STRUCT) cm = parse_col_meta(tr);
        else tr.skip(ft);
    }
    return cm;
}

PqRowGroup parse_row_group(ThriftReader& tr) {
    PqRowGroup rg;
    int16_t last = 0, fid = 0; uint8_t ft = 0;
    while (tr.read_field_header(last, fid, ft)) {
        if (fid == 1 && ft == T_LIST) {
            uint8_t et = 0; uint32_t cnt = 0;
            tr.read_list_header(et, cnt);
            rg.cols.reserve(cnt);
            for (uint32_t i = 0; i < cnt; ++i) rg.cols.push_back(parse_col_chunk(tr));
        } else if (fid == 3 && ft == T_I64) {
            rg.num_rows = tr.read_i64();
        } else {
            tr.skip(ft);
        }
    }
    return rg;
}

PqFileMeta parse_file_meta(const uint8_t* buf, size_t len) {
    ThriftReader tr{buf, len, 0};
    PqFileMeta fm;
    int16_t last = 0, fid = 0; uint8_t ft = 0;
    while (tr.read_field_header(last, fid, ft)) {
        if (fid == 2 && ft == T_LIST) {
            uint8_t et = 0; uint32_t cnt = 0;
            tr.read_list_header(et, cnt);
            fm.schema.reserve(cnt);
            for (uint32_t i = 0; i < cnt; ++i) fm.schema.push_back(parse_schema_elem(tr));
        } else if (fid == 3 && ft == T_I64) {
            fm.num_rows = tr.read_i64();
        } else if (fid == 4 && ft == T_LIST) {
            uint8_t et = 0; uint32_t cnt = 0;
            tr.read_list_header(et, cnt);
            fm.row_groups.reserve(cnt);
            for (uint32_t i = 0; i < cnt; ++i) fm.row_groups.push_back(parse_row_group(tr));
        } else {
            tr.skip(ft);
        }
    }
    return fm;
}

struct PqPageHeader {
    int32_t type = -1; // 0=DATA_PAGE, 2=DICTIONARY_PAGE, 3=DATA_PAGE_V2
    int32_t uncomp_size = 0;
    int32_t comp_size = 0;
    int32_t num_values = 0;
    int32_t encoding = 0;
    int32_t def_levels_byte_len = 0;
    int32_t rep_levels_byte_len = 0;
    bool is_compressed_v2 = true;
};

PqPageHeader parse_page_header(ThriftReader& tr) {
    PqPageHeader ph;
    int16_t last = 0, fid = 0; uint8_t ft = 0;
    while (tr.read_field_header(last, fid, ft)) {
        if (fid == 1 && ft == T_I32) ph.type = tr.read_i32();
        else if (fid == 2 && ft == T_I32) ph.uncomp_size = tr.read_i32();
        else if (fid == 3 && ft == T_I32) ph.comp_size = tr.read_i32();
        else if (fid == 5 && ft == T_STRUCT) {
            int16_t dlast = 0, dfid = 0; uint8_t dft = 0;
            while (tr.read_field_header(dlast, dfid, dft)) {
                if (dfid == 1 && dft == T_I32) ph.num_values = tr.read_i32();
                else if (dfid == 2 && dft == T_I32) ph.encoding = tr.read_i32();
                else tr.skip(dft);
            }
        } else if (fid == 7 && ft == T_STRUCT) {
            int16_t dlast = 0, dfid = 0; uint8_t dft = 0;
            while (tr.read_field_header(dlast, dfid, dft)) {
                if (dfid == 1 && dft == T_I32) ph.num_values = tr.read_i32();
                else if (dfid == 2 && dft == T_I32) ph.encoding = tr.read_i32();
                else tr.skip(dft);
            }
        } else if (fid == 8 && ft == T_STRUCT) {
            int16_t dlast = 0, dfid = 0; uint8_t dft = 0;
            while (tr.read_field_header(dlast, dfid, dft)) {
                if (dfid == 1 && dft == T_I32) ph.num_values = tr.read_i32();
                else if (dfid == 4 && dft == T_I32) ph.encoding = tr.read_i32();
                else if (dfid == 5 && dft == T_I32) ph.def_levels_byte_len = tr.read_i32();
                else if (dfid == 6 && dft == T_I32) ph.rep_levels_byte_len = tr.read_i32();
                else if (dfid == 7 && (dft == T_BOOL_TRUE || dft == T_BOOL_FALSE)) ph.is_compressed_v2 = (dft == T_BOOL_TRUE);
                else tr.skip(dft);
            }
        } else {
            tr.skip(ft);
        }
    }
    return ph;
}

// =========================================================================
// RLE / Bit-Packed Hybrid & Delta Decoders
// =========================================================================
void decode_rle_hybrid(const uint8_t* src, size_t src_len, uint8_t bit_width, size_t count, std::vector<uint32_t>& out) {
    out.clear();
    out.reserve(count);
    if (bit_width == 0) {
        out.assign(count, 0);
        return;
    }
    size_t pos = 0;
    uint32_t mask = (bit_width == 32) ? 0xFFFFFFFFU : ((1U << bit_width) - 1U);
    size_t byte_width = (bit_width + 7U) / 8U;
    while (out.size() < count && pos < src_len) {
        uint64_t hdr = 0;
        int sh = 0;
        while (pos < src_len) {
            uint8_t b = src[pos++];
            hdr |= static_cast<uint64_t>(b & 0x7FU) << sh;
            if ((b & 0x80U) == 0) break;
            sh += 7;
        }
        if ((hdr & 1ULL) == 0) {
            size_t run_len = static_cast<size_t>(hdr >> 1);
            uint32_t val = 0;
            for (size_t k = 0; k < byte_width && pos < src_len; ++k) val |= static_cast<uint32_t>(src[pos++]) << (8 * k);
            size_t take = std::min(run_len, count - out.size());
            out.insert(out.end(), take, val);
        } else {
            size_t num_vals = static_cast<size_t>(hdr >> 1) * 8;
            size_t total_bits = num_vals * bit_width;
            size_t total_bytes = (total_bits + 7) / 8;
            const uint8_t* bp = src + pos;
            size_t avail_bytes = std::min(total_bytes, src_len - pos);
            uint64_t bitbuf = 0;
            int bits_in_buf = 0;
            size_t bi = 0;
            for (size_t k = 0; k < num_vals && out.size() < count; ++k) {
                while (bits_in_buf < bit_width && bi < avail_bytes) {
                    bitbuf |= static_cast<uint64_t>(bp[bi++]) << bits_in_buf;
                    bits_in_buf += 8;
                }
                out.push_back(static_cast<uint32_t>(bitbuf) & mask);
                bitbuf >>= bit_width;
                bits_in_buf -= bit_width;
            }
            pos += avail_bytes;
        }
    }
}

uint64_t read_uleb(const uint8_t* p, size_t len, size_t& pos) {
    uint64_t res = 0;
    int sh = 0;
    while (pos < len) {
        uint8_t b = p[pos++];
        res |= static_cast<uint64_t>(b & 0x7FU) << sh;
        if ((b & 0x80U) == 0) break;
        sh += 7;
    }
    return res;
}

int64_t read_zigzag_raw(const uint8_t* p, size_t len, size_t& pos) {
    uint64_t u = read_uleb(p, len, pos);
    return static_cast<int64_t>((u >> 1) ^ (~(u & 1ULL) + 1ULL));
}

void decode_delta_binary_packed(const uint8_t* src, size_t src_len, size_t& pos, std::vector<int64_t>& out) {
    uint64_t block_size = read_uleb(src, src_len, pos);
    uint64_t num_miniblocks = read_uleb(src, src_len, pos);
    uint64_t total_count = read_uleb(src, src_len, pos);
    int64_t first_val = read_zigzag_raw(src, src_len, pos);
    out.clear();
    out.reserve(static_cast<size_t>(total_count));
    if (total_count == 0) return;
    out.push_back(first_val);
    int64_t cur = first_val;
    uint64_t vals_per_mb = block_size / std::max<uint64_t>(1, num_miniblocks);

    while (out.size() < total_count && pos < src_len) {
        int64_t min_delta = read_zigzag_raw(src, src_len, pos);
        std::vector<uint8_t> bws(static_cast<size_t>(num_miniblocks));
        for (uint64_t m = 0; m < num_miniblocks && pos < src_len; ++m) bws[static_cast<size_t>(m)] = src[pos++];
        for (uint64_t m = 0; m < num_miniblocks && out.size() < total_count; ++m) {
            uint8_t bw = bws[static_cast<size_t>(m)];
            size_t mb_bytes = static_cast<size_t>((vals_per_mb * bw + 7) / 8);
            const uint8_t* bp = src + pos;
            size_t avail = std::min(mb_bytes, src_len - pos);
            uint64_t mask = (bw == 64) ? ~0ULL : ((1ULL << bw) - 1ULL);
            uint64_t bitbuf = 0;
            int bits = 0;
            size_t bi = 0;
            for (uint64_t k = 0; k < vals_per_mb && out.size() < total_count; ++k) {
                uint64_t u = 0;
                if (bw > 0) {
                    if (bw <= 56) {
                        while (bits < bw && bi < avail) {
                            bitbuf |= static_cast<uint64_t>(bp[bi++]) << bits;
                            bits += 8;
                        }
                        u = bitbuf & mask;
                        bitbuf >>= bw;
                        bits -= bw;
                    } else {
                        for (int b = 0; b < bw; ++b) {
                            size_t bit_idx = static_cast<size_t>(k) * bw + static_cast<size_t>(b);
                            if ((bp[bit_idx >> 3] >> (bit_idx & 7)) & 1U) u |= (1ULL << b);
                        }
                    }
                }
                cur += min_delta + static_cast<int64_t>(u);
                out.push_back(cur);
            }
            pos += avail;
        }
    }
}

__int128 decode_be_decimal_i128(const uint8_t* p, size_t n) {
    __int128 acc = (n > 0 && (p[0] & 0x80U)) ? static_cast<__int128>(-1) : static_cast<__int128>(0);
    for (size_t i = 0; i < n; ++i) {
        acc = (acc << 8) | static_cast<__int128>(p[i]);
    }
    return acc;
}

int64_t scale_parquet_temporal_to_us(int64_t v, const PqSchemaElem& se) {
    int32_t u = se.time_unit;
    if (u == 0) {
        if (se.converted_type == 7 || se.converted_type == 9) u = 1;
        else if (se.converted_type == 8 || se.converted_type == 10) u = 2;
    }
    if (u == 1) return v * 1000LL;
    if (u == 3) return v / 1000LL;
    return v;
}

WarpType map_parquet_to_warp(const PqSchemaElem& se) {
    bool is_dec = (se.converted_type == 5 || se.logical_is_decimal);
    bool is_date = (se.converted_type == 6 || se.logical_is_date);
    bool is_ts = (se.converted_type == 9 || se.converted_type == 10 || se.logical_is_timestamp);
    bool is_tm = (se.converted_type == 7 || se.converted_type == 8 || se.logical_is_time);
    if (is_dec) {
        int32_t p = se.precision > 0 ? se.precision : 18;
        return (p <= 18) ? WarpType::DECIMAL64 : WarpType::DECIMAL128;
    }
    if (is_ts && se.phys_type == 2) return se.logical_is_utc ? WarpType::TIMESTAMPTZ : WarpType::TIMESTAMP;
    if (is_tm && (se.phys_type == 1 || se.phys_type == 2)) return WarpType::TIME;
    if (is_date && se.phys_type == 1) return WarpType::DATE32;
    switch (se.phys_type) {
        case 0: return WarpType::BOOL;
        case 1: return WarpType::INT32;
        case 2: return WarpType::INT64;
        case 4: return WarpType::FLOAT32;
        case 5: return WarpType::FLOAT64;
        case 6: return WarpType::GERMAN_STRING;
        case 7: return WarpType::GERMAN_STRING;
        default: throw std::runtime_error("Unsupported Parquet physical type: " + std::to_string(se.phys_type));
    }
}

bool rg_matches_preds(
    const PqRowGroup& rg,
    const std::vector<PqSchemaElem>& leaves,
    const std::vector<PqFilterPred>& preds) {
    if (preds.empty()) return true;
    for (const auto& pr : preds) {
        for (size_t ci = 0; ci < leaves.size() && ci < rg.cols.size(); ++ci) {
            if (to_lower(leaves[ci].name) != pr.col_lower) continue;
            const auto& st = rg.cols[ci].stats;
            if (!st.has_min || !st.has_max) continue;
            const auto& se = leaves[ci];
            WarpType wt = map_parquet_to_warp(se);
            if ((wt == WarpType::INT32 || wt == WarpType::DATE32) && st.min_val.size() == 4 && st.max_val.size() == 4) {
                int32_t lo = 0, hi = 0;
                std::memcpy(&lo, st.min_val.data(), 4);
                std::memcpy(&hi, st.max_val.data(), 4);
                if (!range_can_match_i64(lo, hi, pr)) return false;
            } else if ((wt == WarpType::INT64 || wt == WarpType::TIMESTAMP || wt == WarpType::TIMESTAMPTZ || wt == WarpType::TIME) &&
                       se.phys_type == 2 && st.min_val.size() == 8 && st.max_val.size() == 8) {
                int64_t lo = 0, hi = 0;
                std::memcpy(&lo, st.min_val.data(), 8);
                std::memcpy(&hi, st.max_val.data(), 8);
                if (wt != WarpType::INT64) {
                    lo = scale_parquet_temporal_to_us(lo, se);
                    hi = scale_parquet_temporal_to_us(hi, se);
                }
                if (!range_can_match_i64(lo, hi, pr)) return false;
            } else if (wt == WarpType::FLOAT32 && st.min_val.size() == 4 && st.max_val.size() == 4) {
                float lo = 0.0f, hi = 0.0f;
                std::memcpy(&lo, st.min_val.data(), 4);
                std::memcpy(&hi, st.max_val.data(), 4);
                if (!range_can_match_f64(lo, hi, pr)) return false;
            } else if (wt == WarpType::FLOAT64 && st.min_val.size() == 8 && st.max_val.size() == 8) {
                double lo = 0.0, hi = 0.0;
                std::memcpy(&lo, st.min_val.data(), 8);
                std::memcpy(&hi, st.max_val.data(), 8);
                if (!range_can_match_f64(lo, hi, pr)) return false;
            } else if (wt == WarpType::GERMAN_STRING && se.phys_type == 6) {
                if (!range_can_match_str(st.min_val, st.max_val, pr)) return false;
            }
        }
    }
    return true;
}

struct DictValues {
    std::vector<int32_t> i32;
    std::vector<int64_t> i64;
    std::vector<__int128> i128;
    std::vector<float> f32;
    std::vector<double> f64;
    std::vector<std::string> str;
};

void decode_dict_page(const PqSchemaElem& se, WarpType wt, const uint8_t* p, size_t len, int32_t nvals, DictValues& dict) {
    size_t pos = 0;
    if (se.phys_type == 1) {
        if (wt == WarpType::DECIMAL64 || wt == WarpType::TIME) {
            dict.i64.resize(static_cast<size_t>(nvals));
            for (int32_t i = 0; i < nvals; ++i) {
                int32_t v = 0; std::memcpy(&v, p + pos, 4); pos += 4;
                dict.i64[static_cast<size_t>(i)] = (wt == WarpType::TIME) ? scale_parquet_temporal_to_us(v, se) : static_cast<int64_t>(v);
            }
        } else if (wt == WarpType::DECIMAL128) {
            dict.i128.resize(static_cast<size_t>(nvals));
            for (int32_t i = 0; i < nvals; ++i) {
                int32_t v = 0; std::memcpy(&v, p + pos, 4); pos += 4;
                dict.i128[static_cast<size_t>(i)] = static_cast<__int128>(v);
            }
        } else {
            dict.i32.resize(static_cast<size_t>(nvals));
            std::memcpy(dict.i32.data(), p, static_cast<size_t>(nvals) * 4);
        }
    } else if (se.phys_type == 2) {
        if (wt == WarpType::DECIMAL128) {
            dict.i128.resize(static_cast<size_t>(nvals));
            for (int32_t i = 0; i < nvals; ++i) {
                int64_t v = 0; std::memcpy(&v, p + pos, 8); pos += 8;
                dict.i128[static_cast<size_t>(i)] = static_cast<__int128>(v);
            }
        } else {
            dict.i64.resize(static_cast<size_t>(nvals));
            std::memcpy(dict.i64.data(), p, static_cast<size_t>(nvals) * 8);
            if (wt == WarpType::TIMESTAMP || wt == WarpType::TIMESTAMPTZ || wt == WarpType::TIME) {
                for (int32_t i = 0; i < nvals; ++i) dict.i64[static_cast<size_t>(i)] = scale_parquet_temporal_to_us(dict.i64[static_cast<size_t>(i)], se);
            }
        }
    } else if (se.phys_type == 4) {
        dict.f32.resize(static_cast<size_t>(nvals));
        std::memcpy(dict.f32.data(), p, static_cast<size_t>(nvals) * 4);
    } else if (se.phys_type == 5) {
        dict.f64.resize(static_cast<size_t>(nvals));
        std::memcpy(dict.f64.data(), p, static_cast<size_t>(nvals) * 8);
    } else if (se.phys_type == 6) {
        dict.str.resize(static_cast<size_t>(nvals));
        for (int32_t i = 0; i < nvals; ++i) {
            if (pos + 4 > len) throw std::runtime_error("Parquet dict BYTE_ARRAY EOF");
            uint32_t slen = 0; std::memcpy(&slen, p + pos, 4); pos += 4;
            if (pos + slen > len) throw std::runtime_error("Parquet dict BYTE_ARRAY body EOF");
            dict.str[static_cast<size_t>(i)].assign(reinterpret_cast<const char*>(p + pos), slen);
            pos += slen;
        }
    } else if (se.phys_type == 7) {
        size_t flen = static_cast<size_t>(se.type_length);
        if (wt == WarpType::DECIMAL64) {
            dict.i64.resize(static_cast<size_t>(nvals));
            for (int32_t i = 0; i < nvals; ++i) {
                dict.i64[static_cast<size_t>(i)] = static_cast<int64_t>(decode_be_decimal_i128(p + pos, flen));
                pos += flen;
            }
        } else if (wt == WarpType::DECIMAL128) {
            dict.i128.resize(static_cast<size_t>(nvals));
            for (int32_t i = 0; i < nvals; ++i) {
                dict.i128[static_cast<size_t>(i)] = decode_be_decimal_i128(p + pos, flen);
                pos += flen;
            }
        } else {
            dict.str.resize(static_cast<size_t>(nvals));
            for (int32_t i = 0; i < nvals; ++i) {
                dict.str[static_cast<size_t>(i)].assign(reinterpret_cast<const char*>(p + pos), flen);
                pos += flen;
            }
        }
    }
}

template <typename T>
void append_pod(std::vector<uint8_t>& data, T v) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
    data.insert(data.end(), p, p + sizeof(T));
}

struct MappedParquet {
    const uint8_t* base = nullptr;
    size_t fbytes = 0;
    bool is_remote = false;
    RemoteRangeReader remote;
    PqFileMeta fm;
    std::vector<PqSchemaElem> leaves;

    void open_file(const std::string& path, const HttpSessionContext* http_ctx = nullptr) {
        close();
        if (is_remote_url(path)) {
            is_remote = true;
            HttpSessionContext def_ctx;
            remote.open(path, http_ctx ? *http_ctx : def_ctx);
            fbytes = static_cast<size_t>(remote.file_size());
            if (fbytes < 12) {
                close();
                throw std::runtime_error("Invalid remote Parquet file (too small): " + path);
            }
            // Fetch up to 16 KB tail in a single Range GET; covers almost all Parquet footers
            size_t tail_len = std::min<size_t>(fbytes, 16384ULL);
            uint64_t tail_off = static_cast<uint64_t>(fbytes - tail_len);
            std::vector<uint8_t> tail;
            remote.read_range(tail_off, tail_len, tail);
            if (tail.size() < 12 || std::memcmp(tail.data() + tail.size() - 4, "PAR1", 4) != 0) {
                close();
                throw std::runtime_error("Invalid remote Parquet magic footer: " + path);
            }
            uint32_t footer_len = 0;
            std::memcpy(&footer_len, tail.data() + tail.size() - 8, 4);
            if (footer_len + 12 > fbytes) {
                close();
                throw std::runtime_error("Corrupt remote Parquet footer length: " + path);
            }
            if (footer_len + 8 <= tail.size()) {
                size_t fstart = tail.size() - 8 - footer_len;
                fm = parse_file_meta(tail.data() + fstart, footer_len);
            } else {
                // Footer exceeded 16 KB tail: fetch exact missing prefix
                uint64_t f_off = static_cast<uint64_t>(fbytes - 8 - footer_len);
                size_t miss_len = static_cast<size_t>(tail_off - f_off);
                std::vector<uint8_t> fbuf;
                remote.read_range(f_off, miss_len, fbuf);
                fbuf.insert(fbuf.end(), tail.begin(), tail.end() - 8);
                fm = parse_file_meta(fbuf.data(), footer_len);
            }
            leaves.clear();
            for (size_t i = 1; i < fm.schema.size(); ++i) {
                if (fm.schema[i].num_children == 0 && fm.schema[i].phys_type >= 0) {
                    leaves.push_back(fm.schema[i]);
                }
            }
            return;
        }

        int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) throw std::runtime_error("Failed to open Parquet file: " + path);
        struct stat st{};
        if (::fstat(fd, &st) != 0) { ::close(fd); throw std::runtime_error("fstat failed: " + path); }
        fbytes = static_cast<size_t>(st.st_size);
        if (fbytes < 12) { ::close(fd); throw std::runtime_error("Invalid Parquet file (too small): " + path); }
        void* ptr = ::mmap(nullptr, fbytes, PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (ptr == MAP_FAILED) throw std::runtime_error("mmap failed: " + path);
        base = static_cast<const uint8_t*>(ptr);
        if (std::memcmp(base, "PAR1", 4) != 0 || std::memcmp(base + fbytes - 4, "PAR1", 4) != 0) {
            close();
            throw std::runtime_error("Invalid Parquet magic header/footer: " + path);
        }
        uint32_t footer_len = 0;
        std::memcpy(&footer_len, base + fbytes - 8, 4);
        if (footer_len + 12 > fbytes) {
            close();
            throw std::runtime_error("Corrupt Parquet footer length: " + path);
        }
        fm = parse_file_meta(base + fbytes - 8 - footer_len, footer_len);
        leaves.clear();
        for (size_t i = 1; i < fm.schema.size(); ++i) {
            if (fm.schema[i].num_children == 0 && fm.schema[i].phys_type >= 0) {
                leaves.push_back(fm.schema[i]);
            }
        }
    }

    void close() {
        if (base) {
            ::munmap(const_cast<uint8_t*>(base), fbytes);
            base = nullptr;
        }
        if (is_remote) {
            remote.close();
            is_remote = false;
        }
        fbytes = 0;
    }

    ~MappedParquet() { close(); }
};

void decode_parquet_col_rg(
    MappedParquet& mp,
    const PqRowGroup& rg,
    size_t ci,
    const PqSchemaElem& se,
    WarpType wt,
    ResultColumn& rc,
    std::vector<uint8_t>& valid_tmp,
    bool& any_null,
    std::vector<uint8_t>& page_buf,
    std::vector<uint32_t>& def_lvls,
    std::vector<uint32_t>& dict_idxs) {
    if (ci >= rg.cols.size()) return;
    const PqColMeta& cm = rg.cols[ci];
    int64_t start_off = (cm.dict_page_offset >= 0 && cm.dict_page_offset < cm.data_page_offset)
                            ? cm.dict_page_offset
                            : cm.data_page_offset;
    int64_t end_off = start_off + cm.total_compressed_size;
    if (end_off > static_cast<int64_t>(mp.fbytes)) end_off = static_cast<int64_t>(mp.fbytes);
    if (end_off <= start_off) return;

    std::vector<uint8_t> remote_chunk;
    const uint8_t* chunk_ptr = mp.base;
    size_t chunk_len = mp.fbytes;
    size_t cur_off = static_cast<size_t>(start_off);
    size_t limit_off = static_cast<size_t>(end_off);
    if (mp.is_remote) {
        size_t req_len = static_cast<size_t>(end_off - start_off);
        mp.remote.read_range(static_cast<uint64_t>(start_off), req_len, remote_chunk);
        chunk_ptr = remote_chunk.data();
        chunk_len = remote_chunk.size();
        cur_off = 0;
        limit_off = chunk_len;
    }

    DictValues dict;
    int64_t vals_read = 0;

    while (vals_read < cm.num_values && cur_off < limit_off) {
        ThriftReader htr{chunk_ptr, chunk_len, cur_off};
        PqPageHeader ph = parse_page_header(htr);
        size_t body_off = htr.pos;
        cur_off = body_off + static_cast<size_t>(ph.comp_size);

        if (ph.type == 2) {
            decompress_page(cm.codec, chunk_ptr + body_off, static_cast<size_t>(ph.comp_size),
                            static_cast<size_t>(ph.uncomp_size), page_buf);
            decode_dict_page(se, wt, page_buf.data(), page_buf.size(), ph.num_values, dict);
            continue;
        }
        if (ph.type != 0 && ph.type != 3) continue;

        size_t nvals = static_cast<size_t>(ph.num_values);
        const uint8_t* val_ptr = nullptr;
        size_t val_len = 0;
        def_lvls.clear();

        if (ph.type == 0) {
            decompress_page(cm.codec, chunk_ptr + body_off, static_cast<size_t>(ph.comp_size),
                            static_cast<size_t>(ph.uncomp_size), page_buf);
            size_t ppos = 0;
            if (se.repetition == 1) {
                if (ppos + 4 > page_buf.size()) throw std::runtime_error("Parquet v1 def_levels EOF");
                uint32_t dl_len = 0;
                std::memcpy(&dl_len, page_buf.data() + ppos, 4);
                ppos += 4;
                decode_rle_hybrid(page_buf.data() + ppos, dl_len, 1, nvals, def_lvls);
                ppos += dl_len;
            }
            val_ptr = page_buf.data() + ppos;
            val_len = page_buf.size() - ppos;
        } else {
            size_t lvl_off = body_off + static_cast<size_t>(ph.rep_levels_byte_len);
            if (se.repetition == 1 && ph.def_levels_byte_len > 0) {
                decode_rle_hybrid(chunk_ptr + lvl_off, static_cast<size_t>(ph.def_levels_byte_len), 1, nvals, def_lvls);
            }
            size_t data_off = lvl_off + static_cast<size_t>(ph.def_levels_byte_len);
            size_t data_comp = static_cast<size_t>(ph.comp_size) -
                               static_cast<size_t>(ph.rep_levels_byte_len) -
                               static_cast<size_t>(ph.def_levels_byte_len);
            size_t data_uncomp = static_cast<size_t>(ph.uncomp_size) -
                                 static_cast<size_t>(ph.rep_levels_byte_len) -
                                 static_cast<size_t>(ph.def_levels_byte_len);
            if (ph.is_compressed_v2) {
                decompress_page(cm.codec, chunk_ptr + data_off, data_comp, data_uncomp, page_buf);
                val_ptr = page_buf.data();
                val_len = page_buf.size();
            } else {
                val_ptr = chunk_ptr + data_off;
                val_len = data_comp;
            }
        }

        size_t non_null_cnt = nvals;
        if (!def_lvls.empty()) {
            non_null_cnt = 0;
            for (size_t k = 0; k < nvals; ++k) {
                uint8_t v = def_lvls[k] ? 1 : 0;
                if (!v) any_null = true;
                valid_tmp.push_back(v);
                non_null_cnt += v;
            }
        } else {
            valid_tmp.insert(valid_tmp.end(), nvals, 1);
        }

        auto is_present = [&](size_t k) -> bool {
            return def_lvls.empty() || def_lvls[k] != 0;
        };

        if (ph.encoding == 8 || ph.encoding == 2) {
            dict_idxs.clear();
            if (non_null_cnt > 0 && val_len > 0) {
                uint8_t bw = val_ptr[0];
                decode_rle_hybrid(val_ptr + 1, val_len - 1, bw, non_null_cnt, dict_idxs);
            }
            size_t di = 0;
            for (size_t k = 0; k < nvals; ++k) {
                if (!is_present(k)) {
                    if (wt == WarpType::GERMAN_STRING) append_pod(rc.data, GermanString{});
                    else if (wt == WarpType::BOOL) rc.data.push_back(0);
                    else if (wt == WarpType::DECIMAL128) append_pod(rc.data, __int128(0));
                    else if (warp_type_itemsize(wt) == 4) append_pod(rc.data, int32_t(0));
                    else append_pod(rc.data, int64_t(0));
                    continue;
                }
                uint32_t idx = dict_idxs[di++];
                if (wt == WarpType::INT32 || wt == WarpType::DATE32) append_pod(rc.data, dict.i32[idx]);
                else if (wt == WarpType::INT64 || wt == WarpType::TIMESTAMP || wt == WarpType::TIMESTAMPTZ || wt == WarpType::TIME || wt == WarpType::DECIMAL64) append_pod(rc.data, dict.i64[idx]);
                else if (wt == WarpType::DECIMAL128) append_pod(rc.data, dict.i128[idx]);
                else if (wt == WarpType::FLOAT32) append_pod(rc.data, dict.f32[idx]);
                else if (wt == WarpType::FLOAT64) append_pod(rc.data, dict.f64[idx]);
                else if (wt == WarpType::GERMAN_STRING) append_pod(rc.data, gs_encode(dict.str[idx], rc.blob));
            }
        } else if (ph.encoding == 0) {
            size_t vp = 0;
            size_t bool_bit = 0;
            for (size_t k = 0; k < nvals; ++k) {
                if (!is_present(k)) {
                    if (wt == WarpType::GERMAN_STRING) append_pod(rc.data, GermanString{});
                    else if (wt == WarpType::BOOL) rc.data.push_back(0);
                    else if (wt == WarpType::DECIMAL128) append_pod(rc.data, __int128(0));
                    else if (warp_type_itemsize(wt) == 4) append_pod(rc.data, int32_t(0));
                    else append_pod(rc.data, int64_t(0));
                    continue;
                }
                if (se.phys_type == 0) {
                    uint8_t b = (val_ptr[bool_bit >> 3] >> (bool_bit & 7)) & 1U;
                    ++bool_bit;
                    rc.data.push_back(b);
                } else if (se.phys_type == 1) {
                    int32_t v = 0; std::memcpy(&v, val_ptr + vp, 4); vp += 4;
                    if (wt == WarpType::DECIMAL64) append_pod(rc.data, static_cast<int64_t>(v));
                    else if (wt == WarpType::DECIMAL128) append_pod(rc.data, static_cast<__int128>(v));
                    else if (wt == WarpType::TIME) append_pod(rc.data, scale_parquet_temporal_to_us(v, se));
                    else append_pod(rc.data, v);
                } else if (se.phys_type == 2) {
                    int64_t v = 0; std::memcpy(&v, val_ptr + vp, 8); vp += 8;
                    if (wt == WarpType::DECIMAL128) append_pod(rc.data, static_cast<__int128>(v));
                    else if (wt == WarpType::TIMESTAMP || wt == WarpType::TIMESTAMPTZ || wt == WarpType::TIME) append_pod(rc.data, scale_parquet_temporal_to_us(v, se));
                    else append_pod(rc.data, v);
                } else if (se.phys_type == 4) {
                    float v = 0; std::memcpy(&v, val_ptr + vp, 4); vp += 4;
                    append_pod(rc.data, v);
                } else if (se.phys_type == 5) {
                    double v = 0; std::memcpy(&v, val_ptr + vp, 8); vp += 8;
                    append_pod(rc.data, v);
                } else if (se.phys_type == 6) {
                    uint32_t sl = 0; std::memcpy(&sl, val_ptr + vp, 4); vp += 4;
                    std::string_view sv(reinterpret_cast<const char*>(val_ptr + vp), sl);
                    vp += sl;
                    append_pod(rc.data, gs_encode(sv, rc.blob));
                } else if (se.phys_type == 7) {
                    size_t fl = static_cast<size_t>(se.type_length);
                    if (wt == WarpType::DECIMAL64) append_pod(rc.data, static_cast<int64_t>(decode_be_decimal_i128(val_ptr + vp, fl)));
                    else if (wt == WarpType::DECIMAL128) append_pod(rc.data, decode_be_decimal_i128(val_ptr + vp, fl));
                    else append_pod(rc.data, gs_encode(std::string_view(reinterpret_cast<const char*>(val_ptr + vp), fl), rc.blob));
                    vp += fl;
                }
            }
        } else if (ph.encoding == 3 && se.phys_type == 0) {
            size_t vp = 0;
            uint32_t rlen = static_cast<uint32_t>(val_len);
            if (val_len >= 4) { std::memcpy(&rlen, val_ptr, 4); vp = 4; }
            std::vector<uint32_t> bvals;
            decode_rle_hybrid(val_ptr + vp, std::min<size_t>(rlen, val_len - vp), 1, non_null_cnt, bvals);
            size_t bi = 0;
            for (size_t k = 0; k < nvals; ++k) {
                rc.data.push_back(is_present(k) ? static_cast<uint8_t>(bvals[bi++]) : 0);
            }
        } else if (ph.encoding == 5) {
            size_t vp = 0;
            std::vector<int64_t> dvals;
            decode_delta_binary_packed(val_ptr, val_len, vp, dvals);
            size_t di = 0;
            for (size_t k = 0; k < nvals; ++k) {
                if (!is_present(k)) {
                    if (wt == WarpType::DECIMAL128) append_pod(rc.data, __int128(0));
                    else if (warp_type_itemsize(wt) == 4) append_pod(rc.data, int32_t(0));
                    else append_pod(rc.data, int64_t(0));
                    continue;
                }
                int64_t v = dvals[di++];
                if (wt == WarpType::DECIMAL128) append_pod(rc.data, static_cast<__int128>(v));
                else if (wt == WarpType::TIMESTAMP || wt == WarpType::TIMESTAMPTZ || wt == WarpType::TIME) append_pod(rc.data, scale_parquet_temporal_to_us(v, se));
                else if (wt == WarpType::INT32 || wt == WarpType::DATE32) append_pod(rc.data, static_cast<int32_t>(v));
                else append_pod(rc.data, v);
            }
        } else if (ph.encoding == 6) {
            size_t vp = 0;
            std::vector<int64_t> lens;
            decode_delta_binary_packed(val_ptr, val_len, vp, lens);
            size_t di = 0;
            for (size_t k = 0; k < nvals; ++k) {
                if (!is_present(k)) { append_pod(rc.data, GermanString{}); continue; }
                size_t sl = static_cast<size_t>(lens[di++]);
                std::string_view sv(reinterpret_cast<const char*>(val_ptr + vp), sl);
                vp += sl;
                append_pod(rc.data, gs_encode(sv, rc.blob));
            }
        } else if (ph.encoding == 7) {
            size_t vp = 0;
            std::vector<int64_t> pfx_lens, suf_lens;
            decode_delta_binary_packed(val_ptr, val_len, vp, pfx_lens);
            decode_delta_binary_packed(val_ptr, val_len, vp, suf_lens);
            std::string prev;
            size_t di = 0;
            for (size_t k = 0; k < nvals; ++k) {
                if (!is_present(k)) { append_pod(rc.data, GermanString{}); continue; }
                size_t pl = static_cast<size_t>(pfx_lens[di]);
                size_t sl = static_cast<size_t>(suf_lens[di]);
                ++di;
                std::string cur = prev.substr(0, pl);
                cur.append(reinterpret_cast<const char*>(val_ptr + vp), sl);
                vp += sl;
                append_pod(rc.data, gs_encode(cur, rc.blob));
                prev = std::move(cur);
            }
        } else {
            throw std::runtime_error("Unsupported Parquet page encoding: " + std::to_string(ph.encoding));
        }

        vals_read += ph.num_values;
    }
}

std::vector<HiveColSpec> infer_hive_specs(
    const std::vector<std::map<std::string, std::string>>& file_hives,
    const std::set<std::string>& existing_cols_lower) {
    std::set<std::string> all_keys;
    for (const auto& m : file_hives) {
        for (const auto& kv : m) {
            if (!existing_cols_lower.contains(kv.first)) all_keys.insert(kv.first);
        }
    }
    std::vector<HiveColSpec> specs;
    for (const auto& k : all_keys) {
        bool all_i64 = true;
        bool all_date = true;
        bool saw_any = false;
        for (const auto& m : file_hives) {
            auto it = m.find(k);
            if (it == m.end()) continue;
            saw_any = true;
            int64_t tmp_i = 0;
            int32_t tmp_d = 0;
            if (!str_is_int64(it->second, tmp_i)) all_i64 = false;
            if (!str_is_date32(it->second, tmp_d)) all_date = false;
        }
        WarpType dt = WarpType::GERMAN_STRING;
        if (saw_any && all_i64) dt = WarpType::INT64;
        else if (saw_any && all_date) dt = WarpType::DATE32;
        specs.push_back({k, dt});
    }
    return specs;
}

}  // namespace

int64_t parquet_count_rows_fast(
    const std::string& parquet_path_or_glob,
    const std::vector<PqFilterPred>& preds,
    const HttpSessionContext* http_ctx) {
    std::vector<std::string> files = expand_file_glob(parquet_path_or_glob);
    std::vector<std::map<std::string, std::string>> file_hives;
    file_hives.reserve(files.size());
    for (const auto& f : files) file_hives.push_back(parse_hive_partitions(f));
    std::vector<HiveColSpec> hive_specs = infer_hive_specs(file_hives, {});

    // Verify all predicates only target Hive partition keys (else caller must run full scan)
    std::set<std::string> hive_keys;
    for (const auto& hs : hive_specs) hive_keys.insert(hs.name);
    for (const auto& pr : preds) {
        if (!hive_keys.contains(pr.col_lower)) return -1;
    }

    int64_t total = 0;
    for (size_t fi = 0; fi < files.size(); ++fi) {
        if (!hive_file_matches_preds(file_hives[fi], hive_specs, preds)) continue;
        MappedParquet mp;
        mp.open_file(files[fi], http_ctx);
        total += mp.fm.num_rows;
    }
    return total;
}

std::shared_ptr<TableMeta> import_parquet_to_warpdb(
    const std::string& parquet_path_or_glob,
    const std::string& dest_dir,
    const std::string& table_name,
    const std::set<std::string>& projected_cols_lower,
    const std::vector<PqFilterPred>& preds,
    ParquetReadStats* out_stats,
    const HttpSessionContext* http_ctx) {
    std::vector<std::string> files = expand_file_glob(parquet_path_or_glob);
    std::vector<std::map<std::string, std::string>> file_hives;
    file_hives.reserve(files.size());
    for (const auto& f : files) file_hives.push_back(parse_hive_partitions(f));

    // Open first file once and reuse its handle/keep-alive socket for fi == 0
    MappedParquet mp0;
    mp0.open_file(files[0], http_ctx);
    std::vector<PqSchemaElem> schema_leaves = mp0.leaves;
    std::set<std::string> base_cols_lower;
    for (const auto& se : schema_leaves) base_cols_lower.insert(to_lower(se.name));
    std::vector<HiveColSpec> hive_specs = infer_hive_specs(file_hives, base_cols_lower);

    // Select base columns and Hive columns to project
    std::vector<size_t> base_col_indices;
    for (size_t ci = 0; ci < schema_leaves.size(); ++ci) {
        if (projected_cols_lower.empty() || projected_cols_lower.contains(to_lower(schema_leaves[ci].name))) {
            base_col_indices.push_back(ci);
        }
    }
    std::vector<HiveColSpec> active_hives;
    for (const auto& hs : hive_specs) {
        if (projected_cols_lower.empty() || projected_cols_lower.contains(hs.name)) {
            active_hives.push_back(hs);
        }
    }
    if (base_col_indices.empty() && active_hives.empty() && !schema_leaves.empty()) {
        base_col_indices.push_back(0);
    }

    ParquetReadStats stats;
    stats.files_total = static_cast<int32_t>(files.size());

    ResultTable rt;
    rt.num_rows = 0;
    size_t n_base = base_col_indices.size();
    rt.columns.resize(n_base + active_hives.size());

    for (size_t out_ci = 0; out_ci < n_base; ++out_ci) {
        const PqSchemaElem& se = schema_leaves[base_col_indices[out_ci]];
        WarpType wt = map_parquet_to_warp(se);
        auto& rc = rt.columns[out_ci];
        rc.name = se.name;
        rc.dtype = wt;
        if (is_decimal(wt)) {
            rc.decimal_precision = se.precision > 0 ? se.precision : (wt == WarpType::DECIMAL128 ? 38 : 18);
            rc.decimal_scale = se.scale;
        }
        rc.nullable = false;
    }
    for (size_t hi = 0; hi < active_hives.size(); ++hi) {
        auto& rc = rt.columns[n_base + hi];
        rc.name = active_hives[hi].name;
        rc.dtype = active_hives[hi].dtype;
        rc.nullable = false;
    }

    std::vector<std::vector<uint8_t>> base_valids(n_base);
    std::vector<bool> base_any_null(n_base, false);
    std::vector<std::vector<uint8_t>> hive_valids(active_hives.size());
    std::vector<bool> hive_any_null(active_hives.size(), false);

    std::vector<uint8_t> page_buf;
    std::vector<uint32_t> def_lvls;
    std::vector<uint32_t> dict_idxs;

    for (size_t fi = 0; fi < files.size(); ++fi) {
        if (!hive_file_matches_preds(file_hives[fi], hive_specs, preds)) {
            ++stats.files_pruned;
            continue;
        }

        MappedParquet mp_other;
        if (fi > 0) mp_other.open_file(files[fi], http_ctx);
        MappedParquet& mp = (fi == 0) ? mp0 : mp_other;

        // Map base_col_indices by name in case file column order differs slightly
        std::vector<int32_t> file_ci(n_base, -1);
        for (size_t out_ci = 0; out_ci < n_base; ++out_ci) {
            std::string target_l = to_lower(schema_leaves[base_col_indices[out_ci]].name);
            for (size_t k = 0; k < mp.leaves.size(); ++k) {
                if (to_lower(mp.leaves[k].name) == target_l) { file_ci[out_ci] = static_cast<int32_t>(k); break; }
            }
        }

        int64_t file_kept_rows = 0;
        for (const auto& rg : mp.fm.row_groups) {
            ++stats.row_groups_total;
            if (!rg_matches_preds(rg, mp.leaves, preds)) {
                ++stats.row_groups_pruned;
                continue;
            }
            file_kept_rows += rg.num_rows;
            for (size_t out_ci = 0; out_ci < n_base; ++out_ci) {
                int32_t fci = file_ci[out_ci];
                auto& rc = rt.columns[out_ci];
                if (fci < 0) {
                    // Missing column in this file -> NULL fill
                    base_any_null[out_ci] = true;
                    base_valids[out_ci].insert(base_valids[out_ci].end(), static_cast<size_t>(rg.num_rows), 0);
                    rc.data.insert(rc.data.end(), static_cast<size_t>(rg.num_rows) * warp_type_itemsize(rc.dtype), 0);
                    continue;
                }
                const PqSchemaElem& se = mp.leaves[static_cast<size_t>(fci)];
                bool any_n = base_any_null[out_ci];
                decode_parquet_col_rg(mp, rg, static_cast<size_t>(fci), se, rc.dtype, rc,
                                      base_valids[out_ci], any_n, page_buf, def_lvls, dict_idxs);
                base_any_null[out_ci] = any_n;
            }
        }

        if (file_kept_rows > 0) {
            rt.num_rows += file_kept_rows;
            for (size_t hi = 0; hi < active_hives.size(); ++hi) {
                auto& rc = rt.columns[n_base + hi];
                auto hit = file_hives[fi].find(active_hives[hi].name);
                if (hit == file_hives[fi].end()) {
                    hive_any_null[hi] = true;
                    hive_valids[hi].insert(hive_valids[hi].end(), static_cast<size_t>(file_kept_rows), 0);
                    rc.data.insert(rc.data.end(), static_cast<size_t>(file_kept_rows) * warp_type_itemsize(rc.dtype), 0);
                } else {
                    hive_valids[hi].insert(hive_valids[hi].end(), static_cast<size_t>(file_kept_rows), 1);
                    if (rc.dtype == WarpType::INT64) {
                        int64_t v = 0;
                        str_is_int64(hit->second, v);
                        for (int64_t r = 0; r < file_kept_rows; ++r) append_pod(rc.data, v);
                    } else if (rc.dtype == WarpType::DATE32) {
                        int32_t d = 0;
                        str_is_date32(hit->second, d);
                        for (int64_t r = 0; r < file_kept_rows; ++r) append_pod(rc.data, d);
                    } else {
                        GermanString gs = gs_encode(hit->second, rc.blob);
                        for (int64_t r = 0; r < file_kept_rows; ++r) append_pod(rc.data, gs);
                    }
                }
            }
        }
    }

    for (size_t out_ci = 0; out_ci < n_base; ++out_ci) {
        if (base_any_null[out_ci]) {
            rt.columns[out_ci].nullable = true;
            rt.columns[out_ci].valid = std::move(base_valids[out_ci]);
        }
    }
    for (size_t hi = 0; hi < active_hives.size(); ++hi) {
        if (hive_any_null[hi]) {
            rt.columns[n_base + hi].nullable = true;
            rt.columns[n_base + hi].valid = std::move(hive_valids[hi]);
        }
    }

    if (out_stats) *out_stats = stats;
    return write_result_as_table(rt, dest_dir, table_name);
}

void write_result_to_parquet(const ResultTable& rt, const std::string& parquet_path) {
    FILE* f = std::fopen(parquet_path.c_str(), "wb");
    if (!f) throw std::runtime_error("Failed to open Parquet output: " + parquet_path);
    std::fwrite("PAR1", 1, 4, f);
    int64_t file_pos = 4;

    struct WrittenCol {
        std::string name;
        int64_t data_page_offset = 0;
        int64_t total_size = 0;
        int32_t phys_type = 0;
        int32_t type_length = 0;
        int32_t converted_type = -1;
        int32_t decimal_precision = 0;
        int32_t decimal_scale = 0;
        WarpType wtype = WarpType::INT64;
        bool optional = false;
    };
    std::vector<WrittenCol> wcols;
    wcols.reserve(rt.columns.size());

    for (const auto& col : rt.columns) {
        WrittenCol wc;
        wc.name = col.name;
        wc.optional = col.nullable;
        wc.wtype = col.dtype;
        wc.decimal_precision = col.decimal_precision;
        wc.decimal_scale = col.decimal_scale;
        switch (col.dtype) {
            case WarpType::BOOL: wc.phys_type = 0; break;
            case WarpType::INT32: wc.phys_type = 1; break;
            case WarpType::DATE32: wc.phys_type = 1; wc.converted_type = 6; break;
            case WarpType::INT64: wc.phys_type = 2; break;
            case WarpType::TIMESTAMP: wc.phys_type = 2; wc.converted_type = 10; break;
            case WarpType::TIMESTAMPTZ: wc.phys_type = 2; wc.converted_type = 10; break;
            case WarpType::TIME: wc.phys_type = 2; wc.converted_type = 8; break;
            case WarpType::DECIMAL64: wc.phys_type = 2; wc.converted_type = 5; break;
            case WarpType::DECIMAL128: wc.phys_type = 7; wc.type_length = 16; wc.converted_type = 5; break;
            case WarpType::FLOAT32: wc.phys_type = 4; break;
            case WarpType::FLOAT64: wc.phys_type = 5; break;
            case WarpType::DICT_STRING:
            case WarpType::GERMAN_STRING:
                wc.phys_type = 6; wc.converted_type = 0; break;
        }

        std::vector<uint8_t> body;
        if (wc.optional && rt.num_rows > 0) {
            size_t ngroups = static_cast<size_t>((rt.num_rows + 7) / 8);
            std::vector<uint8_t> dl;
            uint64_t hdr = (ngroups << 1) | 1ULL;
            while (hdr >= 0x80ULL) { dl.push_back(static_cast<uint8_t>((hdr & 0x7FU) | 0x80U)); hdr >>= 7; }
            dl.push_back(static_cast<uint8_t>(hdr));
            for (size_t g = 0; g < ngroups; ++g) {
                uint8_t byte = 0;
                for (size_t b = 0; b < 8; ++b) {
                    int64_t r = static_cast<int64_t>(g * 8 + b);
                    if (r < rt.num_rows && (static_cast<size_t>(r) >= col.valid.size() || col.valid[static_cast<size_t>(r)] != 0)) {
                        byte |= static_cast<uint8_t>(1U << b);
                    }
                }
                dl.push_back(byte);
            }
            uint32_t dlen = static_cast<uint32_t>(dl.size());
            append_pod(body, dlen);
            body.insert(body.end(), dl.begin(), dl.end());
        }

        auto is_val = [&](int64_t r) -> bool {
            return !wc.optional || static_cast<size_t>(r) >= col.valid.size() || col.valid[static_cast<size_t>(r)] != 0;
        };

        if (col.dtype == WarpType::BOOL) {
            uint8_t cur = 0;
            int bit = 0;
            for (int64_t r = 0; r < rt.num_rows; ++r) {
                if (!is_val(r)) continue;
                if (col.data[static_cast<size_t>(r)]) cur |= static_cast<uint8_t>(1U << bit);
                if (++bit == 8) { body.push_back(cur); cur = 0; bit = 0; }
            }
            if (bit > 0) body.push_back(cur);
        } else if (col.dtype == WarpType::INT32 || col.dtype == WarpType::DATE32 || col.dtype == WarpType::FLOAT32) {
            for (int64_t r = 0; r < rt.num_rows; ++r) {
                if (!is_val(r)) continue;
                body.insert(body.end(), col.data.begin() + r * 4, col.data.begin() + (r + 1) * 4);
            }
        } else if (col.dtype == WarpType::INT64 || col.dtype == WarpType::FLOAT64 ||
                   col.dtype == WarpType::TIMESTAMP || col.dtype == WarpType::TIMESTAMPTZ ||
                   col.dtype == WarpType::TIME || col.dtype == WarpType::DECIMAL64) {
            for (int64_t r = 0; r < rt.num_rows; ++r) {
                if (!is_val(r)) continue;
                body.insert(body.end(), col.data.begin() + r * 8, col.data.begin() + (r + 1) * 8);
            }
        } else if (col.dtype == WarpType::DECIMAL128) {
            const auto* d128 = reinterpret_cast<const __int128*>(col.data.data());
            for (int64_t r = 0; r < rt.num_rows; ++r) {
                if (!is_val(r)) continue;
                unsigned __int128 u = static_cast<unsigned __int128>(d128[r]);
                for (int b = 15; b >= 0; --b) body.push_back(static_cast<uint8_t>((u >> (b * 8)) & 0xFFU));
            }
        } else if (col.dtype == WarpType::DICT_STRING) {
            for (int64_t r = 0; r < rt.num_rows; ++r) {
                if (!is_val(r)) continue;
                int32_t code = reinterpret_cast<const int32_t*>(col.data.data())[r];
                std::string_view sv = (code >= 0 && static_cast<size_t>(code) < col.dict_values.size())
                                          ? std::string_view(col.dict_values[static_cast<size_t>(code)])
                                          : std::string_view();
                uint32_t sl = static_cast<uint32_t>(sv.size());
                append_pod(body, sl);
                body.insert(body.end(), reinterpret_cast<const uint8_t*>(sv.data()), reinterpret_cast<const uint8_t*>(sv.data()) + sl);
            }
        } else if (col.dtype == WarpType::GERMAN_STRING) {
            const auto* gs = reinterpret_cast<const GermanString*>(col.data.data());
            for (int64_t r = 0; r < rt.num_rows; ++r) {
                if (!is_val(r)) continue;
                std::string sv = gs_decode(gs[r], col.blob.data());
                uint32_t sl = static_cast<uint32_t>(sv.size());
                append_pod(body, sl);
                body.insert(body.end(), reinterpret_cast<const uint8_t*>(sv.data()), reinterpret_cast<const uint8_t*>(sv.data()) + sl);
            }
        }

        ThriftWriter ph;
        int16_t last = 0;
        ph.write_i32_field(last, 1, 0); // DATA_PAGE
        ph.write_i32_field(last, 2, static_cast<int32_t>(body.size()));
        ph.write_i32_field(last, 3, static_cast<int32_t>(body.size()));
        ph.write_field_header(last, 5, T_STRUCT);
        {
            int16_t dlast = 0;
            ph.write_i32_field(dlast, 1, static_cast<int32_t>(rt.num_rows));
            ph.write_i32_field(dlast, 2, 0); // PLAIN
            ph.write_i32_field(dlast, 3, 3); // RLE def level encoding
            ph.write_i32_field(dlast, 4, 3); // RLE rep level encoding
            ph.write_stop();
        }
        ph.write_stop();

        wc.data_page_offset = file_pos;
        wc.total_size = static_cast<int64_t>(ph.buf.size() + body.size());
        std::fwrite(ph.buf.data(), 1, ph.buf.size(), f);
        if (!body.empty()) std::fwrite(body.data(), 1, body.size(), f);
        file_pos += wc.total_size;
        wcols.push_back(std::move(wc));
    }

    ThriftWriter fm;
    int16_t flast = 0;
    fm.write_i32_field(flast, 1, 1); // version = 1
    fm.write_field_header(flast, 2, T_LIST);
    fm.write_list_header(T_STRUCT, static_cast<uint32_t>(1 + wcols.size()));
    {
        int16_t rlast = 0;
        fm.write_string_field(rlast, 4, "schema");
        fm.write_i32_field(rlast, 5, static_cast<int32_t>(wcols.size()));
        fm.write_stop();
    }
    for (const auto& wc : wcols) {
        int16_t clast = 0;
        fm.write_i32_field(clast, 1, wc.phys_type);
        if (wc.type_length > 0) fm.write_i32_field(clast, 2, wc.type_length);
        fm.write_i32_field(clast, 3, wc.optional ? 1 : 0);
        fm.write_string_field(clast, 4, wc.name);
        if (wc.converted_type >= 0) fm.write_i32_field(clast, 6, wc.converted_type);
        if (wc.converted_type == 5) {
            fm.write_i32_field(clast, 7, wc.decimal_scale);
            fm.write_i32_field(clast, 8, wc.decimal_precision > 0 ? wc.decimal_precision : 18);
        }
        if (wc.wtype == WarpType::TIMESTAMP || wc.wtype == WarpType::TIMESTAMPTZ || wc.wtype == WarpType::TIME) {
            fm.write_field_header(clast, 10, T_STRUCT);
            int16_t llast = 0;
            fm.write_field_header(llast, wc.wtype == WarpType::TIME ? 7 : 8, T_STRUCT);
            int16_t tlast = 0;
            fm.write_field_header(tlast, 1, wc.wtype == WarpType::TIMESTAMPTZ ? T_BOOL_TRUE : T_BOOL_FALSE);
            fm.write_field_header(tlast, 2, T_STRUCT);
            int16_t ulast = 0;
            fm.write_field_header(ulast, 2, T_STRUCT); // MICROS
            fm.write_stop(); // close MicroSeconds
            fm.write_stop(); // close TimeUnit
            fm.write_stop(); // close TimestampType / TimeType
            fm.write_stop(); // close LogicalType
        }
        fm.write_stop();
    }
    fm.write_i64_field(flast, 3, rt.num_rows);
    fm.write_field_header(flast, 4, T_LIST);
    fm.write_list_header(T_STRUCT, 1);
    {
        int16_t rglast = 0;
        fm.write_field_header(rglast, 1, T_LIST);
        fm.write_list_header(T_STRUCT, static_cast<uint32_t>(wcols.size()));
        int64_t total_rg_bytes = 0;
        for (const auto& wc : wcols) {
            total_rg_bytes += wc.total_size;
            int16_t cclast = 0;
            fm.write_i64_field(cclast, 2, wc.data_page_offset);
            fm.write_field_header(cclast, 3, T_STRUCT);
            {
                int16_t mlast = 0;
                fm.write_i32_field(mlast, 1, wc.phys_type);
                fm.write_field_header(mlast, 2, T_LIST);
                fm.write_list_header(T_I32, 1);
                fm.write_zigzag(0); // PLAIN
                fm.write_field_header(mlast, 3, T_LIST);
                fm.write_list_header(T_BINARY, 1);
                fm.write_binary(wc.name);
                fm.write_i32_field(mlast, 4, 0); // UNCOMPRESSED
                fm.write_i64_field(mlast, 5, rt.num_rows);
                fm.write_i64_field(mlast, 6, wc.total_size);
                fm.write_i64_field(mlast, 7, wc.total_size);
                fm.write_i64_field(mlast, 9, wc.data_page_offset);
                fm.write_stop();
            }
            fm.write_stop();
        }
        fm.write_i64_field(rglast, 2, total_rg_bytes);
        fm.write_i64_field(rglast, 3, rt.num_rows);
        fm.write_stop();
    }
    fm.write_stop();

    std::fwrite(fm.buf.data(), 1, fm.buf.size(), f);
    uint32_t flen = static_cast<uint32_t>(fm.buf.size());
    std::fwrite(&flen, 4, 1, f);
    std::fwrite("PAR1", 1, 4, f);
    std::fclose(f);
}

}  // namespace warpdb
