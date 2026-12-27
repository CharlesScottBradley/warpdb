#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "warpdb/http_io.hpp"
#include "warpdb/storage.hpp"

namespace warpdb {

struct PqFilterPred {
    std::string col_lower;
    std::string op; // "=", "!=", "<", "<=", ">", ">=", "IN"
    int64_t ival = 0;
    double dval = 0.0;
    std::string sval;
    std::vector<int64_t> in_ints;
    std::vector<std::string> in_strs;
    bool is_float = false;
    bool is_string = false;
};

struct ParquetReadStats {
    int32_t files_total = 0;
    int32_t files_pruned = 0;
    int32_t row_groups_total = 0;
    int32_t row_groups_pruned = 0;
};

std::vector<std::string> expand_file_glob(const std::string& pattern);

int64_t parquet_count_rows_fast(
    const std::string& parquet_path_or_glob,
    const std::vector<PqFilterPred>& preds = {},
    const HttpSessionContext* http_ctx = nullptr);

ResultTable read_parquet_schema_empty(
    const std::string& file,
    const std::map<std::string, std::string>& extra_partitions = {},
    const std::set<std::string>& projected_cols_lower = {},
    const HttpSessionContext* http_ctx = nullptr);

ResultTable read_parquet_files_to_result(
    const std::vector<std::string>& files,
    const std::vector<std::map<std::string, std::string>>& extra_partitions = {},
    const std::set<std::string>& projected_cols_lower = {},
    const std::vector<PqFilterPred>& preds = {},
    ParquetReadStats* out_stats = nullptr,
    const HttpSessionContext* http_ctx = nullptr);

std::shared_ptr<TableMeta> import_parquet_files_to_warpdb(
    const std::vector<std::string>& files,
    const std::vector<std::map<std::string, std::string>>& extra_partitions,
    const std::string& dest_dir,
    const std::string& table_name,
    const std::set<std::string>& projected_cols_lower = {},
    const std::vector<PqFilterPred>& preds = {},
    ParquetReadStats* out_stats = nullptr,
    const HttpSessionContext* http_ctx = nullptr);

std::shared_ptr<TableMeta> import_parquet_to_warpdb(
    const std::string& parquet_path_or_glob,
    const std::string& dest_dir,
    const std::string& table_name,
    const std::set<std::string>& projected_cols_lower = {},
    const std::vector<PqFilterPred>& preds = {},
    ParquetReadStats* out_stats = nullptr,
    const HttpSessionContext* http_ctx = nullptr);

void write_result_to_parquet(const ResultTable& rt, const std::string& parquet_path);

}  // namespace warpdb
