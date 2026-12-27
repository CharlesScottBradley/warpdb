#include "warpdb/runtime_internal.hpp"
#include <atomic>
#include <cmath>
#include <sys/mman.h>
#include <unordered_set>

namespace warpdb {

namespace runtime_detail {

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

    std::string out_path;
    int ofd = -1;
    if (capture_stdout) {
        char out_tmpl[] = "/tmp/warpdb_out_XXXXXX";
        ofd = ::mkstemp(out_tmpl);
        if (ofd < 0) { ::close(efd); ::unlink(err_tmpl); throw std::runtime_error("mkstemp failed for stdout"); }
        out_path = out_tmpl;
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, efd, 2);
    posix_spawn_file_actions_addclose(&actions, efd);
    if (capture_stdout) {
        posix_spawn_file_actions_adddup2(&actions, ofd, 1);
        posix_spawn_file_actions_addclose(&actions, ofd);
    } else {
        posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
    }

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid = 0;
    int rc = ::posix_spawn(&pid, exe.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(efd);
    if (ofd >= 0) ::close(ofd);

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

ResultTable read_result_shm(
    const uint8_t* shm_base,
    size_t shm_cap,
    const QueryPlan& plan,
    double& out_exec_ms,
    int64_t* out_spilled_bytes = nullptr,
    int32_t* out_spill_files = nullptr) {
    constexpr uint64_t kWarpOutMagic = 0x574152504F555431ULL;
    if (!shm_base || shm_cap < 64) throw std::runtime_error("Invalid SHM result buffer");
    const auto* hdr = reinterpret_cast<const uint64_t*>(shm_base);
    if (hdr[0] != kWarpOutMagic) throw std::runtime_error("Corrupt SHM result magic");
    int64_t n_rows = static_cast<int64_t>(hdr[1]);
    uint64_t n_cols = hdr[2];
    uint64_t ems_bits = hdr[3];
    std::memcpy(&out_exec_ms, &ems_bits, sizeof(double));
    if (out_spilled_bytes) *out_spilled_bytes = static_cast<int64_t>(hdr[4]);
    if (out_spill_files) *out_spill_files = static_cast<int32_t>(hdr[5]);

    ResultTable rt;
    rt.num_rows = n_rows;
    size_t vis_i = 0;
    for (const auto& oc : plan.outputs) {
        if (oc.hidden_order_col) continue;
        if (vis_i >= n_cols) throw std::runtime_error("SHM column count mismatch");
        ResultColumn rc;
        rc.name = oc.name;
        rc.dtype = oc.expr->dtype;
        rc.decimal_precision = oc.decimal_precision > 0 ? oc.decimal_precision : oc.expr->decimal_precision;
        rc.decimal_scale = oc.decimal_scale > 0 ? oc.decimal_scale : oc.expr->decimal_scale;
        rc.nullable = oc.expr->nullable;
        rc.dict_values = oc.dict_values;
        uint64_t d_off = hdr[6 + vis_i * 6 + 0];
        uint64_t d_len = hdr[6 + vis_i * 6 + 1];
        uint64_t v_off = hdr[6 + vis_i * 6 + 2];
        uint64_t v_len = hdr[6 + vis_i * 6 + 3];
        uint64_t b_off = hdr[6 + vis_i * 6 + 4];
        uint64_t b_len = hdr[6 + vis_i * 6 + 5];
        if (is_nested(oc.expr->dtype)) {
            const uint8_t* ptr = (n_rows > 0 && d_len > 0 && d_off + d_len <= shm_cap) ? (shm_base + d_off) : nullptr;
            size_t len = ptr ? static_cast<size_t>(d_len) : 0;
            TypeDesc td = oc.nested_type.dtype == oc.expr->dtype ? oc.nested_type : oc.expr->nested_type;
            rt.columns.push_back(unpack_nested_column(ptr, len, n_rows, oc.name, td, oc.expr->nullable));
            ++vis_i;
            continue;
        }
        if (n_rows > 0) {
            if (d_len > 0 && d_off + d_len <= shm_cap) {
                rc.data.assign(shm_base + d_off, shm_base + d_off + d_len);
            }
            if (rc.dtype == WarpType::GERMAN_STRING && b_len > 0 && b_off + b_len <= shm_cap) {
                rc.blob.assign(reinterpret_cast<const char*>(shm_base + b_off),
                               reinterpret_cast<const char*>(shm_base + b_off + b_len));
            }
            if (rc.nullable && v_len > 0 && v_off + v_len <= shm_cap) {
                rc.valid.assign(shm_base + v_off, shm_base + v_off + v_len);
            }
        }
        rt.columns.push_back(std::move(rc));
        ++vis_i;
    }
    return rt;
}

ResultTable read_result_dir(
    const std::string& out_dir,
    const QueryPlan& plan,
    double& out_exec_ms,
    int64_t* out_spilled_bytes = nullptr,
    int32_t* out_spill_files = nullptr) {
    std::string mtxt = read_file_text(out_dir + "/result.meta.json");
    JsonValue mj = parse_json(mtxt);
    int64_t n_rows = mj.at("num_rows").as_int();
    out_exec_ms = mj.at("exec_ms").as_double();
    if (out_spilled_bytes) *out_spilled_bytes = mj.has("spilled_bytes") ? mj.at("spilled_bytes").as_int() : 0;
    if (out_spill_files) *out_spill_files = mj.has("spill_files") ? static_cast<int32_t>(mj.at("spill_files").as_int()) : 0;

    ResultTable rt;
    rt.num_rows = n_rows;
    size_t vis_i = 0;
    for (const auto& oc : plan.outputs) {
        if (oc.hidden_order_col) continue;
        ResultColumn rc;
        rc.name = oc.name;
        rc.dtype = oc.expr->dtype;
        rc.decimal_precision = oc.decimal_precision > 0 ? oc.decimal_precision : oc.expr->decimal_precision;
        rc.decimal_scale = oc.decimal_scale > 0 ? oc.decimal_scale : oc.expr->decimal_scale;
        rc.nullable = oc.expr->nullable;
        rc.dict_values = oc.dict_values;
        if (is_nested(oc.expr->dtype)) {
            std::vector<char> raw;
            if (n_rows > 0) {
                raw = read_blob_vec(out_dir + "/out_" + std::to_string(vis_i) + ".data.bin");
            }
            TypeDesc td = oc.nested_type.dtype == oc.expr->dtype ? oc.nested_type : oc.expr->nested_type;
            rt.columns.push_back(unpack_nested_column(
                raw.empty() ? nullptr : reinterpret_cast<const uint8_t*>(raw.data()),
                raw.size(), n_rows, oc.name, td, oc.expr->nullable));
            ++vis_i;
            continue;
        }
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

std::string format_param_str_msp(const ParamValue& pv, WarpType expected_t, const MultiStagePlan& msp) {
    if (expected_t == WarpType::DATE32 && !pv.sval.empty()) {
        return std::to_string(parse_date_literal(pv.sval));
    }
    if ((expected_t == WarpType::TIMESTAMP || expected_t == WarpType::TIMESTAMPTZ) && !pv.sval.empty()) {
        return std::to_string(parse_timestamp_literal(pv.sval));
    }
    if (expected_t == WarpType::TIME && !pv.sval.empty()) {
        return std::to_string(parse_time_literal(pv.sval));
    }
    if (expected_t == WarpType::DICT_STRING && !pv.sval.empty()) {
        int32_t code = -1;
        for (const auto& st : msp.stages) {
            for (const auto& sc : st.plan.cols_used_per_slot) {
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

std::shared_ptr<TableMeta> make_virtual_stage_meta(
    int32_t stage_id,
    const std::string& name,
    const QueryPlan& plan,
    const std::vector<std::string>& col_aliases,
    bool single_in_key_col) {
    auto tm = std::make_shared<TableMeta>();
    tm->name = name;
    tm->path = "";
    tm->row_group_size = 65536;
    tm->format_version = 3;
    tm->producer_stage = stage_id;
    tm->is_virtual = true;

    int64_t est = plan.probe_table ? plan.probe_table->num_rows : 1;
    if (plan.is_aggregate && plan.group_keys.empty()) {
        est = 1;
    } else if (plan.is_aggregate && !plan.group_keys.empty()) {
        est = std::min(est, std::max<int64_t>(16, plan.est_groups));
        if (plan.having) est = std::max<int64_t>(64, est / 100);
        if (!plan.joins.empty()) est = std::max<int64_t>(64, est / 5);
    } else {
        if (plan.probe_filter) est = std::max<int64_t>(64, est / 10);
        if (plan.limit.has_value()) est = std::min(est, *plan.limit);
    }
    tm->num_rows = std::max<int64_t>(1, est);

    size_t vi = 0;
    for (const auto& oc : plan.outputs) {
        if (oc.hidden_order_col) continue;
        ColumnMeta cm;
        cm.index = static_cast<int32_t>(vi);
        if (single_in_key_col) {
            cm.name = "_k";
        } else if (!col_aliases.empty() && vi < col_aliases.size() && !col_aliases[vi].empty()) {
            cm.name = col_aliases[vi];
        } else {
            cm.name = oc.name;
        }
        cm.dtype = oc.expr->dtype;
        cm.decimal_precision = oc.decimal_precision > 0 ? oc.decimal_precision : oc.expr->decimal_precision;
        cm.decimal_scale = oc.decimal_scale > 0 ? oc.decimal_scale : oc.expr->decimal_scale;
        cm.phys_encoding = PhysEncoding::RAW;
        cm.has_nulls = oc.expr->nullable;
        cm.dict_values = oc.dict_values;
        cm.is_sorted = false;
        tm->col_index_by_lower[to_lower(cm.name)] = cm.index;
        tm->columns.push_back(std::move(cm));
        ++vi;
        if (single_in_key_col) break;
    }
    return tm;
}

bool expr_col_might_be_null(
    const ExprAstPtr& e,
    const SelectStmt& enclosing,
    const std::unordered_map<std::string, std::shared_ptr<TableMeta>>& scope_tables) {
    if (!e || e->kind != ExprAst::Kind::Column) return true;
    std::string cn_l = to_lower(e->sval);
    std::string tn_l = to_lower(e->table_name);
    auto check_meta = [&](const std::shared_ptr<TableMeta>& tm, bool& found) -> bool {
        if (!tm) return false;
        for (const auto& cm : tm->columns) {
            if (to_lower(cm.name) == cn_l) {
                if (cm.has_nulls) return true;
                found = true;
            }
        }
        return false;
    };
    bool found = false;
    auto check_src = [&](const TableSourceAst& ts) -> bool {
        if (ts.table_name.empty()) return false;
        std::string tname_l = to_lower(ts.table_name);
        std::string alias_l = to_lower(ts.alias.empty() ? ts.table_name : ts.alias);
        if (!tn_l.empty() && tn_l != alias_l && tn_l != tname_l) return false;
        auto it = scope_tables.find(tname_l);
        if (it == scope_tables.end()) return false;
        return check_meta(it->second, found);
    };
    if (enclosing.has_from) {
        if (check_src(enclosing.from)) return true;
        for (const auto& j : enclosing.joins) {
            if (check_src(j.right)) return true;
        }
    }
    return !found;
}

std::string format_param_str(const ParamValue& pv, WarpType expected_t, const QueryPlan& plan) {
    if (expected_t == WarpType::DATE32 && !pv.sval.empty()) {
        return std::to_string(parse_date_literal(pv.sval));
    }
    if ((expected_t == WarpType::TIMESTAMP || expected_t == WarpType::TIMESTAMPTZ) && !pv.sval.empty()) {
        return std::to_string(parse_timestamp_literal(pv.sval));
    }
    if (expected_t == WarpType::TIME && !pv.sval.empty()) {
        return std::to_string(parse_time_literal(pv.sval));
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
        case WarpType::TIMESTAMP: {
            n->kind = ExprAst::Kind::LitTimestamp;
            n->ival = reinterpret_cast<const int64_t*>(col.data.data())[row];
            n->sval = format_timestamp_literal(n->ival, false);
            return n;
        }
        case WarpType::TIMESTAMPTZ: {
            n->kind = ExprAst::Kind::LitTimestamptz;
            n->ival = reinterpret_cast<const int64_t*>(col.data.data())[row];
            n->sval = format_timestamp_literal(n->ival, true);
            return n;
        }
        case WarpType::TIME: {
            n->kind = ExprAst::Kind::LitTime;
            n->ival = reinterpret_cast<const int64_t*>(col.data.data())[row];
            n->sval = format_time_literal(n->ival);
            return n;
        }
        case WarpType::DECIMAL64: {
            auto s = std::make_shared<ExprAst>();
            s->kind = ExprAst::Kind::LitString;
            s->sval = format_decimal_i128(static_cast<__int128>(reinterpret_cast<const int64_t*>(col.data.data())[row]), col.decimal_scale);
            n->kind = ExprAst::Kind::Cast;
            n->left = s;
            n->sval = "DECIMAL";
            n->cast_precision = col.decimal_precision > 0 ? col.decimal_precision : 18;
            n->cast_scale = col.decimal_scale;
            return n;
        }
        case WarpType::DECIMAL128: {
            auto s = std::make_shared<ExprAst>();
            s->kind = ExprAst::Kind::LitString;
            s->sval = format_decimal_i128(reinterpret_cast<const __int128*>(col.data.data())[row], col.decimal_scale);
            n->kind = ExprAst::Kind::Cast;
            n->left = s;
            n->sval = "DECIMAL";
            n->cast_precision = col.decimal_precision > 0 ? col.decimal_precision : 38;
            n->cast_scale = col.decimal_scale;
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
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP:
            throw std::runtime_error("Nested scalar subquery literal conversion is not supported");
    }
    return n;
}

}  // namespace runtime_detail

using namespace runtime_detail;

bool Session::backend_has_plugin(const std::string& backend, const std::string& plugin_name) const {
    std::string b = to_lower(backend.empty() ? backend_ : backend);
    if (b != "ftlc" && b != "warpcc") return false;
    std::string comp_bin;
    try {
        comp_bin = resolve_compiler(b);
    } catch (...) {
        return false;
    }
    struct stat st{};
    std::string cache_key = comp_bin;
    if (::stat(comp_bin.c_str(), &st) == 0) {
        cache_key += "|" + std::to_string(static_cast<long long>(st.st_size))
                   + "|" + std::to_string(static_cast<long long>(st.st_mtime));
    }
    static std::mutex s_plug_mu;
    static std::unordered_map<std::string, std::set<std::string>> s_plug_cache;
    {
        std::lock_guard<std::mutex> lk(s_plug_mu);
        auto it = s_plug_cache.find(cache_key);
        if (it != s_plug_cache.end()) return it->second.contains(plugin_name);
    }
    std::set<std::string> found;
    SpawnResult sr = posix_spawn_capture({comp_bin, "--plugins"}, true);
    if (sr.exit_code == 0) {
        std::istringstream iss(sr.stdout_str);
        std::string line;
        while (std::getline(iss, line)) {
            size_t p0 = line.find_first_not_of(" \t\r\n");
            if (p0 == std::string::npos) continue;
            size_t p1 = line.find_first_of(" \t\r\n", p0);
            std::string pname = (p1 == std::string::npos) ? line.substr(p0) : line.substr(p0, p1 - p0);
            if (!pname.empty() && pname != "no" && pname != "(none)") found.insert(pname);
        }
    }
    {
        std::lock_guard<std::mutex> lk(s_plug_mu);
        s_plug_cache[cache_key] = found;
    }
    return found.contains(plugin_name);
}

CodegenOptions Session::codegen_options_for(const std::string& backend, bool has_udfs) const {
    CodegenOptions cg;
    std::string b = to_lower(backend.empty() ? backend_ : backend);
    cg.use_re_plugin = backend_has_plugin(b, "re");
    if (has_udfs) {
        if (udf_policy_ == UdfPolicy::Off) {
            throw std::runtime_error("insufficient_privilege: inline C++ UDF execution is disabled (udf_policy=off)");
        }
        if (udf_policy_ == UdfPolicy::Checked) {
            if (!backend_has_plugin(b, "warpdb")) {
                throw std::runtime_error("insufficient_privilege: udf_policy=checked requires a plugin-enabled warpcc backend with the 'warpdb' capability plugin");
            }
            for (const auto& kv : udfs_) {
                if (!kv.second) continue;
                validate_cpp_identifier(kv.second->name, kv.second->is_aggregate ? "UDAF name" : "UDF name");
                for (const auto& a : kv.second->args) {
                    validate_cpp_identifier(a.first, "UDF parameter name");
                }
                validate_checked_udf_source(kv.second->body, kv.second->is_aggregate, kv.second->is_aggregate ? "UDAF body" : "UDF body");
                if (!kv.second->helpers.empty()) {
                    validate_checked_udf_source(kv.second->helpers, true, "UDF helpers");
                }
            }
            cg.checked_udf_attr = true;
        }
    }
    return cg;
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
    bool is_ftl_family = (b == "ftlc" || b == "warpcc");
    if (use_cache && explicit_out_path.empty() && ::stat(bin_path.c_str(), &bst) == 0 && S_ISREG(bst.st_mode)) {
        std::string fjson;
        if (emit_facts && is_ftl_family) {
            try { fjson = read_file_text(facts_path); } catch (...) {}
        }
        if (!emit_facts || !fjson.empty() || !is_ftl_family) {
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

    static std::atomic<uint64_t> s_comp_seq{0};
    std::string tmp_tag = "." + std::to_string(static_cast<long>(::getpid())) + "_" +
                          std::to_string(s_comp_seq.fetch_add(1, std::memory_order_relaxed));
    std::string tmp_src = src_path + tmp_tag + ".cpp";
    std::string tmp_bin = bin_path + tmp_tag + ".tmp";
    std::string tmp_facts = facts_path + tmp_tag + ".tmp";

    {
        std::ofstream ofs(tmp_src, std::ios::binary);
        ofs << cpp_src;
    }

    std::vector<std::string> cmd;
    if (is_ftl_family) {
        cmd = {comp_bin, "-std=c++23", "-O3", "--cache=off", "--diagnostics-format=json"};
        if (b == "warpcc") cmd.push_back("-ffp-contract=on");
#if defined(__linux__) && defined(__aarch64__)
        if (b == "warpcc" && explicit_out_path.empty()) cmd.push_back("-march=native");
#elif defined(__linux__) && defined(__x86_64__)
        if (explicit_out_path.empty()) cmd.push_back("-march=native");
#endif
        if (emit_facts) cmd.push_back("--facts=" + tmp_facts);
        cmd.push_back(tmp_src);
        cmd.push_back("-o");
        cmd.push_back(tmp_bin);
    } else {
        cmd = {comp_bin, "-std=c++20", "-O3", "-pthread", tmp_src, "-o", tmp_bin};
    }

    auto t0 = std::chrono::steady_clock::now();
    SpawnResult sr = posix_spawn_capture(cmd, false);
    double c_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    if (sr.exit_code != 0) {
        ::unlink(tmp_src.c_str());
        ::unlink(tmp_bin.c_str());
        if (emit_facts) ::unlink(tmp_facts.c_str());
        std::string djson = "[";
        if (is_ftl_family) {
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

        // Map diagnostics back to user C++ UDF/UDAF body lines when possible (stripping temp paths)
        struct UdfSpan { std::string name; int64_t start_line = 0; int64_t end_line = 0; };
        std::vector<std::string> src_lines;
        std::vector<UdfSpan> spans;
        {
            std::istringstream sss(cpp_src);
            std::string l;
            int64_t lno = 0;
            UdfSpan cur{};
            bool in_span = false;
            while (std::getline(sss, l)) {
                ++lno;
                src_lines.push_back(l);
                if (l.rfind("// WARPDB_UDF_START:", 0) == 0) {
                    cur = UdfSpan{l.substr(20), lno + 1, lno};
                    in_span = true;
                } else if (in_span && l.rfind("// WARPDB_UDF_END:", 0) == 0) {
                    cur.end_line = lno - 1;
                    spans.push_back(cur);
                    in_span = false;
                }
            }
        }
        auto find_udf_span = [&](int64_t ln_num) -> const UdfSpan* {
            for (const auto& sp : spans) {
                if (ln_num >= sp.start_line && ln_num <= sp.end_line + 1) return &sp;
            }
            return nullptr;
        };
        std::ostringstream nice_udf_err;
        int nice_hits = 0;
        if (!spans.empty()) {
            if (is_ftl_family && djson.size() > 2) {
                try {
                    auto jarr = parse_json(djson);
                    if (jarr.is_array()) {
                        for (const auto& dobj : jarr.arr) {
                            if (!dobj.is_object()) continue;
                            std::string sev = (dobj.has("severity") && dobj.at("severity").is_string()) ? dobj.at("severity").sval : "error";
                            if (sev != "error" && sev != "fatal") continue;
                            int64_t ln_num = (dobj.has("line") && dobj.at("line").is_number()) ? dobj.at("line").as_int() : 0;
                            int64_t col_num = (dobj.has("column") && dobj.at("column").is_number())
                                                  ? dobj.at("column").as_int()
                                                  : ((dobj.has("col") && dobj.at("col").is_number()) ? dobj.at("col").as_int() : 0);
                            std::string msg = (dobj.has("message") && dobj.at("message").is_string()) ? dobj.at("message").sval : "";
                            const UdfSpan* sp = find_udf_span(ln_num);
                            if (sp && !msg.empty()) {
                                int64_t rel_ln = std::max<int64_t>(1, ln_num - sp->start_line + 1);
                                nice_udf_err << "C++ UDF '" << sp->name << "' compile error (line " << rel_ln;
                                if (col_num > 0) nice_udf_err << ", col " << col_num;
                                nice_udf_err << "): " << msg << "\n";
                                if (ln_num >= 1 && static_cast<size_t>(ln_num) <= src_lines.size()) {
                                    const std::string& code_ln = src_lines[static_cast<size_t>(ln_num - 1)];
                                    nice_udf_err << "  " << code_ln << "\n";
                                    if (col_num > 0 && static_cast<size_t>(col_num) <= code_ln.size() + 2) {
                                        nice_udf_err << "  " << std::string(static_cast<size_t>(col_num - 1), ' ') << "^\n";
                                    }
                                }
                                if (++nice_hits >= 4) break;
                            }
                        }
                    }
                } catch (...) {
                    // Fall back to stderr text scan below
                }
            }
            if (nice_hits == 0) {
                std::istringstream eiss(sr.stderr_str);
                std::string eln;
                while (std::getline(eiss, eln)) {
                    size_t ep = eln.find(": error:");
                    if (ep == std::string::npos) continue;
                    std::string prefix = eln.substr(0, ep);
                    std::string msg = eln.substr(ep + 8);
                    while (!msg.empty() && msg[0] == ' ') msg.erase(msg.begin());
                    // Parse trailing :line:col or :line
                    size_t c2 = prefix.rfind(':');
                    if (c2 == std::string::npos) continue;
                    size_t c1 = prefix.rfind(':', c2 - 1);
                    int64_t ln_num = 0, col_num = 0;
                    if (c1 != std::string::npos && std::isdigit(static_cast<unsigned char>(prefix[c1 + 1]))) {
                        ln_num = std::strtoll(prefix.c_str() + c1 + 1, nullptr, 10);
                        col_num = std::strtoll(prefix.c_str() + c2 + 1, nullptr, 10);
                    } else if (std::isdigit(static_cast<unsigned char>(prefix[c2 + 1]))) {
                        ln_num = std::strtoll(prefix.c_str() + c2 + 1, nullptr, 10);
                    }
                    const UdfSpan* sp = find_udf_span(ln_num);
                    if (sp && !msg.empty()) {
                        int64_t rel_ln = std::max<int64_t>(1, ln_num - sp->start_line + 1);
                        nice_udf_err << "C++ UDF '" << sp->name << "' compile error (line " << rel_ln;
                        if (col_num > 0) nice_udf_err << ", col " << col_num;
                        nice_udf_err << "): " << msg << "\n";
                        if (ln_num >= 1 && static_cast<size_t>(ln_num) <= src_lines.size()) {
                            const std::string& code_ln = src_lines[static_cast<size_t>(ln_num - 1)];
                            nice_udf_err << "  " << code_ln << "\n";
                            if (col_num > 0 && static_cast<size_t>(col_num) <= code_ln.size() + 2) {
                                nice_udf_err << "  " << std::string(static_cast<size_t>(col_num - 1), ' ') << "^\n";
                            }
                        }
                        if (++nice_hits >= 4) break;
                    }
                }
            }
        }
        if (nice_hits > 0) {
            throw CompileError("WarpDB compilation failed (" + b + "):\n" + nice_udf_err.str(),
                               sanitize_compiler_diag(djson, tmp_src, cache_dir_));
        }
        throw CompileError("WarpDB compilation failed (" + b + ", exit " + std::to_string(sr.exit_code) + "):\n" +
                               sanitize_compiler_diag(sr.stderr_str, tmp_src, cache_dir_),
                           sanitize_compiler_diag(djson, tmp_src, cache_dir_));
    }

    if (::rename(tmp_src.c_str(), src_path.c_str()) != 0) ::unlink(tmp_src.c_str());
    if (emit_facts && is_ftl_family) {
        if (::rename(tmp_facts.c_str(), facts_path.c_str()) != 0) ::unlink(tmp_facts.c_str());
    }
    if (::rename(tmp_bin.c_str(), bin_path.c_str()) != 0) {
        ::unlink(tmp_bin.c_str());
        throw std::runtime_error("Failed to install compiled WarpDB binary into cache");
    }

    ::stat(bin_path.c_str(), &bst);
    CompileArtifact art;
    art.binary_path = bin_path;
    art.source_path = src_path;
    art.backend = b;
    art.compile_ms = c_ms;
    art.cache_hit = false;
    art.binary_bytes = static_cast<int64_t>(bst.st_size);
    if (emit_facts && is_ftl_family) {
        try { art.facts_json = read_file_text(facts_path); } catch (...) {}
    }
    return art;
}

PersistentWorker* Session::get_or_start_worker_tables(
    const std::vector<DiskTableRef>& disk_tables,
    const CompileArtifact& art) {
    std::ostringstream kos;
    kos << art.binary_path;
    for (const auto& dt : disk_tables) {
        kos << "|" << dt.meta->path << "|" << dt.meta->num_rows;
    }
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

    std::vector<std::string> cmd = {art.binary_path, "--serve"};
    if (cancel_shm_fd_ >= 0) {
        cmd.push_back("--cancel-fd");
        cmd.push_back(std::to_string(cancel_shm_fd_));
    }
    if (out_shm_fd_ >= 0 && out_shm_bytes_ > 0) {
        cmd.push_back("--out-shm-fd");
        cmd.push_back(std::to_string(out_shm_fd_));
        cmd.push_back("--out-shm-bytes");
        cmd.push_back(std::to_string(out_shm_bytes_));
    }
    if (memory_limit_bytes_ > 0) {
        cmd.push_back("--mem-limit");
        cmd.push_back(std::to_string(memory_limit_bytes_));
        cmd.push_back("--spill-dir");
        cmd.push_back(temp_directory_.empty() ? "/tmp" : temp_directory_);
    }
    for (size_t d = 0; d < disk_tables.size(); ++d) {
        std::string s = std::to_string(d);
        cmd.push_back("--t" + s);
        cmd.push_back(disk_tables[d].meta->path);
        cmd.push_back("--t" + s + "-rows");
        cmd.push_back(std::to_string(disk_tables[d].meta->num_rows));
    }
    workers_.push_back({key, std::make_unique<PersistentWorker>(cmd)});
    return workers_.back().worker.get();
}

PersistentWorker* Session::get_or_start_worker(const QueryPlan& plan, const CompileArtifact& art) {
    std::vector<DiskTableRef> dts;
    dts.reserve(1 + plan.joins.size());
    dts.push_back({plan.probe_table, 0});
    for (size_t j = 0; j < plan.joins.size(); ++j) {
        dts.push_back({plan.joins[j].build_table, static_cast<int32_t>(j + 1)});
    }
    return get_or_start_worker_tables(dts, art);
}

namespace {

// Helpers for Neumann/Kemper automatic subquery decorrelation
struct ScopeNames {
    std::set<std::string> aliases;
    std::set<std::string> cols;
};

ScopeNames collect_select_scope(
    const SelectStmt& s,
    const std::unordered_map<std::string, std::shared_ptr<TableMeta>>& scope_tables) {
    ScopeNames sc;
    auto add_src = [&](const TableSourceAst& ts) {
        if (!ts.alias.empty()) sc.aliases.insert(to_lower(ts.alias));
        if (!ts.table_name.empty()) {
            sc.aliases.insert(to_lower(ts.table_name));
            auto it = scope_tables.find(to_lower(ts.table_name));
            if (it != scope_tables.end()) {
                for (const auto& cm : it->second->columns) sc.cols.insert(to_lower(cm.name));
            }
        }
    };
    if (s.has_from) {
        add_src(s.from);
        for (const auto& j : s.joins) add_src(j.right);
    }
    return sc;
}

bool expr_ref_is_outer(const ExprAstPtr& col, const ScopeNames& inner, const ScopeNames& outer) {
    if (!col || col->kind != ExprAst::Kind::Column) return false;
    if (!col->table_name.empty()) {
        std::string lt = to_lower(col->table_name);
        if (inner.aliases.contains(lt)) return false;
        return outer.aliases.contains(lt);
    }
    std::string lc = to_lower(col->sval);
    if (inner.cols.contains(lc)) return false;
    return outer.cols.contains(lc);
}

bool expr_has_outer_ref(const ExprAstPtr& e, const ScopeNames& inner, const ScopeNames& outer) {
    if (!e) return false;
    if (e->kind == ExprAst::Kind::Column) return expr_ref_is_outer(e, inner, outer);
    if (expr_has_outer_ref(e->left, inner, outer) || expr_has_outer_ref(e->right, inner, outer) || expr_has_outer_ref(e->third, inner, outer)) return true;
    for (const auto& a : e->args) if (expr_has_outer_ref(a, inner, outer)) return true;
    for (const auto& w : e->whens) if (expr_has_outer_ref(w.first, inner, outer) || expr_has_outer_ref(w.second, inner, outer)) return true;
    return false;
}

bool expr_has_inner_ref(const ExprAstPtr& e, const ScopeNames& inner, const ScopeNames& outer) {
    if (!e) return false;
    if (e->kind == ExprAst::Kind::Column) return !expr_ref_is_outer(e, inner, outer);
    if (expr_has_inner_ref(e->left, inner, outer) || expr_has_inner_ref(e->right, inner, outer) || expr_has_inner_ref(e->third, inner, outer)) return true;
    for (const auto& a : e->args) if (expr_has_inner_ref(a, inner, outer)) return true;
    for (const auto& w : e->whens) if (expr_has_inner_ref(w.first, inner, outer) || expr_has_inner_ref(w.second, inner, outer)) return true;
    return false;
}

void split_and_ast(const ExprAstPtr& e, std::vector<ExprAstPtr>& out) {
    if (!e) return;
    if (e->kind == ExprAst::Kind::Binary && e->sval == "AND") {
        split_and_ast(e->left, out);
        split_and_ast(e->right, out);
        return;
    }
    out.push_back(e);
}

ExprAstPtr join_and_ast(const std::vector<ExprAstPtr>& cs) {
    if (cs.empty()) return nullptr;
    ExprAstPtr cur = cs[0];
    for (size_t i = 1; i < cs.size(); ++i) {
        auto n = std::make_shared<ExprAst>();
        n->kind = ExprAst::Kind::Binary;
        n->sval = "AND";
        n->left = cur;
        n->right = cs[i];
        cur = n;
    }
    return cur;
}

// Re-qualify inner-table column references in an AST when lifting a single inner table into an outer SEMI/ANTI join
ExprAstPtr qualify_inner_cols(const ExprAstPtr& e, const ScopeNames& inner, const ScopeNames& outer, const std::string& new_alias) {
    if (!e) return nullptr;
    auto c = std::make_shared<ExprAst>(*e);
    if (c->kind == ExprAst::Kind::Column) {
        if (!expr_ref_is_outer(c, inner, outer)) {
            c->table_name = new_alias;
        }
        return c;
    }
    c->left = qualify_inner_cols(e->left, inner, outer, new_alias);
    c->right = qualify_inner_cols(e->right, inner, outer, new_alias);
    c->third = qualify_inner_cols(e->third, inner, outer, new_alias);
    for (auto& a : c->args) a = qualify_inner_cols(a, inner, outer, new_alias);
    for (auto& w : c->whens) {
        w.first = qualify_inner_cols(w.first, inner, outer, new_alias);
        w.second = qualify_inner_cols(w.second, inner, outer, new_alias);
    }
    return c;
}

bool is_agg_func_name(const std::string& fn) {
    return fn == "COUNT" || fn == "SUM" || fn == "AVG" || fn == "MIN" || fn == "MAX" ||
           fn == "STRING_AGG" || fn == "GROUP_CONCAT" ||
           fn == "STDDEV" || fn == "STDDEV_SAMP" || fn == "STDDEV_POP" ||
           fn == "VAR_SAMP" || fn == "VAR_POP" || fn == "VARIANCE" ||
           fn == "MEDIAN" || fn == "QUANTILE" || fn == "QUANTILE_CONT" || fn == "PERCENTILE_CONT" ||
           fn == "ARG_MAX" || fn == "ARG_MIN" || fn == "MAX_BY" || fn == "MIN_BY" ||
           fn == "FIRST" || fn == "LAST" || fn == "ANY_VALUE";
}

bool ast_has_agg_fn(const ExprAstPtr& e, const std::unordered_map<std::string, std::shared_ptr<UdfSpec>>* udfs = nullptr) {
    if (!e) return false;
    if (e->kind == ExprAst::Kind::FuncCall && !e->window.has_value()) {
        if (is_agg_func_name(e->sval)) return true;
        if (udfs) {
            auto it = udfs->find(to_lower(e->sval));
            if (it != udfs->end() && it->second && it->second->is_aggregate) return true;
        }
    }
    if (ast_has_agg_fn(e->left, udfs) || ast_has_agg_fn(e->right, udfs) || ast_has_agg_fn(e->third, udfs) || ast_has_agg_fn(e->filter_expr, udfs)) return true;
    for (const auto& a : e->args) if (ast_has_agg_fn(a, udfs)) return true;
    for (const auto& w : e->whens) if (ast_has_agg_fn(w.first, udfs) || ast_has_agg_fn(w.second, udfs)) return true;
    return false;
}

bool ast_has_subquery_node(const ExprAstPtr& e) {
    if (!e) return false;
    if (e->kind == ExprAst::Kind::ScalarSubquery || e->kind == ExprAst::Kind::ExistsSubquery || e->kind == ExprAst::Kind::InSubquery) return true;
    if (ast_has_subquery_node(e->left) || ast_has_subquery_node(e->right) || ast_has_subquery_node(e->third)) return true;
    for (const auto& a : e->args) if (ast_has_subquery_node(a)) return true;
    for (const auto& w : e->whens) if (ast_has_subquery_node(w.first) || ast_has_subquery_node(w.second)) return true;
    return false;
}

bool ast_only_refs_single_table(
    const ExprAstPtr& e,
    const std::string& t_alias_l,
    const std::string& t_name_l,
    const std::shared_ptr<TableMeta>& t_meta,
    int& col_count) {
    if (!e) return true;
    if (e->kind == ExprAst::Kind::Column) {
        ++col_count;
        std::string tn = to_lower(e->table_name);
        if (!tn.empty()) {
            return (tn == t_alias_l || tn == t_name_l);
        }
        std::string cn = to_lower(e->sval);
        for (const auto& c : t_meta->columns) if (to_lower(c.name) == cn) return true;
        return false;
    }
    if (!ast_only_refs_single_table(e->left, t_alias_l, t_name_l, t_meta, col_count)) return false;
    if (!ast_only_refs_single_table(e->right, t_alias_l, t_name_l, t_meta, col_count)) return false;
    if (!ast_only_refs_single_table(e->third, t_alias_l, t_name_l, t_meta, col_count)) return false;
    for (const auto& a : e->args) if (!ast_only_refs_single_table(a, t_alias_l, t_name_l, t_meta, col_count)) return false;
    for (const auto& w : e->whens) {
        if (!ast_only_refs_single_table(w.first, t_alias_l, t_name_l, t_meta, col_count)) return false;
        if (!ast_only_refs_single_table(w.second, t_alias_l, t_name_l, t_meta, col_count)) return false;
    }
    return true;
}

ExprAstPtr requalify_all_cols(const ExprAstPtr& e, const std::string& new_alias) {
    if (!e) return nullptr;
    auto c = std::make_shared<ExprAst>(*e);
    if (c->kind == ExprAst::Kind::Column) {
        c->table_name = new_alias;
        return c;
    }
    c->left = requalify_all_cols(e->left, new_alias);
    c->right = requalify_all_cols(e->right, new_alias);
    c->third = requalify_all_cols(e->third, new_alias);
    for (auto& a : c->args) a = requalify_all_cols(a, new_alias);
    for (auto& w : c->whens) {
        w.first = requalify_all_cols(w.first, new_alias);
        w.second = requalify_all_cols(w.second, new_alias);
    }
    return c;
}

bool ast_has_agg_win_subq_or_star(const ExprAstPtr& e) {
    if (!e) return false;
    if (e->kind == ExprAst::Kind::Star || e->kind == ExprAst::Kind::ScalarSubquery ||
        e->kind == ExprAst::Kind::ExistsSubquery || e->kind == ExprAst::Kind::InSubquery) return true;
    if (e->kind == ExprAst::Kind::FuncCall) {
        if (e->window.has_value()) return true;
        if (is_agg_func_name(e->sval)) return true;
    }
    if (ast_has_agg_win_subq_or_star(e->left) || ast_has_agg_win_subq_or_star(e->right) || ast_has_agg_win_subq_or_star(e->third)) return true;
    for (const auto& a : e->args) if (ast_has_agg_win_subq_or_star(a)) return true;
    for (const auto& w : e->whens) if (ast_has_agg_win_subq_or_star(w.first) || ast_has_agg_win_subq_or_star(w.second)) return true;
    return false;
}

ExprAstPtr subst_derived_cols(
    const ExprAstPtr& e,
    const std::string& derived_alias_lower,
    const std::unordered_map<std::string, ExprAstPtr>& col_map) {
    if (!e) return nullptr;
    if (e->kind == ExprAst::Kind::Column) {
        std::string tn = to_lower(e->table_name);
        if (tn.empty() || (!derived_alias_lower.empty() && tn == derived_alias_lower)) {
            auto it = col_map.find(to_lower(e->sval));
            if (it != col_map.end()) return it->second;
        }
        return e;
    }
    auto c = std::make_shared<ExprAst>(*e);
    c->left = subst_derived_cols(e->left, derived_alias_lower, col_map);
    c->right = subst_derived_cols(e->right, derived_alias_lower, col_map);
    c->third = subst_derived_cols(e->third, derived_alias_lower, col_map);
    for (auto& a : c->args) a = subst_derived_cols(a, derived_alias_lower, col_map);
    for (auto& w : c->whens) {
        w.first = subst_derived_cols(w.first, derived_alias_lower, col_map);
        w.second = subst_derived_cols(w.second, derived_alias_lower, col_map);
    }
    if (c->window.has_value()) {
        for (auto& p : c->window->partition_by) p = subst_derived_cols(p, derived_alias_lower, col_map);
        for (auto& o : c->window->order_by) o.expr = subst_derived_cols(o.expr, derived_alias_lower, col_map);
    }
    return c;
}

// Safe 1-level SQL view/derived-table merging: fuses `SELECT ... FROM (SELECT ... FROM t1, t2 WHERE ...) AS sub GROUP BY ...`
// into a single Neumann-fused query pipeline with zero intermediate materialization (e.g. TPC-H Q7, Q8, Q9, Q22).
bool try_merge_simple_derived_table(SelectStmt& outer) {
    if (!outer.has_from || !outer.joins.empty() || !outer.from.subquery) return false;
    const auto& sq = *outer.from.subquery;
    if (!sq.ctes.empty() || sq.branches.size() != 1 || !sq.outer_order_by.empty() || sq.outer_limit.has_value() || sq.outer_offset > 0) return false;
    const auto& inner = *sq.branches[0];
    if (!inner.has_from || inner.distinct || !inner.group_by.empty() || inner.having_expr ||
        !inner.order_by.empty() || inner.limit.has_value() || inner.offset > 0) return false;
    for (const auto& oi : outer.items) {
        if (!oi.expr || oi.expr->kind == ExprAst::Kind::Star) return false;
    }
    std::unordered_map<std::string, ExprAstPtr> cmap;
    for (size_t i = 0; i < inner.items.size(); ++i) {
        const auto& it = inner.items[i];
        if (!it.expr || ast_has_agg_win_subq_or_star(it.expr)) return false;
        std::string cname;
        if (i < outer.from.col_aliases.size() && !outer.from.col_aliases[i].empty()) cname = outer.from.col_aliases[i];
        else if (!it.alias.empty()) cname = it.alias;
        else if (it.expr->kind == ExprAst::Kind::Column) cname = it.expr->sval;
        else return false;
        std::string lcn = to_lower(cname);
        if (lcn.empty() || cmap.contains(lcn)) return false;
        cmap[lcn] = it.expr;
    }
    std::string dalias = to_lower(outer.from.alias);
    std::unordered_map<std::string, uint8_t> outer_aliases;
    for (auto& oi : outer.items) {
        if (oi.alias.empty() && oi.expr->kind == ExprAst::Kind::Column) {
            oi.alias = oi.expr->sval;
        }
        if (!oi.alias.empty()) outer_aliases[to_lower(oi.alias)] = 1;
        oi.expr = subst_derived_cols(oi.expr, dalias, cmap);
    }
    outer.where_expr = subst_derived_cols(outer.where_expr, dalias, cmap);
    if (inner.where_expr && outer.where_expr) {
        outer.where_expr = join_and_ast({inner.where_expr, outer.where_expr});
    } else if (inner.where_expr) {
        outer.where_expr = inner.where_expr;
    }
    for (auto& g : outer.group_by) g = subst_derived_cols(g, dalias, cmap);
    outer.having_expr = subst_derived_cols(outer.having_expr, dalias, cmap);
    for (auto& ob : outer.order_by) {
        if (ob.expr && ob.expr->kind == ExprAst::Kind::Column && ob.expr->table_name.empty() &&
            outer_aliases.contains(to_lower(ob.expr->sval))) {
            continue;
        }
        ob.expr = subst_derived_cols(ob.expr, dalias, cmap);
    }
    outer.from = inner.from;
    outer.joins = inner.joins;
    return true;
}

ResultTable make_status_table(const std::string& col_name, const std::string& val) {
    ResultTable rt;
    rt.num_rows = 1;
    ResultColumn rc;
    rc.name = col_name;
    rc.dtype = WarpType::GERMAN_STRING;
    GermanString gs = gs_encode(val, rc.blob);
    const uint8_t* gp = reinterpret_cast<const uint8_t*>(&gs);
    rc.data.assign(gp, gp + sizeof(GermanString));
    rt.columns.push_back(std::move(rc));
    return rt;
}

int32_t add_months_date_rt(int32_t days, int32_t delta_months) {
    int64_t z = static_cast<int64_t>(days) + 719468LL;
    int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    uint32_t doe = static_cast<uint32_t>(z - era * 146097LL);
    uint32_t yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    int64_t y = static_cast<int64_t>(yoe) + era * 400LL;
    uint32_t doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    uint32_t mp = (5U * doy + 2U) / 153U;
    int32_t d = static_cast<int32_t>(doy - (153U * mp + 2U) / 5U + 1U);
    int32_t m = static_cast<int32_t>(mp < 10U ? mp + 3U : mp - 9U);
    y += (m <= 2) ? 1 : 0;
    int64_t tm = y * 12LL + (m - 1) + delta_months;
    int64_t ny = tm / 12LL;
    int32_t nm = static_cast<int32_t>(tm % 12LL);
    if (nm < 0) { nm += 12; --ny; }
    nm += 1;
    static constexpr int32_t mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    bool leap = ((ny % 4 == 0) && (ny % 100 != 0)) || (ny % 400 == 0);
    int32_t dim = (nm == 2 && leap) ? 29 : mdays[nm - 1];
    if (d > dim) d = dim;
    int64_t cy = ny - (nm <= 2 ? 1 : 0);
    int64_t cera = (cy >= 0 ? cy : cy - 399LL) / 400LL;
    uint32_t cyoe = static_cast<uint32_t>(cy - cera * 400LL);
    uint32_t cdoy = (153U * static_cast<uint32_t>(nm > 2 ? nm - 3 : nm + 9) + 2U) / 5U + static_cast<uint32_t>(d - 1);
    uint32_t cdoe = cyoe * 365U + cyoe / 4U - cyoe / 100U + cdoy;
    return static_cast<int32_t>(cera * 146097LL + static_cast<int64_t>(cdoe) - 719468LL);
}

std::string readable_sql_type(const ResultColumn& rc) {
    switch (rc.dtype) {
        case WarpType::BOOL: return "BOOLEAN";
        case WarpType::INT32: return "INTEGER";
        case WarpType::INT64: return "BIGINT";
        case WarpType::FLOAT32: return "FLOAT";
        case WarpType::FLOAT64: return "DOUBLE";
        case WarpType::DATE32: return "DATE";
        case WarpType::TIMESTAMP: return "TIMESTAMP";
        case WarpType::TIMESTAMPTZ: return "TIMESTAMPTZ";
        case WarpType::TIME: return "TIME";
        case WarpType::DECIMAL64:
        case WarpType::DECIMAL128:
            return "DECIMAL(" + std::to_string(rc.decimal_precision > 0 ? rc.decimal_precision : 18) + "," +
                   std::to_string(rc.decimal_scale) + ")";
        case WarpType::DICT_STRING:
        case WarpType::GERMAN_STRING: return "VARCHAR";
        case WarpType::LIST: return "LIST";
        case WarpType::STRUCT: return "STRUCT";
        case WarpType::MAP: return "MAP";
    }
    return "UNKNOWN";
}

ResultTable build_values_result(
    const std::vector<std::vector<ExprAstPtr>>& rows_ast,
    const std::vector<std::string>& col_aliases,
    const std::map<int32_t, ParamValue>& params) {
    if (rows_ast.empty()) throw std::runtime_error("VALUES requires at least one row");
    size_t ncols = rows_ast[0].size();
    size_t nrows = rows_ast.size();
    std::vector<std::vector<runtime_detail::ConstVal>> grid(nrows, std::vector<runtime_detail::ConstVal>(ncols));
    for (size_t r = 0; r < nrows; ++r) {
        if (rows_ast[r].size() != ncols) {
            throw std::runtime_error("VALUES rows must all have the same number of columns");
        }
        for (size_t c = 0; c < ncols; ++c) {
            if (!runtime_detail::eval_const_expr(rows_ast[r][c], params, grid[r][c])) {
                throw std::runtime_error("VALUES expressions must be constant or parameter expressions");
            }
        }
    }
    ResultTable rt;
    rt.num_rows = static_cast<int64_t>(nrows);
    rt.columns.resize(ncols);
    for (size_t c = 0; c < ncols; ++c) {
        WarpType dt = WarpType::INT64;
        int32_t dec_p = 0, dec_s = 0;
        bool have_t = false;
        bool any_null = false;
        for (size_t r = 0; r < nrows; ++r) {
            const auto& cv = grid[r][c];
            if (cv.is_null) { any_null = true; continue; }
            if (!have_t) {
                dt = cv.dtype; dec_p = cv.dec_prec; dec_s = cv.dec_scale; have_t = true;
            } else if (dt != cv.dtype) {
                if (is_string(dt) || is_string(cv.dtype)) {
                    dt = WarpType::GERMAN_STRING;
                } else if ((dt == WarpType::DATE32 && is_timestamp(cv.dtype)) ||
                           (is_timestamp(dt) && cv.dtype == WarpType::DATE32)) {
                    dt = WarpType::TIMESTAMP;
                } else if (is_decimal(dt) && is_decimal(cv.dtype)) {
                    dec_s = std::max(dec_s, cv.dec_scale);
                    dec_p = std::min(38, std::max(dec_p, cv.dec_prec));
                    dt = (dec_p <= 18) ? WarpType::DECIMAL64 : WarpType::DECIMAL128;
                } else {
                    dt = promote_numeric(dt, cv.dtype);
                }
            }
        }
        if (dt == WarpType::DICT_STRING) dt = WarpType::GERMAN_STRING;
        auto& rc = rt.columns[c];
        rc.name = (c < col_aliases.size() && !col_aliases[c].empty()) ? col_aliases[c] : ("col" + std::to_string(c + 1));
        rc.dtype = dt;
        rc.decimal_precision = dec_p;
        rc.decimal_scale = dec_s;
        rc.nullable = any_null;
        if (any_null) rc.valid.resize(nrows, 1);
        for (size_t r = 0; r < nrows; ++r) {
            const auto& cv = grid[r][c];
            if (cv.is_null) {
                if (any_null) rc.valid[r] = 0;
                if (dt == WarpType::GERMAN_STRING) {
                    GermanString z{};
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&z), reinterpret_cast<const uint8_t*>(&z) + sizeof(GermanString));
                } else {
                    rc.data.insert(rc.data.end(), warp_type_itemsize(dt), static_cast<uint8_t>(0));
                }
                continue;
            }
            switch (dt) {
                case WarpType::BOOL:
                    rc.data.push_back(cv.bval ? 1 : 0);
                    break;
                case WarpType::INT32: {
                    int32_t v = static_cast<int32_t>(runtime_detail::cv_as_int64(cv));
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 4);
                    break;
                }
                case WarpType::DATE32: {
                    int32_t v = static_cast<int32_t>(cv.ival);
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 4);
                    break;
                }
                case WarpType::INT64: {
                    int64_t v = runtime_detail::cv_as_int64(cv);
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 8);
                    break;
                }
                case WarpType::TIMESTAMP:
                case WarpType::TIMESTAMPTZ: {
                    int64_t v = (cv.dtype == WarpType::DATE32) ? (cv.ival * 86400000000LL) : cv.ival;
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 8);
                    break;
                }
                case WarpType::TIME: {
                    int64_t v = cv.ival;
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 8);
                    break;
                }
                case WarpType::DECIMAL64: {
                    int64_t v = (cv.dtype == WarpType::DECIMAL64 && cv.dec_scale == dec_s)
                                    ? cv.ival
                                    : static_cast<int64_t>(parse_decimal_i128(runtime_detail::cv_as_string(cv), dec_s));
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 8);
                    break;
                }
                case WarpType::DECIMAL128: {
                    __int128 v = (cv.dtype == WarpType::DECIMAL128 && cv.dec_scale == dec_s)
                                     ? cv.i128val
                                     : parse_decimal_i128(runtime_detail::cv_as_string(cv), dec_s);
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 16);
                    break;
                }
                case WarpType::FLOAT32: {
                    float v = static_cast<float>(runtime_detail::cv_as_double(cv));
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 4);
                    break;
                }
                case WarpType::FLOAT64: {
                    double v = runtime_detail::cv_as_double(cv);
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&v), reinterpret_cast<const uint8_t*>(&v) + 8);
                    break;
                }
                case WarpType::GERMAN_STRING:
                case WarpType::DICT_STRING: {
                    GermanString g = gs_encode(runtime_detail::cv_as_string(cv), rc.blob);
                    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&g), reinterpret_cast<const uint8_t*>(&g) + sizeof(GermanString));
                    break;
                }
                case WarpType::LIST:
                case WarpType::STRUCT:
                case WarpType::MAP:
                    throw std::runtime_error("Nested types inside VALUES are not yet supported");
            }
        }
    }
    return rt;
}

