#include "warpdb/storage.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include "warpdb/json_mini.hpp"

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

std::shared_ptr<TableMeta> open_table_meta(const std::string& dir_path, const std::string& name_override) {
    std::string meta_path = dir_path + "/table.meta.json";
    std::string txt = read_file_text(meta_path);
    JsonValue root = parse_json(txt);

    auto tm = std::make_shared<TableMeta>();
    tm->path = dir_path;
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
static std::vector<ZoneMap> compute_numeric_zones(const T* data, const uint8_t* valid, int64_t n, int64_t rg_size, bool flt) {
    std::vector<ZoneMap> out;
    if (n <= 0) return out;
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
                continue;
            }
            if (flt) {
                double v = static_cast<double>(data[i]);
                if (std::isnan(v)) { has_nan = true; continue; }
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

std::shared_ptr<TableMeta> write_result_as_table(
    const ResultTable& res,
    const std::string& dest_dir,
    const std::string& table_name,
    int64_t row_group_size) {
    ensure_dir(dest_dir);
    auto tm = std::make_shared<TableMeta>();
    tm->name = table_name;
    tm->path = dest_dir;
    tm->num_rows = res.num_rows;
    tm->row_group_size = row_group_size;

    std::ostringstream meta_json;
    meta_json << "{\"version\":2,\"name\":" << json_escape(table_name)
              << ",\"num_rows\":" << res.num_rows
              << ",\"row_group_size\":" << row_group_size
              << ",\"columns\":[";

    for (size_t ci = 0; ci < res.columns.size(); ++ci) {
        const auto& rc = res.columns[ci];
        ColumnMeta cm;
        cm.index = static_cast<int32_t>(ci);
        cm.name = rc.name;
        cm.dtype = rc.dtype;
        cm.data_file = "col_" + std::to_string(ci) + ".data.bin";
        write_file_bytes_aligned(dest_dir + "/" + cm.data_file, rc.data.data(), rc.data.size());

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
        if (rc.dtype == WarpType::GERMAN_STRING) {
            cm.blob_file = "col_" + std::to_string(ci) + ".blob.bin";
            write_file_bytes_aligned(dest_dir + "/" + cm.blob_file, rc.blob.data(), rc.blob.size());
            cm.zone_maps = compute_gs_zones(reinterpret_cast<const GermanString*>(rc.data.data()), vptr, res.num_rows, row_group_size);
        } else {
            cm.dict_values = rc.dict_values;
            switch (rc.dtype) {
                case WarpType::INT32:
                case WarpType::DATE32:
                case WarpType::DICT_STRING:
                    cm.zone_maps = compute_numeric_zones(reinterpret_cast<const int32_t*>(rc.data.data()), vptr, res.num_rows, row_group_size, false);
                    break;
                case WarpType::INT64:
                    cm.zone_maps = compute_numeric_zones(reinterpret_cast<const int64_t*>(rc.data.data()), vptr, res.num_rows, row_group_size, false);
                    break;
                case WarpType::FLOAT32:
                    cm.zone_maps = compute_numeric_zones(reinterpret_cast<const float*>(rc.data.data()), vptr, res.num_rows, row_group_size, true);
                    break;
                case WarpType::FLOAT64:
                    cm.zone_maps = compute_numeric_zones(reinterpret_cast<const double*>(rc.data.data()), vptr, res.num_rows, row_group_size, true);
                    break;
                case WarpType::BOOL:
                    cm.zone_maps = compute_numeric_zones(rc.data.data(), vptr, res.num_rows, row_group_size, false);
                    break;
                case WarpType::GERMAN_STRING:
                    break;
            }
        }

        if (ci > 0) meta_json << ",";
        meta_json << "{\"index\":" << cm.index
                  << ",\"name\":" << json_escape(cm.name)
                  << ",\"dtype\":" << json_escape(warp_type_name(cm.dtype))
                  << ",\"has_nulls\":" << (cm.has_nulls ? "true" : "false")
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
