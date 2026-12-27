#include <algorithm>
#include <cctype>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "warpdb/german_string.hpp"
#include "warpdb/json_mini.hpp"
#include "warpdb/pgwire.hpp"
#include "warpdb/runtime.hpp"
#include "warpdb/storage.hpp"
#include "warpdb/types.hpp"

namespace {

static warpdb::Session* g_sigint_sess = nullptr;
static void warpdb_sigint_handler(int) {
    if (g_sigint_sess) g_sigint_sess->cancel();
}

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
        case warpdb::WarpType::TIMESTAMP:
            return warpdb::format_timestamp_literal(reinterpret_cast<const int64_t*>(col.data.data())[row], false);
        case warpdb::WarpType::TIMESTAMPTZ:
            return warpdb::format_timestamp_literal(reinterpret_cast<const int64_t*>(col.data.data())[row], true);
        case warpdb::WarpType::TIME:
            return warpdb::format_time_literal(reinterpret_cast<const int64_t*>(col.data.data())[row]);
        case warpdb::WarpType::DECIMAL64:
            return warpdb::format_decimal_i128(static_cast<__int128>(reinterpret_cast<const int64_t*>(col.data.data())[row]), col.decimal_scale);
        case warpdb::WarpType::DECIMAL128:
            return warpdb::format_decimal_i128(reinterpret_cast<const __int128*>(col.data.data())[row], col.decimal_scale);
        case warpdb::WarpType::DICT_STRING: {
            int32_t code = reinterpret_cast<const int32_t*>(col.data.data())[row];
            if (code >= 0 && static_cast<size_t>(code) < col.dict_values.size()) return col.dict_values[static_cast<size_t>(code)];
            return "";
        }
        case warpdb::WarpType::GERMAN_STRING:
            return warpdb::gs_decode(reinterpret_cast<const warpdb::GermanString*>(col.data.data())[row], col.blob.data());
        case warpdb::WarpType::LIST:
        case warpdb::WarpType::STRUCT:
        case warpdb::WarpType::MAP:
            return warpdb::format_nested_cell(col, row, false);
    }
    return "";
}

std::string escape_display_cell(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(c);
    }
    return out;
}

void print_box_border(const std::vector<size_t>& widths) {
    std::putchar('+');
    for (size_t w : widths) {
        for (size_t k = 0; k < w + 2; ++k) std::putchar('-');
        std::putchar('+');
    }
    std::putchar('\n');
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
                } else if (warpdb::is_nested(col.dtype)) {
                    std::fputs(warpdb::format_nested_cell(col, r, true).c_str(), stdout);
                } else if (warpdb::is_string(col.dtype) || warpdb::is_temporal(col.dtype)) {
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

    // Box or clean table format
    std::vector<size_t> widths(tbl.columns.size(), 0);
    for (size_t c = 0; c < tbl.columns.size(); ++c) widths[c] = tbl.columns[c].name.size();
    int64_t show_rows = tbl.num_rows < 100 ? tbl.num_rows : 100;
    std::vector<std::vector<std::string>> grid(static_cast<size_t>(show_rows), std::vector<std::string>(tbl.columns.size()));
    for (int64_t r = 0; r < show_rows; ++r) {
        for (size_t c = 0; c < tbl.columns.size(); ++c) {
            grid[static_cast<size_t>(r)][c] = escape_display_cell(format_cell(tbl.columns[c], r));
            if (grid[static_cast<size_t>(r)][c].size() > widths[c]) widths[c] = grid[static_cast<size_t>(r)][c].size();
        }
    }

    if (fmt == "box") {
        print_box_border(widths);
        std::putchar('|');
        for (size_t c = 0; c < tbl.columns.size(); ++c) {
            std::printf(" %-*s |", static_cast<int>(widths[c]), tbl.columns[c].name.c_str());
        }
        std::putchar('\n');
        print_box_border(widths);
        for (int64_t r = 0; r < show_rows; ++r) {
            std::putchar('|');
            for (size_t c = 0; c < tbl.columns.size(); ++c) {
                std::printf(" %-*s |", static_cast<int>(widths[c]), grid[static_cast<size_t>(r)][c].c_str());
            }
            std::putchar('\n');
        }
        print_box_border(widths);
    } else {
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
    }
    if (tbl.num_rows > show_rows) {
        std::printf("... (%lld more rows)\n", static_cast<long long>(tbl.num_rows - show_rows));
    }
}

