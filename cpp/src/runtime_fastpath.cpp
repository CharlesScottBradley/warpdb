#include "warpdb/runtime_internal.hpp"

namespace warpdb {

std::optional<ExecResult> Session::try_execute_fastpath(
    const SelectStmt& /*stmt*/,
    const ExecOptions& /*opts*/,
    const std::unordered_map<std::string, std::shared_ptr<TableMeta>>& /*scope_tables*/) {
    return std::nullopt;
}

}  // namespace warpdb
