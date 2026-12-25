#pragma once

#include <memory>
#include <string>

#include "warpdb/storage.hpp"

namespace warpdb {

std::shared_ptr<TableMeta> import_csv_to_warpdb(
    const std::string& csv_path,
    const std::string& dest_dir,
    const std::string& table_name,
    char delim = ',');

void write_result_to_csv(const ResultTable& rt, const std::string& csv_path);

}  // namespace warpdb
