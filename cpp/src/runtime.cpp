#include "warpdb/runtime.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <signal.h>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "warpdb/codegen.hpp"
#include "warpdb/json_mini.hpp"
#include "warpdb/parser.hpp"
#include "warpdb/planner.hpp"

extern char** environ;

namespace warpdb {

namespace {

std::string find_in_path(const std::string& exe) {
    if (exe.contains('/')) {
        if (::access(exe.c_str(), X_OK) == 0) return exe;
        return "";
    }
    const char* path_env = std::getenv("PATH");
    if (!path_env) return "";
    std::string pstr(path_env);
    size_t pos = 0;
    while (pos <= pstr.size()) {
        size_t next = pstr.find(':', pos);
        std::string dir = (next == std::string::npos) ? pstr.substr(pos) : pstr.substr(pos, next - pos);
        if (!dir.empty()) {
            std::string cand = dir + "/" + exe;
            if (::access(cand.c_str(), X_OK) == 0) return cand;
        }
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    return "";
}

// 128-bit FNV-1a hex hash for fast content-addressed query cache keys
std::string hash_hex_128(std::string_view s) {
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 0xcbf29ce484222325ULL ^ 0x9e3779b97f4a7c15ULL;
    for (unsigned char c : s) {
        h1 ^= c; h1 *= 1099511628211ULL;
        h2 ^= c; h2 *= 0x100000001b3ULL;
        h2 = (h2 << 7) | (h2 >> 57);
    }
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(h1),
                  static_cast<unsigned long long>(h2));
    return std::string(buf, 24);
}

struct SpawnResult {
    int exit_code = -1;
    std::string stdout_str;
    std::string stderr_str;
};

SpawnResult posix_spawn_capture(const std::vector<std::string>& args, bool capture_stdout = false) {
    SpawnResult res;
    std::string exe = find_in_path(args[0]);
    if (exe.empty()) exe = args[0];

    char err_tmpl[] = "/tmp/warpdb_err_XXXXXX";
    int efd = ::mkstemp(err_tmpl);
    if (efd < 0) throw std::runtime_error("mkstemp failed for stderr");
    ::close(efd);

    std::string out_path;
    if (capture_stdout) {
        char out_tmpl[] = "/tmp/warpdb_out_XXXXXX";
        int ofd = ::mkstemp(out_tmpl);
        if (ofd < 0) { ::unlink(err_tmpl); throw std::runtime_error("mkstemp failed for stdout"); }
        ::close(ofd);
        out_path = out_tmpl;
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, 2, err_tmpl, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_addopen(&actions, 1, capture_stdout ? out_path.c_str() : "/dev/null", O_WRONLY | O_CREAT | O_TRUNC, 0600);

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid = 0;
    int rc = ::posix_spawn(&pid, exe.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);

    if (rc == 0) {
        int status = 0;
        ::waitpid(pid, &status, 0);
        if (WIFEXITED(status)) res.exit_code = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) res.exit_code = 128 + WTERMSIG(status);
    } else {
        res.exit_code = -1;
        res.stderr_str = std::string("posix_spawn failed: ") + std::strerror(rc);
    }

    if (capture_stdout && !out_path.empty()) {
        try { res.stdout_str = read_file_text(out_path); } catch (...) {}
        ::unlink(out_path.c_str());
    }
    if (res.exit_code != 0 || capture_stdout) {
        try { res.stderr_str += read_file_text(err_tmpl); } catch (...) {}
    }
    ::unlink(err_tmpl);
    return res;
}

std::string make_temp_dir(const char* prefix) {
    std::string tmpl = std::string("/tmp/") + prefix + "XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char* res = ::mkdtemp(buf.data());
    if (!res) throw std::runtime_error("mkdtemp failed");
    return std::string(res);
}

void remove_dir_quiet(const std::string& p) {
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
}

std::vector<uint8_t> read_bin_vec(const std::string& path, size_t expected_bytes) {
    std::vector<uint8_t> buf(expected_bytes);
    if (expected_bytes == 0) return buf;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) throw std::runtime_error("Failed to open binary output: " + path);
    size_t got = std::fread(buf.data(), 1, expected_bytes, f);
    std::fclose(f);
    buf.resize(got);
    return buf;
}

std::vector<char> read_blob_vec(const std::string& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || st.st_size <= 0) return {};
    std::vector<char> buf(static_cast<size_t>(st.st_size));
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return {};
    size_t got = std::fread(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    buf.resize(got);
    return buf;
}

ResultTable read_result_dir(const std::string& out_dir, const QueryPlan& plan, double& out_exec_ms) {
    std::string mtxt = read_file_text(out_dir + "/result.meta.json");
    JsonValue mj = parse_json(mtxt);
    int64_t n_rows = mj.at("num_rows").as_int();
    out_exec_ms = mj.at("exec_ms").as_double();

    ResultTable rt;
    rt.num_rows = n_rows;
    size_t vis_i = 0;
    for (const auto& oc : plan.outputs) {
        if (oc.hidden_order_col) continue;
        ResultColumn rc;
        rc.name = oc.name;
        rc.dtype = oc.expr->dtype;
        rc.nullable = oc.expr->nullable;
        rc.dict_values = oc.dict_values;
        if (n_rows > 0) {
            size_t item_sz = warp_type_itemsize(rc.dtype);
            rc.data = read_bin_vec(out_dir + "/out_" + std::to_string(vis_i) + ".data.bin", static_cast<size_t>(n_rows) * item_sz);
            if (rc.dtype == WarpType::GERMAN_STRING) {
                rc.blob = read_blob_vec(out_dir + "/out_" + std::to_string(vis_i) + ".blob.bin");
            }
            if (rc.nullable) {
                rc.valid = read_bin_vec(out_dir + "/out_" + std::to_string(vis_i) + ".valid.bin", static_cast<size_t>(n_rows));
            }
        }
        rt.columns.push_back(std::move(rc));
        ++vis_i;
    }
    return rt;
}

std::string format_param_str(const ParamValue& pv, WarpType expected_t, const QueryPlan& plan) {
    if (expected_t == WarpType::DATE32 && !pv.sval.empty()) {
        return std::to_string(parse_date_literal(pv.sval));
    }
    if (expected_t == WarpType::DICT_STRING && !pv.sval.empty()) {
        int32_t code = -1;
        for (const auto& sc : plan.cols_used_per_slot) {
            for (const auto& cm : sc) {
                if (cm.dtype == WarpType::DICT_STRING) {
                    for (size_t di = 0; di < cm.dict_values.size(); ++di) {
                        if (cm.dict_values[di] == pv.sval) { code = static_cast<int32_t>(di); break; }
                    }
                }
                if (code >= 0) break;
            }
            if (code >= 0) break;
        }
        return std::to_string(code);
    }
    if (expected_t == WarpType::GERMAN_STRING) return pv.sval;
    if (is_float(expected_t)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.17g", is_float(pv.dtype) ? pv.dval : static_cast<double>(pv.ival));
        return std::string(buf);
    }
    return std::to_string(pv.ival);
}

// Convert a single cell from ResultTable into a literal AST node (for scalar/IN subquery rewriting)
ExprAstPtr result_cell_to_lit(const ResultColumn& col, int64_t row) {
    auto n = std::make_shared<ExprAst>();
    if (col.nullable && static_cast<size_t>(row) < col.valid.size() && col.valid[static_cast<size_t>(row)] == 0) {
        n->kind = ExprAst::Kind::LitNull;
        return n;
    }
    switch (col.dtype) {
        case WarpType::INT32: {
            n->kind = ExprAst::Kind::LitInt;
            n->ival = reinterpret_cast<const int32_t*>(col.data.data())[row];
            return n;
        }
        case WarpType::INT64: {
            n->kind = ExprAst::Kind::LitInt;
            n->ival = reinterpret_cast<const int64_t*>(col.data.data())[row];
            return n;
        }
        case WarpType::FLOAT32: {
            n->kind = ExprAst::Kind::LitFloat;
            n->dval = reinterpret_cast<const float*>(col.data.data())[row];
            return n;
        }
        case WarpType::FLOAT64: {
            n->kind = ExprAst::Kind::LitFloat;
            n->dval = reinterpret_cast<const double*>(col.data.data())[row];
            return n;
        }
        case WarpType::BOOL: {
            n->kind = ExprAst::Kind::LitBool;
            n->bval = col.data[static_cast<size_t>(row)] != 0;
            return n;
        }
        case WarpType::DATE32: {
            n->kind = ExprAst::Kind::LitDate;
            n->ival = reinterpret_cast<const int32_t*>(col.data.data())[row];
            n->sval = format_date_literal(static_cast<int32_t>(n->ival));
            return n;
        }
        case WarpType::DICT_STRING: {
            n->kind = ExprAst::Kind::LitString;
            int32_t code = reinterpret_cast<const int32_t*>(col.data.data())[row];
            if (code >= 0 && static_cast<size_t>(code) < col.dict_values.size()) n->sval = col.dict_values[static_cast<size_t>(code)];
            return n;
        }
        case WarpType::GERMAN_STRING: {
            n->kind = ExprAst::Kind::LitString;
            const auto& gs = reinterpret_cast<const GermanString*>(col.data.data())[row];
            n->sval = gs_decode(gs, col.blob.data());
            return n;
        }
    }
    return n;
}

}  // namespace

