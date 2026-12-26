#include "warpdb/runtime_internal.hpp"

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <sys/mman.h>

namespace warpdb {

using runtime_detail::find_in_path;
using runtime_detail::hash_hex_128;
using runtime_detail::make_temp_dir;
using runtime_detail::remove_dir_quiet;

namespace {

std::atomic<uint64_t> g_shm_table_seq{1};

constexpr uint64_t kWarpShmMagic = 0x5741525053484D31ULL;

inline size_t align64(size_t n) {
    return (n == 0) ? 64U : ((n + 63U) & ~size_t(63U));
}

[[maybe_unused]] int create_packed_shm_fd(size_t total_bytes, void** out_base) {
    uint64_t seq = g_shm_table_seq.fetch_add(1, std::memory_order_relaxed);
    unsigned pid_low = static_cast<unsigned>(::getpid()) & 0xFFFFFU;
    char sname[32];
    std::snprintf(sname, sizeof(sname), "/w%x_%llx", pid_low, static_cast<unsigned long long>(seq));
    ::shm_unlink(sname);
    int fd = ::shm_open(sname, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd < 0) {
        throw std::runtime_error(std::string("shm_open failed for ") + sname + ": " + std::strerror(errno));
    }
    ::shm_unlink(sname); // unlink immediately so kernel reclaims RAM automatically on fd close
    size_t alloc_b = align64(total_bytes);
    if (::ftruncate(fd, static_cast<off_t>(alloc_b)) != 0) {
        int e = errno;
        ::close(fd);
        throw std::runtime_error(std::string("ftruncate failed for SHM: ") + std::strerror(e));
    }
    void* ptr = ::mmap(nullptr, alloc_b, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        int e = errno;
        ::close(fd);
        throw std::runtime_error(std::string("mmap failed for SHM: ") + std::strerror(e));
    }
    ::fcntl(fd, F_SETFD, 0); // keep inheritable across posix_spawn
    *out_base = ptr;
    return fd;
}

template <typename T>
std::vector<ZoneMap> compute_shm_num_zones(const T* data, const uint8_t* valid, int64_t n, int64_t rg_size, bool flt, bool& is_sorted_out, bool& is_unique_out) {
    std::vector<ZoneMap> out;
    is_sorted_out = false;
    is_unique_out = false;
    if (n <= 0) return out;
    bool sorted = (valid == nullptr);
    bool strict_inc = (valid == nullptr && !flt);
    int64_t n_rg = (n + rg_size - 1) / rg_size;
    out.reserve(static_cast<size_t>(n_rg));
    for (int64_t g = 0; g < n_rg; ++g) {
        int64_t lo = g * rg_size;
        int64_t hi = std::min(n, lo + rg_size);
        ZoneMap zm;
        zm.is_float = flt;
        bool has_nan = false;
        for (int64_t i = lo; i < hi; ++i) {
            if (valid && valid[i] == 0) { ++zm.null_count; sorted = false; strict_inc = false; continue; }
            if ((sorted || strict_inc) && i > 0) {
                if (flt) {
                    if (std::isnan(static_cast<double>(data[i])) || static_cast<double>(data[i]) < static_cast<double>(data[i - 1])) sorted = false;
                } else {
                    if (data[i] < data[i - 1]) { sorted = false; strict_inc = false; }
                    else if (data[i] == data[i - 1]) { strict_inc = false; }
                }
            }
            if (flt) {
                double v = static_cast<double>(data[i]);
                if (std::isnan(v)) { has_nan = true; sorted = false; continue; }
                if (!zm.has_bounds) { zm.min_d = zm.max_d = v; zm.has_bounds = true; }
                else { if (v < zm.min_d) zm.min_d = v; if (v > zm.max_d) zm.max_d = v; }
            } else {
                int64_t v = static_cast<int64_t>(data[i]);
                if (!zm.has_bounds) { zm.min_i = zm.max_i = v; zm.has_bounds = true; }
                else { if (v < zm.min_i) zm.min_i = v; if (v > zm.max_i) zm.max_i = v; }
            }
        }
        if (has_nan) zm.has_bounds = false;
        out.push_back(zm);
    }
    is_sorted_out = sorted;
    is_unique_out = strict_inc;
    return out;
}

}  // namespace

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