ResultTable build_tvf_series_result(
    const std::string& tvf_name,
    const std::vector<ExprAstPtr>& args,
    const std::vector<std::string>& col_aliases,
    const std::map<int32_t, ParamValue>& params) {
    bool inclusive = (tvf_name == "generate_series");
    if (args.empty() || args.size() > 3) {
        throw std::runtime_error(tvf_name + " expects 1, 2, or 3 arguments");
    }
    std::string col_name = (!col_aliases.empty() && !col_aliases[0].empty()) ? col_aliases[0] : tvf_name;
    runtime_detail::ConstVal a0;
    if (!runtime_detail::eval_const_expr(args[0], params, a0)) {
        throw std::runtime_error(tvf_name + " arguments must be constant or parameter expressions");
    }
    if (a0.is_null) {
        ResultTable empty;
        ResultColumn rc; rc.name = col_name; rc.dtype = WarpType::INT64;
        empty.columns.push_back(std::move(rc));
        return empty;
    }

    if (a0.dtype == WarpType::DATE32 || is_timestamp(a0.dtype)) {
        if (args.size() < 2) throw std::runtime_error(tvf_name + " with DATE/TIMESTAMP requires at least (start, stop)");
        runtime_detail::ConstVal a1;
        if (!runtime_detail::eval_const_expr(args[1], params, a1)) {
            throw std::runtime_error(tvf_name + " stop argument must be constant");
        }
        int64_t step_val = 1;
        std::string step_unit = "DAY";
        if (args.size() == 3) {
            if (!args[2] || args[2]->kind != ExprAst::Kind::LitInterval) {
                throw std::runtime_error(tvf_name + " temporal step must be an INTERVAL literal");
            }
            step_val = args[2]->ival;
            step_unit = args[2]->sval;
        }
        if (step_val == 0) throw std::runtime_error(tvf_name + " step cannot be 0");
        bool subday = (step_unit == "HOUR" || step_unit == "MINUTE" || step_unit == "SECOND" ||
                       step_unit == "MILLISECOND" || step_unit == "MICROSECOND");
        bool use_date = (a0.dtype == WarpType::DATE32 && a1.dtype == WarpType::DATE32 && !subday);
        ResultTable rt;
        ResultColumn rc;
        rc.name = col_name;
        rc.dtype = use_date ? WarpType::DATE32 : WarpType::TIMESTAMP;
        if (a1.is_null) {
            rt.columns.push_back(std::move(rc));
            return rt;
        }
        constexpr int64_t kMaxSeriesRows = 10000000LL;
        if (use_date) {
            int32_t cur = static_cast<int32_t>(a0.ival);
            int32_t stop = static_cast<int32_t>(a1.ival);
            while ((step_val > 0) ? (inclusive ? (cur <= stop) : (cur < stop))
                                  : (inclusive ? (cur >= stop) : (cur > stop))) {
                if (rt.num_rows >= kMaxSeriesRows) throw std::runtime_error(tvf_name + " exceeded maximum 10M rows");
                rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&cur), reinterpret_cast<const uint8_t*>(&cur) + 4);
                ++rt.num_rows;
                if (step_unit == "DAY") cur += static_cast<int32_t>(step_val);
                else if (step_unit == "WEEK") cur += static_cast<int32_t>(step_val * 7);
                else if (step_unit == "MONTH") cur = add_months_date_rt(cur, static_cast<int32_t>(step_val));
                else if (step_unit == "YEAR") cur = add_months_date_rt(cur, static_cast<int32_t>(step_val * 12));
                else throw std::runtime_error("Unsupported INTERVAL unit in " + tvf_name + ": " + step_unit);
            }
        } else {
            int64_t cur = (a0.dtype == WarpType::DATE32) ? (a0.ival * 86400000000LL) : a0.ival;
            int64_t stop = (a1.dtype == WarpType::DATE32) ? (a1.ival * 86400000000LL) : a1.ival;
            int64_t dus = 0;
            bool is_us = true;
            if (step_unit == "MICROSECOND") dus = step_val;
            else if (step_unit == "MILLISECOND") dus = step_val * 1000LL;
            else if (step_unit == "SECOND") dus = step_val * 1000000LL;
            else if (step_unit == "MINUTE") dus = step_val * 60000000LL;
            else if (step_unit == "HOUR") dus = step_val * 3600000000LL;
            else if (step_unit == "DAY") dus = step_val * 86400000000LL;
            else if (step_unit == "WEEK") dus = step_val * 7LL * 86400000000LL;
            else if (step_unit == "MONTH" || step_unit == "YEAR") is_us = false;
            else throw std::runtime_error("Unsupported INTERVAL unit in " + tvf_name + ": " + step_unit);
            while ((step_val > 0) ? (inclusive ? (cur <= stop) : (cur < stop))
                                  : (inclusive ? (cur >= stop) : (cur > stop))) {
                if (rt.num_rows >= kMaxSeriesRows) throw std::runtime_error(tvf_name + " exceeded maximum 10M rows");
                rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&cur), reinterpret_cast<const uint8_t*>(&cur) + 8);
                ++rt.num_rows;
                if (is_us) {
                    cur += dus;
                } else {
                    int64_t days = cur / 86400000000LL;
                    int64_t rem = cur % 86400000000LL;
                    if (rem < 0) { rem += 86400000000LL; --days; }
                    int32_t nd = add_months_date_rt(static_cast<int32_t>(days), static_cast<int32_t>(step_unit == "YEAR" ? step_val * 12 : step_val));
                    cur = static_cast<int64_t>(nd) * 86400000000LL + rem;
                }
            }
        }
        rt.columns.push_back(std::move(rc));
        return rt;
    }

    int64_t start = 0, stop = 0, step = 1;
    if (args.size() == 1) {
        start = 0;
        stop = runtime_detail::cv_as_int64(a0);
    } else {
        start = runtime_detail::cv_as_int64(a0);
        runtime_detail::ConstVal a1;
        if (!runtime_detail::eval_const_expr(args[1], params, a1)) {
            throw std::runtime_error(tvf_name + " stop argument must be constant");
        }
        if (a1.is_null) {
            ResultTable empty;
            ResultColumn rc; rc.name = col_name; rc.dtype = WarpType::INT64;
            empty.columns.push_back(std::move(rc));
            return empty;
        }
        stop = runtime_detail::cv_as_int64(a1);
        if (args.size() == 3) {
            runtime_detail::ConstVal a2;
            if (!runtime_detail::eval_const_expr(args[2], params, a2)) {
                throw std::runtime_error(tvf_name + " step argument must be constant");
            }
            if (a2.is_null) {
                ResultTable empty;
                ResultColumn rc; rc.name = col_name; rc.dtype = WarpType::INT64;
                empty.columns.push_back(std::move(rc));
                return empty;
            }
            step = runtime_detail::cv_as_int64(a2);
        }
    }
    if (step == 0) throw std::runtime_error(tvf_name + " step cannot be 0");
    ResultTable rt;
    ResultColumn rc;
    rc.name = col_name;
    rc.dtype = WarpType::INT64;
    int64_t count = 0;
    if (step > 0) {
        if ((inclusive && start <= stop) || (!inclusive && start < stop)) {
            __int128 diff = static_cast<__int128>(stop) - static_cast<__int128>(start);
            __int128 n = inclusive ? (diff / step + 1) : ((diff - 1) / step + 1);
            if (n > 100000000) throw std::runtime_error(tvf_name + " exceeded maximum 100M rows");
            count = static_cast<int64_t>(n);
        }
    } else {
        if ((inclusive && start >= stop) || (!inclusive && start > stop)) {
            __int128 diff = static_cast<__int128>(start) - static_cast<__int128>(stop);
            __int128 neg_step = -static_cast<__int128>(step);
            __int128 n = inclusive ? (diff / neg_step + 1) : ((diff - 1) / neg_step + 1);
            if (n > 100000000) throw std::runtime_error(tvf_name + " exceeded maximum 100M rows");
            count = static_cast<int64_t>(n);
        }
    }
    rt.num_rows = count;
    rc.data.resize(static_cast<size_t>(count) * sizeof(int64_t));
    auto* dst = reinterpret_cast<int64_t*>(rc.data.data());
    for (int64_t i = 0; i < count; ++i) dst[i] = start + i * step;
    rt.columns.push_back(std::move(rc));
    return rt;
}