class PersistentWorker {
public:
    explicit PersistentWorker(const std::vector<std::string>& cmd) {
        int p_in[2], p_out[2];
        if (::pipe(p_in) != 0) throw std::runtime_error("pipe(in) failed");
        if (::pipe(p_out) != 0) { ::close(p_in[0]); ::close(p_in[1]); throw std::runtime_error("pipe(out) failed"); }

        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, p_in[0], 0);
        posix_spawn_file_actions_adddup2(&actions, p_out[1], 1);
        posix_spawn_file_actions_addclose(&actions, p_in[0]);
        posix_spawn_file_actions_addclose(&actions, p_in[1]);
        posix_spawn_file_actions_addclose(&actions, p_out[0]);
        posix_spawn_file_actions_addclose(&actions, p_out[1]);

        std::vector<char*> argv;
        argv.reserve(cmd.size() + 1);
        for (const auto& a : cmd) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);

        int rc = ::posix_spawn(&pid_, cmd[0].c_str(), &actions, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        ::close(p_in[0]);
        ::close(p_out[1]);

        if (rc != 0) {
            ::close(p_in[1]);
            ::close(p_out[0]);
            throw std::runtime_error(std::string("posix_spawn persistent worker failed: ") + std::strerror(rc));
        }
        in_f_ = ::fdopen(p_in[1], "w");
        out_f_ = ::fdopen(p_out[0], "r");
    }

    ~PersistentWorker() { close(); }

    void request(const std::string& line) {
        std::fputs(line.c_str(), in_f_);
        std::fputc('\n', in_f_);
        std::fflush(in_f_);
        char resp[64] = {};
        if (!std::fgets(resp, sizeof(resp), out_f_) || std::strncmp(resp, "OK", 2) != 0) {
            throw std::runtime_error("WarpDB persistent worker returned error");
        }
    }

    void close() {
        if (in_f_) {
            std::fputs("QUIT\n", in_f_);
            std::fflush(in_f_);
            std::fclose(in_f_);
            in_f_ = nullptr;
        }
        if (out_f_) {
            std::fclose(out_f_);
            out_f_ = nullptr;
        }
        if (pid_ > 0) {
            int st = 0;
            ::waitpid(pid_, &st, 0);
            pid_ = -1;
        }
    }