    // Auto-discover existing tables and views inside db_dir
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
    load_views_catalog();
}

void Session::save_views_catalog() const {
    std::string vpath = db_dir_ + "/_views.json";
    std::ostringstream oss;
    oss << "{\n";
    bool first = true;
    for (const auto& kv : views_) {
        if (!first) oss << ",\n";
        first = false;
        oss << "  " << json_escape(kv.first) << ": " << json_escape(kv.second);
    }
    oss << "\n}\n";
    std::ofstream ofs(vpath, std::ios::binary);
    ofs << oss.str();
}

void Session::load_views_catalog() {
    std::string vpath = db_dir_ + "/_views.json";
    struct stat st{};
    if (::stat(vpath.c_str(), &st) != 0) return;
    try {
        JsonValue j = parse_json(read_file_text(vpath));
        if (j.is_object()) {
            for (const auto& kv : j.obj) {
                if (kv.second.is_string()) views_[to_lower(kv.first)] = kv.second.sval;
            }
        }
    } catch (...) {}
}

void Session::import_file_as_table(const std::string& file_path, const std::string& table_name, const std::string& format) {
    std::string fmt = to_lower(format);
    if (fmt.empty()) {
        std::string lp = to_lower(file_path);
        if ((lp.size() >= 8 && lp.substr(lp.size() - 8) == ".parquet") ||
            (lp.size() >= 3 && lp.substr(lp.size() - 3) == ".pq")) {
            fmt = "parquet";
        } else {
            fmt = "csv";
        }
    }
    std::string lname = to_lower(table_name);
    std::string dest = db_dir_ + "/" + lname;
    close_workers();
    remove_dir_quiet(dest);
    if (fmt == "parquet") {
        tables_[lname] = import_parquet_to_warpdb(file_path, dest, lname);
    } else if (fmt == "csv") {
        tables_[lname] = import_csv_to_warpdb(file_path, dest, lname);
    } else {
        throw std::runtime_error("Unsupported import format: " + fmt);
    }
}

void Session::materialize_file_source(
    TableSourceAst& ts,
    std::unordered_map<std::string, std::shared_ptr<TableMeta>>& scope_tables,
    std::vector<std::string>&) {
    struct stat st{};
    if (::stat(ts.file_path.c_str(), &st) != 0) {
        throw std::runtime_error("File not found: " + ts.file_path);
    }
    std::string ckey = ts.file_format + "|" + ts.file_path + "|" + std::to_string(st.st_mtime) + "|" + std::to_string(st.st_size);
    std::string tname = "_file_" + hash_hex_128(ckey);
    auto it = file_cache_.find(ckey);
    if (it == file_cache_.end()) {
        std::string tdir = db_dir_ + "/" + tname;
        std::shared_ptr<TableMeta> tm;
        if (ts.file_format == "parquet") {
            tm = import_parquet_to_warpdb(ts.file_path, tdir, tname);
        } else {
            tm = import_csv_to_warpdb(ts.file_path, tdir, tname);
        }
        file_cache_[ckey] = tm;
        it = file_cache_.find(ckey);
    }
    scope_tables[tname] = it->second;
    ts.table_name = tname;
    ts.file_path.clear();
}

Session::~Session() {
    close_workers();
    for (const auto& kv : tables_) {
        if (kv.second && kv.second->is_inmem_shm) unlink_table_shm(*kv.second);
    }
    if (owns_tmp_db_) remove_dir_quiet(db_dir_);
}

void Session::unlink_table_shm(TableMeta& tm) {
    if (!tm.is_inmem_shm) return;
    if (tm.shm_fd >= 0) {
        ::close(tm.shm_fd);
        tm.shm_fd = -1;
    }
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
    std::string lname = to_lower(name);
    auto it = tables_.find(lname);
    if (it != tables_.end() && it->second && it->second->is_inmem_shm) {
        close_workers();
        unlink_table_shm(*it->second);
    }
    auto tm = open_table_meta(dir_path, name);
    tables_[lname] = tm;
}

