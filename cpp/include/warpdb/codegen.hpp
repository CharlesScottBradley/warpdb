#pragma once

#include <string>

#include "warpdb/ir.hpp"

namespace warpdb {

std::string generate_query_cpp(const QueryPlan& plan, bool bake_table_paths = false);

}  // namespace warpdb
