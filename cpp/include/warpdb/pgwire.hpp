#pragma once

#include <cstdint>
#include <string>

#include "warpdb/runtime.hpp"

namespace warpdb {

struct PgWireConfig {
    std::string db_dir;
    std::string host = "127.0.0.1";
    std::string backend;
    int32_t port = 5432;
    int32_t threads = 0;
    bool quiet = false;
    bool allow_cpp_udf = false;
    UdfPolicy udf_policy = UdfPolicy::Off;
};

// Runs a multi-client zero-dependency PostgreSQL v3 wire-protocol TCP server.
// Handles SIGINT/SIGTERM for graceful shutdown and returns 0 on clean exit.
int run_pgwire_server(const PgWireConfig& cfg);

}  // namespace warpdb
