#pragma once

#include <string>
#include <string_view>

#include "warpdb/ast.hpp"

namespace warpdb {

ParsedStmt parse_sql(std::string_view sql);

}  // namespace warpdb