ResultTable summarize_result_table(const ResultTable& src) {
    ResultTable out;
    ResultColumn c_name; c_name.name = "column_name"; c_name.dtype = WarpType::GERMAN_STRING;
    ResultColumn c_type; c_type.name = "column_type"; c_type.dtype = WarpType::GERMAN_STRING;
    ResultColumn c_min;  c_min.name = "min"; c_min.dtype = WarpType::GERMAN_STRING; c_min.nullable = true;
    ResultColumn c_max;  c_max.name = "max"; c_max.dtype = WarpType::GERMAN_STRING; c_max.nullable = true;
    ResultColumn c_uniq; c_uniq.name = "approx_unique"; c_uniq.dtype = WarpType::INT64;
    ResultColumn c_avg;  c_avg.name = "avg"; c_avg.dtype = WarpType::GERMAN_STRING; c_avg.nullable = true;
    ResultColumn c_std;  c_std.name = "std"; c_std.dtype = WarpType::GERMAN_STRING; c_std.nullable = true;
    ResultColumn c_cnt;  c_cnt.name = "count"; c_cnt.dtype = WarpType::INT64;
    ResultColumn c_npct; c_npct.name = "null_percentage"; c_npct.dtype = WarpType::GERMAN_STRING;

    auto push_gs = [](ResultColumn& col, const std::string& s, bool is_null = false) {
        if (col.nullable) col.valid.push_back(is_null ? 0 : 1);
        GermanString g = is_null ? GermanString{} : gs_encode(s, col.blob);
        col.data.insert(col.data.end(), reinterpret_cast<const uint8_t*>(&g),
                        reinterpret_cast<const uint8_t*>(&g) + sizeof(GermanString));
    };
    auto push_i64 = [](ResultColumn& col, int64_t v) {
        col.data.insert(col.data.end(), reinterpret_cast<const uint8_t*>(&v),
                        reinterpret_cast<const uint8_t*>(&v) + 8);
    };
    auto fmt_dbl = [](double d) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.6g", d);
        return std::string(buf);
    };

    int64_t nr = src.num_rows;
    for (const auto& col : src.columns) {
        push_gs(c_name, col.name);
        push_gs(c_type, readable_sql_type(col));
        push_i64(c_cnt, nr);

        int64_t null_cnt = 0;
        int64_t non_null = 0;
        double mean = 0.0, m2 = 0.0;
        bool is_num = (col.dtype == WarpType::INT32 || col.dtype == WarpType::INT64 ||
                       col.dtype == WarpType::FLOAT32 || col.dtype == WarpType::FLOAT64 ||
                       col.dtype == WarpType::DECIMAL64 || col.dtype == WarpType::DECIMAL128);
        bool has_mm = false;
        double min_d = 0.0, max_d = 0.0;
        int64_t min_i = 0, max_i = 0;
        __int128 min_128 = 0, max_128 = 0;
        std::string min_s, max_s;
        std::unordered_set<std::string> uniq_s;
        std::unordered_set<int64_t> uniq_i;
        std::unordered_set<uint64_t> uniq_u;

        for (int64_t r = 0; r < nr; ++r) {
            if (col.nullable && static_cast<size_t>(r) < col.valid.size() && col.valid[static_cast<size_t>(r)] == 0) {
                ++null_cnt;
                continue;
            }
            ++non_null;
            if (is_nested(col.dtype)) continue;
            switch (col.dtype) {
                case WarpType::BOOL: {
                    int64_t v = col.data[static_cast<size_t>(r)] ? 1 : 0;
                    uniq_i.insert(v);
                    if (!has_mm) { min_i = max_i = v; has_mm = true; }
                    else { if (v < min_i) min_i = v; if (v > max_i) max_i = v; }
                    break;
                }
                case WarpType::INT32:
                case WarpType::DATE32: {
                    int64_t v = static_cast<int64_t>(reinterpret_cast<const int32_t*>(col.data.data())[r]);
                    uniq_i.insert(v);
                    if (!has_mm) { min_i = max_i = v; has_mm = true; }
                    else { if (v < min_i) min_i = v; if (v > max_i) max_i = v; }
                    if (is_num) {
                        double x = static_cast<double>(v);
                        double d1 = x - mean; mean += d1 / static_cast<double>(non_null); m2 += d1 * (x - mean);
                    }
                    break;
                }
                case WarpType::INT64:
                case WarpType::TIMESTAMP:
                case WarpType::TIMESTAMPTZ:
                case WarpType::TIME:
                case WarpType::DECIMAL64: {
                    int64_t v = reinterpret_cast<const int64_t*>(col.data.data())[r];
                    uniq_i.insert(v);
                    if (!has_mm) { min_i = max_i = v; has_mm = true; }
                    else { if (v < min_i) min_i = v; if (v > max_i) max_i = v; }
                    if (is_num) {
                        double x = (col.dtype == WarpType::DECIMAL64)
                                       ? (static_cast<double>(v) / static_cast<double>(pow10_i64(col.decimal_scale)))
                                       : static_cast<double>(v);
                        double d1 = x - mean; mean += d1 / static_cast<double>(non_null); m2 += d1 * (x - mean);
                    }
                    break;
                }
                case WarpType::DECIMAL128: {
                    __int128 v = reinterpret_cast<const __int128*>(col.data.data())[r];
                    uniq_s.insert(i128_to_string(v));
                    if (!has_mm) { min_128 = max_128 = v; has_mm = true; }
                    else { if (v < min_128) min_128 = v; if (v > max_128) max_128 = v; }
                    double x = static_cast<double>(v) / static_cast<double>(pow10_i128(col.decimal_scale));
                    double d1 = x - mean; mean += d1 / static_cast<double>(non_null); m2 += d1 * (x - mean);
                    break;
                }
                case WarpType::FLOAT32:
                case WarpType::FLOAT64: {
                    double v = (col.dtype == WarpType::FLOAT32)
                                   ? static_cast<double>(reinterpret_cast<const float*>(col.data.data())[r])
                                   : reinterpret_cast<const double*>(col.data.data())[r];
                    uint64_t bits = 0; std::memcpy(&bits, &v, 8);
                    uniq_u.insert(bits);
                    if (!has_mm) { min_d = max_d = v; has_mm = true; }
                    else { if (v < min_d) min_d = v; if (v > max_d) max_d = v; }
                    double d1 = v - mean; mean += d1 / static_cast<double>(non_null); m2 += d1 * (v - mean);
                    break;
                }
                case WarpType::DICT_STRING: {
                    int32_t cd = reinterpret_cast<const int32_t*>(col.data.data())[r];
                    std::string sv = (cd >= 0 && static_cast<size_t>(cd) < col.dict_values.size())
                                         ? col.dict_values[static_cast<size_t>(cd)] : "";
                    uniq_s.insert(sv);
                    if (!has_mm) { min_s = max_s = sv; has_mm = true; }
                    else { if (sv < min_s) min_s = sv; if (sv > max_s) max_s = sv; }
                    break;
                }
                case WarpType::GERMAN_STRING: {
                    std::string sv = gs_decode(reinterpret_cast<const GermanString*>(col.data.data())[r], col.blob.data());
                    uniq_s.insert(sv);
                    if (!has_mm) { min_s = max_s = sv; has_mm = true; }
                    else { if (sv < min_s) min_s = sv; if (sv > max_s) max_s = sv; }
                    break;
                }
                case WarpType::LIST:
                case WarpType::STRUCT:
                case WarpType::MAP:
                    break;
            }
        }

        if (!has_mm) {
            push_gs(c_min, "", true);
            push_gs(c_max, "", true);
        } else if (col.dtype == WarpType::BOOL) {
            push_gs(c_min, min_i ? "true" : "false");
            push_gs(c_max, max_i ? "true" : "false");
        } else if (col.dtype == WarpType::INT32 || col.dtype == WarpType::INT64) {
            push_gs(c_min, std::to_string(min_i));
            push_gs(c_max, std::to_string(max_i));
        } else if (col.dtype == WarpType::DATE32) {
            push_gs(c_min, format_date_literal(static_cast<int32_t>(min_i)));
            push_gs(c_max, format_date_literal(static_cast<int32_t>(max_i)));
        } else if (col.dtype == WarpType::TIMESTAMP || col.dtype == WarpType::TIMESTAMPTZ) {
            push_gs(c_min, format_timestamp_literal(min_i, col.dtype == WarpType::TIMESTAMPTZ));
            push_gs(c_max, format_timestamp_literal(max_i, col.dtype == WarpType::TIMESTAMPTZ));
        } else if (col.dtype == WarpType::TIME) {
            push_gs(c_min, format_time_literal(min_i));
            push_gs(c_max, format_time_literal(max_i));
        } else if (col.dtype == WarpType::DECIMAL64) {
            push_gs(c_min, format_decimal_i128(static_cast<__int128>(min_i), col.decimal_scale));
            push_gs(c_max, format_decimal_i128(static_cast<__int128>(max_i), col.decimal_scale));
        } else if (col.dtype == WarpType::DECIMAL128) {
            push_gs(c_min, format_decimal_i128(min_128, col.decimal_scale));
            push_gs(c_max, format_decimal_i128(max_128, col.decimal_scale));
        } else if (col.dtype == WarpType::FLOAT32 || col.dtype == WarpType::FLOAT64) {
            push_gs(c_min, fmt_dbl(min_d));
            push_gs(c_max, fmt_dbl(max_d));
        } else {
            push_gs(c_min, min_s);
            push_gs(c_max, max_s);
        }

        int64_t uniq = static_cast<int64_t>(std::max({uniq_s.size(), uniq_i.size(), uniq_u.size()}));
        push_i64(c_uniq, uniq);

        if (is_num && non_null > 0) {
            push_gs(c_avg, fmt_dbl(mean));
            if (non_null >= 2) push_gs(c_std, fmt_dbl(std::sqrt(m2 / static_cast<double>(non_null - 1))));
            else push_gs(c_std, "", true);
        } else {
            push_gs(c_avg, "", true);
            push_gs(c_std, "", true);
        }

        char pbuf[32];
        double pct = (nr > 0) ? (100.0 * static_cast<double>(null_cnt) / static_cast<double>(nr)) : 0.0;
        std::snprintf(pbuf, sizeof(pbuf), "%.2f%%", pct);
        push_gs(c_npct, pbuf);
        ++out.num_rows;
    }

    out.columns = {std::move(c_name), std::move(c_type), std::move(c_min), std::move(c_max),
                   std::move(c_uniq), std::move(c_avg), std::move(c_std), std::move(c_cnt), std::move(c_npct)};
    return out;
}

}  // namespace

ExprAstPtr Session::resolve_subqueries_in_expr(
    const ExprAstPtr& expr,
    const ExecOptions& opts,
    std::unordered_map<std::string, std::shared_ptr<TableMeta>>& scope_tables,
    SelectStmt* enclosing_stmt,
    std::vector<std::string>* temp_dirs,
    double* extra_compile_ms,
    double* extra_exec_ms,
    double* extra_wall_ms) {
    if (!expr) return nullptr;

    if (expr->kind == ExprAst::Kind::ScalarSubquery) {
        // Check if correlated scalar aggregate subquery (e.g. TPC-H Q2, Q17, Q20)
        if (enclosing_stmt && temp_dirs && expr->subquery && expr->subquery->branches.size() == 1 && expr->subquery->ctes.empty()) {
            const auto& sub_s = *expr->subquery->branches[0];
            if (sub_s.has_from && sub_s.group_by.empty() && sub_s.items.size() == 1 && ast_has_agg_fn(sub_s.items[0].expr, &udfs_)) {
                ScopeNames outer_sc = collect_select_scope(*enclosing_stmt, scope_tables);
                ScopeNames inner_sc = collect_select_scope(sub_s, scope_tables);
                if (expr_has_outer_ref(sub_s.where_expr, inner_sc, outer_sc)) {
                    // Neumann unnesting: split correlation equalities, group inner query by inner keys, join into outer!
                    std::vector<ExprAstPtr> wcs, pure_inner;
                    std::vector<std::pair<ExprAstPtr, ExprAstPtr>> corr_eqs; // (outer_expr, inner_expr)
                    split_and_ast(sub_s.where_expr, wcs);
                    bool can_unnest = true;
                    for (const auto& c : wcs) {
                        bool has_out = expr_has_outer_ref(c, inner_sc, outer_sc);
                        if (!has_out) {
                            pure_inner.push_back(c);
                        } else if (c->kind == ExprAst::Kind::Binary && c->sval == "=") {
                            bool lo = expr_has_outer_ref(c->left, inner_sc, outer_sc);
                            bool li = expr_has_inner_ref(c->left, inner_sc, outer_sc);
                            bool ro = expr_has_outer_ref(c->right, inner_sc, outer_sc);
                            bool ri = expr_has_inner_ref(c->right, inner_sc, outer_sc);
                            if (lo && !li && ri && !ro) corr_eqs.emplace_back(c->left, c->right);
                            else if (ro && !ri && li && !lo) corr_eqs.emplace_back(c->right, c->left);
                            else can_unnest = false;
                        } else {
                            can_unnest = false;
                        }
                    }
                    if (can_unnest && !corr_eqs.empty()) {
                        SelectStmt grouped = sub_s;
                        grouped.where_expr = join_and_ast(pure_inner);
                        grouped.items.clear();
                        grouped.group_by.clear();
                        for (size_t k = 0; k < corr_eqs.size(); ++k) {
                            grouped.items.push_back({corr_eqs[k].second, "_ck" + std::to_string(k)});
                            grouped.group_by.push_back(corr_eqs[k].second);
                        }
                        grouped.items.push_back({sub_s.items[0].expr, "_agg_val"});
                        // Magic-Set Semi-Join Pushdown (SIP): narrow correlated grouped inner query by outer SEMI joins
                        // (e.g. TPC-H Q20) or selective single-table outer filters (e.g. TPC-H Q2, Q17) on correlation keys!
                        bool added_magic = false;
                        auto inner_from_it = scope_tables.find(to_lower(grouped.from.table_name));
                        int64_t inner_rows = (inner_from_it != scope_tables.end()) ? inner_from_it->second->num_rows : 0;
                        for (size_t k = 0; k < corr_eqs.size() && !added_magic; ++k) {
                            const auto& oe = corr_eqs[k].first;
                            const auto& ie = corr_eqs[k].second;
                            if (!oe || oe->kind != ExprAst::Kind::Column) continue;
                            std::string ocol_l = to_lower(oe->sval);
                            // Case A: outer query already has a SEMI join equating `oe` to a materialized IN-subquery table
                            for (const auto& ej : enclosing_stmt->joins) {
                                if (ej.join_type != "SEMI" || ej.right.table_name.empty() || !ej.on_expr) continue;
                                if (ej.on_expr->kind == ExprAst::Kind::Binary && ej.on_expr->sval == "=") {
                                    ExprAstPtr a = ej.on_expr->left, b = ej.on_expr->right;
                                    std::string ej_al = to_lower(ej.right.alias.empty() ? ej.right.table_name : ej.right.alias);
                                    ExprAstPtr semi_col;
                                    if (a && b && a->kind == ExprAst::Kind::Column && b->kind == ExprAst::Kind::Column) {
                                        if (to_lower(a->sval) == ocol_l && to_lower(b->table_name) == ej_al) semi_col = b;
                                        else if (to_lower(b->sval) == ocol_l && to_lower(a->table_name) == ej_al) semi_col = a;
                                    }
                                    if (semi_col) {
                                        std::string msa = "_ms_" + std::to_string(++tmp_seq_);
                                        JoinAst mja;
                                        mja.join_type = "SEMI";
                                        mja.right = ej.right;
                                        mja.right.alias = msa;
                                        auto meq = std::make_shared<ExprAst>();
                                        meq->kind = ExprAst::Kind::Binary;
                                        meq->sval = "=";
                                        meq->left = ie;
                                        auto rc = std::make_shared<ExprAst>();
                                        rc->kind = ExprAst::Kind::Column;
                                        rc->table_name = msa;
                                        rc->sval = semi_col->sval;
                                        meq->right = rc;
                                        mja.on_expr = meq;
                                        grouped.joins.push_back(std::move(mja));
                                        added_magic = true;
                                        break;
                                    }
                                }
                            }
                            if (added_magic) break;
                            // Case B: outer table owning `oe` is smaller than inner table and has selective single-table WHERE filters
                            std::vector<TableSourceAst> cand_ts;
                            if (enclosing_stmt->has_from && !enclosing_stmt->from.table_name.empty()) cand_ts.push_back(enclosing_stmt->from);
                            for (const auto& ej : enclosing_stmt->joins) {
                                if ((ej.join_type == "INNER" || ej.join_type == "COMMA") && !ej.right.table_name.empty()) {
                                    cand_ts.push_back(ej.right);
                                }
                            }
                            for (const auto& ts : cand_ts) {
                                std::string tn_l = to_lower(ts.table_name);
                                std::string ta_l = to_lower(ts.alias.empty() ? ts.table_name : ts.alias);
                                auto tit = scope_tables.find(tn_l);
                                if (tit == scope_tables.end()) continue;
                                const auto& tm = tit->second;
                                if (inner_rows <= 0 || tm->num_rows * 2 >= inner_rows) continue;
                                if (!oe->table_name.empty() && to_lower(oe->table_name) != ta_l && to_lower(oe->table_name) != tn_l) continue;
                                bool has_col = false;
                                for (const auto& c : tm->columns) if (to_lower(c.name) == ocol_l) { has_col = true; break; }
                                if (!has_col) continue;
                                std::vector<ExprAstPtr> ow_cs, ts_filts;
                                split_and_ast(enclosing_stmt->where_expr, ow_cs);
                                for (const auto& wc : ow_cs) {
                                    if (ast_has_subquery_node(wc)) continue;
                                    int ccnt = 0;
                                    if (ast_only_refs_single_table(wc, ta_l, tn_l, tm, ccnt) && ccnt > 0) {
                                        ts_filts.push_back(wc);
                                    }
                                }
                                if (!ts_filts.empty()) {
                                    std::string msa = "_ms_" + std::to_string(++tmp_seq_);
                                    JoinAst mja;
                                    mja.join_type = "SEMI";
                                    mja.right = ts;
                                    mja.right.alias = msa;
                                    std::vector<ExprAstPtr> mon;
                                    auto meq = std::make_shared<ExprAst>();
                                    meq->kind = ExprAst::Kind::Binary;
                                    meq->sval = "=";
                                    meq->left = ie;
                                    auto rc = std::make_shared<ExprAst>();
                                    rc->kind = ExprAst::Kind::Column;
                                    rc->table_name = msa;
                                    rc->sval = oe->sval;
                                    meq->right = rc;
                                    mon.push_back(meq);
                                    for (const auto& f : ts_filts) mon.push_back(requalify_all_cols(f, msa));
                                    mja.on_expr = join_and_ast(mon);
                                    grouped.joins.push_back(std::move(mja));
                                    added_magic = true;
                                    break;
                                }
                            }
                        }
                        ExecOptions sub_opts = opts;
                        sub_opts.use_worker = 0;
                        auto sr = execute_select_stmt(grouped, sub_opts, scope_tables);
                        if (extra_compile_ms) *extra_compile_ms += sr.stats.compile_ms;
                        if (extra_exec_ms) *extra_exec_ms += sr.stats.exec_ms;
                        if (extra_wall_ms) *extra_wall_ms += sr.stats.wall_exec_ms;

                        std::string tname = "_corr_agg_" + std::to_string(++tmp_seq_);
                        std::string tdir = db_dir_ + "/" + tname;
                        temp_dirs->push_back(tdir);
                        scope_tables[tname] = write_result_as_table(sr.table, tdir, tname);

                        JoinAst ja;
                        ja.join_type = "INNER";
                        ja.right.table_name = tname;
                        ja.right.alias = tname;
                        std::vector<ExprAstPtr> on_cs;
                        for (size_t k = 0; k < corr_eqs.size(); ++k) {
                            auto eq = std::make_shared<ExprAst>();
                            eq->kind = ExprAst::Kind::Binary;
                            eq->sval = "=";
                            eq->left = corr_eqs[k].first;
                            auto rc = std::make_shared<ExprAst>();
                            rc->kind = ExprAst::Kind::Column;
                            rc->table_name = tname;
                            rc->sval = "_ck" + std::to_string(k);
                            eq->right = rc;
                            on_cs.push_back(eq);
                        }
                        ja.on_expr = join_and_ast(on_cs);
                        enclosing_stmt->joins.push_back(std::move(ja));

                        auto col = std::make_shared<ExprAst>();
                        col->kind = ExprAst::Kind::Column;
                        col->table_name = tname;
                        col->sval = "_agg_val";
                        return col;
                    }
                }
            }
        }
        // Non-correlated scalar subquery
        ExecOptions sub_opts = opts;
        sub_opts.use_worker = 0;
        auto sr = execute_query_stmt(*expr->subquery, sub_opts, scope_tables);
        if (extra_compile_ms) *extra_compile_ms += sr.stats.compile_ms;
        if (extra_exec_ms) *extra_exec_ms += sr.stats.exec_ms;
        if (extra_wall_ms) *extra_wall_ms += sr.stats.wall_exec_ms;
        if (sr.table.num_rows == 0 || sr.table.columns.empty()) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitNull;
            return n;
        }
        return result_cell_to_lit(sr.table.columns[0], 0);
    }

    if (expr->kind == ExprAst::Kind::ExistsSubquery) {
        // Check if correlated EXISTS / NOT EXISTS (e.g. TPC-H Q4, Q21, Q22)
        if (enclosing_stmt && temp_dirs && expr->subquery && expr->subquery->branches.size() == 1 && expr->subquery->ctes.empty()) {
            const auto& sub_s = *expr->subquery->branches[0];
            if (sub_s.has_from && sub_s.joins.empty() && sub_s.group_by.empty() && !sub_s.from.subquery) {
                ScopeNames outer_sc = collect_select_scope(*enclosing_stmt, scope_tables);
                ScopeNames inner_sc = collect_select_scope(sub_s, scope_tables);
                if (expr_has_outer_ref(sub_s.where_expr, inner_sc, outer_sc)) {
                    std::string jalias = "_ex_" + std::to_string(++tmp_seq_);
                    JoinAst ja;
                    ja.join_type = expr->negated ? "ANTI" : "SEMI";
                    ja.right = sub_s.from;
                    if (!ja.right.file_path.empty()) {
                        materialize_file_source(ja.right, scope_tables, *temp_dirs);
                    }
                    ja.right.alias = jalias;
                    ja.on_expr = qualify_inner_cols(sub_s.where_expr, inner_sc, outer_sc, jalias);
                    enclosing_stmt->joins.push_back(std::move(ja));
                    auto t = std::make_shared<ExprAst>();
                    t->kind = ExprAst::Kind::LitBool;
                    t->bval = true;
                    return t;
                }
            }
        }
        ExecOptions sub_opts = opts;
        sub_opts.use_worker = 0;
        auto sr = execute_query_stmt(*expr->subquery, sub_opts, scope_tables);
        if (extra_compile_ms) *extra_compile_ms += sr.stats.compile_ms;
        if (extra_exec_ms) *extra_exec_ms += sr.stats.exec_ms;
        if (extra_wall_ms) *extra_wall_ms += sr.stats.wall_exec_ms;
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
        if (extra_compile_ms) *extra_compile_ms += sr.stats.compile_ms;
        if (extra_exec_ms) *extra_exec_ms += sr.stats.exec_ms;
        if (extra_wall_ms) *extra_wall_ms += sr.stats.wall_exec_ms;
        ExprAstPtr lhs = resolve_subqueries_in_expr(expr->left, opts, scope_tables, enclosing_stmt, temp_dirs, extra_compile_ms, extra_exec_ms, extra_wall_ms);
        // For large IN / NOT IN subqueries (> 32 rows), rewrite into hash SEMI / ANTI join (TPC-H Q16, Q18, Q20)!
        if (enclosing_stmt && temp_dirs && !sr.table.columns.empty() && sr.table.num_rows > 32) {
            bool has_null = false;
            const auto& c0 = sr.table.columns[0];
            if (c0.nullable && !c0.valid.empty()) {
                for (uint8_t v : c0.valid) if (v == 0) { has_null = true; break; }
            }
            if (expr->negated && has_null) {
                auto f = std::make_shared<ExprAst>();
                f->kind = ExprAst::Kind::LitBool;
                f->bval = false;
                return f;
            }
            std::string tname = "_in_sub_" + std::to_string(++tmp_seq_);
            std::string tdir = db_dir_ + "/" + tname;
            temp_dirs->push_back(tdir);
            // Rename col 0 cleanly to "_k"
            ResultTable rt = std::move(sr.table);
            rt.columns.resize(1);
            rt.columns[0].name = "_k";
            scope_tables[tname] = write_result_as_table(rt, tdir, tname);

            JoinAst ja;
            ja.join_type = expr->negated ? "ANTI" : "SEMI";
            ja.right.table_name = tname;
            ja.right.alias = tname;
            auto eq = std::make_shared<ExprAst>();
            eq->kind = ExprAst::Kind::Binary;
            eq->sval = "=";
            eq->left = lhs;
            auto rc = std::make_shared<ExprAst>();
            rc->kind = ExprAst::Kind::Column;
            rc->table_name = tname;
            rc->sval = "_k";
            eq->right = rc;
            ja.on_expr = eq;
            enclosing_stmt->joins.push_back(std::move(ja));

            auto t = std::make_shared<ExprAst>();
            t->kind = ExprAst::Kind::LitBool;
            t->bval = true;
            return t;
        }
        auto n = std::make_shared<ExprAst>();
        n->kind = ExprAst::Kind::InList;
        n->negated = expr->negated;
        n->left = lhs;
        if (!sr.table.columns.empty()) {
            for (int64_t r = 0; r < sr.table.num_rows; ++r) {
                n->args.push_back(result_cell_to_lit(sr.table.columns[0], r));
            }
        }
        return n;
    }

    auto copy = std::make_shared<ExprAst>(*expr);
    copy->left = resolve_subqueries_in_expr(expr->left, opts, scope_tables, enclosing_stmt, temp_dirs, extra_compile_ms, extra_exec_ms, extra_wall_ms);
    copy->right = resolve_subqueries_in_expr(expr->right, opts, scope_tables, enclosing_stmt, temp_dirs, extra_compile_ms, extra_exec_ms, extra_wall_ms);
    copy->third = resolve_subqueries_in_expr(expr->third, opts, scope_tables, enclosing_stmt, temp_dirs, extra_compile_ms, extra_exec_ms, extra_wall_ms);
    for (auto& a : copy->args) a = resolve_subqueries_in_expr(a, opts, scope_tables, enclosing_stmt, temp_dirs, extra_compile_ms, extra_exec_ms, extra_wall_ms);
    for (auto& wt : copy->whens) {
        wt.first = resolve_subqueries_in_expr(wt.first, opts, scope_tables, enclosing_stmt, temp_dirs, extra_compile_ms, extra_exec_ms, extra_wall_ms);
        wt.second = resolve_subqueries_in_expr(wt.second, opts, scope_tables, enclosing_stmt, temp_dirs, extra_compile_ms, extra_exec_ms, extra_wall_ms);
    }
    return copy;
}

