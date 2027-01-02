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

// Pure-C++23 Apache Iceberg table reader (local, remote s3:///gs:///r2:///http(s)://, and Iceberg REST catalog rest+http(s)://)
std::shared_ptr<TableMeta> import_iceberg_to_warpdb(
    const std::string& table_uri,
    const std::string& dest_dir,
    const std::string& table_name,
    int64_t target_snapshot_id = -1,
    const std::set<std::string>& projected_cols_lower = {},
    const std::vector<PqFilterPred>& preds = {},
    LakehouseReadStats* out_stats = nullptr,
    const HttpSessionContext* http_ctx = nullptr);

// Pure-C++23 Apache Iceberg v2 writer (atomic Parquet data file + Avro manifest + Avro manifest-list
// + conditional vN.metadata.json or Iceberg REST catalog commit). Returns the new snapshot_id.
int64_t export_iceberg_append(
    const ResultTable& rt,
    const std::string& table_uri,
    const HttpSessionContext* http_ctx = nullptr,
    const std::string& temp_dir = "");

// Zero-dependency Iceberg REST Catalog client helpers (atop http_request + json_mini)
struct IcebergRestTableLoad {
    std::string metadata_location;
    std::string table_location;
    std::string metadata_json;
};

bool parse_iceberg_rest_uri(
    const std::string& uri,
    std::string& out_catalog_url,
    std::string& out_namespace,
    std::string& out_table);

std::string iceberg_rest_get_config(
    const std::string& catalog_url,
    const HttpSessionContext& ctx);

IcebergRestTableLoad iceberg_rest_load_table(
    const std::string& catalog_url,
    const std::string& ns,
    const std::string& table,
    const HttpSessionContext& ctx);

IcebergRestTableLoad iceberg_rest_create_table(
    const std::string& catalog_url,
    const std::string& ns,
    const std::string& table,
    const std::string& schema_json,
    const HttpSessionContext& ctx);

IcebergRestTableLoad iceberg_rest_commit_table(
    const std::string& catalog_url,
    const std::string& ns,
    const std::string& table,
    const std::string& commit_body_json,
    const HttpSessionContext& ctx);

}  // namespace warpdb