private:
    pid_t pid_ = -1;
    FILE* in_f_ = nullptr;
    FILE* out_f_ = nullptr;
};

Session::Session(
    const std::string& db_dir,
    const std::string& backend,
    const std::string& cache_dir,
    int32_t threads,
    bool persistent_workers,
    size_t max_workers)
    : max_workers_(max_workers > 0 ? max_workers : 1), threads_(threads), persistent_workers_(persistent_workers) {
    if (db_dir.empty()) {
        db_dir_ = make_temp_dir("warpdb_db_");
        owns_tmp_db_ = true;
    } else {
        db_dir_ = db_dir;
        ensure_dir(db_dir_);
    }
    cache_dir_ = cache_dir.empty() ? (db_dir_ + "/_cache") : cache_dir;
    ensure_dir(cache_dir_);
    backend_ = backend.empty() ? pick_default_backend() : to_lower(backend);

    // Auto-discover existing tables inside db_dir
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(db_dir_, ec)) {
        if (!entry.is_directory()) continue;
        std::string nm = entry.path().filename().string();
        if (nm.empty() || nm[0] == '_') continue;
        std::string mpath = entry.path().string() + "/table.meta.json";
        if (std::filesystem::exists(mpath, ec)) {
            auto tm = open_table_meta(entry.path().string());
            tables_[to_lower(tm->name)] = tm;
        }
    }
}

Session::~Session() {
    close_workers();
    if (owns_tmp_db_) remove_dir_quiet(db_dir_);
}

void Session::close_workers() {
    workers_.clear();
}

std::string Session::resolve_compiler(const std::string& backend) const {
    std::string b = to_lower(backend);
    if (b == "ftlc") {
        if (const char* e = std::getenv("WARPDB_FTLC_BIN")) {
            if (::access(e, X_OK) == 0) return e;
        }
        if (const char* e = std::getenv("FTLC")) {
            if (::access(e, X_OK) == 0) return e;
        }
        if (const char* h = std::getenv("HOME")) {
            std::string hb = std::string(h) + "/.ftlc/bin/ftlc";
            if (::access(hb.c_str(), X_OK) == 0) return hb;
        }
        std::string f = find_in_path("ftlc");
        if (!f.empty()) return f;
        throw std::runtime_error("FTLC binary not found in $WARPDB_FTLC_BIN, ~/.ftlc/bin/ftlc, or PATH");
    }
    if (b == "clang" || b == "clang++") {
        std::string f = find_in_path("clang++");
        if (!f.empty()) return f;
        throw std::runtime_error("clang++ not found in PATH");
    }
    if (b == "gcc" || b == "g++") {
        std::string f = find_in_path("g++");
        if (!f.empty()) return f;
        throw std::runtime_error("g++ not found in PATH");
    }
    throw std::runtime_error("Unsupported compiler backend: " + backend);
}

std::string Session::pick_default_backend() const {
    for (const char* b : {"ftlc", "clang", "gcc"}) {
        try { resolve_compiler(b); return b; } catch (...) {}
    }
    throw std::runtime_error("No supported C++ compiler found (ftlc, clang++, g++)");
}

void Session::register_table_dir(const std::string& name, const std::string& dir_path) {
    auto tm = open_table_meta(dir_path, name);
    tables_[to_lower(name)] = tm;
}

void Session::register_cpp_udf(
    const std::string& name,
    const std::vector<std::pair<std::string, WarpType>>& args,
    WarpType ret_type,
    const std::string& body,
    const std::string& helpers) {
    auto spec = std::make_shared<UdfSpec>();
    spec->name = to_lower(name);
    spec->cpp_fn_name = "warp_udf_" + spec->name;
    spec->args = args;
    spec->ret_type = ret_type;
    spec->body = body;
    spec->helpers = helpers;
    udfs_[spec->name] = spec;
}

