#pragma once

#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "warpdb/host_ctx.hpp"
#include "warpdb/ir.hpp"
#include "warpdb/mmap_cache.hpp"
#include "warpdb/storage.hpp"
#ifdef __FTLC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-field"
#endif
#include "warpdb/warpcc_jit.h"
#ifdef __FTLC__
#pragma GCC diagnostic pop
#endif

namespace warpdb {

enum class BackendTier : uint8_t {
    Eval = 0,
    InProcJit = 1,
    Subprocess = 2,
    CudaJit = 3,
};

struct JitRunOutcome {
    ResultTable table;
    std::string backend = "warpcc-jit";
    double compile_ms = 0.0;
    double exec_ms = 0.0;
    double wall_ms = 0.0;
    int64_t binary_bytes = 0;
    int64_t spilled_bytes = 0;
    int32_t spill_files = 0;
    bool cache_hit = false;
};

// Format compiler JSON/text diagnostics cleanly with UDF/UDAF relative line numbers and carets.
std::string format_warpdb_compile_error(
    const std::string& backend,
    const std::string& cpp_src,
    const std::string& raw_stderr_or_diag,
    const std::string& cache_dir,
    const std::string& tmp_src_path,
    std::string& out_sanitized_diag_json);

class InProcJitBackend {
public:
    InProcJitBackend(
        std::string warpcc_bin,
        std::string cache_dir,
        size_t max_loaded_mods = 64,
        std::string libwarpcc_path = "");
    ~InProcJitBackend();

    InProcJitBackend(const InProcJitBackend&) = delete;
    InProcJitBackend& operator=(const InProcJitBackend&) = delete;

    // Resolve a path relative to the shared library or binary containing sym_addr (realpath + raw fallback).
    static std::string resolve_sibling_path(const void* sym_addr, const char* rel_suffix);

    // Probe whether libwarpcc.{dylib,so} can be dlopen'd with matching ABI version and warpcc is executable.
    // Respects explicit_lib_path and $WARPCC_JIT_LIB dynamically (fail-closed on invalid explicit path).
    static bool is_available(const std::string& warpcc_bin = "", const std::string& explicit_lib_path = "");
    static std::string resolve_lib_path(const std::string& warpcc_bin = "", const std::string& explicit_lib_path = "");

    JitRunOutcome execute(
        const std::string& cpp_src,
        const std::string& content_key,
        bool use_cache,
        const QueryPlan& output_plan,
        const std::vector<DiskTableRef>& disk_tables,
        const std::vector<std::vector<ColumnMeta>>& used_cols_per_table,
        const std::map<int32_t, WarpType>& plan_params,
        const std::vector<std::pair<int32_t, std::string>>& formatted_params,
        const ZoneMapStats& zm_stats,
        bool allow_rg_override,
        int32_t threads,
        uint64_t memory_limit_bytes,
        const std::string& spill_dir,
        volatile uint32_t* cancel_flag,
        MmapCache& mmap_cache,
        const std::vector<ZoneMapStats>* stage_zone_maps = nullptr,
        const std::map<int32_t, ParamValue>* raw_params = nullptr);

    void clear_loaded_cache();
    size_t loaded_count() const;
    void trim_scratch_pool(uint64_t limit_bytes);

    struct ScratchPool;

private:
    struct LibApi {
        void* handle = nullptr;
        uint32_t (*abi_version)(void) = nullptr;
        void (*opts_init)(WarpccJitOpts*) = nullptr;
        WarpccJitCtx* (*create)(const WarpccJitOpts*, char**) = nullptr;
        void (*destroy)(WarpccJitCtx*) = nullptr;
        int (*compile_blob)(WarpccJitCtx*, const char*, size_t, uint8_t**, size_t*, char**) = nullptr;
        WarpccJitMod* (*load_blob)(WarpccJitCtx*, const uint8_t*, size_t, const WarpccHostSym*, size_t, char**) = nullptr;
        WarpccJitMod* (*compile_and_load)(WarpccJitCtx*, const char*, size_t, const WarpccHostSym*, size_t, char**) = nullptr;
        void* (*sym)(const WarpccJitMod*, const char*) = nullptr;
        void (*unload)(WarpccJitMod*) = nullptr;
        void (*free_ptr)(void*) = nullptr;

        bool loaded() const {
            return handle && abi_version && opts_init && create && destroy && compile_blob
                && load_blob && sym && unload && free_ptr;
        }
    };

    struct PinnedMod {
        WarpccJitMod* mod = nullptr;
        void (*unload_fn)(WarpccJitMod*) = nullptr;
        PinnedMod(WarpccJitMod* m, void (*u)(WarpccJitMod*)) : mod(m), unload_fn(u) {}
        ~PinnedMod() {
            if (mod && unload_fn) unload_fn(mod);
        }
        PinnedMod(const PinnedMod&) = delete;
        PinnedMod& operator=(const PinnedMod&) = delete;
    };

    struct LoadedEntry {
        std::string key;
        std::shared_ptr<PinnedMod> pinned;
        WarpExecEntryFn entry = nullptr;
        void (*par_entry)(void*, uint32_t) = nullptr;
        int64_t blob_bytes = 0;
        std::thread::id owner_tid{};
        std::vector<uint8_t> blob;
    };

    void ensure_api_loaded_locked();
    void ensure_ctx_locked();

    std::string warpcc_bin_;
    std::string libwarpcc_path_;
    std::string cache_dir_;
    size_t max_loaded_mods_ = 64;
    mutable std::mutex mu_;
    LibApi api_{};
    WarpccJitCtx* jit_ctx_ = nullptr;
    std::list<LoadedEntry> lru_;
    std::unordered_map<std::string, std::list<LoadedEntry>::iterator> by_key_;
    std::unique_ptr<ScratchPool> scratch_pool_;
};

} // namespace warpdb
