#pragma once

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <set>
#include <signal.h>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "warpdb/codegen.hpp"
#include "warpdb/csv_io.hpp"
#include "warpdb/json_io.hpp"
#include "warpdb/json_mini.hpp"
#include "warpdb/parquet_io.hpp"
#include "warpdb/parser.hpp"
#include "warpdb/planner.hpp"
#include "warpdb/runtime.hpp"
#include "warpdb/v4_storage.hpp"

extern char** environ;

namespace warpdb {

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

    // Returns true if worker wrote result into pre-mapped SHM slab ("OK_SHM"), false if written to out_dir ("OK")
    bool request(const std::string& line) {
        std::fputs(line.c_str(), in_f_);
        std::fputc('\n', in_f_);
        std::fflush(in_f_);
        char resp[128] = {};
        if (!std::fgets(resp, sizeof(resp), out_f_)) {
            throw std::runtime_error("WarpDB persistent worker returned error");
        }
        if (std::strncmp(resp, "CANCELLED", 9) == 0) {
            throw std::runtime_error("Query cancelled");
        }
        if (std::strncmp(resp, "OK_SHM", 6) == 0) {
            return true;
        }
        if (std::strncmp(resp, "OK", 2) == 0) {
            return false;
        }
        throw std::runtime_error("WarpDB persistent worker returned error");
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

namespace runtime_detail {

struct ConstVal {
    __int128 i128val = 0;
    int64_t ival = 0;
    double dval = 0.0;
    std::string sval;
    WarpType dtype = WarpType::INT64;
    int32_t dec_prec = 0;
    int32_t dec_scale = 0;
    bool bval = false;
    bool is_null = false;
};

double cv_as_double(const ConstVal& v);
int64_t cv_as_int64(const ConstVal& v);
std::string cv_as_string(const ConstVal& v);
bool eval_const_expr(const ExprAstPtr& e, const std::map<int32_t, ParamValue>& params, ConstVal& out);
ResultColumn const_val_to_column(const std::string& name, const ConstVal& cv);
bool slice_disk_column(
    const TableMeta& tm,
    const ColumnMeta& cm,
    int64_t start_row,
    int64_t count,
    const std::string& out_name,
    ResultColumn& rc);
bool slice_shm_column(
    const uint8_t* shm_base,
    size_t shm_len,
    const ColumnMeta& cm,
    int64_t start_row,
    int64_t count,
    const std::string& out_name,
    ResultColumn& rc);

std::string find_in_path(const std::string& exe);
std::string hash_hex_128(std::string_view s);
std::string make_temp_dir(const char* prefix);
void remove_dir_quiet(const std::string& p);
void validate_safe_table_name(std::string_view name);
std::string safe_table_dir_path(const std::string& db_dir, std::string_view lower_name);
bool safe_dir_inside_db(const std::string& db_dir, const std::string& dir_path);
void validate_cpp_identifier(std::string_view id, const char* label);
void validate_checked_udf_source(std::string_view src, bool is_aggregate, const char* label, bool strict_keywords = true);
std::string sanitize_compiler_diag(std::string text, const std::string& tmp_src, const std::string& cache_dir);
void extract_pq_filter_preds(
    const ExprAstPtr& expr,
    const std::map<int32_t, ParamValue>* params,
    std::vector<PqFilterPred>& out,
    bool& all_exact);
void collect_projected_cols_ast(
    const SelectStmt& stmt,
    std::set<std::string>& out_cols_lower,
    bool& has_star);

}  // namespace runtime_detail

}  // namespace warpdb