void Session::register_arrow_table(const std::string& name, const ResultTable& rt) {
    std::string lname = to_lower(name);
    auto old_it = tables_.find(lname);
    if (old_it != tables_.end() && old_it->second) {
        close_workers();
        if (old_it->second->is_inmem_shm) unlink_table_shm(*old_it->second);
    }

    size_t ncols = rt.columns.size();
    std::vector<uint8_t> col_has_null(ncols, 0);
    for (size_t ci = 0; ci < ncols; ++ci) {
        const auto& rc = rt.columns[ci];
        if (rc.nullable && !rc.valid.empty()) {
            for (uint8_t b : rc.valid) { if (b == 0) { col_has_null[ci] = 1; break; } }
        }
    }

    // Compute 64-byte-aligned offsets inside a single packed kernel SHM FD
    size_t hdr_bytes = align64((2 + 6 * ncols) * sizeof(uint64_t));
    size_t cur_off = hdr_bytes;
    struct ColOffs { uint64_t d_off = 0, d_len = 0, v_off = 0, v_len = 0, b_off = 0, b_len = 0; };
    std::vector<ColOffs> coffs(ncols);
    for (size_t ci = 0; ci < ncols; ++ci) {
        const auto& rc = rt.columns[ci];
        coffs[ci].d_off = cur_off;
        coffs[ci].d_len = rc.data.size();
        cur_off += align64(rc.data.size());
        if (col_has_null[ci]) {
            coffs[ci].v_off = cur_off;
            coffs[ci].v_len = rc.valid.size();
            cur_off += align64(rc.valid.size());
        }
        if (rc.dtype == WarpType::GERMAN_STRING) {
            coffs[ci].b_off = cur_off;
            coffs[ci].b_len = rc.blob.size();
            cur_off += align64(rc.blob.size());
        }
    }
    size_t total_bytes = align64(cur_off);

    void* base_raw = nullptr;
    int fd = create_packed_shm_fd(total_bytes, &base_raw);
    auto* base = static_cast<uint8_t*>(base_raw);
    auto* hdr = reinterpret_cast<uint64_t*>(base);
    hdr[0] = kWarpShmMagic;
    hdr[1] = static_cast<uint64_t>(ncols);
    for (size_t ci = 0; ci < ncols; ++ci) {
        const auto& rc = rt.columns[ci];
        const auto& co = coffs[ci];
        hdr[2 + ci * 6 + 0] = co.d_off;
        hdr[2 + ci * 6 + 1] = co.d_len;
        hdr[2 + ci * 6 + 2] = co.v_off;
        hdr[2 + ci * 6 + 3] = co.v_len;
        hdr[2 + ci * 6 + 4] = co.b_off;
        hdr[2 + ci * 6 + 5] = co.b_len;
        if (!rc.data.empty()) std::memcpy(base + co.d_off, rc.data.data(), rc.data.size());
        if (col_has_null[ci] && !rc.valid.empty()) std::memcpy(base + co.v_off, rc.valid.data(), rc.valid.size());
        if (rc.dtype == WarpType::GERMAN_STRING && !rc.blob.empty()) std::memcpy(base + co.b_off, rc.blob.data(), rc.blob.size());
    }
    ::munmap(base_raw, total_bytes);

    auto tm = std::make_shared<TableMeta>();
    tm->name = name;
    tm->shm_fd = fd;
    tm->path = "@shmfd:" + std::to_string(fd);
    tm->num_rows = rt.num_rows;
    tm->row_group_size = kDefaultRowGroupSize;
    tm->format_version = 3;
    tm->is_inmem_shm = true;

    try {
        for (size_t ci = 0; ci < ncols; ++ci) {
            const auto& rc = rt.columns[ci];
            ColumnMeta cm;
            cm.index = static_cast<int32_t>(ci);
            cm.name = rc.name;
            cm.dtype = rc.dtype;
            cm.decimal_precision = rc.decimal_precision;
            cm.decimal_scale = rc.decimal_scale;
            cm.phys_encoding = PhysEncoding::RAW;
            cm.data_file = std::to_string(ci) + "d";

            const uint8_t* vptr = nullptr;
            if (col_has_null[ci]) {
                cm.has_nulls = true;
                cm.valid_file = std::to_string(ci) + "v";
                vptr = rc.valid.data();
            }

            if (rc.dtype == WarpType::GERMAN_STRING) {
                cm.blob_file = std::to_string(ci) + "b";
                const auto* gs = reinterpret_cast<const GermanString*>(rc.data.data());
                int64_t n_rg = (rt.num_rows > 0) ? ((rt.num_rows + tm->row_group_size - 1) / tm->row_group_size) : 0;
                cm.zone_maps.reserve(static_cast<size_t>(n_rg));
                for (int64_t g = 0; g < n_rg; ++g) {
                    int64_t lo = g * tm->row_group_size;
                    int64_t hi = std::min(rt.num_rows, lo + tm->row_group_size);
                    ZoneMap zm;
                    for (int64_t i = lo; i < hi; ++i) {
                        if (vptr && vptr[i] == 0) { ++zm.null_count; continue; }
                        uint32_t p = gs[i].prefix;
                        if (!zm.has_bounds) { zm.min_prefix = zm.max_prefix = p; zm.has_bounds = true; }
                        else { if (p < zm.min_prefix) zm.min_prefix = p; if (p > zm.max_prefix) zm.max_prefix = p; }
                    }
                    cm.zone_maps.push_back(zm);
                }
            } else {
                switch (rc.dtype) {
                    case WarpType::INT32:
                    case WarpType::DATE32:
                    case WarpType::DICT_STRING:
                        cm.zone_maps = compute_shm_num_zones(reinterpret_cast<const int32_t*>(rc.data.data()), vptr, rt.num_rows, tm->row_group_size, false, cm.is_sorted, cm.is_unique);
                        break;
                    case WarpType::INT64:
                    case WarpType::TIMESTAMP:
                    case WarpType::TIMESTAMPTZ:
                    case WarpType::TIME:
                    case WarpType::DECIMAL64:
                        cm.zone_maps = compute_shm_num_zones(reinterpret_cast<const int64_t*>(rc.data.data()), vptr, rt.num_rows, tm->row_group_size, false, cm.is_sorted, cm.is_unique);
                        break;
                    case WarpType::FLOAT32:
                        cm.zone_maps = compute_shm_num_zones(reinterpret_cast<const float*>(rc.data.data()), vptr, rt.num_rows, tm->row_group_size, true, cm.is_sorted, cm.is_unique);
                        break;
                    case WarpType::FLOAT64:
                        cm.zone_maps = compute_shm_num_zones(reinterpret_cast<const double*>(rc.data.data()), vptr, rt.num_rows, tm->row_group_size, true, cm.is_sorted, cm.is_unique);
                        break;
                    case WarpType::BOOL:
                        cm.zone_maps = compute_shm_num_zones(rc.data.data(), vptr, rt.num_rows, tm->row_group_size, false, cm.is_sorted, cm.is_unique);
                        break;
                    case WarpType::DECIMAL128: {
                        int64_t n_rg = (rt.num_rows > 0) ? ((rt.num_rows + tm->row_group_size - 1) / tm->row_group_size) : 0;
                        cm.zone_maps.resize(static_cast<size_t>(n_rg));
                        for (int64_t g = 0; g < n_rg; ++g) {
                            int64_t lo = g * tm->row_group_size;
                            int64_t hi = std::min(rt.num_rows, lo + tm->row_group_size);
                            ZoneMap zm;
                            if (vptr) for (int64_t i = lo; i < hi; ++i) if (vptr[i] == 0) ++zm.null_count;
                            cm.zone_maps[static_cast<size_t>(g)] = zm;
                        }
                        break;
                    }
                    case WarpType::GERMAN_STRING:
                        break;
                }
            }
            tm->col_index_by_lower[to_lower(cm.name)] = static_cast<int32_t>(tm->columns.size());
            tm->columns.push_back(std::move(cm));
        }
    } catch (...) {
        unlink_table_shm(*tm);
        throw;
    }

    tables_[lname] = std::move(tm);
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

}  // namespace warpdb
