#pragma once

#include <cstdint>
#include <map>
#include <vector>

#include "warpdb/ast.hpp"
#include "warpdb/ir.hpp"

namespace warpdb {

struct AutoParamResult {
    QueryStmt stmt;
    std::map<int32_t, ParamValue> merged_params;
    std::vector<int32_t> added_param_ids;
};

// Pure AST pass that lifts safe scalar predicate literals into synthetic
// parameter nodes (`$id`) starting above all existing parameter IDs.
// Preserves structural literals (LIMIT/OFFSET, GROUP BY/ORDER BY ordinals,
// SELECT projection formulas, LIKE/REGEXP patterns, CAST targets, EXTRACT/
// DATE_TRUNC units, function positional/format args, NULL/BOOL, IN lists > 8)
// and folds literal-only date+interval / numeric subexpressions before lifting.
AutoParamResult auto_parameterize_ast(
    const QueryStmt& in,
    const std::map<int32_t, ParamValue>& existing_params);

}  // namespace warpdb