ExecResult Session::execute_select_stmt(
    const SelectStmt& stmt,
    const ExecOptions& opts,
    std::unordered_map<std::string, std::shared_ptr<TableMeta>>& scope_tables) {
    SelectStmt resolved = stmt;
    double extra_compile_ms = 0.0;
    double extra_exec_ms = 0.0;
    double extra_wall_ms = 0.0;
    std::vector<std::string> temp_dirs;
    std::vector<std::shared_ptr<TableMeta>> temp_shms;
    struct ShmGuard {
        std::vector<std::shared_ptr<TableMeta>>& shms;
        ~ShmGuard() {
            for (auto& tm : shms) {
                if (tm && tm->shm_fd >= 0) {
                    ::close(tm->shm_fd);
                    tm->shm_fd = -1;
                }
            }
        }
    } shm_guard{temp_shms};

    auto store_ephemeral_rt = [&](const ResultTable& rt, const std::string& prefix) -> std::string {
        std::string tname = prefix + std::to_string(++tmp_seq_);
        if (rt.num_rows <= 65536) {
            auto stm = pack_result_to_shm(tname, rt);
            temp_shms.push_back(stm);
            scope_tables[tname] = std::move(stm);
        } else {
            std::string tdir = db_dir_ + "/" + tname;
            temp_dirs.push_back(tdir);
            scope_tables[tname] = write_result_as_table(rt, tdir, tname);
        }
        return tname;
    };

    auto materialize_source = [&](TableSourceAst& ts) {
        if (!ts.values_rows.empty()) {
            ResultTable vrt = build_values_result(ts.values_rows, ts.col_aliases, opts.params);
            ts.table_name = store_ephemeral_rt(vrt, "_val_");
            ts.values_rows.clear();
            return;
        }
        if (!ts.tvf_name.empty()) {
            ResultTable trt = build_tvf_series_result(ts.tvf_name, ts.tvf_args, ts.col_aliases, opts.params);
            ts.table_name = store_ephemeral_rt(trt, "_tvf_");
            ts.tvf_name.clear();
            ts.tvf_args.clear();
            return;
        }
        if (ts.subquery && ts.subquery->ctes.empty() && ts.subquery->branches.size() == 1 &&
            ts.subquery->outer_order_by.empty() && !ts.subquery->outer_limit.has_value() && ts.subquery->outer_offset == 0) {
            const auto& br = *ts.subquery->branches[0];
            if (br.has_from && !br.from.values_rows.empty() && br.joins.empty() &&
                !br.where_expr && br.group_by.empty() && !br.having_expr && br.order_by.empty() &&
                !br.limit.has_value() && br.offset == 0 && !br.distinct &&
                br.items.size() == 1 && br.items[0].expr && br.items[0].expr->kind == ExprAst::Kind::Star) {
                ResultTable vrt = build_values_result(br.from.values_rows, ts.col_aliases, opts.params);
                ts.table_name = store_ephemeral_rt(vrt, "_val_");
                ts.subquery.reset();
                return;
            }
        }
        // Expand direct file source ('file.parquet' / 'file.csv')
        if (!ts.file_path.empty()) {
            materialize_file_source(ts, scope_tables, temp_dirs, &resolved, &opts.params);
            return;
        }
        // Expand registered VIEW if table_name matches a view and not shadowed by a CTE/table
        if (!ts.subquery && !ts.table_name.empty()) {
            std::string ln = to_lower(ts.table_name);
            if (!scope_tables.contains(ln)) {
                auto vit = views_.find(ln);
                if (vit != views_.end()) {
                    ParsedStmt vp = parse_sql(vit->second);
                    ts.subquery = vp.query;
                    if (ts.alias.empty()) ts.alias = ts.table_name;
                    ts.table_name.clear();
                }
            }
        }
        if (!ts.subquery) return;
        ExecOptions sub_opts = opts;
        sub_opts.use_worker = 0;
        auto sr = execute_query_stmt(*ts.subquery, sub_opts, scope_tables);
        extra_compile_ms += sr.stats.compile_ms;
        extra_exec_ms += sr.stats.exec_ms;
        extra_wall_ms += sr.stats.wall_exec_ms;
        // Apply derived-table explicit column aliases: AS c_orders (c_custkey, c_count)
        if (!ts.col_aliases.empty()) {
            for (size_t ci = 0; ci < ts.col_aliases.size() && ci < sr.table.columns.size(); ++ci) {
                sr.table.columns[ci].name = ts.col_aliases[ci];
            }
        }
        std::string tname = "_sub_" + std::to_string(++tmp_seq_);
        std::string tdir = db_dir_ + "/" + tname;
        temp_dirs.push_back(tdir);
        scope_tables[tname] = write_result_as_table(sr.table, tdir, tname);
        ts.table_name = tname;
        ts.subquery.reset();
    };

    if (!resolved.has_from || resolved.from.unnest_expr != nullptr) {
        TableSourceAst orig_unnest;
        bool had_from_unnest = (resolved.has_from && resolved.from.unnest_expr != nullptr);
        if (had_from_unnest) orig_unnest = resolved.from;
        ResultTable dummy;
        dummy.num_rows = 1;
        ResultColumn dc; dc.name = "_one"; dc.dtype = WarpType::INT32; dc.data.assign(4, static_cast<uint8_t>(0));
        dummy.columns.push_back(std::move(dc));
        std::string tname = "_dual_" + std::to_string(++tmp_seq_);
        std::string tdir = db_dir_ + "/" + tname;
        temp_dirs.push_back(tdir);
        scope_tables[tname] = write_result_as_table(dummy, tdir, tname);
        resolved.has_from = true;
        resolved.from = TableSourceAst{};
        resolved.from.table_name = tname;
        resolved.from.alias = tname;
        if (had_from_unnest) {
            JoinAst jc;
            jc.join_type = "CROSS";
            jc.right = std::move(orig_unnest);
            resolved.joins.insert(resolved.joins.begin(), std::move(jc));
            for (auto& j : resolved.joins) materialize_source(j.right);
        }
    } else {
        while (try_merge_simple_derived_table(resolved)) {}
        materialize_source(resolved.from);
        for (auto& j : resolved.joins) materialize_source(j.right);
    }

    // Resolve scalar / IN / EXISTS (including correlated decorrelation!) in WHERE, HAVING, SELECT
    resolved.where_expr = resolve_subqueries_in_expr(resolved.where_expr, opts, scope_tables, &resolved, &temp_dirs, &extra_compile_ms, &extra_exec_ms, &extra_wall_ms);
    resolved.having_expr = resolve_subqueries_in_expr(resolved.having_expr, opts, scope_tables, nullptr, &temp_dirs, &extra_compile_ms, &extra_exec_ms, &extra_wall_ms);
    for (auto& it : resolved.items) it.expr = resolve_subqueries_in_expr(it.expr, opts, scope_tables, nullptr, &temp_dirs, &extra_compile_ms, &extra_exec_ms, &extra_wall_ms);

    // Tiered Execution: Tiny-Table Zero-Compile Evaluator (VALUES, GENERATE_SERIES, RANGE, small files, and tiny tables in < 1 ms)
    if (auto te = try_execute_tiny_eval(resolved, opts, scope_tables)) {
        for (const auto& td : temp_dirs) remove_dir_quiet(td);
        te->stats.compile_ms += extra_compile_ms;
        te->stats.exec_ms += extra_exec_ms;
        te->stats.wall_exec_ms += extra_wall_ms;
        return *te;
    }

    auto t_ppc0 = std::chrono::steady_clock::now();
    auto apply_mem_limit = [&](QueryPlan& qp) {
        if (memory_limit_bytes_ == 0) return;
        qp.memory_limit_bytes = memory_limit_bytes_;
        qp.spill_dir = temp_directory_.empty() ? "/tmp" : temp_directory_;
        if (qp.dense_agg_range.has_value()) {
            uint64_t span = static_cast<uint64_t>(qp.dense_agg_range->second - qp.dense_agg_range->first + 1);
            if (span * 64ULL * 16ULL > memory_limit_bytes_ / 2ULL) {
                qp.dense_agg_range.reset();
                qp.dense_agg_key_ranges.clear();
            }
        }
        if (!qp.group_keys.empty() && !qp.use_sorted_streaming_agg && !qp.dense_agg_range.has_value()) {
            bool pod_ok = true;
            for (const auto& gk : qp.group_keys) {
                if (std::get<1>(gk)->dtype == WarpType::GERMAN_STRING || is_nested(std::get<1>(gk)->dtype)) pod_ok = false;
            }
            for (const auto& ag : qp.aggregates) {
                if (ag.filter || (ag.arg && (ag.arg->dtype == WarpType::GERMAN_STRING || is_nested(ag.arg->dtype))) ||
                    (ag.func != "COUNT_STAR" && ag.func != "COUNT" && ag.func != "SUM" && ag.func != "AVG" &&
                     ag.func != "MIN" && ag.func != "MAX")) {
                    pod_ok = false;
                }
            }
            if (pod_ok) qp.use_radix_agg = true;
        }
    };
    SQLPlanner planner(scope_tables, udfs_);
    QueryPlan plan = planner.plan_select(resolved, opts.params);
    apply_mem_limit(plan);
    std::string b = opts.backend.empty() ? backend_ : opts.backend;
    CodegenOptions cg_opts = codegen_options_for(b, !plan.udfs_used.empty());
    std::string cpp_src = generate_query_cpp(plan, false, true, cg_opts);
    double ppc_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_ppc0).count();

    CompileArtifact art = compile_cpp(cpp_src, b, opts.use_cache, opts.emit_facts);

    int32_t th = (opts.threads > 0) ? opts.threads : threads_;
    bool use_w = (opts.use_worker >= 0 ? (opts.use_worker != 0) : persistent_workers_) && opts.use_cache && temp_dirs.empty();

    bool need_rg_file = (plan.zone_maps.pruned_row_groups > 0 && !plan.params.empty());
    bool use_shm_fast = use_w && !need_rg_file && out_shm_ptr_ != nullptr && !shm_fallback_dir_.empty();

    std::string run_tmp;
    std::string out_dir;
    std::string rg_path;
    if (use_shm_fast) {
        out_dir = shm_fallback_dir_;
    } else {
        run_tmp = make_temp_dir("warpdb_run_");
        out_dir = run_tmp + "/out";
        ensure_dir(out_dir);
        if (need_rg_file) {
            rg_path = run_tmp + "/active_rgs.bin";
            FILE* rf = std::fopen(rg_path.c_str(), "wb");
            if (rf) {
                if (!plan.zone_maps.active_rg_indices.empty()) {
                    std::fwrite(plan.zone_maps.active_rg_indices.data(), sizeof(int32_t), plan.zone_maps.active_rg_indices.size(), rf);
                }
                std::fclose(rf);
            }
        }
    }

    std::vector<std::pair<int32_t, std::string>> param_cli;
    for (const auto& kv : plan.params) {
        auto pit = opts.params.find(kv.first);
        if (pit == opts.params.end()) {
            if (!run_tmp.empty()) remove_dir_quiet(run_tmp);
            for (const auto& td : temp_dirs) remove_dir_quiet(td);
            throw std::runtime_error("Missing parameter binding for $" + std::to_string(kv.first));
        }
        param_cli.emplace_back(kv.first, format_param_str(pit->second, kv.second, plan));
    }

    double wall_ms = 0.0;
    bool got_shm = false;
    try {
        if (use_w) {
            std::ostringstream req;
            req << out_dir << "\t" << (rg_path.empty() ? "-" : rg_path) << "\t" << th;
            for (const auto& pv : param_cli) req << "\t" << pv.second;
            auto t0 = std::chrono::steady_clock::now();
            PersistentWorker* w = get_or_start_worker(plan, art);
            got_shm = w->request(req.str());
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
            if (cancel_shm_fd_ >= 0) { cmd.push_back("--cancel-fd"); cmd.push_back(std::to_string(cancel_shm_fd_)); }
            if (memory_limit_bytes_ > 0) {
                cmd.push_back("--mem-limit"); cmd.push_back(std::to_string(memory_limit_bytes_));
                cmd.push_back("--spill-dir"); cmd.push_back(temp_directory_.empty() ? "/tmp" : temp_directory_);
            }
            if (!rg_path.empty()) { cmd.push_back("--rg-file"); cmd.push_back(rg_path); }
            for (const auto& pv : param_cli) { cmd.push_back("--p" + std::to_string(pv.first)); cmd.push_back(pv.second); }

            auto t0 = std::chrono::steady_clock::now();
            SpawnResult sr = posix_spawn_capture(cmd, false);
            wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (sr.exit_code == 130 || is_cancelled()) {
                throw std::runtime_error("Query cancelled");
            }
            if (sr.exit_code != 0) {
                throw std::runtime_error("WarpDB binary failed (exit " + std::to_string(sr.exit_code) + "): " + sr.stderr_str);
            }
        }
    } catch (...) {
        if (!run_tmp.empty()) remove_dir_quiet(run_tmp);
        for (const auto& td : temp_dirs) remove_dir_quiet(td);
        throw;
    }

    double exec_ms = 0.0;
    int64_t spilled_b = 0;
    int32_t spill_f = 0;
    ResultTable rt = got_shm
                         ? read_result_shm(out_shm_ptr_, out_shm_bytes_, plan, exec_ms, &spilled_b, &spill_f)
                         : read_result_dir(out_dir, plan, exec_ms, &spilled_b, &spill_f);
    if (!run_tmp.empty()) remove_dir_quiet(run_tmp);
    for (const auto& td : temp_dirs) remove_dir_quiet(td);

    ExecResult er;
    er.table = std::move(rt);
    er.stats.backend = art.backend;
    er.stats.parse_plan_codegen_ms = ppc_ms;
    er.stats.compile_ms = art.compile_ms + extra_compile_ms;
    er.stats.exec_ms = exec_ms + extra_exec_ms;
    er.stats.wall_exec_ms = wall_ms + extra_wall_ms;
    er.stats.cache_hit = art.cache_hit;
    er.stats.binary_bytes = art.binary_bytes;
    er.stats.rows_returned = er.table.num_rows;
    er.stats.row_groups_total = plan.zone_maps.total_row_groups;
    er.stats.row_groups_scanned = plan.zone_maps.active_row_groups;
    er.stats.row_groups_pruned = plan.zone_maps.pruned_row_groups;
    er.stats.num_stages = 1;
    er.stats.num_compiles = 1 + static_cast<int32_t>(temp_dirs.size());
    er.stats.temp_dirs_used = static_cast<int32_t>(temp_dirs.size());
    er.stats.spilled_bytes = spilled_b;
    er.stats.spill_files = spill_f;
    er.stats.http_requests = last_http_stats_.requests;
    er.stats.http_bytes_read = last_http_stats_.bytes_read;
    er.stats.use_radix_agg = plan.use_radix_agg;
    er.stats.facts_json = art.facts_json;
    return er;
}

