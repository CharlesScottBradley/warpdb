#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

#include "warpdb/german_string.hpp"
#include "warpdb/json_mini.hpp"
#include "warpdb/parser.hpp"
#include "warpdb/pgwire.hpp"
#include "warpdb/runtime.hpp"
#include "warpdb/storage.hpp"
#include "warpdb/types.hpp"
#include "warpdb/version.hpp"

namespace {

static warpdb::Session* g_sigint_sess = nullptr;
static void warpdb_sigint_handler(int) {
    if (g_sigint_sess) g_sigint_sess->cancel();
}

std::string format_cell(const warpdb::ResultColumn& col, int64_t row) {
    return warpdb::format_cell_value(col, row, /*json_mode=*/false, /*pg_bool=*/false);
}

void write_csv_field(std::string_view s) {
    bool need_q = false;
    for (char c : s) {
        if (c == ',' || c == '"' || c == '\n' || c == '\r') { need_q = true; break; }
    }
    if (!need_q) {
        std::fwrite(s.data(), 1, s.size(), stdout);
        return;
    }
    std::putchar('"');
    for (char c : s) {
        if (c == '"') std::fputs("\"\"", stdout);
        else std::putchar(c);
    }
    std::putchar('"');
}

bool repl_statement_complete(std::string_view s) {
    bool in_sq = false, in_dq = false, in_dollar = false;
    char last_code = '\0';
    const size_t n = s.size();
    for (size_t i = 0; i < n; ++i) {
        char c = s[i];
        if (in_dollar) {
            if (c == '$' && i + 1 < n && s[i + 1] == '$') { in_dollar = false; ++i; last_code = '$'; }
            continue;
        }
        if (in_sq) {
            if (c == '\'') {
                if (i + 1 < n && s[i + 1] == '\'') { ++i; continue; }
                in_sq = false;
                last_code = '\'';
            }
            continue;
        }
        if (in_dq) {
            if (c == '"') {
                if (i + 1 < n && s[i + 1] == '"') { ++i; continue; }
                in_dq = false;
                last_code = '"';
            }
            continue;
        }
        if (c == '-' && i + 1 < n && s[i + 1] == '-') {
            while (i < n && s[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) ++i;
            if (i + 1 >= n) return false; // unclosed block comment
            ++i;
            continue;
        }
        if (c == '$' && i + 1 < n && s[i + 1] == '$') { in_dollar = true; ++i; continue; }
        if (c == '\'') { in_sq = true; continue; }
        if (c == '"') { in_dq = true; continue; }
        if (!std::isspace(static_cast<unsigned char>(c))) last_code = c;
    }
    return !in_sq && !in_dq && !in_dollar && last_code == ';';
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
            write_csv_field(tbl.columns[c].name);
        }
        std::putchar('\n');
        for (int64_t r = 0; r < tbl.num_rows; ++r) {
            for (size_t c = 0; c < tbl.columns.size(); ++c) {
                if (c) std::putchar(',');
                write_csv_field(format_cell(tbl.columns[c], r));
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
                std::string jv = warpdb::format_cell_value(tbl.columns[c], r, /*json_mode=*/true, /*pg_bool=*/false);
                std::fwrite(jv.data(), 1, jv.size(), stdout);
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
    std::printf(
        "WarpDB Native C++23 Analytical SQL Engine (v%s)\n"
        "Usage:\n"
        "  warpdb --version\n"
        "  warpdb [db_dir]                                                # Interactive SQL REPL\n"
        "  warpdb serve [db_dir] [--host 127.0.0.1] [--port 5432] [--backend ftlc|warpcc|clang|gcc] [--threads N] [--udf-policy=off|checked|unrestricted] [--allow-cpp-udf] [--allow-local-io|--no-local-io] [--password-env VAR | --password-fd FD | --password <pw>] [--max-connections N]\n"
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
        "  .quit / .exit        Exit REPL\n\n",
        WARPDB_VERSION);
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
        std::printf("warpdb %s (native C++23)\n", WARPDB_VERSION);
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
    bool serve_password_from_argv = false;
    std::string serve_password_env;
    int serve_password_fd = -1;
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
        else if (a == "--password" && i + 1 < argc) { serve_password = argv[++i]; serve_password_from_argv = true; }
        else if (a == "--password-env" && i + 1 < argc) serve_password_env = argv[++i];
        else if (a == "--password-fd" && i + 1 < argc) {
            const char* raw_fd = argv[++i];
            char* ep = nullptr;
            long fd_val = std::strtol(raw_fd, &ep, 10);
            if (!ep || *ep != '\0' || ep == raw_fd || fd_val < 0 || fd_val > 65535) {
                std::fprintf(stderr, "warpdb: invalid --password-fd '%s'\n", raw_fd);
                return 2;
            }
            serve_password_fd = static_cast<int>(fd_val);
        }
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
            try {
                udf_policy = warpdb::parse_udf_policy(a.substr(13));
            } catch (const std::exception& ex) {
                std::fprintf(stderr, "warpdb: %s\n", ex.what());
                return 2;
            }
            udf_policy_explicit = true;
        } else if (a == "--udf-policy" && i + 1 < argc) {
            try {
                udf_policy = warpdb::parse_udf_policy(argv[++i]);
            } catch (const std::exception& ex) {
                std::fprintf(stderr, "warpdb: %s\n", ex.what());
                return 2;
            }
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
        if (!serve_password_env.empty()) {
            const char* ev = std::getenv(serve_password_env.c_str());
            if (!ev || !*ev) {
                std::fprintf(stderr, "warpdb serve: environment variable '%s' specified by --password-env is unset or empty\n",
                             serve_password_env.c_str());
                return 2;
            }
            serve_password = ev;
            serve_password_from_argv = false;
        } else if (serve_password_fd >= 0) {
            std::string pw_buf;
            char chunk[256];
            for (;;) {
                ssize_t n = ::read(serve_password_fd, chunk, sizeof(chunk));
                if (n < 0) {
                    if (errno == EINTR) continue;
                    std::fprintf(stderr, "warpdb serve: failed to read --password-fd %d: %s\n",
                                 serve_password_fd, std::strerror(errno));
                    return 2;
                }
                if (n == 0) break;
                if (pw_buf.size() + static_cast<size_t>(n) > 4096) {
                    std::fprintf(stderr, "warpdb serve: password from --password-fd exceeds 4096 bytes\n");
                    return 2;
                }
                pw_buf.append(chunk, static_cast<size_t>(n));
                if (pw_buf.contains('\n')) break;
            }
            while (!pw_buf.empty() && (pw_buf.back() == '\n' || pw_buf.back() == '\r')) pw_buf.pop_back();
            if (pw_buf.empty()) {
                std::fprintf(stderr, "warpdb serve: empty password read from --password-fd %d\n", serve_password_fd);
                return 2;
            }
            serve_password = std::move(pw_buf);
            serve_password_from_argv = false;
        } else if (serve_password_from_argv && !quiet) {
            std::fprintf(stderr, "warpdb serve: WARNING: --password exposes credentials in process argv; prefer --password-env, --password-fd, or WARPDB_SERVER_PASSWORD\n");
        }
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
            auto stmts = warpdb::split_sql_statements(sql);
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
            auto stmts = warpdb::split_sql_statements(sql);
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
            std::printf("WarpDB %s interactive SQL shell (backend=%s, type .help or .quit)\n",
                        WARPDB_VERSION, sess.default_backend().c_str());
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
            if (!trimmed.empty() && repl_statement_complete(trimmed)) {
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
