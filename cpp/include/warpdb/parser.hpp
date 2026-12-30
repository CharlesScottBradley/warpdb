#pragma once

#include <cctype>
#include <string>
#include <string_view>
#include <vector>

#include "warpdb/ast.hpp"

namespace warpdb {

ParsedStmt parse_sql(std::string_view sql);
QueryStmtPtr parse_query_only(std::string_view sql);

// Split semicolon-delimited SQL statements respecting '...', "...", $$...$$, --, and /* ... */
inline std::vector<std::string> split_sql_statements(std::string_view sql) {
    auto trim_sv = [](std::string_view s) -> std::string {
        size_t a = 0, b = s.size();
        while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
        while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
        return std::string(s.substr(a, b - a));
    };
    std::vector<std::string> stmts;
    size_t start = 0;
    size_t i = 0;
    bool in_sq = false, in_dq = false, in_dollar = false;
    while (i < sql.size()) {
        char c = sql[i];
        if (in_dollar) {
            if (c == '$' && i + 1 < sql.size() && sql[i + 1] == '$') {
                in_dollar = false;
                i += 2;
                continue;
            }
            ++i;
            continue;
        }
        if (in_sq) {
            if (c == '\'' && i + 1 < sql.size() && sql[i + 1] == '\'') { i += 2; continue; }
            if (c == '\'') in_sq = false;
            ++i;
            continue;
        }
        if (in_dq) {
            if (c == '"') in_dq = false;
            ++i;
            continue;
        }
        if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
            while (i < sql.size() && sql[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
            i += 2;
            while (i + 1 < sql.size() && !(sql[i] == '*' && sql[i + 1] == '/')) ++i;
            if (i + 1 < sql.size()) i += 2;
            else i = sql.size();
            continue;
        }
        if (c == '\'') { in_sq = true; ++i; continue; }
        if (c == '"') { in_dq = true; ++i; continue; }
        if (c == '$' && i + 1 < sql.size() && sql[i + 1] == '$') { in_dollar = true; i += 2; continue; }
        if (c == ';') {
            std::string part = trim_sv(sql.substr(start, i - start));
            if (!part.empty()) stmts.push_back(std::move(part));
            start = i + 1;
        }
        ++i;
    }
    std::string tail = trim_sv(sql.substr(start));
    if (!tail.empty()) stmts.push_back(std::move(tail));
    return stmts;
}

}  // namespace warpdb
