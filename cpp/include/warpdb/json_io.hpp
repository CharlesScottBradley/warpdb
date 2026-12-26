#pragma once

#include <memory>
#include <set>
#include <string>

#include "warpdb/storage.hpp"

namespace warpdb {

std::shared_ptr<TableMeta> import_json_to_warpdb(
    const std::string& json_path_or_glob,
    const std::string& dest_dir,
    const std::string& table_name,
    const std::set<std::string>& projected_cols_lower = {});

void write_result_to_json(
    const ResultTable& rt,
    const std::string& out_path,
    bool json_array = false);

}  // namespace warpdb
