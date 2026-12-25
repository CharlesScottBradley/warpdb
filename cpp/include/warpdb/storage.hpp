#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "warpdb/german_string.hpp"
#include "warpdb/types.hpp"

namespace warpdb {

constexpr int64_t kDefaultRowGroupSize = 65536;

struct ZoneMap {
    bool has_bounds = false;
    bool is_float = false;
    int64_t min_i = 0;
    int64_t max_i = 0;
    double min_d = 0.0;
    double max_d = 0.0;
    uint32_t min_prefix = 0;
    uint32_t max_prefix = 0xFFFFFFFFU;
    int64_t null_count = 0;
};

struct ColumnMeta {
    int32_t index = 0;
    std::string name;
    WarpType dtype = WarpType::INT64;
    bool has_nulls = false;
    std::string data_file;
    std::string valid_file;
    std::string blob_file;
    std::vector<std::string> dict_values;
    std::vector<ZoneMap> zone_maps;
};

struct TableMeta {
    std::string name;
    std::string path;
    int64_t num_rows = 0;
    int64_t row_group_size = kDefaultRowGroupSize;
    std::vector<ColumnMeta> columns;
    std::unordered_map<std::string, int32_t> col_index_by_lower;

    int32_t find_col(const std::string& col_name) const {
        auto it = col_index_by_lower.find(to_lower(col_name));
        return it == col_index_by_lower.end() ? -1 : it->second;
    }

    int32_t num_row_groups() const {
        if (num_rows <= 0) return 0;
        return static_cast<int32_t>((num_rows + row_group_size - 1) / row_group_size);
    }
};

// Materialized columnar result buffer (also used to write CTE/subquery/UNION temp tables & Arrow C export)
struct ResultColumn {
    std::string name;
    WarpType dtype = WarpType::INT64;
    bool nullable = false;
    std::vector<uint8_t> data;   // raw typed values (GermanString[n] for GERMAN_STRING, int32[n] for DICT_STRING)
    std::vector<uint8_t> valid;  // 1 byte per row (1=valid, 0=NULL) when nullable
    std::vector<char> blob;      // contiguous UTF-8 heap for GERMAN_STRING
    std::vector<std::string> dict_values;
};

struct ResultTable {
    int64_t num_rows = 0;
    std::vector<ResultColumn> columns;
};

std::shared_ptr<TableMeta> open_table_meta(const std::string& dir_path, const std::string& name_override = "");

std::shared_ptr<TableMeta> write_result_as_table(
    const ResultTable& res,
    const std::string& dest_dir,
    const std::string& table_name,
    int64_t row_group_size = kDefaultRowGroupSize);

std::string read_file_text(const std::string& path);
void write_file_bytes_aligned(const std::string& path, const void* data, size_t nbytes);
void ensure_dir(const std::string& path);

}  // namespace warpdb
