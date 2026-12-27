#include "warpdb/csv_io.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "warpdb/german_string.hpp"
#include "warpdb/types.hpp"

namespace warpdb {

namespace {

inline bool try_parse_int64(std::string_view s, int64_t& out) {
    if (s.empty()) return false;
    size_t i = 0;
    bool neg = false;
    if (s[0] == '-') { neg = true; i = 1; }
    else if (s[0] == '+') { i = 1; }
    if (i >= s.size()) return false;
    uint64_t acc = 0;
    for (; i < s.size(); ++i) {
        char c = s[i];
        if (c < '0' || c > '9') return false;
        uint64_t d = static_cast<uint64_t>(c - '0');
        if (acc > (UINT64_MAX - d) / 10ULL) return false;
        acc = acc * 10ULL + d;
    }
    if (neg) {
        if (acc > static_cast<uint64_t>(INT64_MAX) + 1ULL) return false;
        out = (acc == static_cast<uint64_t>(INT64_MAX) + 1ULL) ? INT64_MIN : -static_cast<int64_t>(acc);
    } else {
        if (acc > static_cast<uint64_t>(INT64_MAX)) return false;
        out = static_cast<int64_t>(acc);
    }
    return true;
}

inline bool try_parse_double(std::string_view s, double& out) {
    if (s.empty()) return false;
    char buf[128];
    if (s.size() >= sizeof(buf)) return false;
    std::memcpy(buf, s.data(), s.size());
    buf[s.size()] = '\0';
    char* endp = nullptr;
    double v = std::strtod(buf, &endp);
    if (endp != buf + s.size() || !std::isfinite(v)) return false;
    out = v;
    return true;
}

inline bool try_parse_date(std::string_view s, int32_t& out) {
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
    for (int idx : {0, 1, 2, 3, 5, 6, 8, 9}) {
        if (!std::isdigit(static_cast<unsigned char>(s[static_cast<size_t>(idx)]))) return false;
    }
    try {
        out = parse_date_literal(s);
        return true;
    } catch (...) {
        return false;
    }
}

inline bool try_parse_timestamp(std::string_view s, int64_t& out) {
    if (s.size() < 16 || s[4] != '-' || s[7] != '-' || (s[10] != ' ' && s[10] != 'T' && s[10] != 't')) return false;
    for (int idx : {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15}) {
        if (!std::isdigit(static_cast<unsigned char>(s[static_cast<size_t>(idx)]))) return false;
    }
    if (s[13] != ':') return false;
    try {
        out = parse_timestamp_literal(s);
        return true;
    } catch (...) {
        return false;
    }
}

inline bool try_parse_bool(std::string_view s, uint8_t& out) {
    if (s == "true" || s == "TRUE" || s == "True") { out = 1; return true; }
    if (s == "false" || s == "FALSE" || s == "False") { out = 0; return true; }
    return false;
}

inline bool is_null_token(std::string_view s) {
    return s.empty() || s == "NULL" || s == "null" || s == "\\N" || s == "NA";
}

// Parse one RFC-4180 CSV line starting at `pos` into `fields`, advancing `pos` past newline
bool parse_csv_row(std::string_view data, size_t& pos, char delim, std::vector<std::string>& fields) {
    fields.clear();
    if (pos >= data.size()) return false;
    while (pos < data.size()) {
        std::string f;
        if (data[pos] == '"') {
            ++pos;
            while (pos < data.size()) {
                char c = data[pos++];
                if (c == '"') {
                    if (pos < data.size() && data[pos] == '"') {
                        f.push_back('"');
                        ++pos;
                    } else {
                        break;
                    }
                } else {
                    f.push_back(c);
                }
            }
            while (pos < data.size() && data[pos] != delim && data[pos] != '\n' && data[pos] != '\r') ++pos;
        } else {
            size_t start = pos;
            while (pos < data.size() && data[pos] != delim && data[pos] != '\n' && data[pos] != '\r') ++pos;
            f.assign(data.data() + start, pos - start);
        }
        fields.push_back(std::move(f));
        if (pos < data.size() && data[pos] == delim) {
            ++pos;
            if (pos >= data.size() || data[pos] == '\n' || data[pos] == '\r') {
                fields.emplace_back();
                if (pos < data.size() && data[pos] == '\r') ++pos;
                if (pos < data.size() && data[pos] == '\n') ++pos;
                break;
            }
        } else {
            if (pos < data.size() && data[pos] == '\r') ++pos;
            if (pos < data.size() && data[pos] == '\n') ++pos;
            break;
        }
    }
    return !fields.empty();
}

void write_csv_escaped(FILE* f, std::string_view s) {
    bool need_q = false;
    for (char c : s) {
        if (c == ',' || c == '"' || c == '\n' || c == '\r') { need_q = true; break; }
    }
    if (!need_q) {
        if (!s.empty()) std::fwrite(s.data(), 1, s.size(), f);
        return;
    }
    std::fputc('"', f);
    for (char c : s) {
        if (c == '"') std::fputs("\"\"", f);
        else std::fputc(c, f);
    }
    std::fputc('"', f);
}

}  // namespace

std::shared_ptr<TableMeta> import_csv_to_warpdb(
    const std::string& csv_path,
    const std::string& dest_dir,
    const std::string& table_name,
    char delim) {
    int fd = ::open(csv_path.c_str(), O_RDONLY);
    if (fd < 0) throw std::runtime_error("Failed to open CSV file: " + csv_path);
    struct stat st{};
    if (::fstat(fd, &st) != 0) { ::close(fd); throw std::runtime_error("fstat failed: " + csv_path); }
    size_t fbytes = static_cast<size_t>(st.st_size);
    void* ptr = nullptr;
    if (fbytes > 0) {
        ptr = ::mmap(nullptr, fbytes, PROT_READ, MAP_SHARED, fd, 0);
        if (ptr == MAP_FAILED) { ::close(fd); throw std::runtime_error("mmap failed: " + csv_path); }
    }
    ::close(fd);

    std::string_view data(static_cast<const char*>(ptr ? ptr : ""), fbytes);
    // Strip UTF-8 BOM if present
    size_t pos = 0;
    if (data.size() >= 3 && static_cast<uint8_t>(data[0]) == 0xEF &&
        static_cast<uint8_t>(data[1]) == 0xBB && static_cast<uint8_t>(data[2]) == 0xBF) {
        pos = 3;
    }

    std::vector<std::string> headers;
    if (!parse_csv_row(data, pos, delim, headers) || headers.empty()) {
        if (ptr) ::munmap(ptr, fbytes);
        throw std::runtime_error("Empty CSV file: " + csv_path);
    }
    size_t ncols = headers.size();
    for (size_t c = 0; c < ncols; ++c) {
        if (headers[c].empty()) headers[c] = "col" + std::to_string(c);
    }

    // Parse all rows into per-column string pools (compact linear pass)
    std::vector<std::vector<std::string>> cols_raw(ncols);
    std::vector<std::string> row;
    row.reserve(ncols);
    int64_t nrows = 0;
    while (pos < data.size()) {
        if (data[pos] == '\n' || data[pos] == '\r') { ++pos; continue; }
        if (!parse_csv_row(data, pos, delim, row)) break;
        if (row.size() == 1 && row[0].empty() && ncols > 1) continue;
        for (size_t c = 0; c < ncols; ++c) {
            cols_raw[c].push_back(c < row.size() ? std::move(row[c]) : std::string());
        }
        ++nrows;
    }
    if (ptr) ::munmap(ptr, fbytes);

    // Infer column types cleanly across ALL rows (zero mid-file type failure!)
    ResultTable rt;
    rt.num_rows = nrows;
    rt.columns.resize(ncols);

    for (size_t c = 0; c < ncols; ++c) {
        bool can_int = true, can_dbl = true, can_date = true, can_ts = true, can_bool = true;
        bool has_nulls = false;
        int64_t non_null = 0;
        for (int64_t r = 0; r < nrows; ++r) {
            const std::string& v = cols_raw[c][static_cast<size_t>(r)];
            if (is_null_token(v)) { has_nulls = true; continue; }
            ++non_null;
            if (can_int) { int64_t iv = 0; if (!try_parse_int64(v, iv)) can_int = false; }
            if (can_dbl) { double dv = 0.0; if (!try_parse_double(v, dv)) can_dbl = false; }
            if (can_date) { int32_t dt = 0; if (!try_parse_date(v, dt)) can_date = false; }
            if (can_ts) { int64_t ts = 0; if (!try_parse_timestamp(v, ts)) can_ts = false; }
            if (can_bool) { uint8_t bv = 0; if (!try_parse_bool(v, bv)) can_bool = false; }
            if (!can_int && !can_dbl && !can_date && !can_ts && !can_bool && has_nulls) break;
        }
        WarpType wt = WarpType::GERMAN_STRING;
        if (non_null > 0) {
            if (can_bool) wt = WarpType::BOOL;
            else if (can_int) wt = WarpType::INT64;
            else if (can_dbl) wt = WarpType::FLOAT64;
            else if (can_date) wt = WarpType::DATE32;
            else if (can_ts) wt = WarpType::TIMESTAMP;
        }

        auto& rc = rt.columns[c];
        rc.name = headers[c];
        rc.dtype = wt;
        rc.nullable = has_nulls;
        if (has_nulls) rc.valid.resize(static_cast<size_t>(nrows), 1);

        if (wt == WarpType::INT64) {
            rc.data.resize(static_cast<size_t>(nrows) * 8, 0);
            auto* dst = reinterpret_cast<int64_t*>(rc.data.data());
            for (int64_t r = 0; r < nrows; ++r) {
                const auto& v = cols_raw[c][static_cast<size_t>(r)];
                if (is_null_token(v)) { if (has_nulls) rc.valid[static_cast<size_t>(r)] = 0; dst[r] = 0; }
                else { int64_t iv = 0; try_parse_int64(v, iv); dst[r] = iv; }
            }
        } else if (wt == WarpType::FLOAT64) {
            rc.data.resize(static_cast<size_t>(nrows) * 8, 0);
            auto* dst = reinterpret_cast<double*>(rc.data.data());
            for (int64_t r = 0; r < nrows; ++r) {
                const auto& v = cols_raw[c][static_cast<size_t>(r)];
                if (is_null_token(v)) { if (has_nulls) rc.valid[static_cast<size_t>(r)] = 0; dst[r] = 0.0; }
                else { double dv = 0.0; try_parse_double(v, dv); dst[r] = dv; }
            }
        } else if (wt == WarpType::DATE32) {
            rc.data.resize(static_cast<size_t>(nrows) * 4, 0);
            auto* dst = reinterpret_cast<int32_t*>(rc.data.data());
            for (int64_t r = 0; r < nrows; ++r) {
                const auto& v = cols_raw[c][static_cast<size_t>(r)];
                if (is_null_token(v)) { if (has_nulls) rc.valid[static_cast<size_t>(r)] = 0; dst[r] = 0; }
                else { int32_t dt = 0; try_parse_date(v, dt); dst[r] = dt; }
            }
        } else if (wt == WarpType::TIMESTAMP) {
            rc.data.resize(static_cast<size_t>(nrows) * 8, 0);
            auto* dst = reinterpret_cast<int64_t*>(rc.data.data());
            for (int64_t r = 0; r < nrows; ++r) {
                const auto& v = cols_raw[c][static_cast<size_t>(r)];
                if (is_null_token(v)) { if (has_nulls) rc.valid[static_cast<size_t>(r)] = 0; dst[r] = 0; }
                else { int64_t ts = 0; try_parse_timestamp(v, ts); dst[r] = ts; }
            }
        } else if (wt == WarpType::BOOL) {
            rc.data.resize(static_cast<size_t>(nrows), 0);
            for (int64_t r = 0; r < nrows; ++r) {
                const auto& v = cols_raw[c][static_cast<size_t>(r)];
                if (is_null_token(v)) { if (has_nulls) rc.valid[static_cast<size_t>(r)] = 0; rc.data[static_cast<size_t>(r)] = 0; }
                else { uint8_t bv = 0; try_parse_bool(v, bv); rc.data[static_cast<size_t>(r)] = bv; }
            }
        } else {
            rc.data.resize(static_cast<size_t>(nrows) * sizeof(GermanString), 0);
            auto* dst = reinterpret_cast<GermanString*>(rc.data.data());
            for (int64_t r = 0; r < nrows; ++r) {
                const auto& v = cols_raw[c][static_cast<size_t>(r)];
                if (is_null_token(v)) {
                    if (has_nulls) rc.valid[static_cast<size_t>(r)] = 0;
                    dst[r] = GermanString{};
                } else {
                    dst[r] = gs_encode(v, rc.blob);
                }
            }
        }
        std::vector<std::string>().swap(cols_raw[c]);
    }

    return write_result_as_table(rt, dest_dir, table_name);
}

void write_result_to_csv(const ResultTable& rt, const std::string& csv_path) {
    FILE* f = std::fopen(csv_path.c_str(), "wb");
    if (!f) throw std::runtime_error("Failed to open CSV output: " + csv_path);
    for (size_t c = 0; c < rt.columns.size(); ++c) {
        if (c > 0) std::fputc(',', f);
        write_csv_escaped(f, rt.columns[c].name);
    }
    std::fputc('\n', f);
    for (int64_t r = 0; r < rt.num_rows; ++r) {
        for (size_t c = 0; c < rt.columns.size(); ++c) {
            if (c > 0) std::fputc(',', f);
            const auto& col = rt.columns[c];
            if (col.nullable && static_cast<size_t>(r) < col.valid.size() && col.valid[static_cast<size_t>(r)] == 0) {
                continue;
            }
            switch (col.dtype) {
                case WarpType::INT32:
                    std::fprintf(f, "%d", reinterpret_cast<const int32_t*>(col.data.data())[r]);
                    break;
                case WarpType::INT64:
                    std::fprintf(f, "%lld", static_cast<long long>(reinterpret_cast<const int64_t*>(col.data.data())[r]));
                    break;
                case WarpType::FLOAT32:
                    std::fprintf(f, "%.9g", static_cast<double>(reinterpret_cast<const float*>(col.data.data())[r]));
                    break;
                case WarpType::FLOAT64:
                    std::fprintf(f, "%.15g", reinterpret_cast<const double*>(col.data.data())[r]);
                    break;
                case WarpType::BOOL:
                    std::fputs(col.data[static_cast<size_t>(r)] ? "true" : "false", f);
                    break;
                case WarpType::DATE32: {
                    std::string ds = format_date_literal(reinterpret_cast<const int32_t*>(col.data.data())[r]);
                    std::fwrite(ds.data(), 1, ds.size(), f);
                    break;
                }
                case WarpType::TIMESTAMP: {
                    std::string ds = format_timestamp_literal(reinterpret_cast<const int64_t*>(col.data.data())[r], false);
                    std::fwrite(ds.data(), 1, ds.size(), f);
                    break;
                }
                case WarpType::TIMESTAMPTZ: {
                    std::string ds = format_timestamp_literal(reinterpret_cast<const int64_t*>(col.data.data())[r], true);
                    std::fwrite(ds.data(), 1, ds.size(), f);
                    break;
                }
                case WarpType::TIME: {
                    std::string ds = format_time_literal(reinterpret_cast<const int64_t*>(col.data.data())[r]);
                    std::fwrite(ds.data(), 1, ds.size(), f);
                    break;
                }
                case WarpType::DECIMAL64: {
                    std::string ds = format_decimal_i128(static_cast<__int128>(reinterpret_cast<const int64_t*>(col.data.data())[r]), col.decimal_scale);
                    std::fwrite(ds.data(), 1, ds.size(), f);
                    break;
                }
                case WarpType::DECIMAL128: {
                    std::string ds = format_decimal_i128(reinterpret_cast<const __int128*>(col.data.data())[r], col.decimal_scale);
                    std::fwrite(ds.data(), 1, ds.size(), f);
                    break;
                }
                case WarpType::DICT_STRING: {
                    int32_t code = reinterpret_cast<const int32_t*>(col.data.data())[r];
                    if (code >= 0 && static_cast<size_t>(code) < col.dict_values.size()) {
                        write_csv_escaped(f, col.dict_values[static_cast<size_t>(code)]);
                    }
                    break;
                }
                case WarpType::GERMAN_STRING: {
                    std::string s = gs_decode(reinterpret_cast<const GermanString*>(col.data.data())[r], col.blob.data());
                    write_csv_escaped(f, s);
                    break;
                }
                case WarpType::LIST:
                case WarpType::STRUCT:
                case WarpType::MAP: {
                    std::string s = format_nested_cell(col, r, false);
                    write_csv_escaped(f, s);
                    break;
                }
            }
        }
        std::fputc('\n', f);
    }
    std::fclose(f);
}

}  // namespace warpdb
