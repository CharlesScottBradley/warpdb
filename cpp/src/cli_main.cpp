#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "warpdb/german_string.hpp"
#include "warpdb/json_mini.hpp"
#include "warpdb/runtime.hpp"
#include "warpdb/storage.hpp"
#include "warpdb/types.hpp"

namespace {

std::string format_cell(const warpdb::ResultColumn& col, int64_t row) {
    if (col.nullable && static_cast<size_t>(row) < col.valid.size() && col.valid[static_cast<size_t>(row)] == 0) {
        return "NULL";
    }
    char buf[64];
    switch (col.dtype) {
        case warpdb::WarpType::INT32:
            std::snprintf(buf, sizeof(buf), "%d", reinterpret_cast<const int32_t*>(col.data.data())[row]);
            return buf;
        case warpdb::WarpType::INT64:
            std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(reinterpret_cast<const int64_t*>(col.data.data())[row]));
            return buf;
        case warpdb::WarpType::FLOAT32:
            std::snprintf(buf, sizeof(buf), "%.6g", static_cast<double>(reinterpret_cast<const float*>(col.data.data())[row]));
            return buf;
        case warpdb::WarpType::FLOAT64:
            std::snprintf(buf, sizeof(buf), "%.10g", reinterpret_cast<const double*>(col.data.data())[row]);
            return buf;
        case warpdb::WarpType::BOOL:
            return col.data[static_cast<size_t>(row)] ? "true" : "false";
        case warpdb::WarpType::DATE32:
            return warpdb::format_date_literal(reinterpret_cast<const int32_t*>(col.data.data())[row]);
        case warpdb::WarpType::DICT_STRING: {
            int32_t code = reinterpret_cast<const int32_t*>(col.data.data())[row];
            if (code >= 0 && static_cast<size_t>(code) < col.dict_values.size()) return col.dict_values[static_cast<size_t>(code)];
            return "";
        }
        case warpdb::WarpType::GERMAN_STRING:
            return warpdb::gs_decode(reinterpret_cast<const warpdb::GermanString*>(col.data.data())[row], col.blob.data());
    }
    return "";
}

void print_result(const warpdb::ExecResult& res, const std::string& fmt) {
    const auto& tbl = res.table;
    if (fmt == "csv") {
        for (size_t c = 0; c < tbl.columns.size(); ++c) {
            if (c) std::putchar(',');
            std::fputs(tbl.columns[c].name.c_str(), stdout);
        }
        std::putchar('\n');
        for (int64_t r = 0; r < tbl.num_rows; ++r) {
            for (size_t c = 0; c < tbl.columns.size(); ++c) {
                if (c) std::putchar(',');
                std::fputs(format_cell(tbl.columns[c], r).c_str(), stdout);
            }
            std::putchar('\n');
        }
        return;
    }
    if (fmt == "json") {
        std::fputs("[\n", stdout);
        for (int64_t r = 0; r < tbl.num_rows; ++r) {
            if (r) std::fputs(",\n", stdout);
            std::fputs("  {", stdout);
            for (size_t c = 0; c < tbl.columns.size(); ++c) {
                if (c) std::fputs(", ", stdout);
                std::fputs(warpdb::json_escape(tbl.columns[c].name).c_str(), stdout);
                std::fputs(": ", stdout);
                const auto& col = tbl.columns[c];
                if (col.nullable && static_cast<size_t>(r) < col.valid.size() && col.valid[static_cast<size_t>(r)] == 0) {
                    std::fputs("null", stdout);
                } else if (warpdb::is_string(col.dtype) || col.dtype == warpdb::WarpType::DATE32) {
                    std::fputs(warpdb::json_escape(format_cell(col, r)).c_str(), stdout);
                } else {
                    std::fputs(format_cell(col, r).c_str(), stdout);
                }
            }
            std::putchar('}');
        }
        std::fputs("\n]\n", stdout);
        return;
    }
    // Clean table format
    std::vector<size_t> widths(tbl.columns.size(), 0);
    for (size_t c = 0; c < tbl.columns.size(); ++c) widths[c] = tbl.columns[c].name.size();
    int64_t show_rows = tbl.num_rows < 100 ? tbl.num_rows : 100;
    std::vector<std::vector<std::string>> grid(static_cast<size_t>(show_rows), std::vector<std::string>(tbl.columns.size()));
    for (int64_t r = 0; r < show_rows; ++r) {
        for (size_t c = 0; c < tbl.columns.size(); ++c) {
            grid[static_cast<size_t>(r)][c] = format_cell(tbl.columns[c], r);
            if (grid[static_cast<size_t>(r)][c].size() > widths[c]) widths[c] = grid[static_cast<size_t>(r)][c].size();
        }
    }
    for (size_t c = 0; c < tbl.columns.size(); ++c) {
        if (c) std::fputs(" | ", stdout);
        std::printf("%-*s", static_cast<int>(widths[c]), tbl.columns[c].name.c_str());
    }
    std::putchar('\n');
    for (size_t c = 0; c < tbl.columns.size(); ++c) {
        if (c) std::fputs("-+-", stdout);
        for (size_t k = 0; k < widths[c]; ++k) std::putchar('-');
    }
    std::putchar('\n');
    for (int64_t r = 0; r < show_rows; ++r) {
        for (size_t c = 0; c < tbl.columns.size(); ++c) {
            if (c) std::fputs(" | ", stdout);
            std::printf("%-*s", static_cast<int>(widths[c]), grid[static_cast<size_t>(r)][c].c_str());
        }
        std::putchar('\n');
    }
    if (tbl.num_rows > show_rows) {
        std::printf("... (%lld more rows)\n", static_cast<long long>(tbl.num_rows - show_rows));
    }
}