Session::CompileArtifact Session::compile_cpp(
    const std::string& cpp_src,
    const std::string& backend,
    bool use_cache,
    bool emit_facts,
    const std::string& explicit_out_path) {
    std::string b = to_lower(backend.empty() ? backend_ : backend);
    if (b == "clang++") b = "clang";
    else if (b == "g++") b = "gcc";
    std::string comp_bin = resolve_compiler(b);

    std::string key = hash_hex_128(b + "|" + comp_bin + "|" + cpp_src);
    std::string src_path = cache_dir_ + "/q_" + key + ".cpp";
    std::string bin_path = explicit_out_path.empty() ? (cache_dir_ + "/q_" + key + "_" + b + ".bin") : explicit_out_path;
    std::string facts_path = cache_dir_ + "/q_" + key + "_" + b + ".facts.json";

    struct stat bst{};
    if (use_cache && explicit_out_path.empty() && ::stat(bin_path.c_str(), &bst) == 0 && S_ISREG(bst.st_mode)) {
        std::string fjson;
        if (emit_facts && b == "ftlc") {
            try { fjson = read_file_text(facts_path); } catch (...) {}
        }
        if (!emit_facts || !fjson.empty() || b != "ftlc") {
            CompileArtifact art;
            art.binary_path = bin_path;
            art.source_path = src_path;
            art.backend = b;
            art.compile_ms = 0.0;
            art.cache_hit = true;
            art.binary_bytes = static_cast<int64_t>(bst.st_size);
            art.facts_json = std::move(fjson);
            return art;
        }
    }

    {
        std::ofstream ofs(src_path, std::ios::binary);
        ofs << cpp_src;
    }

    std::vector<std::string> cmd;
    if (b == "ftlc") {
        cmd = {comp_bin, "-std=c++23", "-O3", "--diagnostics-format=json"};
        if (emit_facts) cmd.push_back("--facts=" + facts_path);
        cmd.push_back(src_path);
        cmd.push_back("-o");
        cmd.push_back(bin_path);
    } else {
        cmd = {comp_bin, "-std=c++20", "-O3", "-pthread", src_path, "-o", bin_path};
    }

    auto t0 = std::chrono::steady_clock::now();
    SpawnResult sr = posix_spawn_capture(cmd, false);
    double c_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    if (sr.exit_code != 0) {
        std::string djson = "[";
        if (b == "ftlc") {
            std::istringstream iss(sr.stderr_str);
            std::string ln;
            bool first = true;
            while (std::getline(iss, ln)) {
                size_t s0 = ln.find_first_not_of(" \t\r\n");
                size_t s1 = ln.find_last_not_of(" \t\r\n");
                if (s0 != std::string::npos && ln[s0] == '{' && ln[s1] == '}') {
                    if (!first) djson += ",";
                    first = false;
                    djson += ln.substr(s0, s1 - s0 + 1);
                }
            }
        }
        djson += "]";
        throw CompileError("WarpDB compilation failed (" + b + ", exit " + std::to_string(sr.exit_code) + "):\n" + sr.stderr_str, djson);
    }

    ::stat(bin_path.c_str(), &bst);
    CompileArtifact art;
    art.binary_path = bin_path;
    art.source_path = src_path;
    art.backend = b;
    art.compile_ms = c_ms;
    art.cache_hit = false;
    art.binary_bytes = static_cast<int64_t>(bst.st_size);
    if (emit_facts && b == "ftlc") {
        try { art.facts_json = read_file_text(facts_path); } catch (...) {}
    }
    return art;
}

PersistentWorker* Session::get_or_start_worker(const QueryPlan& plan, const CompileArtifact& art) {
    std::ostringstream kos;
    kos << art.binary_path << "|" << plan.probe_table->path << "|" << plan.probe_table->num_rows;
    for (const auto& j : plan.joins) kos << "|" << j.build_table->path << "|" << j.build_table->num_rows;
    std::string key = kos.str();

    for (auto it = workers_.begin(); it != workers_.end(); ++it) {
        if (it->key == key) {
            workers_.splice(workers_.end(), workers_, it);
            return it->worker.get();
        }
    }
    while (workers_.size() >= max_workers_) {
        workers_.pop_front();
    }

    std::vector<std::string> cmd = {
        art.binary_path,
        "--serve",
        "--t0", plan.probe_table->path,
        "--t0-rows", std::to_string(plan.probe_table->num_rows),
    };
    for (size_t j = 0; j < plan.joins.size(); ++j) {
        std::string s = std::to_string(j + 1);
        cmd.push_back("--t" + s);
        cmd.push_back(plan.joins[j].build_table->path);
        cmd.push_back("--t" + s + "-rows");
        cmd.push_back(std::to_string(plan.joins[j].build_table->num_rows));
    }
    workers_.push_back({key, std::make_unique<PersistentWorker>(cmd)});
    return workers_.back().worker.get();
}

ExprAstPtr Session::resolve_subqueries_in_expr(
    const ExprAstPtr& expr,
    const ExecOptions& opts,
    std::unordered_map<std::string, std::shared_ptr<TableMeta>>& scope_tables) {
    if (!expr) return nullptr;
    if (expr->kind == ExprAst::Kind::ScalarSubquery) {
        ExecOptions sub_opts = opts;
        sub_opts.use_worker = 0;
        auto sr = execute_query_stmt(*expr->subquery, sub_opts, scope_tables);
        if (sr.table.num_rows == 0 || sr.table.columns.empty()) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitNull;
            return n;
        }
        return result_cell_to_lit(sr.table.columns[0], 0);
    }
    if (expr->kind == ExprAst::Kind::ExistsSubquery) {
        ExecOptions sub_opts = opts;
        sub_opts.use_worker = 0;
        auto sr = execute_query_stmt(*expr->subquery, sub_opts, scope_tables);
        bool exists = sr.table.num_rows > 0;
        auto n = std::make_shared<ExprAst>();
        n->kind = ExprAst::Kind::LitBool;
        n->bval = expr->negated ? !exists : exists;
        return n;
    }
    if (expr->kind == ExprAst::Kind::InSubquery) {
        ExecOptions sub_opts = opts;
        sub_opts.use_worker = 0;
        auto sr = execute_query_stmt(*expr->subquery, sub_opts, scope_tables);
        auto n = std::make_shared<ExprAst>();
        n->kind = ExprAst::Kind::InList;
        n->negated = expr->negated;
        n->left = resolve_subqueries_in_expr(expr->left, opts, scope_tables);
        if (!sr.table.columns.empty()) {
            for (int64_t r = 0; r < sr.table.num_rows; ++r) {
                n->args.push_back(result_cell_to_lit(sr.table.columns[0], r));
            }
        }
        return n;
    }
    auto copy = std::make_shared<ExprAst>(*expr);
    copy->left = resolve_subqueries_in_expr(expr->left, opts, scope_tables);
    copy->right = resolve_subqueries_in_expr(expr->right, opts, scope_tables);
    copy->third = resolve_subqueries_in_expr(expr->third, opts, scope_tables);
    for (auto& a : copy->args) a = resolve_subqueries_in_expr(a, opts, scope_tables);
    for (auto& wt : copy->whens) {
        wt.first = resolve_subqueries_in_expr(wt.first, opts, scope_tables);
        wt.second = resolve_subqueries_in_expr(wt.second, opts, scope_tables);
    }
    return copy;
}

