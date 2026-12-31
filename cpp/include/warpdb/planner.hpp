#pragma once

#include <map>
#include <memory>
#include <string>
#include <unordered_map>

#include "warpdb/ast.hpp"
#include "warpdb/ir.hpp"
#include "warpdb/storage.hpp"

namespace warpdb {

class SQLPlanner {
public:
    SQLPlanner(
        const std::unordered_map<std::string, std::shared_ptr<TableMeta>>& tables,
        const std::unordered_map<std::string, std::shared_ptr<UdfSpec>>& udfs);

    QueryPlan plan_select(const SelectStmt& stmt, const std::map<int32_t, ParamValue>& param_bindings = {});

private:
    const std::unordered_map<std::string, std::shared_ptr<TableMeta>>& tables_;
    const std::unordered_map<std::string, std::shared_ptr<UdfSpec>>& udfs_;
};

std::string format_explain_plan(const QueryPlan& plan);
ExprAstPtr factor_or_common_conjuncts_ast(const ExprAstPtr& where_ast);

}  // namespace warpdb
