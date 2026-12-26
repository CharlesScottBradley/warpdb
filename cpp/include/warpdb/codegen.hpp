#pragma once

#include <string>

#include "warpdb/ir.hpp"

namespace warpdb {

std::string generate_query_cpp(const QueryPlan& plan, bool bake_table_paths = false, bool bake_static_rgs = true);
std::string generate_multistage_cpp(const MultiStagePlan& msp, bool bake_table_paths = false, bool bake_static_rgs = true);

}  // namespace warpdb
