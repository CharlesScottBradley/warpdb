#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace warpdb {

struct ExprAst;
struct SelectStmt;
struct QueryStmt;

using ExprAstPtr = std::shared_ptr<ExprAst>;
using SelectStmtPtr = std::shared_ptr<SelectStmt>;
using QueryStmtPtr = std::shared_ptr<QueryStmt>;

struct OrderAst {
    ExprAstPtr expr;
    bool desc = false;
    bool nulls_first = false;
    bool nulls_specified = false;
};

struct FrameBoundAst {
    enum class Kind { UnboundedPreceding, Preceding, CurrentRow, Following, UnboundedFollowing };
    Kind kind = Kind::UnboundedPreceding;
    int64_t offset = 0;
};

struct WindowSpecAst {
    std::vector<ExprAstPtr> partition_by;
    std::vector<OrderAst> order_by;
    bool has_frame = false;
    FrameBoundAst start{FrameBoundAst::Kind::UnboundedPreceding, 0};
    FrameBoundAst end{FrameBoundAst::Kind::CurrentRow, 0};
};

struct ExprAst {
    enum class Kind {
        LitNull,
        LitBool,
        LitInt,
        LitFloat,
        LitString,
        LitDate,
        LitInterval,
        Param,
        Column,
        Star,
        Unary,
        Binary,
        Cast,
        Between,
        InList,
        InSubquery,
        ExistsSubquery,
        ScalarSubquery,
        Like,
        Case,
        Extract,
        FuncCall,
    };

    int64_t ival = 0;
    double dval = 0.0;
    std::string sval;       // string literal, op name, func name, interval unit, col name, cast target
    std::string table_name; // optional qualifier for Column / Star
    ExprAstPtr left;
    ExprAstPtr right;
    ExprAstPtr third;
    std::vector<ExprAstPtr> args;
    std::vector<std::pair<ExprAstPtr, ExprAstPtr>> whens;
    QueryStmtPtr subquery;
    std::optional<WindowSpecAst> window;
    Kind kind = Kind::LitNull;
    bool bval = false;
    bool negated = false;
    bool case_insensitive = false;
    bool distinct = false;
};

struct SelectItemAst {
    ExprAstPtr expr;
    std::string alias;
};

struct TableSourceAst {
    std::string table_name;
    QueryStmtPtr subquery;
    std::string alias;
};

struct JoinAst {
    std::string join_type; // INNER, LEFT, RIGHT, FULL, SEMI, ANTI, CROSS, ASOF, LEFT_ASOF
    TableSourceAst right;
    ExprAstPtr on_expr;
};

struct SelectStmt {
    std::vector<SelectItemAst> items;
    TableSourceAst from;
    std::vector<JoinAst> joins;
    ExprAstPtr where_expr;
    std::vector<ExprAstPtr> group_by;
    ExprAstPtr having_expr;
    std::vector<OrderAst> order_by;
    std::optional<int64_t> limit;
    int64_t offset = 0;
    bool distinct = false;
    bool has_from = false;
};

struct CteAst {
    std::string name;
    QueryStmtPtr query;
};

struct QueryStmt {
    std::vector<CteAst> ctes;
    std::vector<SelectStmtPtr> branches;
    std::vector<bool> union_all; // size == branches.size() - 1
    std::vector<OrderAst> outer_order_by;
    std::optional<int64_t> outer_limit;
    int64_t outer_offset = 0;
};

struct CreateUdfStmt {
    std::string name;
    std::vector<std::pair<std::string, std::string>> args;
    std::string ret_type;
    std::string body;
};

struct ParsedStmt {
    enum class Kind { Query, CreateUdf, Explain, ExplainAnalyze };
    Kind kind = Kind::Query;
    QueryStmtPtr query;
    CreateUdfStmt udf;
};

}  // namespace warpdb
