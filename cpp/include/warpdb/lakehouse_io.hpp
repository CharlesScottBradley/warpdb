#pragma once

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "warpdb/http_io.hpp"
#include "warpdb/parquet_io.hpp"
#include "warpdb/storage.hpp"

namespace warpdb {

struct LakehouseReadStats {
    int32_t files_total = 0;
    int32_t files_pruned = 0;
    int32_t row_groups_total = 0;
    int32_t row_groups_pruned = 0;
    int64_t resolved_version = -1;
    int64_t resolved_snapshot_id = -1;
};

// Pure-C++23 Delta Lake table reader (local & remote s3:///http:///https://, checkpoints, time travel, stats/partition pruning)
std::shared_ptr<TableMeta> import_delta_to_warpdb(
    const std::string& table_uri,
    const std::string& dest_dir,
    const std::string& table_name,
    int64_t target_version = -1,
    const std::set<std::string>& projected_cols_lower = {},
    const std::vector<PqFilterPred>& preds = {},
    LakehouseReadStats* out_stats = nullptr,
    const HttpSessionContext* http_ctx = nullptr);

// Pure-C++23 Apache Iceberg table reader (local & remote s3:///http:///https://, Avro manifest lists/manifests, time travel, bounds/partition pruning)
std::shared_ptr<TableMeta> import_iceberg_to_warpdb(
    const std::string& table_uri,
    const std::string& dest_dir,
    const std::string& table_name,
    int64_t target_snapshot_id = -1,
    const std::set<std::string>& projected_cols_lower = {},
    const std::vector<PqFilterPred>& preds = {},
    LakehouseReadStats* out_stats = nullptr,
    const HttpSessionContext* http_ctx = nullptr);

}  // namespace warpdb