bool Session::try_build_multistage_plan(
    const QueryStmt& qstmt,
    const ExecOptions& opts,
    std::unordered_map<std::string, std::shared_ptr<TableMeta>>& scope_tables,
    MultiStagePlan& out_msp,
    std::vector<std::string>& temp_dirs) {
    out_msp = MultiStagePlan{};
    std::unordered_map<std::string, int32_t> disk_idx_by_path;

    auto add_disk_table = [&](const std::shared_ptr<TableMeta>& tm) -> int32_t {
        auto it = disk_idx_by_path.find(tm->path);
        if (it != disk_idx_by_path.end()) return it->second;
        int32_t idx = static_cast<int32_t>(out_msp.disk_tables.size());
        out_msp.disk_tables.push_back({tm, idx});
        disk_idx_by_path[tm->path] = idx;
        return idx;
    };

    auto add_stage = [&](QueryPlan&& plan,
                         bool is_scalar,
                         bool is_exists,
                         bool scalar_negated,
                         const std::string& vname,
                         const std::vector<std::string>& col_aliases,
                         bool single_in_key_col,
                         std::shared_ptr<TableMeta>* out_vmeta) -> int32_t {
        StageSpec st;
        st.stage_id = static_cast<int32_t>(out_msp.stages.size());
        st.is_scalar = is_scalar;
        st.is_exists = is_exists;
        st.scalar_negated = scalar_negated;

        if (is_scalar) {
            bool found_vis = false;
            for (const auto& oc : plan.outputs) {
                if (oc.hidden_order_col) continue;
                st.scalar_type = oc.expr->dtype;
                st.scalar_precision = oc.decimal_precision > 0 ? oc.decimal_precision : oc.expr->decimal_precision;
                st.scalar_scale = oc.decimal_scale > 0 ? oc.decimal_scale : oc.expr->decimal_scale;
                found_vis = true;
                break;
            }
            if (!found_vis || st.scalar_type == WarpType::DICT_STRING) return -1;
        } else if (is_exists) {
            st.scalar_type = WarpType::BOOL;
        }

        size_t n_slots = 1 + plan.joins.size();
        st.slot_inputs.reserve(n_slots);
        for (size_t s = 0; s < n_slots; ++s) {
            const auto& tbl = (s == 0) ? plan.probe_table : plan.joins[s - 1].build_table;
            if (!tbl) return -1;
            if (tbl->is_virtual) {
                st.slot_inputs.push_back({tbl->producer_stage, true});
            } else {
                st.slot_inputs.push_back({add_disk_table(tbl), false});
            }
        }
        for (const auto& kv : plan.params) {
            out_msp.params[kv.first] = kv.second;
        }
        if (out_vmeta) {
            auto vm = make_virtual_stage_meta(st.stage_id, vname, plan, col_aliases, single_in_key_col);
            st.virtual_meta = vm;
            *out_vmeta = vm;
        }
        st.plan = std::move(plan);
        out_msp.stages.push_back(std::move(st));
        return static_cast<int32_t>(out_msp.stages.size()) - 1;
    };

    std::function<bool(const QueryStmt&,
                       const std::unordered_map<std::string, std::shared_ptr<TableMeta>>&,
                       bool, bool, bool,
                       const std::string&,
                       const std::vector<std::string>&,
                       bool,
                       int32_t&,
                       std::shared_ptr<TableMeta>&)> lower_query;

    std::function<bool(const SelectStmt&,
                       std::unordered_map<std::string, std::shared_ptr<TableMeta>>,
                       bool, bool, bool,
                       const std::string&,
                       const std::vector<std::string>&,
                       bool,
                       int32_t&,
                       std::shared_ptr<TableMeta>&)> lower_select;

    std::function<bool(const ExprAstPtr&,
                       std::unordered_map<std::string, std::shared_ptr<TableMeta>>&,
                       SelectStmt*,
                       bool,
                       ExprAstPtr&)> lower_expr;

    lower_expr = [&](const ExprAstPtr& expr,
                     std::unordered_map<std::string, std::shared_ptr<TableMeta>>& local_tables,
                     SelectStmt* enclosing_stmt,
                     bool in_conjunction,
                     ExprAstPtr& out_expr) -> bool {
        if (!expr) { out_expr = nullptr; return true; }

        if (expr->kind == ExprAst::Kind::ScalarSubquery) {
            if (!expr->subquery || expr->subquery->branches.size() != 1) return false;
            if (enclosing_stmt && expr->subquery->ctes.empty()) {
                const auto& sub_s = *expr->subquery->branches[0];
                if (sub_s.has_from && sub_s.group_by.empty() && sub_s.items.size() == 1 && ast_has_agg_fn(sub_s.items[0].expr, &udfs_)) {
                    ScopeNames outer_sc = collect_select_scope(*enclosing_stmt, local_tables);
                    ScopeNames inner_sc = collect_select_scope(sub_s, local_tables);
                    if (expr_has_outer_ref(sub_s.where_expr, inner_sc, outer_sc)) {
                        if (!in_conjunction) return false;
                        std::vector<ExprAstPtr> wcs, pure_inner;
                        std::vector<std::pair<ExprAstPtr, ExprAstPtr>> corr_eqs;
                        split_and_ast(sub_s.where_expr, wcs);
                        bool can_unnest = true;
                        for (const auto& c : wcs) {
                            bool has_out = expr_has_outer_ref(c, inner_sc, outer_sc);
                            if (!has_out) {
                                pure_inner.push_back(c);
                            } else if (c->kind == ExprAst::Kind::Binary && c->sval == "=") {
                                bool lo = expr_has_outer_ref(c->left, inner_sc, outer_sc);
                                bool li = expr_has_inner_ref(c->left, inner_sc, outer_sc);
                                bool ro = expr_has_outer_ref(c->right, inner_sc, outer_sc);
                                bool ri = expr_has_inner_ref(c->right, inner_sc, outer_sc);
                                if (lo && !li && ri && !ro) corr_eqs.emplace_back(c->left, c->right);
                                else if (ro && !ri && li && !lo) corr_eqs.emplace_back(c->right, c->left);
                                else can_unnest = false;
                            } else {
                                can_unnest = false;
                            }
                        }
                        if (!can_unnest || corr_eqs.empty()) return false;

                        SelectStmt grouped = sub_s;
                        grouped.where_expr = join_and_ast(pure_inner);
                        grouped.items.clear();
                        grouped.group_by.clear();
                        for (size_t k = 0; k < corr_eqs.size(); ++k) {
                            grouped.items.push_back({corr_eqs[k].second, "_ck" + std::to_string(k)});
                            grouped.group_by.push_back(corr_eqs[k].second);
                        }
                        grouped.items.push_back({sub_s.items[0].expr, "_agg_val"});

                        // Magic-Set Semi-Join Pushdown (SIP) into correlated grouped stage (TPC-H Q02, Q17, Q20)
                        bool added_magic = false;
                        auto inner_from_it = local_tables.find(to_lower(grouped.from.table_name));
                        int64_t inner_rows = (inner_from_it != local_tables.end()) ? inner_from_it->second->num_rows : 0;
                        for (size_t k = 0; k < corr_eqs.size() && !added_magic; ++k) {
                            const auto& oe = corr_eqs[k].first;
                            const auto& ie = corr_eqs[k].second;
                            if (!oe || oe->kind != ExprAst::Kind::Column) continue;
                            std::string ocol_l = to_lower(oe->sval);
                            for (const auto& ej : enclosing_stmt->joins) {
                                if (ej.join_type != "SEMI" || ej.right.table_name.empty() || !ej.on_expr) continue;
                                if (ej.on_expr->kind == ExprAst::Kind::Binary && ej.on_expr->sval == "=") {
                                    ExprAstPtr a = ej.on_expr->left, b = ej.on_expr->right;
                                    std::string ej_al = to_lower(ej.right.alias.empty() ? ej.right.table_name : ej.right.alias);
                                    ExprAstPtr semi_col;
                                    if (a && b && a->kind == ExprAst::Kind::Column && b->kind == ExprAst::Kind::Column) {
                                        if (to_lower(a->sval) == ocol_l && to_lower(b->table_name) == ej_al) semi_col = b;
                                        else if (to_lower(b->sval) == ocol_l && to_lower(a->table_name) == ej_al) semi_col = a;
                                    }
                                    if (semi_col) {
                                        std::string msa = "_ms_" + std::to_string(++tmp_seq_);
                                        JoinAst mja;
                                        mja.join_type = "SEMI";
                                        mja.right = ej.right;
                                        mja.right.alias = msa;
                                        auto meq = std::make_shared<ExprAst>();
                                        meq->kind = ExprAst::Kind::Binary;
                                        meq->sval = "=";
                                        meq->left = ie;
                                        auto rc = std::make_shared<ExprAst>();
                                        rc->kind = ExprAst::Kind::Column;
                                        rc->table_name = msa;
                                        rc->sval = semi_col->sval;
                                        meq->right = rc;
                                        mja.on_expr = meq;
                                        grouped.joins.push_back(std::move(mja));
                                        added_magic = true;
                                        break;
                                    }
                                }
                            }
                            if (added_magic) break;
                            std::vector<TableSourceAst> cand_ts;
                            if (enclosing_stmt->has_from && !enclosing_stmt->from.table_name.empty()) cand_ts.push_back(enclosing_stmt->from);
                            for (const auto& ej : enclosing_stmt->joins) {
                                if ((ej.join_type == "INNER" || ej.join_type == "COMMA") && !ej.right.table_name.empty()) {
                                    cand_ts.push_back(ej.right);
                                }
                            }
                            for (const auto& ts : cand_ts) {
                                std::string tn_l = to_lower(ts.table_name);
                                std::string ta_l = to_lower(ts.alias.empty() ? ts.table_name : ts.alias);
                                auto tit = local_tables.find(tn_l);
                                if (tit == local_tables.end()) continue;
                                const auto& tm = tit->second;
                                if (inner_rows <= 0 || tm->num_rows * 2 >= inner_rows) continue;
                                if (!oe->table_name.empty() && to_lower(oe->table_name) != ta_l && to_lower(oe->table_name) != tn_l) continue;
                                bool has_col = false;
                                for (const auto& c : tm->columns) if (to_lower(c.name) == ocol_l) { has_col = true; break; }
                                if (!has_col) continue;
                                std::vector<ExprAstPtr> ow_cs, ts_filts;
                                split_and_ast(enclosing_stmt->where_expr, ow_cs);
                                for (const auto& wc : ow_cs) {
                                    if (ast_has_subquery_node(wc)) continue;
                                    int ccnt = 0;
                                    if (ast_only_refs_single_table(wc, ta_l, tn_l, tm, ccnt) && ccnt > 0) {
                                        ts_filts.push_back(wc);
                                    }
                                }
                                if (!ts_filts.empty()) {
                                    std::string msa = "_ms_" + std::to_string(++tmp_seq_);
                                    JoinAst mja;
                                    mja.join_type = "SEMI";
                                    mja.right = ts;
                                    mja.right.alias = msa;
                                    std::vector<ExprAstPtr> mon;
                                    auto meq = std::make_shared<ExprAst>();
                                    meq->kind = ExprAst::Kind::Binary;
                                    meq->sval = "=";
                                    meq->left = ie;
                                    auto rc = std::make_shared<ExprAst>();
                                    rc->kind = ExprAst::Kind::Column;
                                    rc->table_name = msa;
                                    rc->sval = oe->sval;
                                    meq->right = rc;
                                    mon.push_back(meq);
                                    for (const auto& f : ts_filts) mon.push_back(requalify_all_cols(f, msa));
                                    mja.on_expr = join_and_ast(mon);
                                    grouped.joins.push_back(std::move(mja));
                                    added_magic = true;
                                    break;
                                }
                            }
                        }

                        std::string tname = "_corr_agg_" + std::to_string(++tmp_seq_);
                        int32_t g_sid = -1;
                        std::shared_ptr<TableMeta> g_vmeta;
                        if (!lower_select(grouped, local_tables, false, false, false, tname, {}, false, g_sid, g_vmeta)) return false;
                        local_tables[tname] = g_vmeta;

                        JoinAst ja;
                        ja.join_type = "INNER";
                        ja.right.table_name = tname;
                        ja.right.alias = tname;
                        std::vector<ExprAstPtr> on_cs;
                        for (size_t k = 0; k < corr_eqs.size(); ++k) {
                            auto eq = std::make_shared<ExprAst>();
                            eq->kind = ExprAst::Kind::Binary;
                            eq->sval = "=";
                            eq->left = corr_eqs[k].first;
                            auto rc = std::make_shared<ExprAst>();
                            rc->kind = ExprAst::Kind::Column;
                            rc->table_name = tname;
                            rc->sval = "_ck" + std::to_string(k);
                            eq->right = rc;
                            on_cs.push_back(eq);
                        }
                        ja.on_expr = join_and_ast(on_cs);
                        enclosing_stmt->joins.push_back(std::move(ja));

                        auto col = std::make_shared<ExprAst>();
                        col->kind = ExprAst::Kind::Column;
                        col->table_name = tname;
                        col->sval = "_agg_val";
                        out_expr = col;
                        return true;
                    }
                }
            }
            // Non-correlated scalar subquery -> fused StageScalar
            if (enclosing_stmt) {
                const auto& sub_s = *expr->subquery->branches[0];
                ScopeNames outer_sc = collect_select_scope(*enclosing_stmt, local_tables);
                ScopeNames inner_sc = collect_select_scope(sub_s, local_tables);
                if (expr_has_outer_ref(sub_s.where_expr, inner_sc, outer_sc)) return false;
            }
            int32_t s_sid = -1;
            std::shared_ptr<TableMeta> s_vmeta;
            if (!lower_query(*expr->subquery, local_tables, true, false, false, "_sc_" + std::to_string(++tmp_seq_), {}, false, s_sid, s_vmeta)) return false;
            auto sc = std::make_shared<ExprAst>();
            sc->kind = ExprAst::Kind::StageScalar;
            sc->ival = s_sid;
            sc->sval = warp_type_name(out_msp.stages[static_cast<size_t>(s_sid)].scalar_type);
            sc->cast_precision = out_msp.stages[static_cast<size_t>(s_sid)].scalar_precision;
            sc->cast_scale = out_msp.stages[static_cast<size_t>(s_sid)].scalar_scale;
            sc->bval = true; // scalar subquery may return 0 rows or NULL
            out_expr = sc;
            return true;
        }

        if (expr->kind == ExprAst::Kind::ExistsSubquery) {
            if (!expr->subquery || expr->subquery->branches.size() != 1) return false;
            if (enclosing_stmt && expr->subquery->ctes.empty()) {
                const auto& sub_s = *expr->subquery->branches[0];
                if (sub_s.has_from && sub_s.joins.empty() && sub_s.group_by.empty() && !sub_s.from.subquery) {
                    ScopeNames outer_sc = collect_select_scope(*enclosing_stmt, local_tables);
                    ScopeNames inner_sc = collect_select_scope(sub_s, local_tables);
                    if (expr_has_outer_ref(sub_s.where_expr, inner_sc, outer_sc)) {
                        if (!in_conjunction) return false;
                        std::string jalias = "_ex_" + std::to_string(++tmp_seq_);
                        JoinAst ja;
                        ja.join_type = expr->negated ? "ANTI" : "SEMI";
                        ja.right = sub_s.from;
                        if (!ja.right.file_path.empty()) {
                            materialize_file_source(ja.right, local_tables, temp_dirs);
                        } else if (!ja.right.table_name.empty()) {
                            std::string ln = to_lower(ja.right.table_name);
                            if (!local_tables.contains(ln)) {
                                auto vit = views_.find(ln);
                                if (vit != views_.end()) {
                                    ParsedStmt vp = parse_sql(vit->second);
                                    int32_t vsid = -1;
                                    std::shared_ptr<TableMeta> vvmeta;
                                    std::string vtname = "_vw_" + std::to_string(++tmp_seq_);
                                    if (!lower_query(*vp.query, local_tables, false, false, false, vtname, {}, false, vsid, vvmeta)) return false;
                                    local_tables[vtname] = vvmeta;
                                    ja.right.table_name = vtname;
                                }
                            }
                        }
                        ja.right.alias = jalias;
                        ja.on_expr = qualify_inner_cols(sub_s.where_expr, inner_sc, outer_sc, jalias);
                        enclosing_stmt->joins.push_back(std::move(ja));
                        auto t = std::make_shared<ExprAst>();
                        t->kind = ExprAst::Kind::LitBool;
                        t->bval = true;
                        out_expr = t;
                        return true;
                    }
                }
            }
            if (enclosing_stmt) {
                const auto& sub_s = *expr->subquery->branches[0];
                ScopeNames outer_sc = collect_select_scope(*enclosing_stmt, local_tables);
                ScopeNames inner_sc = collect_select_scope(sub_s, local_tables);
                if (expr_has_outer_ref(sub_s.where_expr, inner_sc, outer_sc)) return false;
            }
            int32_t e_sid = -1;
            std::shared_ptr<TableMeta> e_vmeta;
            if (!lower_query(*expr->subquery, local_tables, false, true, expr->negated, "_exsc_" + std::to_string(++tmp_seq_), {}, false, e_sid, e_vmeta)) return false;
            auto sc = std::make_shared<ExprAst>();
            sc->kind = ExprAst::Kind::StageScalar;
            sc->ival = e_sid;
            sc->sval = "bool";
            sc->bval = false;
            out_expr = sc;
            return true;
        }

        if (expr->kind == ExprAst::Kind::InSubquery) {
            if (!enclosing_stmt || !in_conjunction || !expr->subquery) return false;
            ExprAstPtr lhs;
            if (!lower_expr(expr->left, local_tables, enclosing_stmt, false, lhs)) return false;
            std::string tname = "_in_sub_" + std::to_string(++tmp_seq_);
            int32_t in_sid = -1;
            std::shared_ptr<TableMeta> in_vmeta;
            if (!lower_query(*expr->subquery, local_tables, false, false, false, tname, {}, true, in_sid, in_vmeta)) return false;
            if (!in_vmeta || in_vmeta->columns.empty()) return false;
            if (in_vmeta->columns[0].dtype == WarpType::DICT_STRING) return false;
            if (expr->negated && (in_vmeta->columns[0].has_nulls || expr_col_might_be_null(lhs, *enclosing_stmt, local_tables))) {
                return false;
            }
            local_tables[tname] = in_vmeta;

            JoinAst ja;
            ja.join_type = expr->negated ? "ANTI" : "SEMI";
            ja.right.table_name = tname;
            ja.right.alias = tname;
            auto eq = std::make_shared<ExprAst>();
            eq->kind = ExprAst::Kind::Binary;
            eq->sval = "=";
            eq->left = lhs;
            auto rc = std::make_shared<ExprAst>();
            rc->kind = ExprAst::Kind::Column;
            rc->table_name = tname;
            rc->sval = "_k";
            eq->right = rc;
            ja.on_expr = eq;
            enclosing_stmt->joins.push_back(std::move(ja));

            auto t = std::make_shared<ExprAst>();
            t->kind = ExprAst::Kind::LitBool;
            t->bval = true;
            out_expr = t;
            return true;
        }

        auto copy = std::make_shared<ExprAst>(*expr);
        bool child_conj = in_conjunction && (expr->kind == ExprAst::Kind::Binary && expr->sval == "AND");
        bool cmp_conj = in_conjunction && (expr->kind == ExprAst::Kind::Binary &&
            (expr->sval == "=" || expr->sval == "!=" || expr->sval == "<" || expr->sval == "<=" || expr->sval == ">" || expr->sval == ">="));
        // Correlated scalar aggregate comparisons like `l_quantity < (SELECT ...)` sit directly under a comparison on the AND spine
        bool sub_conj = child_conj || cmp_conj;
        if (!lower_expr(expr->left, local_tables, enclosing_stmt, sub_conj, copy->left)) return false;
        if (!lower_expr(expr->right, local_tables, enclosing_stmt, sub_conj, copy->right)) return false;
        if (!lower_expr(expr->third, local_tables, enclosing_stmt, false, copy->third)) return false;
        for (size_t i = 0; i < copy->args.size(); ++i) {
            if (!lower_expr(expr->args[i], local_tables, enclosing_stmt, false, copy->args[i])) return false;
        }
        for (size_t i = 0; i < copy->whens.size(); ++i) {
            if (!lower_expr(expr->whens[i].first, local_tables, enclosing_stmt, false, copy->whens[i].first)) return false;
            if (!lower_expr(expr->whens[i].second, local_tables, enclosing_stmt, false, copy->whens[i].second)) return false;
        }
        out_expr = copy;
        return true;
    };

    lower_select = [&](const SelectStmt& stmt,
                       std::unordered_map<std::string, std::shared_ptr<TableMeta>> local_tables,
                       bool is_scalar,
                       bool is_exists,
                       bool scalar_negated,
                       const std::string& vname,
                       const std::vector<std::string>& col_aliases,
                       bool single_in_key_col,
                       int32_t& out_stage_id,
                       std::shared_ptr<TableMeta>& out_vmeta) -> bool {
        if (!stmt.has_from || stmt.from.unnest_expr != nullptr) return false;
        SelectStmt resolved = stmt;

        auto expand_view = [&](TableSourceAst& ts) {
            if (!ts.subquery && !ts.table_name.empty()) {
                std::string ln = to_lower(ts.table_name);
                if (!local_tables.contains(ln)) {
                    auto vit = views_.find(ln);
                    if (vit != views_.end()) {
                        ParsedStmt vp = parse_sql(vit->second);
                        ts.subquery = vp.query;
                        if (ts.alias.empty()) ts.alias = ts.table_name;
                        ts.table_name.clear();
                    }
                }
            }
        };

        expand_view(resolved.from);
        while (try_merge_simple_derived_table(resolved)) {
            expand_view(resolved.from);
        }

        auto lower_source = [&](TableSourceAst& ts) -> bool {
            if (!ts.values_rows.empty() || !ts.tvf_name.empty()) return false;
            if (!ts.file_path.empty()) {
                materialize_file_source(ts, local_tables, temp_dirs, &resolved, &opts.params);
                return true;
            }
            expand_view(ts);
            if (!ts.subquery) return true;
            std::string tname = "_sub_" + std::to_string(++tmp_seq_);
            int32_t sub_sid = -1;
            std::shared_ptr<TableMeta> sub_vmeta;
            if (!lower_query(*ts.subquery, local_tables, false, false, false, tname, ts.col_aliases, false, sub_sid, sub_vmeta)) return false;
            local_tables[tname] = sub_vmeta;
            ts.table_name = tname;
            ts.subquery.reset();
            return true;
        };

        if (!lower_source(resolved.from)) return false;
        for (auto& j : resolved.joins) {
            if (!lower_source(j.right)) return false;
        }

        if (!lower_expr(resolved.where_expr, local_tables, &resolved, true, resolved.where_expr)) return false;
        if (!lower_expr(resolved.having_expr, local_tables, nullptr, false, resolved.having_expr)) return false;
        for (auto& it : resolved.items) {
            if (!lower_expr(it.expr, local_tables, nullptr, false, it.expr)) return false;
        }

        SQLPlanner planner(local_tables, udfs_);
        QueryPlan plan = planner.plan_select(resolved, opts.params);
        if (plan.has_unnest || (plan.probe_table && table_has_nested_cols(*plan.probe_table))) return false;
        for (const auto& oc : plan.outputs) {
            if (oc.expr && is_nested(oc.expr->dtype)) return false;
        }
        for (const auto& ag : plan.aggregates) {
            if (ag.func == "ARRAY_AGG" || (ag.arg && is_nested(ag.arg->dtype))) return false;
        }
        for (const auto& js : plan.joins) {
            if (js.build_table && table_has_nested_cols(*js.build_table)) return false;
        }
        bool need_vmeta = !vname.empty() && !is_scalar && !is_exists;
        out_stage_id = add_stage(
            std::move(plan), is_scalar, is_exists, scalar_negated,
            vname, col_aliases, single_in_key_col,
            need_vmeta ? &out_vmeta : nullptr);
        return out_stage_id >= 0;
    };

    lower_query = [&](const QueryStmt& qs,
                      const std::unordered_map<std::string, std::shared_ptr<TableMeta>>& parent_tables,
                      bool is_scalar,
                      bool is_exists,
                      bool scalar_negated,
                      const std::string& vname,
                      const std::vector<std::string>& col_aliases,
                      bool single_in_key_col,
                      int32_t& out_stage_id,
                      std::shared_ptr<TableMeta>& out_vmeta) -> bool {
        if (qs.branches.size() != 1) return false;
        if (!qs.outer_order_by.empty() || qs.outer_limit.has_value() || qs.outer_offset > 0) return false;
        auto local_tables = parent_tables;
        for (const auto& cte : qs.ctes) {
            int32_t c_sid = -1;
            std::shared_ptr<TableMeta> c_vmeta;
            std::string cname = to_lower(cte.name);
            if (!lower_query(*cte.query, local_tables, false, false, false, cte.name, cte.col_aliases, false, c_sid, c_vmeta)) return false;
            local_tables[cname] = c_vmeta;
        }
        return lower_select(*qs.branches[0], std::move(local_tables), is_scalar, is_exists, scalar_negated, vname, col_aliases, single_in_key_col, out_stage_id, out_vmeta);
    };

    int32_t root_sid = -1;
    std::shared_ptr<TableMeta> root_vmeta;
    if (!lower_query(qstmt, scope_tables, false, false, false, "", {}, false, root_sid, root_vmeta)) {
        out_msp = MultiStagePlan{};
        return false;
    }
    if (out_msp.stages.empty()) return false;
    out_msp.root_zone_maps = out_msp.stages.back().plan.zone_maps;
    return true;
}

ExecResult Session::execute_multistage_plan(
    MultiStagePlan& msp,
    const ExecOptions& opts,
    double ppc_ms,
    std::vector<std::string>& temp_dirs) {
    if (memory_limit_bytes_ > 0) {
        msp.memory_limit_bytes = memory_limit_bytes_;
        msp.spill_dir = temp_directory_.empty() ? "/tmp" : temp_directory_;
        for (auto& st : msp.stages) {
            st.plan.memory_limit_bytes = memory_limit_bytes_;
            st.plan.spill_dir = msp.spill_dir;
            if (st.plan.dense_agg_range.has_value()) {
                uint64_t span = static_cast<uint64_t>(st.plan.dense_agg_range->second - st.plan.dense_agg_range->first + 1);
                if (span * 64ULL * 16ULL > memory_limit_bytes_ / 2ULL) {
                    st.plan.dense_agg_range.reset();
                    st.plan.dense_agg_key_ranges.clear();
                }
            }
            if (!st.plan.group_keys.empty() && !st.plan.use_sorted_streaming_agg && !st.plan.dense_agg_range.has_value()) {
                bool pod_ok = true;
                for (const auto& gk : st.plan.group_keys) {
                    if (std::get<1>(gk)->dtype == WarpType::GERMAN_STRING) pod_ok = false;
                }
                for (const auto& ag : st.plan.aggregates) {
                    if (ag.filter || (ag.arg && ag.arg->dtype == WarpType::GERMAN_STRING) ||
                        (ag.func != "COUNT_STAR" && ag.func != "COUNT" && ag.func != "SUM" && ag.func != "AVG" &&
                         ag.func != "MIN" && ag.func != "MAX")) {
                        pod_ok = false;
                    }
                }
                if (pod_ok) st.plan.use_radix_agg = true;
            }
        }
    }
    auto t_cg0 = std::chrono::steady_clock::now();
    std::string b = opts.backend.empty() ? backend_ : opts.backend;
    bool any_udfs = false;
    for (const auto& st : msp.stages) if (!st.plan.udfs_used.empty()) any_udfs = true;
    CodegenOptions cg_opts = codegen_options_for(b, any_udfs);
    std::string cpp_src = generate_multistage_cpp(msp, false, true, cg_opts);
    ppc_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_cg0).count();

    CompileArtifact art = compile_cpp(cpp_src, b, opts.use_cache, opts.emit_facts);

    const auto& final_st = msp.stages.back();
    const auto& final_plan = final_st.plan;
    bool single_direct = (msp.stages.size() == 1 && !final_st.is_scalar && !final_st.is_exists);
    std::vector<DiskTableRef> cli_tables;
    if (single_direct) {
        cli_tables.reserve(1 + final_plan.joins.size());
        cli_tables.push_back({final_plan.probe_table, 0});
        for (size_t j = 0; j < final_plan.joins.size(); ++j) {
            cli_tables.push_back({final_plan.joins[j].build_table, static_cast<int32_t>(j + 1)});
        }
    } else {
        cli_tables = msp.disk_tables;
    }

    int32_t th = (opts.threads > 0) ? opts.threads : threads_;
    bool use_w = (opts.use_worker >= 0 ? (opts.use_worker != 0) : persistent_workers_) && opts.use_cache && temp_dirs.empty();

    bool need_rg_file = (!msp.params.empty() && !final_st.slot_inputs[0].is_stage && msp.root_zone_maps.pruned_row_groups > 0);
    bool use_shm_fast = use_w && !need_rg_file && out_shm_ptr_ != nullptr && !shm_fallback_dir_.empty();

    std::string run_tmp;
    std::string out_dir;
    std::string rg_path;
    if (use_shm_fast) {
        out_dir = shm_fallback_dir_;
    } else {
        run_tmp = make_temp_dir("warpdb_run_");
        out_dir = run_tmp + "/out";
        ensure_dir(out_dir);
        if (need_rg_file) {
            rg_path = run_tmp + "/active_rgs.bin";
            FILE* rf = std::fopen(rg_path.c_str(), "wb");
            if (rf) {
                if (!msp.root_zone_maps.active_rg_indices.empty()) {
                    std::fwrite(msp.root_zone_maps.active_rg_indices.data(), sizeof(int32_t), msp.root_zone_maps.active_rg_indices.size(), rf);
                }
                std::fclose(rf);
            }
        }
    }

    std::vector<std::pair<int32_t, std::string>> param_cli;
    for (const auto& kv : msp.params) {
        auto pit = opts.params.find(kv.first);
        if (pit == opts.params.end()) {
            if (!run_tmp.empty()) remove_dir_quiet(run_tmp);
            for (const auto& td : temp_dirs) remove_dir_quiet(td);
            throw std::runtime_error("Missing parameter binding for $" + std::to_string(kv.first));
        }
        param_cli.emplace_back(kv.first, format_param_str_msp(pit->second, kv.second, msp));
    }

    double wall_ms = 0.0;
    bool got_shm = false;
    try {
        if (use_w) {
            std::ostringstream req;
            req << out_dir << "\t" << (rg_path.empty() ? "-" : rg_path) << "\t" << th;
            for (const auto& pv : param_cli) req << "\t" << pv.second;
            auto t0 = std::chrono::steady_clock::now();
            PersistentWorker* w = get_or_start_worker_tables(cli_tables, art);
            got_shm = w->request(req.str());
            wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        } else {
            std::vector<std::string> cmd = {art.binary_path, "--out-dir", out_dir};
            for (size_t d = 0; d < cli_tables.size(); ++d) {
                std::string s = std::to_string(d);
                cmd.push_back("--t" + s);
                cmd.push_back(cli_tables[d].meta->path);
                cmd.push_back("--t" + s + "-rows");
                cmd.push_back(std::to_string(cli_tables[d].meta->num_rows));
            }
            if (th > 0) { cmd.push_back("--threads"); cmd.push_back(std::to_string(th)); }
            if (cancel_shm_fd_ >= 0) { cmd.push_back("--cancel-fd"); cmd.push_back(std::to_string(cancel_shm_fd_)); }
            if (memory_limit_bytes_ > 0) {
                cmd.push_back("--mem-limit"); cmd.push_back(std::to_string(memory_limit_bytes_));
                cmd.push_back("--spill-dir"); cmd.push_back(temp_directory_.empty() ? "/tmp" : temp_directory_);
            }
            if (!rg_path.empty()) { cmd.push_back("--rg-file"); cmd.push_back(rg_path); }
            for (const auto& pv : param_cli) { cmd.push_back("--p" + std::to_string(pv.first)); cmd.push_back(pv.second); }

            auto t0 = std::chrono::steady_clock::now();
            SpawnResult sr = posix_spawn_capture(cmd, false);
            wall_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (sr.exit_code == 130 || is_cancelled()) {
                throw std::runtime_error("Query cancelled");
            }
            if (sr.exit_code != 0) {
                throw std::runtime_error("WarpDB binary failed (exit " + std::to_string(sr.exit_code) + "): " + sr.stderr_str);
            }
        }
    } catch (...) {
        if (!run_tmp.empty()) remove_dir_quiet(run_tmp);
        for (const auto& td : temp_dirs) remove_dir_quiet(td);
        throw;
    }

    double exec_ms = 0.0;
    int64_t spilled_b = 0;
    int32_t spill_f = 0;
    ResultTable rt = got_shm
                         ? read_result_shm(out_shm_ptr_, out_shm_bytes_, final_plan, exec_ms, &spilled_b, &spill_f)
                         : read_result_dir(out_dir, final_plan, exec_ms, &spilled_b, &spill_f);
    if (!run_tmp.empty()) remove_dir_quiet(run_tmp);
    for (const auto& td : temp_dirs) remove_dir_quiet(td);

    ExecResult er;
    er.table = std::move(rt);
    er.stats.backend = art.backend;
    er.stats.parse_plan_codegen_ms = ppc_ms;
    er.stats.compile_ms = art.compile_ms;
    er.stats.exec_ms = exec_ms;
    er.stats.wall_exec_ms = wall_ms;
    er.stats.cache_hit = art.cache_hit;
    er.stats.binary_bytes = art.binary_bytes;
    er.stats.rows_returned = er.table.num_rows;
    er.stats.row_groups_total = msp.root_zone_maps.total_row_groups;
    er.stats.row_groups_scanned = msp.root_zone_maps.active_row_groups;
    er.stats.row_groups_pruned = msp.root_zone_maps.pruned_row_groups;
    er.stats.num_stages = static_cast<int32_t>(msp.stages.size());
    er.stats.num_compiles = 1;
    er.stats.temp_dirs_used = static_cast<int32_t>(temp_dirs.size());
    er.stats.spilled_bytes = spilled_b;
    er.stats.spill_files = spill_f;
    er.stats.http_requests = last_http_stats_.requests;
    er.stats.http_bytes_read = last_http_stats_.bytes_read;
    er.stats.use_radix_agg = final_plan.use_radix_agg;
    er.stats.facts_json = art.facts_json;
    return er;
}

static ResultTable concat_results(const std::vector<ResultTable>& parts) {
    if (parts.empty()) return {};
    ResultTable out;
    size_t ncols = parts[0].columns.size();
    out.columns.resize(ncols);
    auto is_all_null_col = [](const ResultColumn& col, int64_t nr) -> bool {
        if (nr == 0) return true;
        if (!col.nullable || col.valid.size() < static_cast<size_t>(nr)) return false;
        for (int64_t r = 0; r < nr; ++r) if (col.valid[static_cast<size_t>(r)] != 0) return false;
        return true;
    };
    for (size_t c = 0; c < ncols; ++c) {
        out.columns[c].name = parts[0].columns[c].name;
        bool has_typed = false;
        for (size_t p = 0; p < parts.size(); ++p) {
            const auto& pc = parts[p].columns[c];
            if (pc.nullable) out.columns[c].nullable = true;
            if (is_all_null_col(pc, parts[p].num_rows)) continue;
            if (!has_typed) {
                out.columns[c].dtype = pc.dtype;
                out.columns[c].decimal_precision = pc.decimal_precision;
                out.columns[c].decimal_scale = pc.decimal_scale;
                has_typed = true;
            } else {
                if (pc.dtype != out.columns[c].dtype) {
                    out.columns[c].dtype = promote_numeric(out.columns[c].dtype, pc.dtype);
                }
                if (pc.decimal_precision > out.columns[c].decimal_precision) out.columns[c].decimal_precision = pc.decimal_precision;
                if (pc.decimal_scale > out.columns[c].decimal_scale) out.columns[c].decimal_scale = pc.decimal_scale;
            }
        }
        if (!has_typed) {
            out.columns[c].dtype = parts[0].columns[c].dtype;
            out.columns[c].decimal_precision = parts[0].columns[c].decimal_precision;
            out.columns[c].decimal_scale = parts[0].columns[c].decimal_scale;
        }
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
            } else if (sc.dtype == dc.dtype && sc.decimal_scale == dc.decimal_scale) {
                dc.data.insert(dc.data.end(), sc.data.begin(), sc.data.end());
            } else {
                // Numeric/decimal/temporal upcast
                size_t dst_sz = warp_type_itemsize(dc.dtype);
                size_t old_sz = dc.data.size();
                dc.data.resize(old_sz + static_cast<size_t>(pt.num_rows) * dst_sz);
                for (int64_t r = 0; r < pt.num_rows; ++r) {
                    double dv = 0.0;
                    int64_t iv = 0;
                    __int128 i128 = 0;
                    if (sc.dtype == WarpType::INT32) { iv = reinterpret_cast<const int32_t*>(sc.data.data())[r]; dv = static_cast<double>(iv); i128 = iv; }
                    else if (sc.dtype == WarpType::INT64 || sc.dtype == WarpType::TIMESTAMP || sc.dtype == WarpType::TIMESTAMPTZ || sc.dtype == WarpType::TIME) { iv = reinterpret_cast<const int64_t*>(sc.data.data())[r]; dv = static_cast<double>(iv); i128 = iv; }
                    else if (sc.dtype == WarpType::DATE32) { iv = reinterpret_cast<const int32_t*>(sc.data.data())[r]; if (is_timestamp(dc.dtype)) iv *= 86400000000LL; dv = static_cast<double>(iv); i128 = iv; }
                    else if (sc.dtype == WarpType::DECIMAL64) { iv = reinterpret_cast<const int64_t*>(sc.data.data())[r]; i128 = iv; dv = static_cast<double>(iv) / static_cast<double>(pow10_i64(sc.decimal_scale)); }
                    else if (sc.dtype == WarpType::DECIMAL128) { i128 = reinterpret_cast<const __int128*>(sc.data.data())[r]; iv = static_cast<int64_t>(i128); dv = static_cast<double>(i128) / static_cast<double>(pow10_i128(sc.decimal_scale)); }
                    else if (sc.dtype == WarpType::FLOAT32) { dv = reinterpret_cast<const float*>(sc.data.data())[r]; iv = static_cast<int64_t>(dv); i128 = iv; }
                    else if (sc.dtype == WarpType::FLOAT64) { dv = reinterpret_cast<const double*>(sc.data.data())[r]; iv = static_cast<int64_t>(dv); i128 = iv; }
                    else if (sc.dtype == WarpType::BOOL) { iv = sc.data[static_cast<size_t>(r)]; dv = static_cast<double>(iv); i128 = iv; }
                    uint8_t* dst = dc.data.data() + old_sz + static_cast<size_t>(r) * dst_sz;
                    if (dc.dtype == WarpType::INT64 || dc.dtype == WarpType::TIMESTAMP || dc.dtype == WarpType::TIMESTAMPTZ || dc.dtype == WarpType::TIME) std::memcpy(dst, &iv, 8);
                    else if (dc.dtype == WarpType::DECIMAL64) { int64_t v = static_cast<int64_t>(i128 * pow10_i128(dc.decimal_scale - sc.decimal_scale)); std::memcpy(dst, &v, 8); }
                    else if (dc.dtype == WarpType::DECIMAL128) { __int128 v = i128 * pow10_i128(dc.decimal_scale - sc.decimal_scale); std::memcpy(dst, &v, 16); }
                    else if (dc.dtype == WarpType::FLOAT64) std::memcpy(dst, &dv, 8);
                    else if (dc.dtype == WarpType::FLOAT32) { float fv = static_cast<float>(dv); std::memcpy(dst, &fv, 4); }
                }
            }
        }
    }
    return out;
}

