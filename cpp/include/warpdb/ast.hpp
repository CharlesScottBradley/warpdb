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
        LitTimestamp,
        LitTimestamptz,
        LitTime,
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
        StageScalar,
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
    int32_t cast_precision = 0;
    int32_t cast_scale = 0;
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
    std::string file_path;   // non-empty for FROM 'file.parquet' / read_parquet(...) / read_csv(...)
    std::string file_format; // "parquet", "csv", or ""
    QueryStmtPtr subquery;
    std::string alias;
    std::vector<std::string> col_aliases;
};

struct JoinAst {
    std::string join_type; // INNER, LEFT, RIGHT, FULL, SEMI, ANTI, CROSS, COMMA, ASOF, LEFT_ASOF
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
    std::vector<std::string> col_aliases;
    QueryStmtPtr query;
};

struct QueryStmt {
    std::vector<CteAst> ctes;
    std::vector<SelectStmtPtr> branches;
    std::vector<std::string> set_ops; // size == branches.size() - 1: UNION, UNION_ALL, INTERSECT, INTERSECT_ALL, EXCEPT, EXCEPT_ALL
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

struct CopyToStmt {
    QueryStmtPtr query;
    std::string table_name;
    std::string path;
    std::string format; // "parquet" or "csv"
};

struct ParsedStmt {
    enum class Kind {
        Query,
        CreateUdf,
        CreateTableAs,
        CreateView,
        DropTable,
        DropView,
        CopyTo,
        ShowTables,
        DescribeTable,
        Explain,
        ExplainAnalyze,
    };
    QueryStmtPtr query;
    CreateUdfStmt udf;
    CopyToStmt copy_to;
    std::string target_name;
    std::string view_sql;
    Kind kind = Kind::Query;
    bool replace = false;
    bool if_exists_or_not_exists = false;
    bool temporary = false;
};

}  // namespace warpdb