ExecResult Session::execute_select_stmt(
    const SelectStmt& stmt,
    const ExecOptions& opts,
    std::unordered_map<std::string, std::shared_ptr<TableMeta>>& scope_tables) {
    // Copy SelectStmt so derived tables & non-correlated subqueries can be materialized cleanly
    SelectStmt resolved = stmt;
    double extra_compile_ms = 0.0;
    std::vector<std::string> temp_dirs;

    auto materialize_source = [&](TableSourceAst& ts) {
        if (!ts.subquery) return;
        ExecOptions sub_opts = opts;
        sub_opts.use_worker = 0;
        auto sr = execute_query_stmt(*ts.subquery, sub_opts, scope_tables);
        extra_compile_ms += sr.stats.compile_ms;
        std::string tname = "_sub_" + std::to_string(++tmp_seq_);
        std::string tdir = db_dir_ + "/" + tname;
        temp_dirs.push_back(tdir);
        scope_tables[tname] = write_result_as_table(sr.table, tdir, tname);
        ts.table_name = tname;
        ts.subquery.reset();
    };

    if (!resolved.has_from) {
        // Synthesize 1-row dummy table for table-less SELECT (e.g. SELECT 1 + 2)
        ResultTable dummy;
        dummy.num_rows = 1;
        ResultColumn dc; dc.name = "_one"; dc.dtype = WarpType::INT32; dc.data.resize(4, 0);
        dummy.columns.push_back(std::move(dc));
        std::string tname = "_dual_" + std::to_string(++tmp_seq_);
        std::string tdir = db_dir_ + "/" + tname;
        temp_dirs.push_back(tdir);
        scope_tables[tname] = write_result_as_table(dummy, tdir, tname);
        resolved.has_from = true;
        resolved.from.table_name = tname;
        resolved.from.alias = tname;
    } else {
        materialize_source(resolved.from);
        for (auto& j : resolved.joins) materialize_source(j.right);
    }

    // Resolve scalar / IN / EXISTS subqueries in WHERE, HAVING, SELECT
    resolved.where_expr = resolve_subqueries_in_expr(resolved.where_expr, opts, scope_tables);
    resolved.having_expr = resolve_subqueries_in_expr(resolved.having_expr, opts, scope_tables);
    for (auto& it : resolved.items) it.expr = resolve_subqueries_in_expr(it.expr, opts, scope_tables);

    auto t_ppc0 = std::chrono::steady_clock::now();
    SQLPlanner planner(scope_tables, udfs_);
    QueryPlan plan = planner.plan_select(resolved, opts.params);
    std::string cpp_src = generate_query_cpp(plan, false);
    double ppc_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_ppc0).count();

    std::string b = opts.backend.empty() ? backend_ : opts.backend;
    CompileArtifact art = compile_cpp(cpp_src, b, opts.use_cache, opts.emit_facts);

    int32_t th = (opts.threads > 0) ? opts.threads : threads_;
    bool use_w = (opts.use_worker >= 0 ? (opts.use_worker != 0) : persistent_workers_) && opts.use_cache && temp_dirs.empty();

    std::string run_tmp = make_temp_dir("warpdb_run_");
    std::string out_dir = run_tmp + "/out";
    ensure_dir(out_dir);

    std::string rg_path;
    if (plan.zone_maps.pruned_row_groups > 0) {
        rg_path = run_tmp + "/active_rgs.bin";
        FILE* rf = std::fopen(rg_path.c_str(), "wb");
        if (rf) {
            if (!plan.zone_maps.active_rg_indices.empty()) {
                std::fwrite(plan.zone_maps.active_rg_indices.data(), sizeof(int32_t), plan.zone_maps.active_rg_indices.size(), rf);
            }
            std::fclose(rf);
        }
    }

    std::vector<std::pair<int32_t, std::string>> param_cli;
    for (const auto& kv : plan.params) {
        auto pit = opts.params.find(kv.first);
        if (pit == opts.params.end()) {
            remove_dir_quiet(run_tmp);
            for (const auto& td : temp_dirs) remove_dir_quiet(td);
            throw std::runtime_error("Missing parameter binding for $" + std::to_string(kv.first));
        }
        param_cli.emplace_back(kv.first, format_param_str(pit->second, kv.second, plan));
    }

    double wall_ms = 0.0;
    try {
        if (use_w) {
            std::ostringstream req;
            req << out_dir << "\t" << (rg_path.empty() ? "-" : rg_path) << "\t" << th;
            for (const auto& pv : param_cli) req << "\t" << pv.second;
            auto t0 = std::chrono::steady_clock::now();
            PersistentWorker* w = get_or_start_worker(plan, art);
            w->request(req.str());
            wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        } else {
            std::vector<std::string> cmd = {
                art.binary_path,
                "--t0", plan.probe_table->path,
                "--t0-rows", std::to_string(plan.probe_table->num_rows),
                "--out-dir", out_dir,
            };
            for (size_t j = 0; j < plan.joins.size(); ++j) {
                std::string s = std::to_string(j + 1);
                cmd.push_back("--t" + s);
                cmd.push_back(plan.joins[j].build_table->path);
                cmd.push_back("--t" + s + "-rows");
                cmd.push_back(std::to_string(plan.joins[j].build_table->num_rows));
            }
            if (th > 0) { cmd.push_back("--threads"); cmd.push_back(std::to_string(th)); }
            if (!rg_path.empty()) { cmd.push_back("--rg-file"); cmd.push_back(rg_path); }
            for (const auto& pv : param_cli) { cmd.push_back("--p" + std::to_string(pv.first)); cmd.push_back(pv.second); }

            auto t0 = std::chrono::steady_clock::now();
            SpawnResult sr = posix_spawn_capture(cmd, false);
            wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (sr.exit_code != 0) {
                throw std::runtime_error("WarpDB binary failed (exit " + std::to_string(sr.exit_code) + "): " + sr.stderr_str);
            }
        }
    } catch (...) {
        remove_dir_quiet(run_tmp);
        for (const auto& td : temp_dirs) remove_dir_quiet(td);
        throw;
    }

    double exec_ms = 0.0;
    ResultTable rt = read_result_dir(out_dir, plan, exec_ms);
    remove_dir_quiet(run_tmp);
    for (const auto& td : temp_dirs) remove_dir_quiet(td);

    ExecResult er;
    er.table = std::move(rt);
    er.stats.backend = art.backend;
    er.stats.parse_plan_codegen_ms = ppc_ms;
    er.stats.compile_ms = art.compile_ms + extra_compile_ms;
    er.stats.exec_ms = exec_ms;
    er.stats.wall_exec_ms = wall_ms;
    er.stats.cache_hit = art.cache_hit;
    er.stats.binary_bytes = art.binary_bytes;
    er.stats.rows_returned = er.table.num_rows;
    er.stats.row_groups_total = plan.zone_maps.total_row_groups;
    er.stats.row_groups_scanned = plan.zone_maps.active_row_groups;
    er.stats.row_groups_pruned = plan.zone_maps.pruned_row_groups;
    er.stats.use_radix_agg = plan.use_radix_agg;
    er.stats.facts_json = art.facts_json;
    return er;
}