static std::string row_key_string(const ResultTable& rt, int64_t r) {
    std::string k;
    for (size_t c = 0; c < rt.columns.size(); ++c) {
        if (c) k.push_back('\x1f');
        const auto& col = rt.columns[c];
        if (col.nullable && static_cast<size_t>(r) < col.valid.size() && col.valid[static_cast<size_t>(r)] == 0) {
            k += "\x00NULL";
            continue;
        }
        k.push_back('V');
        switch (col.dtype) {
            case WarpType::INT32: k += std::to_string(reinterpret_cast<const int32_t*>(col.data.data())[r]); break;
            case WarpType::INT64: k += std::to_string(reinterpret_cast<const int64_t*>(col.data.data())[r]); break;
            case WarpType::FLOAT32: {
                char b[32]; std::snprintf(b, sizeof(b), "%.9g", static_cast<double>(reinterpret_cast<const float*>(col.data.data())[r])); k += b; break;
            }
            case WarpType::FLOAT64: {
                char b[32]; std::snprintf(b, sizeof(b), "%.15g", reinterpret_cast<const double*>(col.data.data())[r]); k += b; break;
            }
            case WarpType::BOOL: k.push_back(col.data[static_cast<size_t>(r)] ? '1' : '0'); break;
            case WarpType::DATE32: k += std::to_string(reinterpret_cast<const int32_t*>(col.data.data())[r]); break;
            case WarpType::TIMESTAMP:
            case WarpType::TIMESTAMPTZ:
            case WarpType::TIME:
            case WarpType::DECIMAL64:
                k += std::to_string(reinterpret_cast<const int64_t*>(col.data.data())[r]); break;
            case WarpType::DECIMAL128:
                k += i128_to_string(reinterpret_cast<const __int128*>(col.data.data())[r]); break;
            case WarpType::DICT_STRING: {
                int32_t cd = reinterpret_cast<const int32_t*>(col.data.data())[r];
                if (cd >= 0 && static_cast<size_t>(cd) < col.dict_values.size()) k += col.dict_values[static_cast<size_t>(cd)];
                break;
            }
            case WarpType::GERMAN_STRING: {
                k += gs_decode(reinterpret_cast<const GermanString*>(col.data.data())[r], col.blob.data());
                break;
            }
            case WarpType::LIST:
            case WarpType::STRUCT:
            case WarpType::MAP: {
                k += format_nested_cell(col, r, true);
                break;
            }
        }
    }
    return k;
}

static ResultTable filter_rows_by_indices(const ResultTable& src, const std::vector<int64_t>& keep) {
    ResultTable out;
    out.num_rows = static_cast<int64_t>(keep.size());
    out.columns.resize(src.columns.size());
    for (size_t c = 0; c < src.columns.size(); ++c) {
        const auto& sc = src.columns[c];
        auto& dc = out.columns[c];
        dc.name = sc.name;
        dc.dtype = sc.dtype;
        dc.decimal_precision = sc.decimal_precision;
        dc.decimal_scale = sc.decimal_scale;
        dc.nullable = sc.nullable;
        dc.dict_values = sc.dict_values;
        if (dc.nullable) dc.valid.reserve(keep.size());
        size_t isz = warp_type_itemsize(sc.dtype);
        dc.data.reserve(keep.size() * isz);
        for (int64_t r : keep) {
            if (dc.nullable) {
                dc.valid.push_back((static_cast<size_t>(r) < sc.valid.size()) ? sc.valid[static_cast<size_t>(r)] : 1);
            }
            if (sc.dtype == WarpType::GERMAN_STRING) {
                std::string sv = gs_decode(reinterpret_cast<const GermanString*>(sc.data.data())[r], sc.blob.data());
                GermanString gs = gs_encode(sv, dc.blob);
                const uint8_t* gp = reinterpret_cast<const uint8_t*>(&gs);
                dc.data.insert(dc.data.end(), gp, gp + sizeof(GermanString));
            } else {
                const uint8_t* p = sc.data.data() + static_cast<size_t>(r) * isz;
                dc.data.insert(dc.data.end(), p, p + isz);
            }
        }
    }
    return out;
}

static ResultTable apply_set_op(const ResultTable& lhs, const ResultTable& rhs, const std::string& op) {
    if (op == "UNION_ALL") return concat_results({lhs, rhs});
    if (op == "UNION") {
        ResultTable comb = concat_results({lhs, rhs});
        std::unordered_map<std::string, uint8_t> seen;
        seen.reserve(static_cast<size_t>(comb.num_rows) * 2 + 16);
        std::vector<int64_t> keep;
        for (int64_t r = 0; r < comb.num_rows; ++r) {
            if (seen.emplace(row_key_string(comb, r), 1).second) keep.push_back(r);
        }
        return filter_rows_by_indices(comb, keep);
    }
    // INTERSECT [ALL] or EXCEPT [ALL]
    bool is_all = (op == "INTERSECT_ALL" || op == "EXCEPT_ALL");
    bool is_inter = (op == "INTERSECT" || op == "INTERSECT_ALL");
    std::unordered_map<std::string, int64_t> rcnt;
    rcnt.reserve(static_cast<size_t>(rhs.num_rows) * 2 + 16);
    for (int64_t r = 0; r < rhs.num_rows; ++r) rcnt[row_key_string(rhs, r)] += 1;
    std::unordered_map<std::string, uint8_t> lseen;
    std::vector<int64_t> keep;
    for (int64_t r = 0; r < lhs.num_rows; ++r) {
        std::string k = row_key_string(lhs, r);
        auto it = rcnt.find(k);
        if (is_inter) {
            if (it != rcnt.end() && it->second > 0) {
                if (is_all) { --it->second; keep.push_back(r); }
                else if (lseen.emplace(k, 1).second) { keep.push_back(r); }
            }
        } else {
            if (is_all) {
                if (it != rcnt.end() && it->second > 0) --it->second;
                else keep.push_back(r);
            } else {
                if ((it == rcnt.end() || it->second == 0) && lseen.emplace(k, 1).second) keep.push_back(r);
            }
        }
    }
    return filter_rows_by_indices(lhs, keep);
}

static std::string ast_sig(const ExprAstPtr& e) {
    if (!e) return "";
    if (e->kind == ExprAst::Kind::Column) {
        return "C:" + to_lower(e->table_name) + "." + to_lower(e->sval);
    }
    if (e->kind == ExprAst::Kind::LitInt) return "I:" + std::to_string(e->ival);
    if (e->kind == ExprAst::Kind::LitString) return "S:" + e->sval;
    std::string s = "K" + std::to_string(static_cast<int>(e->kind)) + ":" + e->sval + "(" + ast_sig(e->left) + "," + ast_sig(e->right);
    for (const auto& a : e->args) s += "," + ast_sig(a);
    return s + ")";
}

static ExprAstPtr subst_select_aliases(const ExprAstPtr& e, const std::unordered_map<std::string, ExprAstPtr>& amap) {
    if (!e) return nullptr;
    if (e->kind == ExprAst::Kind::Column && e->table_name.empty()) {
        auto it = amap.find(to_lower(e->sval));
        if (it != amap.end()) return it->second;
        return e;
    }
    auto c = std::make_shared<ExprAst>(*e);
    c->left = subst_select_aliases(e->left, amap);
    c->right = subst_select_aliases(e->right, amap);
    c->third = subst_select_aliases(e->third, amap);
    c->filter_expr = subst_select_aliases(e->filter_expr, amap);
    for (auto& a : c->args) a = subst_select_aliases(a, amap);
    for (auto& w : c->whens) {
        w.first = subst_select_aliases(w.first, amap);
        w.second = subst_select_aliases(w.second, amap);
    }
    return c;
}

static ExprAstPtr nullify_omitted_group_expr(
    const ExprAstPtr& e,
    const std::set<std::string>& all_sigs,
    const std::set<std::string>& active_sigs,
    const std::unordered_map<std::string, std::string>& alias_to_sig) {
    if (!e) return nullptr;
    if (e->kind == ExprAst::Kind::FuncCall && !e->window.has_value() && is_agg_func_name(e->sval)) {
        return e;
    }
    std::string sg = ast_sig(e);
    if (!sg.empty() && all_sigs.contains(sg) && !active_sigs.contains(sg)) {
        auto n = std::make_shared<ExprAst>();
        n->kind = ExprAst::Kind::LitNull;
        return n;
    }
    if (e->kind == ExprAst::Kind::Column && e->table_name.empty()) {
        auto it = alias_to_sig.find(to_lower(e->sval));
        if (it != alias_to_sig.end() && all_sigs.contains(it->second) && !active_sigs.contains(it->second)) {
            auto n = std::make_shared<ExprAst>();
            n->kind = ExprAst::Kind::LitNull;
            return n;
        }
    }
    auto c = std::make_shared<ExprAst>(*e);
    c->left = nullify_omitted_group_expr(e->left, all_sigs, active_sigs, alias_to_sig);
    c->right = nullify_omitted_group_expr(e->right, all_sigs, active_sigs, alias_to_sig);
    c->third = nullify_omitted_group_expr(e->third, all_sigs, active_sigs, alias_to_sig);
    for (auto& a : c->args) a = nullify_omitted_group_expr(a, all_sigs, active_sigs, alias_to_sig);
    for (auto& w : c->whens) {
        w.first = nullify_omitted_group_expr(w.first, all_sigs, active_sigs, alias_to_sig);
        w.second = nullify_omitted_group_expr(w.second, all_sigs, active_sigs, alias_to_sig);
    }
    return c;
}

static SelectStmtPtr lower_qualify_branch(const SelectStmtPtr& s) {
    if (!s || !s->qualify_expr) return s;
    std::unordered_map<std::string, ExprAstPtr> amap;
    for (const auto& it : s->items) {
        if (!it.alias.empty() && it.expr) amap[to_lower(it.alias)] = it.expr;
    }
    auto inner = std::make_shared<SelectStmt>(*s);
    inner->qualify_expr.reset();
    inner->order_by.clear();
    inner->order_by_all = false;
    inner->limit.reset();
    inner->offset = 0;

    ExprAstPtr q_sub = subst_select_aliases(s->qualify_expr, amap);
    inner->items.push_back({q_sub, "__qualify_ok"});

    auto iq = std::make_shared<QueryStmt>();
    iq->branches.push_back(inner);

    auto outer = std::make_shared<SelectStmt>();
    outer->has_from = true;
    outer->from.subquery = iq;
    outer->from.alias = "__qsub";
    auto star = std::make_shared<ExprAst>();
    star->kind = ExprAst::Kind::Star;
    star->star_exclude.push_back("__qualify_ok");
    outer->items.push_back({star, ""});

    auto wcol = std::make_shared<ExprAst>();
    wcol->kind = ExprAst::Kind::Column;
    wcol->sval = "__qualify_ok";
    outer->where_expr = wcol;
    outer->order_by = s->order_by;
    outer->order_by_all = s->order_by_all;
    outer->order_by_all_desc = s->order_by_all_desc;
    outer->limit = s->limit;
    outer->offset = s->offset;
    return outer;
}

static std::string pivot_lit_label(const ExprAstPtr& e) {
    if (!e) return "col";
    if (e->kind == ExprAst::Kind::LitString) return e->sval;
    if (e->kind == ExprAst::Kind::LitInt) return std::to_string(e->ival);
    if (e->kind == ExprAst::Kind::LitBool) return e->bval ? "true" : "false";
    if (e->kind == ExprAst::Kind::LitDate || e->kind == ExprAst::Kind::LitTimestamp) return e->sval;
    return "val";
}

static ExprAstPtr attach_agg_filter_ast(const ExprAstPtr& e, const ExprAstPtr& fpred) {
    if (!e) return nullptr;
    auto c = std::make_shared<ExprAst>(*e);
    if (c->kind == ExprAst::Kind::FuncCall && !c->window.has_value() && is_agg_func_name(c->sval)) {
        if (c->filter_expr) {
            auto band = std::make_shared<ExprAst>();
            band->kind = ExprAst::Kind::Binary;
            band->sval = "AND";
            band->left = c->filter_expr;
            band->right = fpred;
            c->filter_expr = band;
        } else {
            c->filter_expr = fpred;
        }
        return c;
    }
    c->left = attach_agg_filter_ast(e->left, fpred);
    c->right = attach_agg_filter_ast(e->right, fpred);
    c->third = attach_agg_filter_ast(e->third, fpred);
    for (auto& a : c->args) a = attach_agg_filter_ast(a, fpred);
    return c;
}