void print_help() {
    std::puts(
        "WarpDB Native C++23 Analytical SQL Engine (v0.2.0)\n"
        "Usage:\n"
        "  warpdb --version\n"
        "  warpdb [--db <dir>] [--table name=dir ...] [-c \"SQL\"] [--format table|csv|json] [--backend ftlc|clang|gcc]\n"
        "  warpdb compile <query.sql | -c \"SQL\"> --table name=dir ... -o <out_bin> [--backend ftlc|clang|gcc]\n"
        "  warpdb explain [--analyze] [--db <dir>] [--table name=dir ...] -c \"SQL\"\n"
        "  warpdb info --db <dir>\n"
    );
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && (std::strcmp(argv[1], "--version") == 0 || std::strcmp(argv[1], "-V") == 0)) {
        std::puts("warpdb 0.2.0 (native C++23)");
        return 0;
    }
    if (argc >= 2 && (std::strcmp(argv[1], "--help") == 0 || std::strcmp(argv[1], "-h") == 0)) {
        print_help();
        return 0;
    }

    std::string mode = "query";
    int start_i = 1;
    if (argc >= 2 && (std::strcmp(argv[1], "compile") == 0 || std::strcmp(argv[1], "explain") == 0 || std::strcmp(argv[1], "info") == 0)) {
        mode = argv[1];
        start_i = 2;
    }

    std::string db_dir;
    std::string backend;
    std::string format = "table";
    std::string sql;
    std::string out_bin;
    bool analyze = false;
    bool quiet = false;
    std::vector<std::pair<std::string, std::string>> tables;

    for (int i = start_i; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--db" && i + 1 < argc) db_dir = argv[++i];
        else if (a == "--backend" && i + 1 < argc) backend = argv[++i];
        else if (a == "--format" && i + 1 < argc) format = argv[++i];
        else if ((a == "-c" || a == "--sql") && i + 1 < argc) sql = argv[++i];
        else if ((a == "-o" || a == "--output") && i + 1 < argc) out_bin = argv[++i];
        else if (a == "--analyze") analyze = true;
        else if (a == "--quiet") quiet = true;
        else if (a == "--table" && i + 1 < argc) {
            std::string spec = argv[++i];
            size_t eq = spec.find('=');
            if (eq == std::string::npos) {
                std::fprintf(stderr, "warpdb: --table expects name=path\n");
                return 2;
            }
            tables.emplace_back(spec.substr(0, eq), spec.substr(eq + 1));
        } else if (a[0] != '-' && sql.empty()) {
            sql = warpdb::read_file_text(a);
        }
    }

    try {
        warpdb::Session sess(db_dir, backend);
        for (const auto& kv : tables) sess.register_table_dir(kv.first, kv.second);

        if (mode == "info") {
            for (const auto& kv : sess.tables()) {
                std::printf("%s: %lld rows, %zu cols (%s)\n",
                            kv.second->name.c_str(),
                            static_cast<long long>(kv.second->num_rows),
                            kv.second->columns.size(),
                            kv.second->path.c_str());
            }
            return 0;
        }

        if (mode == "compile") {
            if (sql.empty() || out_bin.empty()) {
                std::fprintf(stderr, "warpdb compile requires SQL and -o <out_bin>\n");
                return 2;
            }
            int64_t bytes = sess.compile_standalone(sql, out_bin, backend, true);
            if (!quiet) {
                std::printf("Compiled standalone WarpDB binary: %s (%.1f KB)\n", out_bin.c_str(), static_cast<double>(bytes) / 1024.0);
            }
            return 0;
        }

        if (mode == "explain") {
            if (sql.empty()) { std::fprintf(stderr, "warpdb explain requires -c \"SQL\"\n"); return 2; }
            std::string q = std::string(analyze ? "EXPLAIN ANALYZE " : "EXPLAIN ") + sql;
            auto res = sess.execute(q);
            if (res.table.num_rows > 0 && !res.table.columns.empty()) {
                std::puts(format_cell(res.table.columns[0], 0).c_str());
            }
            return 0;
        }

        if (!sql.empty()) {
            auto res = sess.execute(sql);
            print_result(res, format);
            if (!quiet) {
                std::fprintf(stderr, "warpdb: rows=%lld rg=%d/%d(pruned=%d) plan=%.2fms compile=%.2fms exec=%.2fms backend=%s\n",
                             static_cast<long long>(res.stats.rows_returned),
                             res.stats.row_groups_scanned,
                             res.stats.row_groups_total,
                             res.stats.row_groups_pruned,
                             res.stats.parse_plan_codegen_ms,
                             res.stats.compile_ms,
                             res.stats.exec_ms,
                             res.stats.backend.c_str());
            }
            return 0;
        }

        // Interactive REPL
        std::puts("WarpDB 0.2.0 interactive SQL shell (type .quit to exit)");
        std::string line;
        while (true) {
            std::fputs("warpdb> ", stdout);
            std::fflush(stdout);
            if (!std::getline(std::cin, line)) break;
            if (line == ".quit" || line == ".exit" || line == "quit" || line == "exit") break;
            if (line.empty()) continue;
            try {
                auto res = sess.execute(line);
                print_result(res, format);
            } catch (const std::exception& ex) {
                std::fprintf(stderr, "Error: %s\n", ex.what());
            }
        }
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "warpdb error: %s\n", ex.what());
        return 1;
    }
}