static ResultTable concat_results(const std::vector<ResultTable>& parts) {
    if (parts.empty()) return {};
    ResultTable out;
    size_t ncols = parts[0].columns.size();
    out.columns.resize(ncols);
    for (size_t c = 0; c < ncols; ++c) {
        out.columns[c].name = parts[0].columns[c].name;
        out.columns[c].dtype = parts[0].columns[c].dtype;
        // Promote dtype across branches if needed (e.g. DICT_STRING + GERMAN_STRING -> GERMAN_STRING, INT32 + INT64 -> INT64)
        for (size_t p = 1; p < parts.size(); ++p) {
            if (parts[p].columns[c].dtype != out.columns[c].dtype) {
                out.columns[c].dtype = promote_numeric(out.columns[c].dtype, parts[p].columns[c].dtype);
            }
            if (parts[p].columns[c].nullable) out.columns[c].nullable = true;
        }
        if (parts[0].columns[c].nullable) out.columns[c].nullable = true;
        if (out.columns[c].dtype == WarpType::DICT_STRING) {
            // Convert dict_string UNIONs cleanly to GERMAN_STRING so differing dictionaries never collide
            out.columns[c].dtype = WarpType::GERMAN_STRING;
        }
    }
    for (const auto& pt : parts) {
        out.num_rows += pt.num_rows;
        for (size_t c = 0; c < ncols; ++c) {
            const auto& sc = pt.columns[c];
            auto& dc = out.columns[c];
            if (dc.nullable) {
                if (sc.nullable && !sc.valid.empty()) dc.valid.insert(dc.valid.end(), sc.valid.begin(), sc.valid.end());
                else dc.valid.insert(dc.valid.end(), static_cast<size_t>(pt.num_rows), uint8_t(1));
            }
            if (dc.dtype == WarpType::GERMAN_STRING) {
                for (int64_t r = 0; r < pt.num_rows; ++r) {
                    std::string sv;
                    if (sc.dtype == WarpType::GERMAN_STRING) {
                        sv = gs_decode(reinterpret_cast<const GermanString*>(sc.data.data())[r], sc.blob.data());
                    } else if (sc.dtype == WarpType::DICT_STRING) {
                        int32_t code = reinterpret_cast<const int32_t*>(sc.data.data())[r];
                        if (code >= 0 && static_cast<size_t>(code) < sc.dict_values.size()) sv = sc.dict_values[static_cast<size_t>(code)];
                    }
                    GermanString gs = gs_encode(sv, dc.blob);
                    const uint8_t* gp = reinterpret_cast<const uint8_t*>(&gs);
                    dc.data.insert(dc.data.end(), gp, gp + sizeof(GermanString));
                }
            } else if (sc.dtype == dc.dtype) {
                dc.data.insert(dc.data.end(), sc.data.begin(), sc.data.end());
            } else {
                // Numeric upcast
                size_t dst_sz = warp_type_itemsize(dc.dtype);
                size_t old_sz = dc.data.size();
                dc.data.resize(old_sz + static_cast<size_t>(pt.num_rows) * dst_sz);
                for (int64_t r = 0; r < pt.num_rows; ++r) {
                    double dv = 0.0;
                    int64_t iv = 0;
                    if (sc.dtype == WarpType::INT32) { iv = reinterpret_cast<const int32_t*>(sc.data.data())[r]; dv = static_cast<double>(iv); }
                    else if (sc.dtype == WarpType::INT64) { iv = reinterpret_cast<const int64_t*>(sc.data.data())[r]; dv = static_cast<double>(iv); }
                    else if (sc.dtype == WarpType::FLOAT32) { dv = reinterpret_cast<const float*>(sc.data.data())[r]; iv = static_cast<int64_t>(dv); }
                    else if (sc.dtype == WarpType::FLOAT64) { dv = reinterpret_cast<const double*>(sc.data.data())[r]; iv = static_cast<int64_t>(dv); }
                    else if (sc.dtype == WarpType::BOOL) { iv = sc.data[static_cast<size_t>(r)]; dv = static_cast<double>(iv); }
                    uint8_t* dst = dc.data.data() + old_sz + static_cast<size_t>(r) * dst_sz;
                    if (dc.dtype == WarpType::INT64) std::memcpy(dst, &iv, 8);
                    else if (dc.dtype == WarpType::FLOAT64) std::memcpy(dst, &dv, 8);
                    else if (dc.dtype == WarpType::FLOAT32) { float fv = static_cast<float>(dv); std::memcpy(dst, &fv, 4); }
                }
            }
        }
    }
    return out;
}