std::string trim_ws(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

void print_help() {
    std::puts(
        "WarpDB Native C++23 Analytical SQL Engine (v1.4.1)\n"
        "Usage:\n"
        "  warpdb --version\n"
        "  warpdb [db_dir]                                                # Interactive SQL REPL\n"
        "  warpdb serve [db_dir] [--host 127.0.0.1] [--port 5432] [--backend ftlc|warpcc|clang|gcc] [--threads N] [--udf-policy=off|checked|unrestricted] [--allow-cpp-udf] [--allow-local-io|--no-local-io] [--password <pw>] [--max-connections N]\n"
        "  warpdb [query] [--db <dir>] [--table name=dir ...] -c \"SQL\" [--emit-cpp] [--format box|table|csv|json] [--backend ftlc|warpcc|clang|gcc]\n"
        "  warpdb import <file.parquet|file.csv> --as <name> --db <dir> [--format parquet|csv]\n"
        "  warpdb compile <query.sql | -c \"SQL\"> --table name=dir ... -o <out_bin> [--backend ftlc|warpcc|clang|gcc]\n"
        "  warpdb explain [--analyze] [--emit-cpp] [--db <dir>] [--table name=dir ...] -c \"SQL\"\n"
        "  warpdb info --db <dir>\n"
        "\nREPL Dot-Commands:\n"
        "  .tables              List registered tables and views\n"
        "  .schema [table]      Show table column schemas\n"
        "  .timer on|off        Toggle per-query timing telemetry\n"
        "  .backend <name>      Switch compiler backend (ftlc, warpcc, clang, gcc)\n"
        "  .mode <fmt>          Set output mode (box, table, csv, json)\n"
        "  .explain <SQL>       Print physical query plan\n"
        "  .quit / .exit        Exit REPL\n"
    );
}

void print_schema(const warpdb::Session& sess, const std::string& filter_tbl) {
    std::vector<std::string> names;
    for (const auto& kv : sess.tables()) {
        if (filter_tbl.empty() || warpdb::to_lower(filter_tbl) == kv.first) names.push_back(kv.first);
    }
    std::sort(names.begin(), names.end());
    for (const auto& tn : names) {
        const auto& tm = sess.tables().at(tn);
        std::printf("TABLE %s (%lld rows):\n", tm->name.c_str(), static_cast<long long>(tm->num_rows));
        for (const auto& cm : tm->columns) {
            std::printf("  %-20s %-12s %s\n", cm.name.c_str(), warpdb::warp_type_name(cm.dtype), cm.has_nulls ? "NULLABLE" : "NOT NULL");
        }
    }
    for (const auto& kv : sess.views()) {
        if (filter_tbl.empty() || warpdb::to_lower(filter_tbl) == kv.first) {
            std::printf("VIEW %s AS %s;\n", kv.first.c_str(), kv.second.c_str());
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    if (argc >= 2 && (std::strcmp(argv[1], "--version") == 0 || std::strcmp(argv[1], "-V") == 0)) {
        std::puts("warpdb 1.4.1 (native C++23)");
        return 0;
    }
    if (argc >= 2 && (std::strcmp(argv[1], "--help") == 0 || std::strcmp(argv[1], "-h") == 0)) {
        print_help();
        return 0;
    }

    std::string mode = "query";
    int start_i = 1;
    if (argc >= 2 && (std::strcmp(argv[1], "query") == 0 || std::strcmp(argv[1], "compile") == 0 ||
                      std::strcmp(argv[1], "explain") == 0 || std::strcmp(argv[1], "info") == 0 ||
                      std::strcmp(argv[1], "import") == 0 || std::strcmp(argv[1], "serve") == 0)) {
        mode = argv[1];
        start_i = 2;
    }

    std::string db_dir;
    std::string backend;
    std::string serve_host = "127.0.0.1";
    int32_t serve_port = 5432;
    int32_t serve_threads = 0;
    std::string format = "table";
    bool format_explicit = false;
    std::string sql;
    std::string out_bin;
    std::string import_file;
    std::string import_as;
    std::string import_fmt;
    bool analyze = false;
    bool emit_cpp = false;
    bool quiet = false;
    bool allow_cpp_udf = false;
    bool allow_local_io = false;
    bool allow_local_io_explicit = false;
    std::string serve_password;
    int32_t max_connections = 128;
    warpdb::UdfPolicy udf_policy = warpdb::UdfPolicy::Off;
    bool udf_policy_explicit = false;
    std::vector<std::pair<std::string, std::string>> tables;

    for (int i = start_i; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--db" && i + 1 < argc) db_dir = argv[++i];
        else if (a == "--backend" && i + 1 < argc) backend = argv[++i];
        else if (a == "--host" && i + 1 < argc) serve_host = argv[++i];
        else if (a == "--port" && i + 1 < argc) serve_port = static_cast<int32_t>(std::strtol(argv[++i], nullptr, 10));
        else if (a == "--threads" && i + 1 < argc) serve_threads = static_cast<int32_t>(std::strtol(argv[++i], nullptr, 10));
        else if (a == "--max-connections" && i + 1 < argc) max_connections = static_cast<int32_t>(std::strtol(argv[++i], nullptr, 10));
        else if (a == "--password" && i + 1 < argc) serve_password = argv[++i];
        else if (a == "--format" && i + 1 < argc) { format = argv[++i]; format_explicit = true; import_fmt = format; }
        else if ((a == "-c" || a == "--sql") && i + 1 < argc) sql = argv[++i];
        else if ((a == "-o" || a == "--output") && i + 1 < argc) out_bin = argv[++i];
        else if (a == "--as" && i + 1 < argc) import_as = argv[++i];
        else if (a == "--analyze") analyze = true;
        else if (a == "--emit-cpp") emit_cpp = true;
        else if (a == "--quiet") quiet = true;
        else if (a == "--allow-cpp-udf") allow_cpp_udf = true;
        else if (a == "--allow-local-io") { allow_local_io = true; allow_local_io_explicit = true; }
        else if (a == "--no-local-io" || a == "--disable-local-io") { allow_local_io = false; allow_local_io_explicit = true; }
        else if (a.starts_with("--udf-policy=")) {
            udf_policy = warpdb::parse_udf_policy(a.substr(13));
            udf_policy_explicit = true;
        } else if (a == "--udf-policy" && i + 1 < argc) {
            udf_policy = warpdb::parse_udf_policy(argv[++i]);
            udf_policy_explicit = true;
        }
        else if (a == "--table" && i + 1 < argc) {
            std::string spec = argv[++i];
            size_t eq = spec.find('=');
            if (eq == std::string::npos) {
                std::fprintf(stderr, "warpdb: --table expects name=path\n");
                return 2;
            }
            tables.emplace_back(spec.substr(0, eq), spec.substr(eq + 1));
        } else if (!a.empty() && a[0] != '-') {
            if (mode == "serve" && db_dir.empty()) {
                db_dir = a;
            } else if (mode == "import" && import_file.empty()) {
                import_file = a;
            } else if (mode == "query" && argc == 2 && db_dir.empty() && sql.empty()) {
                // Single positional arg: if existing SQL file -> run it; otherwise treat as persistent db_dir for REPL!
                std::error_code ec;
                if (std::filesystem::is_regular_file(a, ec)) sql = warpdb::read_file_text(a);
                else db_dir = a;
            } else if (sql.empty()) {
                std::error_code ec;
                if (std::filesystem::is_regular_file(a, ec)) sql = warpdb::read_file_text(a);
                else sql = a;
            }
        }
    }

    if (mode == "serve") {
        warpdb::PgWireConfig pcfg;
        pcfg.db_dir = db_dir;
        pcfg.host = serve_host;
        pcfg.port = serve_port;
        pcfg.backend = backend;
        pcfg.threads = serve_threads;
        pcfg.quiet = quiet;
        pcfg.allow_cpp_udf = allow_cpp_udf;
        pcfg.allow_local_io = allow_local_io;
        pcfg.allow_local_io_explicit = allow_local_io_explicit;
        pcfg.password = serve_password;
        pcfg.max_connections = max_connections;
        pcfg.udf_policy = udf_policy_explicit ? udf_policy : (allow_cpp_udf ? warpdb::UdfPolicy::Unrestricted : warpdb::UdfPolicy::Off);
        return warpdb::run_pgwire_server(pcfg);
    }

    try {
        warpdb::Session sess(db_dir, backend);
        g_sigint_sess = &sess;
        {
            struct sigaction sa{};
            sa.sa_handler = warpdb_sigint_handler;
            sigemptyset(&sa.sa_mask);
            sa.sa_flags = SA_RESTART;
            sigaction(SIGINT, &sa, nullptr);
        }
        struct SigResetGuard { ~SigResetGuard() { g_sigint_sess = nullptr; } } sig_guard;
        for (const auto& kv : tables) sess.register_table_dir(kv.first, kv.second);

        if (mode == "import") {
            if (import_file.empty() || import_as.empty() || db_dir.empty()) {
                std::fprintf(stderr, "warpdb import requires <file> --as <name> --db <dir>\n");
                return 2;
            }
            sess.import_file_as_table(import_file, import_as, format_explicit ? import_fmt : "");
            if (!quiet) {
                auto tm = sess.tables().at(warpdb::to_lower(import_as));
                std::printf("Imported %s as '%s' (%lld rows, %zu cols)\n",
                            import_file.c_str(), tm->name.c_str(),
                            static_cast<long long>(tm->num_rows), tm->columns.size());
            }
            return 0;
        }

        if (mode == "info") {
            for (const auto& kv : sess.tables()) {
                std::printf("%s: %lld rows, %zu cols (%s)\n",
                            kv.second->name.c_str(),
                            static_cast<long long>(kv.second->num_rows),
                            kv.second->columns.size(),
                            kv.second->path.c_str());
            }
            for (const auto& kv : sess.views()) {
                std::printf("%s: VIEW (%s)\n", kv.first.c_str(), kv.second.c_str());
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
            if (emit_cpp) {
                std::string cpp_src = sess.generate_cpp_for_sql(sql, false);
                std::fwrite(cpp_src.data(), 1, cpp_src.size(), stdout);
                if (cpp_src.empty() || cpp_src.back() != '\n') std::putchar('\n');
                return 0;
            }
            std::string q = std::string(analyze ? "EXPLAIN ANALYZE " : "EXPLAIN ") + sql;
            auto res = sess.execute(q);
            if (res.table.num_rows > 0 && !res.table.columns.empty()) {
                std::puts(format_cell(res.table.columns[0], 0).c_str());
            }
            return 0;
        }

        if (emit_cpp && !sql.empty()) {
            // Support setup statements (CREATE FUNCTION / CREATE TABLE / ...) before emitting C++ for the final SELECT
            std::vector<std::string> stmts;
            std::string cur;
            bool in_sq = false, in_dq = false, in_dollar = false;
            for (size_t i = 0; i < sql.size(); ++i) {
                char c = sql[i];
                if (!in_sq && !in_dq && c == '$' && i + 1 < sql.size() && sql[i + 1] == '$') {
                    in_dollar = !in_dollar; cur += "$$"; ++i; continue;
                }
                if (!in_dollar) {
                    if (c == '\'' && !in_dq) { in_sq = !in_sq; cur.push_back(c); continue; }
                    if (c == '"' && !in_sq) { in_dq = !in_dq; cur.push_back(c); continue; }
                    if (c == ';' && !in_sq && !in_dq) {
                        size_t s0 = cur.find_first_not_of(" \t\r\n");
                        if (s0 != std::string::npos) stmts.push_back(cur.substr(s0));
                        cur.clear(); continue;
                    }
                }
                cur.push_back(c);
            }
            size_t s0 = cur.find_first_not_of(" \t\r\n");
            if (s0 != std::string::npos) stmts.push_back(cur.substr(s0));
            if (stmts.empty()) { std::fprintf(stderr, "warpdb --emit-cpp requires a SQL SELECT query\n"); return 2; }
            for (size_t si = 0; si + 1 < stmts.size(); ++si) {
                (void)sess.execute(stmts[si]);
            }
            std::string cpp_src = sess.generate_cpp_for_sql(stmts.back(), false);
            std::fwrite(cpp_src.data(), 1, cpp_src.size(), stdout);
            if (cpp_src.empty() || cpp_src.back() != '\n') std::putchar('\n');
            return 0;
        }

        if (!sql.empty()) {
            // Split semicolon-separated statements (respecting quotes and $$...$$ blocks)
            std::vector<std::string> stmts;
            std::string cur;
            bool in_sq = false, in_dq = false, in_dollar = false;
            for (size_t i = 0; i < sql.size(); ++i) {
                char c = sql[i];
                if (!in_sq && !in_dq && c == '$' && i + 1 < sql.size() && sql[i + 1] == '$') {
                    in_dollar = !in_dollar;
                    cur += "$$";
                    ++i;
                    continue;
                }
                if (!in_dollar) {
                    if (c == '\'' && !in_dq) {
                        in_sq = !in_sq;
                        cur.push_back(c);
                        continue;
                    }
                    if (c == '"' && !in_sq) {
                        in_dq = !in_dq;
                        cur.push_back(c);
                        continue;
                    }
                    if (c == ';' && !in_sq && !in_dq) {
                        std::string t = trim_ws(cur);
                        if (!t.empty()) stmts.push_back(std::move(t));
                        cur.clear();
                        continue;
                    }
                }
                cur.push_back(c);
            }
            std::string tail = trim_ws(cur);
            if (!tail.empty()) stmts.push_back(std::move(tail));

            warpdb::ExecResult res;
            for (size_t si = 0; si < stmts.size(); ++si) {
                res = sess.execute(stmts[si]);
                if (si + 1 == stmts.size()) {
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
                }
            }
            return 0;
        }

        // Interactive REPL (box mode default, multi-line `;`-terminated SQL, dot-commands)
        if (!format_explicit) format = "box";
        bool timer_on = false;
        if (!quiet) {
            std::printf("WarpDB 1.4.1 interactive SQL shell (backend=%s, type .help or .quit)\n", sess.default_backend().c_str());
            std::fflush(stdout);
        }
        std::string buf;
        std::string line;
        while (true) {
            if (!quiet) {
                std::fputs(buf.empty() ? "warpdb> " : "   ...> ", stdout);
                std::fflush(stdout);
            }
            if (!std::getline(std::cin, line)) break;
            std::string t = trim_ws(line);
            if (buf.empty() && t.empty()) continue;

            if (buf.empty() && t[0] == '.') {
                if (t == ".quit" || t == ".exit") break;
                if (t == ".help") { print_help(); continue; }
                if (t == ".tables") {
                    auto res = sess.execute("SHOW TABLES");
                    print_result(res, format);
                    continue;
                }
                if (t == ".schema" || t.rfind(".schema ", 0) == 0) {
                    std::string arg = (t.size() > 8) ? trim_ws(t.substr(8)) : "";
                    print_schema(sess, arg);
                    continue;
                }
                if (t.rfind(".timer", 0) == 0) {
                    std::string arg = warpdb::to_lower(trim_ws(t.substr(6)));
                    if (arg == "on" || arg == "1" || arg == "true") timer_on = true;
                    else if (arg == "off" || arg == "0" || arg == "false") timer_on = false;
                    else timer_on = !timer_on;
                    std::printf("Timer: %s\n", timer_on ? "on" : "off");
                    continue;
                }
                if (t.rfind(".backend ", 0) == 0) {
                    std::string nb = warpdb::to_lower(trim_ws(t.substr(9)));
                    sess.set_default_backend(nb);
                    std::printf("Backend: %s\n", sess.default_backend().c_str());
                    continue;
                }
                if (t.rfind(".mode ", 0) == 0) {
                    std::string nm = warpdb::to_lower(trim_ws(t.substr(6)));
                    if (nm == "box" || nm == "table" || nm == "csv" || nm == "json") {
                        format = nm;
                        std::printf("Mode: %s\n", format.c_str());
                    } else {
                        std::fprintf(stderr, "Unknown mode: %s (use box, table, csv, json)\n", nm.c_str());
                    }
                    continue;
                }
                if (t.rfind(".explain ", 0) == 0) {
                    std::string eq = trim_ws(t.substr(9));
                    try {
                        auto res = sess.execute("EXPLAIN " + eq);
                        if (res.table.num_rows > 0 && !res.table.columns.empty()) {
                            std::puts(format_cell(res.table.columns[0], 0).c_str());
                        }
                    } catch (const std::exception& ex) {
                        std::fprintf(stderr, "Error: %s\n", ex.what());
                    }
                    continue;
                }
                std::fprintf(stderr, "Unknown dot-command: %s (try .help)\n", t.c_str());
                continue;
            }

            if (buf.empty() && (t == "quit" || t == "exit")) break;
            if (!buf.empty()) buf.push_back('\n');
            buf += line;
            std::string trimmed = trim_ws(buf);
            if (!trimmed.empty() && trimmed.back() == ';') {
                try {
                    auto res = sess.execute(trimmed);
                    print_result(res, format);
                    if (timer_on) {
                        std::printf("Run Time: plan=%.2fms compile=%.2fms exec=%.2fms wall=%.2fms backend=%s\n",
                                    res.stats.parse_plan_codegen_ms, res.stats.compile_ms,
                                    res.stats.exec_ms, res.stats.wall_exec_ms, res.stats.backend.c_str());
                    }
                } catch (const std::exception& ex) {
                    std::fprintf(stderr, "Error: %s\n", ex.what());
                }
                buf.clear();
            }
        }
        // Execute any trailing non-semicolon-terminated statement on EOF
        std::string rem = trim_ws(buf);
        if (!rem.empty()) {
            try {
                auto res = sess.execute(rem);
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
