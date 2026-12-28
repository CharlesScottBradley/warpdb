#pragma once

#include <string>

#include "warpdb/ir.hpp"

namespace warpdb {

struct CodegenOptions {
    bool use_re_plugin = false;
    bool checked_udf_attr = false;
    bool emit_jit_entry = false;
};

std::string generate_query_cpp(
    const QueryPlan& plan,
    bool bake_table_paths = false,
    bool bake_static_rgs = true,
    CodegenOptions cg_opts = {});
std::string generate_multistage_cpp(
    const MultiStagePlan& msp,
    bool bake_table_paths = false,
    bool bake_static_rgs = true,
    CodegenOptions cg_opts = {});

}  // namespace warpdb