ExecResult Session::execute_query_stmt(
    const QueryStmt& qstmt,
    const ExecOptions& opts,
    std::unordered_map<std::string, std::shared_ptr<TableMeta>>& scope_tables) {
    std::vector<std::string> cte_dirs;
    double cte_compile_ms = 0.0;
    auto local_tables = scope_tables;

    try {
        for (const auto& cte : qstmt.ctes) {
            ExecOptions sub_opts = opts;
            sub_opts.use_worker = 0;
            auto cr = execute_query_stmt(*cte.query, sub_opts, local_tables);
            cte_compile_ms += cr.stats.compile_ms;
            std::string cdir = db_dir_ + "/_cte_" + to_lower(cte.name) + "_" + std::to_string(++tmp_seq_);
            cte_dirs.push_back(cdir);
            local_tables[to_lower(cte.name)] = write_result_as_table(cr.table, cdir, cte.name);
        }

        if (qstmt.branches.size() == 1) {
            auto er = execute_select_stmt(*qstmt.branches[0], opts, local_tables);
            er.stats.compile_ms += cte_compile_ms;
            for (const auto& d : cte_dirs) remove_dir_quiet(d);
            return er;
        }

        // UNION / UNION ALL across branches
        std::vector<ResultTable> parts;
        double sum_compile = cte_compile_ms;
        double sum_exec = 0.0;
        double sum_wall = 0.0;
        bool need_distinct = false;
        for (bool ua : qstmt.union_all) if (!ua) need_distinct = true;
        for (const auto& br : qstmt.branches) {
            ExecOptions bopts = opts;
            bopts.use_worker = 0;
            auto r = execute_select_stmt(*br, bopts, local_tables);
            sum_compile += r.stats.compile_ms;
            sum_exec += r.stats.exec_ms;
            sum_wall += r.stats.wall_exec_ms;
            parts.push_back(std::move(r.table));
        }
        ResultTable combined = concat_results(parts);
        if (need_distinct || !qstmt.outer_order_by.empty() || qstmt.outer_limit.has_value() || qstmt.outer_offset > 0) {
            std::string udir = db_dir_ + "/_union_" + std::to_string(++tmp_seq_);
            cte_dirs.push_back(udir);
            std::string uname = "_union_tmp";
            local_tables[uname] = write_result_as_table(combined, udir, uname);
            SelectStmt wrap;
            wrap.distinct = need_distinct;
            wrap.has_from = true;
            wrap.from.table_name = uname;
            wrap.from.alias = uname;
            auto st = std::make_shared<ExprAst>();
            st->kind = ExprAst::Kind::Star;
            wrap.items.push_back({st, ""});
            wrap.order_by = qstmt.outer_order_by;
            wrap.limit = qstmt.outer_limit;
            wrap.offset = qstmt.outer_offset;
            ExecOptions wopts = opts;
            wopts.use_worker = 0;
            auto fr = execute_select_stmt(wrap, wopts, local_tables);
            fr.stats.compile_ms += sum_compile;
            fr.stats.exec_ms += sum_exec;
            fr.stats.wall_exec_ms += sum_wall;
            for (const auto& d : cte_dirs) remove_dir_quiet(d);
            return fr;
        }
        for (const auto& d : cte_dirs) remove_dir_quiet(d);
        ExecResult er;
        er.table = std::move(combined);
        er.stats.backend = opts.backend.empty() ? backend_ : opts.backend;
        er.stats.compile_ms = sum_compile;
        er.stats.exec_ms = sum_exec;
        er.stats.wall_exec_ms = sum_wall;
        er.stats.rows_returned = er.table.num_rows;
        return er;
    } catch (...) {
        for (const auto& d : cte_dirs) remove_dir_quiet(d);
        throw;
    }
}

