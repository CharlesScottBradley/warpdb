#pragma once

#include <memory>
#include <set>
#include <string>

#include "warpdb/storage.hpp"

namespace warpdb {

std::shared_ptr<TableMeta> import_parquet_to_warpdb(
    const std::string& parquet_path,
    const std::string& dest_dir,
    const std::string& table_name,
    const std::set<std::string>& projected_cols_lower = {});

void write_result_to_parquet(const ResultTable& rt, const std::string& parquet_path);

}  // namespace warpdb