ExecResult Session::execute_query_stmt(
    const QueryStmt& qstmt_in,
    const ExecOptions& opts,
    std::unordered_map<std::string, std::shared_ptr<TableMeta>>& scope_tables) {
    // High-level SQL rewrites: PIVOT, UNPIVOT, GROUPING SETS/ROLLUP/CUBE, QUALIFY
    QueryStmt qstmt = qstmt_in;
    if (qstmt.pivot.has_value()) {
        PivotAst pv = *qstmt.pivot;
        qstmt.pivot.reset();
        auto local_t = scope_tables;
        std::vector<std::string> ptemps;
        if (!pv.source.file_path.empty()) {
            materialize_file_source(pv.source, local_t, ptemps);
        }
        std::vector<ExprAstPtr> pvals = pv.in_values;
        if (pvals.empty()) {
            auto dq = std::make_shared<QueryStmt>();
            auto ds = std::make_shared<SelectStmt>();
            ds->has_from = true;
            ds->distinct = true;
            ds->from = pv.source;
            ds->items.push_back({pv.on_expr, "_pv"});
            auto not_null = std::make_shared<ExprAst>();
            not_null->kind = ExprAst::Kind::Unary;
            not_null->sval = "IS_NOT_NULL";
            not_null->left = pv.on_expr;
            ds->where_expr = not_null;
            OrderAst oa; oa.expr = pv.on_expr; ds->order_by.push_back(oa);
            dq->branches.push_back(ds);
            ExecOptions sub_o = opts; sub_o.use_worker = 0;
            auto dr = execute_query_stmt(*dq, sub_o, local_t);
            if (!dr.table.columns.empty()) {
                for (int64_t r = 0; r < dr.table.num_rows; ++r) {
                    pvals.push_back(result_cell_to_lit(dr.table.columns[0], r));
                }
            }
        }
        auto sel = std::make_shared<SelectStmt>();
        sel->has_from = true;
        sel->from = pv.source;
        sel->group_by = pv.group_by;
        for (const auto& gb : pv.group_by) {
            std::string nm = (gb->kind == ExprAst::Kind::Column) ? gb->sval : "";
            sel->items.push_back({gb, nm});
        }
        for (const auto& val : pvals) {
            std::string vlbl = pivot_lit_label(val);
            auto eq = std::make_shared<ExprAst>();
            eq->kind = ExprAst::Kind::Binary;
            eq->sval = "=";
            eq->left = pv.on_expr;
            eq->right = val;
            for (size_t ai = 0; ai < pv.using_aggs.size(); ++ai) {
                std::string aname = vlbl;
                if (pv.using_aggs.size() > 1) {
                    std::string suf = !pv.using_aggs[ai].alias.empty() ? pv.using_aggs[ai].alias : ("agg" + std::to_string(ai));
                    aname += "_" + suf;
                }
                sel->items.push_back({attach_agg_filter_ast(pv.using_aggs[ai].expr, eq), aname});
            }
        }
        sel->order_by = qstmt.outer_order_by;
        sel->limit = qstmt.outer_limit;
        sel->offset = qstmt.outer_offset;
        qstmt.outer_order_by.clear();
        qstmt.outer_limit.reset();
        qstmt.outer_offset = 0;
        qstmt.branches = {sel};
        auto res = execute_query_stmt(qstmt, opts, local_t);
        for (const auto& d : ptemps) remove_dir_quiet(d);
        return res;
    }
    if (qstmt.unpivot.has_value()) {
        UnpivotAst up = *qstmt.unpivot;
        qstmt.unpivot.reset();
        auto local_t = scope_tables;
        std::vector<std::string> utemps;
        if (!up.source.file_path.empty()) {
            materialize_file_source(up.source, local_t, utemps);
        }
        auto tit = local_t.find(to_lower(up.source.table_name));
        if (tit == local_t.end()) throw std::runtime_error("UNPIVOT unknown table: " + up.source.table_name);
        std::set<std::string> on_set;
        for (const auto& c : up.on_cols) on_set.insert(to_lower(c));
        std::vector<std::string> id_cols;
        for (const auto& cm : tit->second->columns) {
            if (!on_set.contains(to_lower(cm.name))) id_cols.push_back(cm.name);
        }
        qstmt.branches.clear();
        qstmt.set_ops.clear();
        for (size_t ci = 0; ci < up.on_cols.size(); ++ci) {
            auto bs = std::make_shared<SelectStmt>();
            bs->has_from = true;
            bs->from = up.source;
            for (const auto& ic : id_cols) {
                auto c = std::make_shared<ExprAst>();
                c->kind = ExprAst::Kind::Column; c->sval = ic;
                bs->items.push_back({c, ic});
            }
            auto nl = std::make_shared<ExprAst>();
            nl->kind = ExprAst::Kind::LitString; nl->sval = up.on_cols[ci];
            bs->items.push_back({nl, up.name_col});
            auto vc = std::make_shared<ExprAst>();
            vc->kind = ExprAst::Kind::Column; vc->sval = up.on_cols[ci];
            bs->items.push_back({vc, up.value_col});
            auto nn = std::make_shared<ExprAst>();
            nn->kind = ExprAst::Kind::Unary; nn->sval = "IS_NOT_NULL"; nn->left = vc;
            bs->where_expr = nn;
            if (ci > 0) qstmt.set_ops.push_back("UNION_ALL");
            qstmt.branches.push_back(bs);
        }
        auto res = execute_query_stmt(qstmt, opts, local_t);
        for (const auto& d : utemps) remove_dir_quiet(d);
        return res;
    }

    // Rewrite QUALIFY and GROUPING SETS / ROLLUP / CUBE on branches
    {
        bool need_expand_gs = false;
        for (auto& br : qstmt.branches) {
            if (br && br->qualify_expr) br = lower_qualify_branch(br);
            if (br && !br->grouping_sets.empty()) need_expand_gs = true;
        }
        if (need_expand_gs && qstmt.branches.size() == 1) {
            auto s = qstmt.branches[0];
            std::set<std::string> all_sigs;
            for (const auto& gs : s->grouping_sets) {
                for (const auto& ge : gs) all_sigs.insert(ast_sig(ge));
            }
            std::unordered_map<std::string, std::string> alias_to_sig;
            for (const auto& it : s->items) {
                if (!it.alias.empty() && it.expr) alias_to_sig[to_lower(it.alias)] = ast_sig(it.expr);
            }
            qstmt.branches.clear();
            qstmt.set_ops.clear();
            for (size_t gi = 0; gi < s->grouping_sets.size(); ++gi) {
                const auto& gs = s->grouping_sets[gi];
                std::set<std::string> active_sigs;
                for (const auto& ge : gs) active_sigs.insert(ast_sig(ge));
                auto bs = std::make_shared<SelectStmt>(*s);
                bs->grouping_sets.clear();
                bs->group_by = gs;
                bs->order_by.clear();
                bs->order_by_all = false;
                bs->limit.reset();
                bs->offset = 0;
                for (auto& it : bs->items) {
                    if (it.alias.empty() && it.expr && it.expr->kind == ExprAst::Kind::Column) it.alias = it.expr->sval;
                    it.expr = nullify_omitted_group_expr(it.expr, all_sigs, active_sigs, alias_to_sig);
                }
                if (bs->having_expr) {
                    bs->having_expr = nullify_omitted_group_expr(bs->having_expr, all_sigs, active_sigs, alias_to_sig);
                }
                if (gi > 0) qstmt.set_ops.push_back("UNION_ALL");
                qstmt.branches.push_back(bs);
            }
            qstmt.outer_order_by = s->order_by;
            qstmt.outer_limit = s->limit;
            qstmt.outer_offset = s->offset;
        }
    }

    // M6b Zero-Compile Fast-Path: constant SELECT, unfiltered COUNT(*), and unfiltered LIMIT k (k <= 1024)
    if (!opts.emit_facts && qstmt.ctes.empty() && qstmt.branches.size() == 1 &&
        qstmt.outer_order_by.empty() && !qstmt.outer_limit.has_value() && qstmt.outer_offset == 0) {
        if (auto fast = try_execute_fastpath(*qstmt.branches[0], opts, scope_tables)) {
            return *fast;
        }
    }

    // M7: Refresh/materialize any multi-segment, WAL-backed, or joined-tombstone .warpdb v4 tables
    {
        bool has_complex = !qstmt.ctes.empty() || qstmt.branches.size() > 1;
        if (!has_complex && qstmt.branches.size() == 1) {
            const auto& b0 = *qstmt.branches[0];
            if (!b0.joins.empty()) has_complex = true;
            for (const auto& it : b0.items) {
                if (it.expr && it.expr->window.has_value()) { has_complex = true; break; }
            }
        }
        prepare_v4_scope_tables(scope_tables, has_complex);
    }

    // Tiered Execution: Sub-millisecond Tiny-Table In-Process Evaluator before multi-stage codegen
    if (jit_threshold_ > 0 && !opts.emit_facts && opts.use_cache && opts.use_worker != 1 && opts.backend.empty() &&
        qstmt.ctes.empty() && qstmt.branches.size() == 1 &&
        qstmt.outer_order_by.empty() && !qstmt.outer_limit.has_value() && qstmt.outer_offset == 0) {
        const auto& b0 = *qstmt.branches[0];
        if (b0.joins.empty() && b0.has_from && b0.from.file_path.empty() && !b0.from.subquery &&
            b0.from.values_rows.empty() && b0.from.tvf_name.empty() && !b0.from.unnest_expr) {
            if (auto te = try_execute_tiny_eval(b0, opts, scope_tables)) {
                return *te;
            }
        }
    }

    // Fast-path: Single-Binary Multi-Stage In-RAM Fusion (zero temp disk, 1 compile, persistent --serve worker)
    // Skip multi-stage fusion for single-table direct file sources when jit_threshold_ > 0 so small files hit tiny eval cleanly.
    bool allow_multistage = true;
    if (jit_threshold_ > 0 && !opts.emit_facts && opts.use_cache && opts.use_worker != 1 && opts.backend.empty() &&
        qstmt.ctes.empty() && qstmt.branches.size() == 1 && qstmt.branches[0]->joins.empty() &&
        !qstmt.branches[0]->from.file_path.empty()) {
        allow_multistage = false;
    }
    if (allow_multistage) {
        std::vector<std::string> msp_temps;
        MultiStagePlan msp;
        auto t_p0 = std::chrono::steady_clock::now();
        bool fused = false;
        try {
            fused = try_build_multistage_plan(qstmt, opts, scope_tables, msp, msp_temps);
        } catch (...) {
            for (const auto& d : msp_temps) remove_dir_quiet(d);
            throw;
        }
        if (fused) {
            double ppc_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_p0).count();
            return execute_multistage_plan(msp, opts, ppc_ms, msp_temps);
        }
        for (const auto& d : msp_temps) remove_dir_quiet(d);
    }

    std::vector<std::string> cte_dirs;
    double cte_compile_ms = 0.0;
    double cte_exec_ms = 0.0;
    double cte_wall_ms = 0.0;
    int32_t cte_compiles = 0;
    auto local_tables = scope_tables;

    try {
        for (const auto& cte : qstmt.ctes) {
            ExecOptions sub_opts = opts;
            sub_opts.use_worker = 0;
            auto cr = execute_query_stmt(*cte.query, sub_opts, local_tables);
            cte_compile_ms += cr.stats.compile_ms;
            cte_exec_ms += cr.stats.exec_ms;
            cte_wall_ms += cr.stats.wall_exec_ms;
            cte_compiles += cr.stats.num_compiles;
            if (!cte.col_aliases.empty()) {
                for (size_t ci = 0; ci < cte.col_aliases.size() && ci < cr.table.columns.size(); ++ci) {
                    cr.table.columns[ci].name = cte.col_aliases[ci];
                }
            }
            std::string cdir = db_dir_ + "/_cte_" + hash_hex_128(to_lower(cte.name)) + "_" + std::to_string(++tmp_seq_);
            cte_dirs.push_back(cdir);
            local_tables[to_lower(cte.name)] = write_result_as_table(cr.table, cdir, cte.name);
        }

        if (qstmt.branches.size() == 1) {
            auto er = execute_select_stmt(*qstmt.branches[0], opts, local_tables);
            er.stats.compile_ms += cte_compile_ms;
            er.stats.exec_ms += cte_exec_ms;
            er.stats.wall_exec_ms += cte_wall_ms;
            er.stats.num_compiles += cte_compiles;
            er.stats.temp_dirs_used += static_cast<int32_t>(cte_dirs.size());
            for (const auto& d : cte_dirs) remove_dir_quiet(d);
            return er;
        }

        // Set operations (UNION [ALL], INTERSECT [ALL], EXCEPT [ALL]) left-to-right across branches
        double sum_compile = cte_compile_ms;
        double sum_exec = cte_exec_ms;
        double sum_wall = cte_wall_ms;
        ExecOptions bopts = opts;
        bopts.use_worker = 0;
        auto r0 = execute_select_stmt(*qstmt.branches[0], bopts, local_tables);
        sum_compile += r0.stats.compile_ms;
        sum_exec += r0.stats.exec_ms;
        sum_wall += r0.stats.wall_exec_ms;
        ResultTable combined = std::move(r0.table);
        for (size_t bi = 1; bi < qstmt.branches.size(); ++bi) {
            auto rb = execute_select_stmt(*qstmt.branches[bi], bopts, local_tables);
            sum_compile += rb.stats.compile_ms;
            sum_exec += rb.stats.exec_ms;
            sum_wall += rb.stats.wall_exec_ms;
            combined = apply_set_op(combined, rb.table, qstmt.set_ops[bi - 1]);
        }
        if (!qstmt.outer_order_by.empty() || qstmt.outer_limit.has_value() || qstmt.outer_offset > 0) {
            std::string udir = db_dir_ + "/_setop_" + std::to_string(++tmp_seq_);
            cte_dirs.push_back(udir);
            std::string uname = "_setop_tmp";
            local_tables[uname] = write_result_as_table(combined, udir, uname);
            SelectStmt wrap;
            wrap.has_from = true;
            wrap.from.table_name = uname;
            wrap.from.alias = uname;
            auto st = std::make_shared<ExprAst>();
            st->kind = ExprAst::Kind::Star;
            wrap.items.push_back({st, ""});
            wrap.order_by = qstmt.outer_order_by;
            wrap.limit = qstmt.outer_limit;
            wrap.offset = qstmt.outer_offset;
            auto fr = execute_select_stmt(wrap, bopts, local_tables);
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

static uint64_t parse_memory_limit_str(const std::string& raw) {
    std::string s = to_lower(raw);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    if (s.empty() || s == "0" || s == "unlimited" || s == "none" || s == "off") return 0;
    char* ep = nullptr;
    double val = std::strtod(s.c_str(), &ep);
    if (ep == s.c_str() || val < 0.0 || !std::isfinite(val)) {
        throw std::runtime_error("Invalid memory_limit value: '" + raw + "'");
    }
    std::string unit = ep ? to_lower(std::string(ep)) : "";
    while (!unit.empty() && std::isspace(static_cast<unsigned char>(unit.front()))) unit.erase(unit.begin());
    uint64_t mult = 1ULL;
    if (unit.empty() || unit == "b" || unit == "bytes") mult = 1ULL;
    else if (unit == "k" || unit == "kb" || unit == "kib") mult = 1024ULL;
    else if (unit == "m" || unit == "mb" || unit == "mib") mult = 1024ULL * 1024ULL;
    else if (unit == "g" || unit == "gb" || unit == "gib") mult = 1024ULL * 1024ULL * 1024ULL;
    else if (unit == "t" || unit == "tb" || unit == "tib") mult = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    else throw std::runtime_error("Unknown memory_limit unit: '" + unit + "'");
    return static_cast<uint64_t>(val * static_cast<double>(mult));
}

struct DmlLitVal {
    bool is_null = true;
    bool is_str = false;
    bool is_flt = false;
    bool is_bool = false;
    int64_t iv = 0;
    double dv = 0.0;
    std::string sv;
};

static DmlLitVal eval_dml_const_expr(const ExprAstPtr& e) {
    DmlLitVal out;
    if (!e || e->kind == ExprAst::Kind::LitNull) return out;
    out.is_null = false;
    if (e->kind == ExprAst::Kind::LitInt || e->kind == ExprAst::Kind::LitDate ||
        e->kind == ExprAst::Kind::LitTimestamp || e->kind == ExprAst::Kind::LitTimestamptz ||
        e->kind == ExprAst::Kind::LitTime) {
        out.iv = e->ival;
        out.dv = static_cast<double>(e->ival);
        return out;
    }
    if (e->kind == ExprAst::Kind::LitFloat) {
        out.is_flt = true;
        out.dv = e->dval;
        out.iv = static_cast<int64_t>(std::llround(e->dval));
        return out;
    }
    if (e->kind == ExprAst::Kind::LitBool) {
        out.is_bool = true;
        out.iv = e->bval ? 1 : 0;
        out.dv = e->bval ? 1.0 : 0.0;
        return out;
    }
    if (e->kind == ExprAst::Kind::LitString) {
        out.is_str = true;
        out.sv = e->sval;
        return out;
    }
    if (e->kind == ExprAst::Kind::Unary) {
        auto v = eval_dml_const_expr(e->left);
        if (v.is_null) return v;
        if (e->sval == "-") {
            v.iv = -v.iv;
            v.dv = -v.dv;
            return v;
        }
        if (e->sval == "+") return v;
        if (e->sval == "NOT") {
            v.is_bool = true;
            v.iv = (v.iv == 0) ? 1 : 0;
            v.dv = static_cast<double>(v.iv);
            return v;
        }
    }
    if (e->kind == ExprAst::Kind::Binary) {
        auto l = eval_dml_const_expr(e->left);
        auto r = eval_dml_const_expr(e->right);
        if (l.is_null || r.is_null) return DmlLitVal{};
        if (e->sval == "||") {
            out.is_str = true;
            out.sv = (l.is_str ? l.sv : std::to_string(l.iv)) + (r.is_str ? r.sv : std::to_string(r.iv));
            return out;
        }
        if (l.is_flt || r.is_flt || e->sval == "/") {
            out.is_flt = true;
            if (e->sval == "+") out.dv = l.dv + r.dv;
            else if (e->sval == "-") out.dv = l.dv - r.dv;
            else if (e->sval == "*") out.dv = l.dv * r.dv;
            else if (e->sval == "/") out.dv = (r.dv != 0.0) ? (l.dv / r.dv) : 0.0;
            out.iv = static_cast<int64_t>(std::llround(out.dv));
            return out;
        }
        if (e->sval == "+") out.iv = l.iv + r.iv;
        else if (e->sval == "-") out.iv = l.iv - r.iv;
        else if (e->sval == "*") out.iv = l.iv * r.iv;
        else if (e->sval == "%") out.iv = (r.iv != 0) ? (l.iv % r.iv) : 0;
        out.dv = static_cast<double>(out.iv);
        return out;
    }
    if (e->kind == ExprAst::Kind::Cast) {
        return eval_dml_const_expr(e->left);
    }
    throw std::runtime_error("Unsupported expression in VALUES / DEFAULT clause");
}

static V4ColSchema col_def_to_v4(const ColumnDefAst& cd) {
    V4ColSchema sc;
    sc.name = cd.name;
    sc.source_name = cd.name;
    std::string u = to_upper(cd.type_name);
    if (u == "DECIMAL" || u == "NUMERIC") {
        sc.decimal_precision = (cd.decimal_precision > 0) ? cd.decimal_precision : 18;
        sc.decimal_scale = cd.decimal_scale;
        sc.dtype = (sc.decimal_precision <= 18) ? WarpType::DECIMAL64 : WarpType::DECIMAL128;
    } else {
        sc.dtype = sql_type_to_warp(cd.type_name);
    }
    sc.not_null = cd.not_null;
    if (cd.default_expr) {
        sc.has_default = true;
        auto dv = eval_dml_const_expr(cd.default_expr);
        sc.default_is_null = dv.is_null;
        if (!dv.is_null) {
            if (sc.dtype == WarpType::DECIMAL64 || sc.dtype == WarpType::DECIMAL128) {
                double p10 = 1.0;
                for (int k = 0; k < sc.decimal_scale; ++k) p10 *= 10.0;
                sc.default_i64 = static_cast<int64_t>(std::llround(dv.dv * p10));
            } else {
                sc.default_i64 = dv.iv;
            }
            sc.default_f64 = dv.dv;
            sc.default_str = dv.sv;
        }
    }
    return sc;
}

static void push_dml_val_to_col(ResultColumn& rc, const DmlLitVal& v, size_t row_idx) {
    if (v.is_null) {
        if (!rc.nullable) {
            rc.nullable = true;
            rc.valid.assign(row_idx, 1);
        }
        rc.valid.push_back(0);
        size_t isz = warp_type_itemsize(rc.dtype);
        rc.data.insert(rc.data.end(), isz, 0);
        return;
    }
    if (rc.nullable) rc.valid.push_back(1);
    auto append_pod = [&](const auto& x) {
        const auto* p = reinterpret_cast<const uint8_t*>(&x);
        rc.data.insert(rc.data.end(), p, p + sizeof(x));
    };
    switch (rc.dtype) {
        case WarpType::INT32: {
            int32_t x = v.is_str ? static_cast<int32_t>(std::strtoll(v.sv.c_str(), nullptr, 10)) : static_cast<int32_t>(v.iv);
            append_pod(x);
            break;
        }
        case WarpType::INT64: {
            int64_t x = v.is_str ? static_cast<int64_t>(std::strtoll(v.sv.c_str(), nullptr, 10)) : v.iv;
            append_pod(x);
            break;
        }
        case WarpType::DATE32: {
            int32_t x = v.is_str ? parse_date_literal(v.sv) : static_cast<int32_t>(v.iv);
            append_pod(x);
            break;
        }
        case WarpType::TIMESTAMP:
        case WarpType::TIMESTAMPTZ: {
            int64_t x = v.is_str ? parse_timestamp_literal(v.sv) : v.iv;
            append_pod(x);
            break;
        }
        case WarpType::TIME: {
            int64_t x = v.is_str ? parse_time_literal(v.sv) : v.iv;
            append_pod(x);
            break;
        }
        case WarpType::FLOAT32: {
            float x = v.is_str ? std::strtof(v.sv.c_str(), nullptr) : static_cast<float>(v.dv);
            append_pod(x);
            break;
        }
        case WarpType::FLOAT64: {
            double x = v.is_str ? std::strtod(v.sv.c_str(), nullptr) : v.dv;
            append_pod(x);
            break;
        }
        case WarpType::BOOL: {
            uint8_t x = 0;
            if (v.is_str) {
                std::string lo = to_lower(v.sv);
                x = (lo == "true" || lo == "1" || lo == "t") ? 1 : 0;
            } else {
                x = (v.iv != 0) ? 1 : 0;
            }
            rc.data.push_back(x);
            break;
        }
        case WarpType::DECIMAL64: {
            double d = v.is_str ? std::strtod(v.sv.c_str(), nullptr) : v.dv;
            double p10 = 1.0;
            for (int k = 0; k < rc.decimal_scale; ++k) p10 *= 10.0;
            int64_t x = static_cast<int64_t>(std::llround(d * p10));
            append_pod(x);
            break;
        }
        case WarpType::DECIMAL128: {
            double d = v.is_str ? std::strtod(v.sv.c_str(), nullptr) : v.dv;
            double p10 = 1.0;
            for (int k = 0; k < rc.decimal_scale; ++k) p10 *= 10.0;
            __int128 x = static_cast<__int128>(std::llround(d * p10));
            append_pod(x);
            break;
        }
        case WarpType::GERMAN_STRING:
        case WarpType::DICT_STRING: {
            std::string s = v.is_str ? v.sv : (v.is_flt ? std::to_string(v.dv) : std::to_string(v.iv));
            GermanString g = gs_encode(s, rc.blob);
            append_pod(g);
            break;
        }
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP:
            throw std::runtime_error("INSERT VALUES into nested columns requires INSERT INTO ... SELECT");
    }
}

ExecResult Session::execute(const std::string& sql, const ExecOptions& opts) {
    auto parts = split_sql_statements(sql);
    if (parts.empty()) {
        ExecResult er;
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        return er;
    }
    if (parts.size() == 1) {
        return execute_single_stmt(parts[0], opts);
    }
    if (!opts.params.empty()) {
        throw std::runtime_error("Parameterized execution supports a single SQL statement");
    }
    ExecResult last_res;
    double tot_ppc = 0.0, tot_comp = 0.0, tot_exec = 0.0, tot_wall = 0.0;
    int32_t tot_compiles = 0;
    int64_t tot_http_req = 0, tot_http_bytes = 0;
    for (const auto& part : parts) {
        last_res = execute_single_stmt(part, opts);
        tot_ppc += last_res.stats.parse_plan_codegen_ms;
        tot_comp += last_res.stats.compile_ms;
        tot_exec += last_res.stats.exec_ms;
        tot_wall += last_res.stats.wall_exec_ms;
        tot_compiles += last_res.stats.num_compiles;
        tot_http_req += last_res.stats.http_requests;
        tot_http_bytes += last_res.stats.http_bytes_read;
    }
    last_res.stats.parse_plan_codegen_ms = tot_ppc;
    last_res.stats.compile_ms = tot_comp;
    last_res.stats.exec_ms = tot_exec;
    last_res.stats.wall_exec_ms = tot_wall;
    last_res.stats.num_compiles = tot_compiles;
    last_res.stats.http_requests = tot_http_req;
    last_res.stats.http_bytes_read = tot_http_bytes;
    return last_res;
}

ExecResult Session::execute_single_stmt(const std::string& sql, const ExecOptions& opts) {
    clear_cancel();
    last_http_stats_ = HttpStats{};
    auto t_parse0 = std::chrono::steady_clock::now();
    ParsedStmt parsed = parse_sql(sql);
    double parse_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_parse0).count();

    if (parsed.kind == ParsedStmt::Kind::BeginTx) {
        begin_transaction();
        ExecResult er;
        er.table = make_status_table("status", "begin");
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::CommitTx) {
        commit_transaction();
        ExecResult er;
        er.table = make_status_table("status", "commit");
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::RollbackTx) {
        rollback_transaction();
        ExecResult er;
        er.table = make_status_table("status", "rollback");
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::SetVar) {
        const std::string& k = parsed.set_stmt.key;
        const std::string& v = parsed.set_stmt.value;
        std::string vl = to_lower(v);
        if (k == "memory_limit") {
            memory_limit_bytes_ = parse_memory_limit_str(v);
            close_workers();
        } else if (k == "temp_directory") {
            if (!allow_local_io_) {
                throw std::runtime_error("insufficient_privilege: SET temp_directory is disabled on this network server (start with --allow-local-io to enable)");
            }
            temp_directory_ = v;
            if (!temp_directory_.empty()) ensure_dir(temp_directory_);
        } else if (k == "threads") {
            int32_t nt = static_cast<int32_t>(std::strtol(v.c_str(), nullptr, 10));
            if (nt < 0) throw std::runtime_error("threads must be >= 0");
            threads_ = nt;
        } else if (k == "backend") {
            if (vl != "ftlc" && vl != "warpcc" && vl != "clang" && vl != "clang++" && vl != "gcc" && vl != "g++") {
                throw std::runtime_error("Unsupported compiler backend: " + v);
            }
            backend_ = vl;
        } else if (k == "jit_threshold") {
            int64_t jt = static_cast<int64_t>(std::strtoll(v.c_str(), nullptr, 10));
            if (jt < 0) throw std::runtime_error("jit_threshold must be >= 0");
            jit_threshold_ = jt;
        } else if (k == "http_verify_ssl") {
            http_verify_ssl_ = (vl == "true" || vl == "1" || vl == "on");
        } else if (k == "http_ca_bundle") {
            if (!allow_local_io_) {
                throw std::runtime_error("insufficient_privilege: SET http_ca_bundle is disabled on this network server (start with --allow-local-io to enable)");
            }
            for (unsigned char ch : v) {
                if (ch == '\r' || ch == '\n' || ch == '\0' || ch < 0x20U || ch == 0x7FU) {
                    throw std::runtime_error("Invalid http_ca_bundle: control or newline characters are not permitted");
                }
            }
            http_ca_bundle_ = v;
        } else if (k == "http_cache") {
            http_cache_ = (vl == "true" || vl == "1" || vl == "on");
            if (!http_cache_) http_clear_global_cache();
        } else if (k == "extra_float_digits" || k == "application_name" || k == "client_encoding" ||
                   k == "datestyle" || k == "search_path" || k == "time_zone" || k == "timezone" ||
                   k == "standard_conforming_strings" || k == "client_min_messages" ||
                   k == "bytea_output" || k == "statement_timeout") {
            // Accepted Postgres client session parameters (no-op in WarpDB)
        } else {
            throw std::runtime_error("Unknown SET variable: " + k);
        }
        ExecResult er;
        er.table = make_status_table("status", "set:" + k + "=" + v);
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::CreateSecret) {
        HttpSecret sec;
        sec.name = to_lower(parsed.secret_stmt.name);
        sec.type = "S3";
        for (const auto& kv : parsed.secret_stmt.options) {
            const std::string& ok = kv.first;
            const std::string& ov = kv.second;
            for (unsigned char ch : ov) {
                if (ch == '\r' || ch == '\n' || ch == '\0' || ch < 0x20U || ch == 0x7FU) {
                    throw std::runtime_error("Invalid CREATE SECRET option '" + ok + "': control or newline characters are not permitted");
                }
            }
            if (ok == "type") sec.type = to_upper(ov);
            else if (ok == "key_id" || ok == "access_key_id") sec.key_id = ov;
            else if (ok == "secret" || ok == "secret_access_key" || ok == "token") sec.secret = ov;
            else if (ok == "session_token") sec.session_token = ov;
            else if (ok == "region") sec.region = ov;
            else if (ok == "endpoint") sec.endpoint = ov;
            else if (ok == "url_style") sec.url_style = to_lower(ov);
            else if (ok == "scope") sec.scope = ov;
            else if (ok == "use_ssl") {
                std::string lo = to_lower(ov);
                sec.use_ssl = !(lo == "false" || lo == "0" || lo == "off");
            }
        }
        if (secrets_.contains(sec.name) && !parsed.replace) {
            if (!parsed.if_exists_or_not_exists) {
                throw std::runtime_error("Secret already exists: " + sec.name);
            }
        } else {
            secrets_[sec.name] = std::move(sec);
        }
        ExecResult er;
        er.table = make_status_table("status", "created_secret:" + to_lower(parsed.secret_stmt.name));
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::DropSecret) {
        std::string sname = to_lower(parsed.target_name);
        auto it = secrets_.find(sname);
        if (it == secrets_.end()) {
            if (!parsed.if_exists_or_not_exists) {
                throw std::runtime_error("Unknown secret: " + parsed.target_name);
            }
        } else {
            secrets_.erase(it);
        }
        ExecResult er;
        er.table = make_status_table("status", "dropped_secret:" + sname);
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::Pragma) {
        const std::string& pn = parsed.pragma_stmt.name;
        const std::string& arg = parsed.pragma_stmt.arg;
        ExecResult er;
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        if (pn == "memory_limit") {
            if (!arg.empty()) {
                memory_limit_bytes_ = parse_memory_limit_str(arg);
                close_workers();
            }
            ResultTable rt; rt.num_rows = 1;
            ResultColumn rc; rc.name = "memory_limit_bytes"; rc.dtype = WarpType::INT64;
            int64_t ml = static_cast<int64_t>(memory_limit_bytes_);
            rc.data.assign(reinterpret_cast<const uint8_t*>(&ml), reinterpret_cast<const uint8_t*>(&ml) + 8);
            rt.columns.push_back(std::move(rc));
            er.table = std::move(rt);
        } else if (pn == "threads") {
            if (!arg.empty()) threads_ = static_cast<int32_t>(std::strtol(arg.c_str(), nullptr, 10));
            ResultTable rt; rt.num_rows = 1;
            ResultColumn rc; rc.name = "threads"; rc.dtype = WarpType::INT64;
            int64_t nt = static_cast<int64_t>(threads_);
            rc.data.assign(reinterpret_cast<const uint8_t*>(&nt), reinterpret_cast<const uint8_t*>(&nt) + 8);
            rt.columns.push_back(std::move(rc));
            er.table = std::move(rt);
        } else if (pn == "jit_threshold") {
            if (!arg.empty()) {
                int64_t jt = static_cast<int64_t>(std::strtoll(arg.c_str(), nullptr, 10));
                if (jt < 0) throw std::runtime_error("jit_threshold must be >= 0");
                jit_threshold_ = jt;
            }
            ResultTable rt; rt.num_rows = 1;
            ResultColumn rc; rc.name = "jit_threshold"; rc.dtype = WarpType::INT64;
            int64_t jt = jit_threshold_;
            rc.data.assign(reinterpret_cast<const uint8_t*>(&jt), reinterpret_cast<const uint8_t*>(&jt) + 8);
            rt.columns.push_back(std::move(rc));
            er.table = std::move(rt);
        } else if (pn == "temp_directory") {
            if (!arg.empty()) { temp_directory_ = arg; ensure_dir(temp_directory_); }
            er.table = make_status_table("temp_directory", temp_directory_);
        } else if (pn == "version") {
            er.table = make_status_table("version", "1.4.1");
        } else if (pn == "secrets") {
            // Never return key_id, secret, or session_token values
            ResultTable rt;
            ResultColumn c_nm; c_nm.name = "name"; c_nm.dtype = WarpType::GERMAN_STRING;
            ResultColumn c_tp; c_tp.name = "type"; c_tp.dtype = WarpType::GERMAN_STRING;
            ResultColumn c_rg; c_rg.name = "region"; c_rg.dtype = WarpType::GERMAN_STRING;
            ResultColumn c_ep; c_ep.name = "endpoint"; c_ep.dtype = WarpType::GERMAN_STRING;
            ResultColumn c_us; c_us.name = "url_style"; c_us.dtype = WarpType::GERMAN_STRING;
            ResultColumn c_sl; c_sl.name = "use_ssl"; c_sl.dtype = WarpType::BOOL;
            ResultColumn c_sc; c_sc.name = "scope"; c_sc.dtype = WarpType::GERMAN_STRING;
            std::vector<std::string> names;
            for (const auto& kv : secrets_) names.push_back(kv.first);
            std::sort(names.begin(), names.end());
            auto push_gs = [](ResultColumn& col, const std::string& s) {
                GermanString g = gs_encode(s, col.blob);
                col.data.insert(col.data.end(), reinterpret_cast<const uint8_t*>(&g),
                                reinterpret_cast<const uint8_t*>(&g) + sizeof(GermanString));
            };
            for (const auto& nm : names) {
                const auto& sc = secrets_.at(nm);
                push_gs(c_nm, sc.name);
                push_gs(c_tp, sc.type);
                push_gs(c_rg, sc.region);
                push_gs(c_ep, sc.endpoint);
                push_gs(c_us, sc.url_style);
                c_sl.data.push_back(sc.use_ssl ? 1 : 0);
                push_gs(c_sc, sc.scope);
                ++rt.num_rows;
            }
            rt.columns = {std::move(c_nm), std::move(c_tp), std::move(c_rg),
                          std::move(c_ep), std::move(c_us), std::move(c_sl), std::move(c_sc)};
            er.table = std::move(rt);
        } else if (pn == "http_verify_ssl") {
            er.table = make_status_table("http_verify_ssl", http_verify_ssl_ ? "true" : "false");
        } else if (pn == "http_cache") {
            er.table = make_status_table("http_cache", http_cache_ ? "true" : "false");
        } else if (pn == "table_info") {
            std::string lname = to_lower(arg);
            auto it = tables_.find(lname);
            if (it == tables_.end()) throw std::runtime_error("Unknown table in PRAGMA table_info: " + arg);
            if (it->second->format_version >= 4 && !it->second->v4_root_dir.empty()) {
                it->second = open_v4_table_meta(it->second->v4_root_dir, it->second->name);
            }
            ResultTable rt;
            ResultColumn cid; cid.name = "cid"; cid.dtype = WarpType::INT32;
            ResultColumn nm; nm.name = "name"; nm.dtype = WarpType::GERMAN_STRING;
            ResultColumn tp; tp.name = "type"; tp.dtype = WarpType::GERMAN_STRING;
            ResultColumn nn; nn.name = "notnull"; nn.dtype = WarpType::BOOL;
            for (size_t i = 0; i < it->second->columns.size(); ++i) {
                const auto& cm = it->second->columns[i];
                int32_t id = static_cast<int32_t>(i);
                cid.data.insert(cid.data.end(), reinterpret_cast<const uint8_t*>(&id), reinterpret_cast<const uint8_t*>(&id) + 4);
                GermanString g1 = gs_encode(cm.name, nm.blob);
                nm.data.insert(nm.data.end(), reinterpret_cast<const uint8_t*>(&g1), reinterpret_cast<const uint8_t*>(&g1) + sizeof(GermanString));
                GermanString g2 = gs_encode(warp_type_name(cm.dtype), tp.blob);
                tp.data.insert(tp.data.end(), reinterpret_cast<const uint8_t*>(&g2), reinterpret_cast<const uint8_t*>(&g2) + sizeof(GermanString));
                nn.data.push_back(cm.has_nulls ? 0 : 1);
                ++rt.num_rows;
            }
            rt.columns = {std::move(cid), std::move(nm), std::move(tp), std::move(nn)};
            er.table = std::move(rt);
        } else {
            throw std::runtime_error("Unknown PRAGMA: " + pn);
        }
        er.stats.rows_returned = er.table.num_rows;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::CreateUdf) {
        std::vector<std::pair<std::string, WarpType>> args;
        for (const auto& kv : parsed.udf.args) args.emplace_back(kv.first, sql_type_to_warp(kv.second));
        register_cpp_udf(parsed.udf.name, args, sql_type_to_warp(parsed.udf.ret_type), parsed.udf.body);
        ExecResult er;
        er.table = make_status_table("status", "registered_udf:" + to_lower(parsed.udf.name));
        er.stats.backend = opts.backend.empty() ? backend_ : opts.backend;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::CreateAggregate) {
        std::vector<std::pair<std::string, WarpType>> args;
        for (const auto& kv : parsed.udf.args) args.emplace_back(kv.first, sql_type_to_warp(kv.second));
        register_cpp_udaf(parsed.udf.name, args, sql_type_to_warp(parsed.udf.ret_type), parsed.udf.body);
        ExecResult er;
        er.table = make_status_table("status", "registered_aggregate:" + to_lower(parsed.udf.name));
        er.stats.backend = opts.backend.empty() ? backend_ : opts.backend;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::DropAggregate) {
        std::string aname = to_lower(parsed.target_name);
        auto it = udfs_.find(aname);
        if (it == udfs_.end() || !it->second->is_aggregate) {
            if (!parsed.if_exists_or_not_exists) {
                throw std::runtime_error("Unknown aggregate: " + parsed.target_name);
            }
        } else {
            udfs_.erase(it);
        }
        ExecResult er;
        er.table = make_status_table("status", "dropped_aggregate:" + aname);
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::CreateTableDef) {
        std::string lname = to_lower(parsed.target_name);
        std::string tdir = safe_table_dir_path(db_dir_, lname);
        if (tables_.contains(lname)) {
            if (parsed.if_exists_or_not_exists) {
                ExecResult er; er.table = make_status_table("status", "exists:" + lname); er.stats.num_compiles = 0; er.stats.rows_returned = 1; return er;
            }
            if (!parsed.replace) throw std::runtime_error("Table already exists: " + parsed.target_name);
            close_workers();
            auto old = tables_[lname];
            std::string old_dir = !old->v4_root_dir.empty() ? old->v4_root_dir : tdir;
            if (!old->v4_root_dir.empty()) invalidate_v4_cache(old->v4_root_dir);
            if (in_tx_) {
                tx_stash_dropped_table(lname, old_dir);
            } else if (safe_dir_inside_db(db_dir_, old_dir)) {
                remove_dir_quiet(old_dir);
            }
            tables_.erase(lname);
        }
        std::vector<V4ColSchema> schema;
        schema.reserve(parsed.table_cols.size());
        for (const auto& cd : parsed.table_cols) schema.push_back(col_def_to_v4(cd));
        tx_record_new_table(lname, tdir);
        tables_[lname] = v4_create_table(tdir, lname, schema);
        ExecResult er;
        er.table = make_status_table("status", "created_table:" + lname + ":0");
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::CreateTableAs) {
        std::string lname = to_lower(parsed.target_name);
        std::string tdir = safe_table_dir_path(db_dir_, lname);
        if (tables_.contains(lname)) {
            if (parsed.if_exists_or_not_exists) {
                ExecResult er; er.table = make_status_table("status", "exists:" + lname); er.stats.num_compiles = 0; er.stats.rows_returned = 1; return er;
            }
            if (!parsed.replace) throw std::runtime_error("Table already exists: " + parsed.target_name);
            close_workers();
            auto old = tables_[lname];
            std::string old_dir = !old->v4_root_dir.empty() ? old->v4_root_dir : tdir;
            if (!old->v4_root_dir.empty()) invalidate_v4_cache(old->v4_root_dir);
            if (in_tx_) {
                tx_stash_dropped_table(lname, old_dir);
            } else if (safe_dir_inside_db(db_dir_, old_dir)) {
                remove_dir_quiet(old_dir);
            }
            tables_.erase(lname);
        }
        auto local_tables = tables_;
        ExecOptions qopts = opts;
        qopts.use_worker = 0;
        auto qr = execute_query_stmt(*parsed.query, qopts, local_tables);
        tx_record_new_table(lname, tdir);
        tables_[lname] = v4_create_table_from_result(tdir, lname, qr.table);
        ExecResult er;
        er.table = make_status_table("status", "created_table:" + lname + ":" + std::to_string(qr.table.num_rows));
        er.stats = qr.stats;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::Insert) {
        std::string lname = to_lower(parsed.insert_stmt.table_name);
        auto it = tables_.find(lname);
        if (it == tables_.end()) throw std::runtime_error("Unknown table in INSERT: " + parsed.insert_stmt.table_name);
        auto tm = it->second;
        if (tm->is_inmem_shm) throw std::runtime_error("Cannot INSERT into read-only in-memory Arrow table: " + parsed.insert_stmt.table_name);
        std::string root_dir = tm->v4_root_dir.empty() ? tm->path : tm->v4_root_dir;
        v4_ensure_upgraded(root_dir);
        tx_snapshot_table_before_write(lname);
        tm = open_v4_table_meta(root_dir, tm->name);

        ResultTable batch;
        bool allow_wal = false;
        if (parsed.insert_stmt.query) {
            auto local_tables = tables_;
            ExecOptions qopts = opts;
            qopts.use_worker = 0;
            auto qr = execute_query_stmt(*parsed.insert_stmt.query, qopts, local_tables);
            batch = std::move(qr.table);
            if (!parsed.insert_stmt.col_names.empty()) {
                if (parsed.insert_stmt.col_names.size() != batch.columns.size()) {
                    throw std::runtime_error("INSERT column list size mismatch with SELECT output");
                }
                for (size_t ci = 0; ci < batch.columns.size(); ++ci) {
                    batch.columns[ci].name = parsed.insert_stmt.col_names[ci];
                }
            } else {
                if (batch.columns.size() != tm->columns.size()) {
                    throw std::runtime_error("INSERT SELECT column count mismatch with table '" + tm->name + "'");
                }
                for (size_t ci = 0; ci < batch.columns.size(); ++ci) {
                    batch.columns[ci].name = tm->columns[ci].name;
                }
            }
        } else {
            allow_wal = true;
            std::vector<int32_t> target_cols;
            if (!parsed.insert_stmt.col_names.empty()) {
                for (const auto& cn : parsed.insert_stmt.col_names) {
                    int32_t ci = tm->find_col(cn);
                    if (ci < 0) throw std::runtime_error("Unknown column '" + cn + "' in INSERT");
                    target_cols.push_back(ci);
                }
            } else {
                for (size_t ci = 0; ci < tm->columns.size(); ++ci) target_cols.push_back(static_cast<int32_t>(ci));
            }
            batch.columns.resize(target_cols.size());
            for (size_t k = 0; k < target_cols.size(); ++k) {
                const auto& cm = tm->columns[static_cast<size_t>(target_cols[k])];
                batch.columns[k].name = cm.name;
                batch.columns[k].dtype = (cm.dtype == WarpType::DICT_STRING) ? WarpType::GERMAN_STRING : cm.dtype;
                batch.columns[k].decimal_precision = cm.decimal_precision;
                batch.columns[k].decimal_scale = cm.decimal_scale;
            }
            for (size_t ri = 0; ri < parsed.insert_stmt.values_rows.size(); ++ri) {
                const auto& row_exprs = parsed.insert_stmt.values_rows[ri];
                if (row_exprs.size() != target_cols.size()) {
                    throw std::runtime_error("INSERT VALUES row " + std::to_string(ri) + " column count mismatch");
                }
                for (size_t k = 0; k < target_cols.size(); ++k) {
                    auto dv = eval_dml_const_expr(row_exprs[k]);
                    push_dml_val_to_col(batch.columns[k], dv, ri);
                }
                ++batch.num_rows;
            }
        }

        int64_t inserted = batch.num_rows;
        close_workers();
        invalidate_v4_cache(root_dir);
        tables_[lname] = v4_append_rows(root_dir, batch, allow_wal);
        ExecResult er;
        er.table = make_status_table("inserted_rows", std::to_string(inserted));
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::Delete) {
        std::string lname = to_lower(parsed.delete_stmt.table_name);
        auto it = tables_.find(lname);
        if (it == tables_.end()) throw std::runtime_error("Unknown table in DELETE: " + parsed.delete_stmt.table_name);
        auto tm = it->second;
        if (tm->is_inmem_shm) throw std::runtime_error("Cannot DELETE from read-only in-memory Arrow table");
        std::string root_dir = tm->v4_root_dir.empty() ? tm->path : tm->v4_root_dir;
        v4_ensure_upgraded(root_dir);
        tx_snapshot_table_before_write(lname);
        close_workers();
        invalidate_v4_cache(root_dir);

        int64_t deleted = 0;
        if (!parsed.delete_stmt.where_expr) {
            deleted = open_v4_table_meta(root_dir, tm->name)->live_rows();
            tables_[lname] = v4_truncate(root_dir);
        } else {
            v4_checkpoint(root_dir);
            ResultTable live = v4_read_live_table(root_dir, /*include_rowid=*/true);
            if (live.num_rows > 0) {
                auto src_shm = pack_result_to_shm("__dml_src", live);
                std::unordered_map<std::string, std::shared_ptr<TableMeta>> dml_scope = tables_;
                dml_scope[lname] = src_shm;
                dml_scope["__dml_src"] = src_shm;
                QueryStmt q;
                auto sel = std::make_shared<SelectStmt>();
                sel->has_from = true;
                sel->from.table_name = lname;
                sel->from.alias = lname;
                auto rc_ast = std::make_shared<ExprAst>();
                rc_ast->kind = ExprAst::Kind::Column;
                rc_ast->sval = "__warp_rowid__";
                sel->items.push_back({rc_ast, "__warp_rowid__"});
                sel->where_expr = parsed.delete_stmt.where_expr;
                q.branches.push_back(sel);
                ExecOptions qopts = opts;
                qopts.use_worker = 0;
                ExecResult qr;
                try {
                    qr = execute_query_stmt(q, qopts, dml_scope);
                } catch (...) {
                    unlink_table_shm(*src_shm);
                    throw;
                }
                unlink_table_shm(*src_shm);
                std::vector<int64_t> rids(static_cast<size_t>(qr.table.num_rows));
                if (qr.table.num_rows > 0) {
                    std::memcpy(rids.data(), qr.table.columns[0].data.data(), static_cast<size_t>(qr.table.num_rows) * 8);
                }
                std::shared_ptr<TableMeta> fresh_tm;
                deleted = v4_delete_rowids(root_dir, rids, &fresh_tm);
                tables_[lname] = fresh_tm;
            } else {
                tables_[lname] = open_v4_table_meta(root_dir, tm->name);
            }
        }
        ExecResult er;
        er.table = make_status_table("deleted_rows", std::to_string(deleted));
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::Update) {
        std::string lname = to_lower(parsed.update_stmt.table_name);
        auto it = tables_.find(lname);
        if (it == tables_.end()) throw std::runtime_error("Unknown table in UPDATE: " + parsed.update_stmt.table_name);
        auto tm = it->second;
        if (tm->is_inmem_shm) throw std::runtime_error("Cannot UPDATE read-only in-memory Arrow table");
        std::string root_dir = tm->v4_root_dir.empty() ? tm->path : tm->v4_root_dir;
        v4_ensure_upgraded(root_dir);
        tx_snapshot_table_before_write(lname);
        close_workers();
        invalidate_v4_cache(root_dir);
        v4_checkpoint(root_dir);
        tm = open_v4_table_meta(root_dir, tm->name);

        std::unordered_map<std::string, ExprAstPtr> assign_map;
        for (const auto& kv : parsed.update_stmt.assignments) {
            if (tm->find_col(kv.first) < 0) {
                throw std::runtime_error("Unknown column '" + kv.first + "' in UPDATE SET");
            }
            assign_map[to_lower(kv.first)] = kv.second;
        }

        int64_t updated = 0;
        ResultTable live = v4_read_live_table(root_dir, /*include_rowid=*/true);
        if (live.num_rows > 0) {
            auto src_shm = pack_result_to_shm("__dml_src", live);
            std::unordered_map<std::string, std::shared_ptr<TableMeta>> dml_scope = tables_;
            dml_scope[lname] = src_shm;
            dml_scope["__dml_src"] = src_shm;
            QueryStmt q;
            auto sel = std::make_shared<SelectStmt>();
            sel->has_from = true;
            sel->from.table_name = lname;
            sel->from.alias = lname;
            auto rid_ast = std::make_shared<ExprAst>();
            rid_ast->kind = ExprAst::Kind::Column;
            rid_ast->sval = "__warp_rowid__";
            sel->items.push_back({rid_ast, "__warp_rowid__"});
            for (const auto& cm : tm->columns) {
                auto ait = assign_map.find(to_lower(cm.name));
                if (ait != assign_map.end()) {
                    sel->items.push_back({ait->second, cm.name});
                } else {
                    auto ca = std::make_shared<ExprAst>();
                    ca->kind = ExprAst::Kind::Column;
                    ca->sval = cm.name;
                    sel->items.push_back({ca, cm.name});
                }
            }
            sel->where_expr = parsed.update_stmt.where_expr;
            q.branches.push_back(sel);
            ExecOptions qopts = opts;
            qopts.use_worker = 0;
            ExecResult qr;
            try {
                qr = execute_query_stmt(q, qopts, dml_scope);
            } catch (...) {
                unlink_table_shm(*src_shm);
                throw;
            }
            unlink_table_shm(*src_shm);
            if (qr.table.num_rows > 0) {
                std::vector<int64_t> rids(static_cast<size_t>(qr.table.num_rows));
                std::memcpy(rids.data(), qr.table.columns[0].data.data(), static_cast<size_t>(qr.table.num_rows) * 8);
                ResultTable repl;
                repl.num_rows = qr.table.num_rows;
                for (size_t ci = 1; ci < qr.table.columns.size(); ++ci) {
                    repl.columns.push_back(std::move(qr.table.columns[ci]));
                }
                std::shared_ptr<TableMeta> fresh_tm;
                updated = v4_update_rowids(root_dir, rids, repl, &fresh_tm);
                tables_[lname] = fresh_tm;
            } else {
                tables_[lname] = tm;
            }
        }
        ExecResult er;
        er.table = make_status_table("updated_rows", std::to_string(updated));
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::AlterTable) {
        std::string lname = to_lower(parsed.alter_stmt.table_name);
        auto it = tables_.find(lname);
        if (it == tables_.end()) throw std::runtime_error("Unknown table in ALTER TABLE: " + parsed.alter_stmt.table_name);
        auto tm = it->second;
        if (tm->is_inmem_shm) throw std::runtime_error("Cannot ALTER read-only in-memory Arrow table");
        std::string root_dir = tm->v4_root_dir.empty() ? tm->path : tm->v4_root_dir;
        v4_ensure_upgraded(root_dir);
        tx_snapshot_table_before_write(lname);
        close_workers();
        invalidate_v4_cache(root_dir);

        if (parsed.alter_stmt.action == AlterTableStmt::Action::AddColumn) {
            if (parsed.alter_stmt.if_exists_or_not_exists && tm->find_col(parsed.alter_stmt.col_def.name) >= 0) {
                ExecResult er; er.table = make_status_table("status", "exists"); er.stats.num_compiles = 0; er.stats.rows_returned = 1; return er;
            }
            tables_[lname] = v4_alter_add_column(root_dir, col_def_to_v4(parsed.alter_stmt.col_def));
        } else if (parsed.alter_stmt.action == AlterTableStmt::Action::DropColumn) {
            if (parsed.alter_stmt.if_exists_or_not_exists && tm->find_col(parsed.alter_stmt.old_name) < 0) {
                ExecResult er; er.table = make_status_table("status", "not_found"); er.stats.num_compiles = 0; er.stats.rows_returned = 1; return er;
            }
            tables_[lname] = v4_alter_drop_column(root_dir, parsed.alter_stmt.old_name);
        } else if (parsed.alter_stmt.action == AlterTableStmt::Action::RenameColumn) {
            tables_[lname] = v4_alter_rename_column(root_dir, parsed.alter_stmt.old_name, parsed.alter_stmt.new_name);
        } else if (parsed.alter_stmt.action == AlterTableStmt::Action::RenameTable) {
            std::string new_l = to_lower(parsed.alter_stmt.new_name);
            if (tables_.contains(new_l)) throw std::runtime_error("Target table already exists: " + parsed.alter_stmt.new_name);
            std::string new_dir = safe_table_dir_path(db_dir_, new_l);
            if (::rename(root_dir.c_str(), new_dir.c_str()) != 0) {
                throw std::runtime_error("Failed to rename table directory");
            }
            tx_record_rename(lname, new_l, root_dir, new_dir);
            tables_.erase(lname);
            tables_[new_l] = open_v4_table_meta(new_dir, new_l);
        }
        ExecResult er;
        er.table = make_status_table("status", "altered_table:" + lname);
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::TruncateTable) {
        std::string lname = to_lower(parsed.target_name);
        auto it = tables_.find(lname);
        if (it == tables_.end()) throw std::runtime_error("Unknown table in TRUNCATE: " + parsed.target_name);
        auto tm = it->second;
        if (tm->is_inmem_shm) throw std::runtime_error("Cannot TRUNCATE read-only in-memory Arrow table");
        std::string root_dir = tm->v4_root_dir.empty() ? tm->path : tm->v4_root_dir;
        v4_ensure_upgraded(root_dir);
        tx_snapshot_table_before_write(lname);
        close_workers();
        invalidate_v4_cache(root_dir);
        tables_[lname] = v4_truncate(root_dir);
        ExecResult er;
        er.table = make_status_table("status", "truncated:" + lname);
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::Vacuum) {
        if (in_tx_) {
            throw std::runtime_error("VACUUM cannot run inside a transaction block");
        }
        close_workers();
        if (!parsed.vacuum_stmt.table_name.empty()) {
            std::string lname = to_lower(parsed.vacuum_stmt.table_name);
            auto it = tables_.find(lname);
            if (it == tables_.end()) throw std::runtime_error("Unknown table in VACUUM: " + parsed.vacuum_stmt.table_name);
            auto tm = it->second;
            std::string root_dir = tm->v4_root_dir.empty() ? tm->path : tm->v4_root_dir;
            invalidate_v4_cache(root_dir);
            tables_[lname] = v4_vacuum(root_dir, parsed.vacuum_stmt.order_by_col, parsed.vacuum_stmt.desc);
        } else {
            for (auto& kv : tables_) {
                if (kv.second && kv.second->format_version >= 4 && !kv.second->v4_root_dir.empty()) {
                    invalidate_v4_cache(kv.second->v4_root_dir);
                    kv.second = v4_vacuum(kv.second->v4_root_dir);
                }
            }
        }
        ExecResult er;
        er.table = make_status_table("status", "vacuum_ok");
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::Checkpoint) {
        close_workers();
        for (auto& kv : tables_) {
            if (kv.second && kv.second->format_version >= 4 && !kv.second->v4_root_dir.empty()) {
                invalidate_v4_cache(kv.second->v4_root_dir);
                kv.second = v4_checkpoint(kv.second->v4_root_dir);
            }
        }
        ExecResult er;
        er.table = make_status_table("status", "checkpoint_ok");
        er.stats.backend = "fastpath";
        er.stats.num_compiles = 0;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::CreateView) {
        std::string lname = to_lower(parsed.target_name);
        if (views_.contains(lname)) {
            if (parsed.if_exists_or_not_exists) {
                ExecResult er; er.table = make_status_table("status", "exists:" + lname); er.stats.rows_returned = 1; return er;
            }
            if (!parsed.replace) throw std::runtime_error("View already exists: " + parsed.target_name);
        }
        views_[lname] = parsed.view_sql;
        if (in_tx_) tx_views_modified_ = true;
        if (!parsed.temporary) save_views_catalog();
        ExecResult er;
        er.table = make_status_table("status", "created_view:" + lname);
        er.stats.backend = opts.backend.empty() ? backend_ : opts.backend;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::DropTable) {
        std::string lname = to_lower(parsed.target_name);
        if (!tables_.contains(lname)) {
            if (parsed.if_exists_or_not_exists) {
                ExecResult er; er.table = make_status_table("status", "not_found:" + lname); er.stats.rows_returned = 1; return er;
            }
            throw std::runtime_error("Table does not exist: " + parsed.target_name);
        }
        close_workers();
        auto old_tm = tables_[lname];
        std::string p = !old_tm->v4_root_dir.empty() ? old_tm->v4_root_dir : old_tm->path;
        if (!old_tm->v4_root_dir.empty()) invalidate_v4_cache(old_tm->v4_root_dir);
        if (in_tx_ && !old_tm->is_inmem_shm) {
            tx_stash_dropped_table(lname, p);
            tables_.erase(lname);
        } else {
            tables_.erase(lname);
            if (old_tm->is_inmem_shm) unlink_table_shm(*old_tm);
            else if (safe_dir_inside_db(db_dir_, p)) remove_dir_quiet(p);
        }
        ExecResult er;
        er.table = make_status_table("status", "dropped_table:" + lname);
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::DropView) {
        std::string lname = to_lower(parsed.target_name);
        if (!views_.contains(lname)) {
            if (parsed.if_exists_or_not_exists) {
                ExecResult er; er.table = make_status_table("status", "not_found:" + lname); er.stats.rows_returned = 1; return er;
            }
            throw std::runtime_error("View does not exist: " + parsed.target_name);
        }
        views_.erase(lname);
        if (in_tx_) tx_views_modified_ = true;
        save_views_catalog();
        ExecResult er;
        er.table = make_status_table("status", "dropped_view:" + lname);
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::ShowTables) {
        ResultTable rt;
        ResultColumn cn; cn.name = "name"; cn.dtype = WarpType::GERMAN_STRING;
        ResultColumn ck; ck.name = "kind"; ck.dtype = WarpType::GERMAN_STRING;
        ResultColumn cr; cr.name = "rows"; cr.dtype = WarpType::INT64;
        std::vector<std::string> tnames;
        for (const auto& kv : tables_) tnames.push_back(kv.first);
        std::sort(tnames.begin(), tnames.end());
        for (const auto& tn : tnames) {
            GermanString g1 = gs_encode(tn, cn.blob);
            cn.data.insert(cn.data.end(), reinterpret_cast<const uint8_t*>(&g1), reinterpret_cast<const uint8_t*>(&g1) + sizeof(GermanString));
            GermanString g2 = gs_encode("TABLE", ck.blob);
            ck.data.insert(ck.data.end(), reinterpret_cast<const uint8_t*>(&g2), reinterpret_cast<const uint8_t*>(&g2) + sizeof(GermanString));
            int64_t nr = tables_[tn]->live_rows();
            cr.data.insert(cr.data.end(), reinterpret_cast<const uint8_t*>(&nr), reinterpret_cast<const uint8_t*>(&nr) + 8);
            ++rt.num_rows;
        }
        std::vector<std::string> vnames;
        for (const auto& kv : views_) vnames.push_back(kv.first);
        std::sort(vnames.begin(), vnames.end());
        for (const auto& vn : vnames) {
            GermanString g1 = gs_encode(vn, cn.blob);
            cn.data.insert(cn.data.end(), reinterpret_cast<const uint8_t*>(&g1), reinterpret_cast<const uint8_t*>(&g1) + sizeof(GermanString));
            GermanString g2 = gs_encode("VIEW", ck.blob);
            ck.data.insert(ck.data.end(), reinterpret_cast<const uint8_t*>(&g2), reinterpret_cast<const uint8_t*>(&g2) + sizeof(GermanString));
            int64_t nr = -1;
            cr.data.insert(cr.data.end(), reinterpret_cast<const uint8_t*>(&nr), reinterpret_cast<const uint8_t*>(&nr) + 8);
            ++rt.num_rows;
        }
        rt.columns = {std::move(cn), std::move(ck), std::move(cr)};
        ExecResult er;
        er.table = std::move(rt);
        er.stats.rows_returned = er.table.num_rows;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::DescribeTable) {
        std::string lname = to_lower(parsed.target_name);
        auto it = tables_.find(lname);
        if (it == tables_.end()) throw std::runtime_error("Unknown table: " + parsed.target_name);
        ResultTable rt;
        ResultColumn cn; cn.name = "column_name"; cn.dtype = WarpType::GERMAN_STRING;
        ResultColumn ct; ct.name = "column_type"; ct.dtype = WarpType::GERMAN_STRING;
        ResultColumn cnu; cnu.name = "nullable"; cnu.dtype = WarpType::BOOL;
        for (const auto& cm : it->second->columns) {
            GermanString g1 = gs_encode(cm.name, cn.blob);
            cn.data.insert(cn.data.end(), reinterpret_cast<const uint8_t*>(&g1), reinterpret_cast<const uint8_t*>(&g1) + sizeof(GermanString));
            GermanString g2 = gs_encode(warp_type_name(cm.dtype), ct.blob);
            ct.data.insert(ct.data.end(), reinterpret_cast<const uint8_t*>(&g2), reinterpret_cast<const uint8_t*>(&g2) + sizeof(GermanString));
            cnu.data.push_back(cm.has_nulls ? 1 : 0);
            ++rt.num_rows;
        }
        rt.columns = {std::move(cn), std::move(ct), std::move(cnu)};
        ExecResult er;
        er.table = std::move(rt);
        er.stats.rows_returned = er.table.num_rows;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::Summarize) {
        auto t0 = std::chrono::steady_clock::now();
        ExecResult src_er;
        if (parsed.query) {
            src_er = execute_query_stmt(*parsed.query, opts, tables_);
        } else {
            std::string lname = to_lower(parsed.target_name);
            auto vit = views_.find(lname);
            auto tit = tables_.find(lname);
            if (tit == tables_.end() && vit != views_.end()) {
                ParsedStmt vp = parse_sql(vit->second);
                src_er = execute_query_stmt(*vp.query, opts, tables_);
            } else if (tit != tables_.end()) {
                auto tm = tit->second;
                if (tm->format_version >= 4 && !tm->v4_root_dir.empty()) {
                    tm = open_v4_table_meta(tm->v4_root_dir, tm->name);
                    tables_[lname] = tm;
                }
                if (tm->needs_v4_materialize() && !tm->v4_root_dir.empty()) {
                    src_er.table = v4_read_live_table(tm->v4_root_dir);
                } else if (tm->num_rows <= 262144 && !table_has_nested_cols(*tm)) {
                    ResultTable rt;
                    rt.num_rows = tm->num_rows;
                    bool loaded = false;
                    if (tm->is_inmem_shm && tm->shm_fd >= 0) {
                        struct stat st{};
                        if (::fstat(tm->shm_fd, &st) == 0 && st.st_size > 0) {
                            void* ptr = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_SHARED, tm->shm_fd, 0);
                            if (ptr != MAP_FAILED) {
                                loaded = true;
                                rt.columns.resize(tm->columns.size());
                                for (size_t c = 0; c < tm->columns.size(); ++c) {
                                    if (!runtime_detail::slice_shm_column(
                                            static_cast<const uint8_t*>(ptr), static_cast<size_t>(st.st_size),
                                            tm->columns[c], 0, tm->num_rows, tm->columns[c].name, rt.columns[c])) {
                                        loaded = false;
                                        break;
                                    }
                                }
                                ::munmap(ptr, static_cast<size_t>(st.st_size));
                            }
                        }
                    } else if (!tm->is_inmem_shm && tm->deleted_count == 0) {
                        loaded = true;
                        rt.columns.resize(tm->columns.size());
                        for (size_t c = 0; c < tm->columns.size(); ++c) {
                            if (!runtime_detail::slice_disk_column(*tm, tm->columns[c], 0, tm->num_rows, tm->columns[c].name, rt.columns[c])) {
                                loaded = false;
                                break;
                            }
                        }
                    }
                    if (loaded) {
                        src_er.table = std::move(rt);
                    } else {
                        ParsedStmt sq = parse_sql("SELECT * FROM \"" + parsed.target_name + "\"");
                        src_er = execute_query_stmt(*sq.query, opts, tables_);
                    }
                } else {
                    ParsedStmt sq = parse_sql("SELECT * FROM \"" + parsed.target_name + "\"");
                    src_er = execute_query_stmt(*sq.query, opts, tables_);
                }
            } else {
                throw std::runtime_error("Unknown table or view in SUMMARIZE: " + parsed.target_name);
            }
        }
        ExecResult er;
        er.table = summarize_result_table(src_er.table);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        er.stats = src_er.stats;
        if (er.stats.backend.empty()) er.stats.backend = "eval";
        er.stats.exec_ms = ms;
        er.stats.wall_exec_ms = ms;
        er.stats.rows_returned = er.table.num_rows;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::CopyTo) {
        if (!allow_local_io_) {
            throw std::runtime_error("insufficient_privilege: COPY TO local filesystem is disabled on this network server (start with --allow-local-io to enable)");
        }
        auto local_tables = tables_;
        ExecOptions qopts = opts;
        qopts.use_worker = 0;
        ExecResult qr;
        if (parsed.copy_to.query) {
            qr = execute_query_stmt(*parsed.copy_to.query, qopts, local_tables);
        } else {
            SelectStmt sel;
            sel.has_from = true;
            sel.from.table_name = parsed.copy_to.table_name;
            sel.from.alias = parsed.copy_to.table_name;
            auto st_ast = std::make_shared<ExprAst>();
            st_ast->kind = ExprAst::Kind::Star;
            sel.items.push_back({st_ast, ""});
            qr = execute_select_stmt(sel, qopts, local_tables);
        }
        if (parsed.copy_to.format == "parquet") {
            write_result_to_parquet(qr.table, parsed.copy_to.path);
        } else if (parsed.copy_to.format == "csv") {
            write_result_to_csv(qr.table, parsed.copy_to.path);
        } else if (parsed.copy_to.format == "json" || parsed.copy_to.format == "ndjson" || parsed.copy_to.format == "jsonl") {
            write_result_to_json(qr.table, parsed.copy_to.path, false);
        } else if (parsed.copy_to.format == "json_array") {
            write_result_to_json(qr.table, parsed.copy_to.path, true);
        } else {
            throw std::runtime_error("Unsupported COPY TO format: " + parsed.copy_to.format);
        }
        ExecResult er;
        er.table = make_status_table("status", "copied:" + std::to_string(qr.table.num_rows) + ":" + parsed.copy_to.format);
        er.stats = qr.stats;
        er.stats.rows_returned = 1;
        return er;
    }

    if (parsed.kind == ParsedStmt::Kind::Explain || parsed.kind == ParsedStmt::Kind::ExplainAnalyze) {
        auto format_msp_explain = [](const MultiStagePlan& msp) -> std::string {
            if (msp.stages.size() == 1) return format_explain_plan(msp.stages[0].plan);
            std::ostringstream oss;
            oss << "WarpDB Fused Multi-Stage Physical Plan (stages=" << msp.stages.size()
                << ", disk_tables=" << msp.disk_tables.size() << ", compiles=1, temp_dirs=0)\n";
            for (const auto& st : msp.stages) {
                oss << "-- Stage " << st.stage_id;
                if (st.is_scalar) oss << " [SCALAR]";
                else if (st.is_exists) oss << " [EXISTS]";
                else if (st.stage_id + 1 == static_cast<int32_t>(msp.stages.size())) oss << " [FINAL]";
                else oss << " [IN-RAM TABLE]";
                oss << " --\n" << format_explain_plan(st.plan);
            }
            return oss.str();
        };
        auto local_tables = tables_;
        if (parsed.kind == ParsedStmt::Kind::ExplainAnalyze) {
            ExecOptions aopts = opts;
            aopts.emit_facts = true;
            auto er = execute_query_stmt(*parsed.query, aopts, local_tables);
            std::string txt;
            {
                auto lt2 = tables_;
                MultiStagePlan msp;
                std::vector<std::string> mtd;
                if (try_build_multistage_plan(*parsed.query, opts, lt2, msp, mtd)) {
                    txt = format_msp_explain(msp);
                } else {
                    txt = "WarpDB Physical Execution Plan\n  Zone Maps: multi-stage query\n";
                }
                for (const auto& d : mtd) remove_dir_quiet(d);
            }
            std::ostringstream oss;
            oss << txt << "Execution Telemetry (EXPLAIN ANALYZE)\n"
                << "  Backend: " << er.stats.backend
                << " | Stages: " << er.stats.num_stages
                << " | Compiles: " << er.stats.num_compiles
                << " | TempDirs: " << er.stats.temp_dirs_used
                << " | Parse+Plan+Codegen: " << er.stats.parse_plan_codegen_ms << " ms"
                << " | Compile: " << er.stats.compile_ms << " ms (cache_hit=" << (er.stats.cache_hit ? "true" : "false") << ")"
                << " | Exec: " << er.stats.exec_ms << " ms (wall=" << er.stats.wall_exec_ms << " ms)"
                << " | Binary: " << (static_cast<double>(er.stats.binary_bytes) / 1024.0) << " KB";
            if (er.stats.spilled_bytes > 0) {
                oss << " | Spill: " << (static_cast<double>(er.stats.spilled_bytes) / (1024.0 * 1024.0))
                    << " MB (" << er.stats.spill_files << " files)";
            }
            if (er.stats.http_requests > 0) {
                oss << " | HTTP: " << er.stats.http_requests << " reqs ("
                    << er.stats.http_bytes_read << " bytes)";
            }
            oss << "\n";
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
            MultiStagePlan msp;
            std::vector<std::string> mtd;
            std::string txt;
            ExecResult out_er;
            out_er.stats.backend = opts.backend.empty() ? backend_ : opts.backend;
            if (try_build_multistage_plan(*parsed.query, opts, local_tables, msp, mtd)) {
                txt = format_msp_explain(msp);
                out_er.stats.row_groups_total = msp.root_zone_maps.total_row_groups;
                out_er.stats.row_groups_scanned = msp.root_zone_maps.active_row_groups;
                out_er.stats.row_groups_pruned = msp.root_zone_maps.pruned_row_groups;
                out_er.stats.num_stages = static_cast<int32_t>(msp.stages.size());
                out_er.stats.num_compiles = 1;
            } else {
                SQLPlanner planner(tables_, udfs_);
                QueryPlan plan = planner.plan_select(*parsed.query->branches[0], opts.params);
                txt = format_explain_plan(plan);
                out_er.stats.row_groups_total = plan.zone_maps.total_row_groups;
                out_er.stats.row_groups_scanned = plan.zone_maps.active_row_groups;
                out_er.stats.row_groups_pruned = plan.zone_maps.pruned_row_groups;
            }
            for (const auto& d : mtd) remove_dir_quiet(d);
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
    ExecOptions opts;
    opts.params = params;
    auto local_tables = tables_;
    // Ensure v4 mutable tables (WAL/multi-segment) are compacted into a single directly mappable segment
    // so standalone compiled binaries (bake_table_paths=true) and --emit-cpp reference real segment files.
    for (auto& kv : local_tables) {
        if (kv.second && kv.second->format_version >= 4 && !kv.second->v4_root_dir.empty()) {
            auto refreshed = open_v4_table_meta(kv.second->v4_root_dir, kv.second->name);
            if (refreshed->needs_v4_materialize() && refreshed->num_rows > 0) {
                invalidate_v4_cache(refreshed->v4_root_dir);
                refreshed = v4_checkpoint(refreshed->v4_root_dir);
                if (refreshed->needs_v4_materialize()) {
                    refreshed = v4_vacuum(refreshed->v4_root_dir);
                }
            }
            kv.second = refreshed;
            tables_[kv.first] = refreshed;
        }
    }
    MultiStagePlan msp;
    std::vector<std::string> mtd;
    bool fused = false;
    try {
        fused = try_build_multistage_plan(*parsed.query, opts, local_tables, msp, mtd);
    } catch (...) {
        for (const auto& d : mtd) remove_dir_quiet(d);
        throw;
    }
    for (const auto& d : mtd) remove_dir_quiet(d);
    if (fused) {
        bool any_udfs = false;
        for (const auto& st : msp.stages) if (!st.plan.udfs_used.empty()) any_udfs = true;
        return generate_multistage_cpp(msp, bake_table_paths, bake_table_paths, codegen_options_for(backend_, any_udfs));
    }
    SQLPlanner planner(local_tables, udfs_);
    QueryPlan plan = planner.plan_select(*parsed.query->branches[0], params);
    return generate_query_cpp(plan, bake_table_paths, bake_table_paths, codegen_options_for(backend_, !plan.udfs_used.empty()));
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