ExecResult Session::execute(const std::string& sql, const ExecOptions& opts) {
    auto t_parse0 = std::chrono::steady_clock::now();
    ParsedStmt parsed = parse_sql(sql);
    double parse_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_parse0).count();

    if (parsed.kind == ParsedStmt::Kind::CreateUdf) {
        std::vector<std::pair<std::string, WarpType>> args;
        for (const auto& kv : parsed.udf.args) args.emplace_back(kv.first, sql_type_to_warp(kv.second));
        register_cpp_udf(parsed.udf.name, args, sql_type_to_warp(parsed.udf.ret_type), parsed.udf.body);
        ExecResult er;
        er.table.num_rows = 1;
        ResultColumn rc;
        rc.name = "status";
        rc.dtype = WarpType::GERMAN_STRING;
        GermanString gs = gs_encode("registered_udf:" + to_lower(parsed.udf.name), rc.blob);
        const uint8_t* gp = reinterpret_cast<const uint8_t*>(&gs);
        rc.data.assign(gp, gp + sizeof(GermanString));
        er.table.columns.push_back(std::move(rc));
        er.stats.backend = opts.backend.empty() ? backend_ : opts.backend;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::Explain || parsed.kind == ParsedStmt::Kind::ExplainAnalyze) {
        auto local_tables = tables_;
        if (parsed.kind == ParsedStmt::Kind::ExplainAnalyze) {
            ExecOptions aopts = opts;
            aopts.emit_facts = true;
            auto er = execute_query_stmt(*parsed.query, aopts, local_tables);
            SQLPlanner planner(tables_, udfs_);
            std::string txt;
            if (parsed.query->branches.size() == 1 && parsed.query->ctes.empty() && parsed.query->branches[0]->has_from && !parsed.query->branches[0]->from.subquery) {
                QueryPlan plan = planner.plan_select(*parsed.query->branches[0], opts.params);
                txt = format_explain_plan(plan);
            } else {
                txt = "WarpDB Physical Execution Plan\n  Zone Maps: multi-stage query\n";
            }
            std::ostringstream oss;
            oss << txt << "Execution Telemetry (EXPLAIN ANALYZE)\n"
                << "  Backend: " << er.stats.backend
                << " | Parse+Plan+Codegen: " << er.stats.parse_plan_codegen_ms << " ms"
                << " | Compile: " << er.stats.compile_ms << " ms (cache_hit=" << (er.stats.cache_hit ? "true" : "false") << ")"
                << " | Exec: " << er.stats.exec_ms << " ms (wall=" << er.stats.wall_exec_ms << " ms)"
                << " | Binary: " << (static_cast<double>(er.stats.binary_bytes) / 1024.0) << " KB\n";
            if (!er.stats.facts_json.empty()) {
                try {
                    JsonValue fj = parse_json(er.stats.facts_json);
                    if (fj.has("functions") && fj.at("functions").is_array()) {
                        int user_fns = 0; int64_t tb = 0, ib = 0, ia = 0, sp = 0;
                        for (const auto& fn : fj.at("functions").arr) {
                            if (fn.has("runtime") && fn.at("runtime").bval) continue;
                            ++user_fns;
                            if (fn.has("code_bytes")) tb += fn.at("code_bytes").as_int();
                            if (fn.has("ir_before")) ib += fn.at("ir_before").as_int();
                            if (fn.has("ir_after")) ia += fn.at("ir_after").as_int();
                            if (fn.has("spill_slots")) sp += fn.at("spill_slots").as_int();
                        }
                        oss << "  FTLC --facts: user_fns=" << user_fns << ", ir=" << ib << "->" << ia
                            << ", code_bytes=" << tb << ", spill_slots=" << sp << "\n";
                    }
                } catch (...) {}
            }
            ExecResult out_er;
            out_er.stats = er.stats;
            out_er.table.num_rows = 1;
            ResultColumn rc; rc.name = "explain_plan"; rc.dtype = WarpType::GERMAN_STRING;
            GermanString gs = gs_encode(oss.str(), rc.blob);
            const uint8_t* gp = reinterpret_cast<const uint8_t*>(&gs);
            rc.data.assign(gp, gp + sizeof(GermanString));
            out_er.table.columns.push_back(std::move(rc));
            return out_er;
        } else {
            SQLPlanner planner(tables_, udfs_);
            QueryPlan plan = planner.plan_select(*parsed.query->branches[0], opts.params);
            std::string txt = format_explain_plan(plan);
            ExecResult out_er;
            out_er.stats.backend = opts.backend.empty() ? backend_ : opts.backend;
            out_er.stats.row_groups_total = plan.zone_maps.total_row_groups;
            out_er.stats.row_groups_scanned = plan.zone_maps.active_row_groups;
            out_er.stats.row_groups_pruned = plan.zone_maps.pruned_row_groups;
            out_er.stats.rows_returned = 1;
            out_er.table.num_rows = 1;
            ResultColumn rc; rc.name = "explain_plan"; rc.dtype = WarpType::GERMAN_STRING;
            GermanString gs = gs_encode(txt, rc.blob);
            const uint8_t* gp = reinterpret_cast<const uint8_t*>(&gs);
            rc.data.assign(gp, gp + sizeof(GermanString));
            out_er.table.columns.push_back(std::move(rc));
            return out_er;
        }
    }

    auto local_tables = tables_;
    auto er = execute_query_stmt(*parsed.query, opts, local_tables);
    er.stats.parse_plan_codegen_ms += parse_ms;
    return er;
}

std::string Session::generate_cpp_for_sql(
    const std::string& sql,
    bool bake_table_paths,
    const std::map<int32_t, ParamValue>& params) {
    ParsedStmt parsed = parse_sql(sql);
    if (parsed.kind != ParsedStmt::Kind::Query || parsed.query->branches.empty()) {
        throw std::runtime_error("generate_cpp_for_sql expects a SELECT query");
    }
    SQLPlanner planner(tables_, udfs_);
    QueryPlan plan = planner.plan_select(*parsed.query->branches[0], params);
    return generate_query_cpp(plan, bake_table_paths);
}

int64_t Session::compile_standalone(
    const std::string& sql,
    const std::string& output_binary_path,
    const std::string& backend,
    bool bake_table_paths) {
    std::string cpp_src = generate_cpp_for_sql(sql, bake_table_paths);
    CompileArtifact art = compile_cpp(cpp_src, backend, false, false, output_binary_path);
    return art.binary_bytes;
}

std::pair<bool, std::string> Session::verify_diff_opt(const std::string& source_path, const std::vector<std::string>& run_args) {
    std::string comp = resolve_compiler("ftlc");
    std::vector<std::string> cmd = {comp, "-std=c++23", "--diff-opt", source_path, "--"};
    for (const auto& a : run_args) cmd.push_back(a);
    SpawnResult sr = posix_spawn_capture(cmd, true);
    return {sr.exit_code == 0, sr.stdout_str + sr.stderr_str};
}

}  // namespace warpdb
