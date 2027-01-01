#pragma once

#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "warpdb/exec_backend.hpp"
#include "warpdb/ir.hpp"
#include "warpdb/mmap_cache.hpp"
#include "warpdb/storage.hpp"
#ifdef __FTLC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-field"
#endif
#include "warpdb/warpcc_cuda.h"
#ifdef __FTLC__
#pragma GCC diagnostic pop
#endif

namespace warpdb {

enum class GpuMode : uint8_t {
    Off = 0,
    Auto = 1,
    On = 2,
};

inline const char* gpu_mode_name(GpuMode m) {
    switch (m) {
        case GpuMode::Off: return "off";
        case GpuMode::Auto: return "auto";
        case GpuMode::On: return "on";
    }
    return "off";
}

inline GpuMode parse_gpu_mode(std::string_view s) {
    std::string lo = to_lower(s);
    if (lo == "off" || lo == "false" || lo == "0" || lo == "disabled") return GpuMode::Off;
    if (lo == "auto" || lo == "default") return GpuMode::Auto;
    if (lo == "on" || lo == "true" || lo == "1" || lo == "force") return GpuMode::On;
    throw std::runtime_error("Invalid gpu_mode '" + std::string(s) + "' (expected off, auto, or on)");
}

enum class CudaOpKind : uint8_t {
    None = 0,
    VecTopK = 1,
    GroupByHashAgg = 2,
    SparseHashJoinAgg = 3,
    ScanFilterGlobalAgg = 4,
};

struct CudaColBinding {
    int64_t phys_base = 0;
    double phys_base_d = 0.0;
    int32_t table_slot = 0;   // 0 = probe, 1 = build (for SparseHashJoinAgg)
    int32_t col_index = 0;    // index into TableMeta::columns
    int32_t used_pos = 0;     // index into cols_used_per_slot[table_slot]
    int32_t phys_scale = 0;
    int32_t decimal_scale = 0;
    WarpType dtype = WarpType::INT64;
    PhysEncoding phys = PhysEncoding::RAW;
    bool has_nulls = false;
    bool is_list_f32 = false; // LIST<FLOAT32> flat vector column
};

struct CudaAggItem {
    std::string func; // COUNT_STAR, COUNT, SUM, AVG, MIN, MAX
    ExprIRPtr arg;
    WarpType dtype = WarpType::INT64;
    int32_t decimal_precision = 0;
    int32_t decimal_scale = 0;
    bool use_i128 = false;
    bool is_float = false;
};

struct CudaVecTopKSpec {
    std::string metric; // VEC_DOT, VEC_L2, VEC_COSINE
    int32_t vec_col_bind = -1;
    int32_t id_col_bind = -1; // optional scalar column projected alongside score (or -1)
    std::vector<int32_t> extra_proj_binds; // additional output scalar columns
    std::vector<float> query_vec;
    float query_inv_norm = 1.0f;
    int32_t dim = 0;
    int32_t top_k = 10;
    bool desc = true;
    int32_t score_out_idx = 0;
};

struct CudaPlanSpec {
    std::vector<CudaColBinding> cols;
    std::unordered_map<uint64_t, int32_t> col_key_to_bind; // (slot<<32 | col_idx) -> bind idx
    std::vector<int32_t> param_ids;
    std::vector<WarpType> param_types;
    CudaVecTopKSpec vec_topk;
    std::vector<int32_t> group_key_binds;
    std::vector<WarpType> group_key_types;
    std::vector<int32_t> group_key_bitwidths; // 32 or 64
    int64_t est_groups = 1;
    ExprIRPtr build_filter;
    ExprIRPtr post_join_filter;
    ExprIRPtr probe_filter;
    std::vector<CudaAggItem> aggs;
    int32_t join_probe_key_bind = -1;
    int32_t join_build_key_bind = -1;
    CudaOpKind kind = CudaOpKind::None;
    bool probe_has_tombstone = false;
    bool build_has_tombstone = false;
};

struct CudaCodegenResult {
    std::string cu_src;
    std::string kernel_name;       // main kernel name
    std::string build_kernel_name; // non-empty for SparseHashJoinAgg (2-kernel build + probe)
    std::string cache_salt;
};

class CudaPlanner {
public:
    static std::optional<CudaPlanSpec> try_plan(
        const QueryPlan& plan,
        const std::map<int32_t, ParamValue>& raw_params,
        GpuMode mode,
        bool is_unified_ats,
        uint64_t gpu_mem_budget);
};

CudaCodegenResult generate_cuda_kernel(const CudaPlanSpec& spec, const QueryPlan& plan);

struct CudaDeviceSummary {
    bool available = false;
    bool unified_ats = false;
    int32_t sm_arch = 0;
    int32_t sm_count = 0;
    int32_t driver_version = 0;
    uint64_t total_mem_bytes = 0;
    std::string device_name;
};

class CudaJitBackend {
public:
    CudaJitBackend(
        std::string cache_dir,
        std::string warpcc_ptx_bin = "",
        std::string libwarpcc_cuda_path = "",
        uint64_t gpu_mem_limit_bytes = 0,
        size_t max_loaded_mods = 64);
    ~CudaJitBackend();

    CudaJitBackend(const CudaJitBackend&) = delete;
    CudaJitBackend& operator=(const CudaJitBackend&) = delete;

    // Lightweight availability probe: checks libcuda.so.1 + cuInit + device CC >= 7.0 + libwarpcc_cuda.so
    // WITHOUT creating a CUcontext (0 ms context creation cost on CPU-only or small-query paths).
    static CudaDeviceSummary probe_device(
        const std::string& warpcc_ptx_bin = "",
        const std::string& explicit_lib_path = "");

    static std::string resolve_cuda_lib_path(
        const std::string& warpcc_ptx_bin = "",
        const std::string& explicit_lib_path = "");

    void set_memory_limit_bytes(uint64_t limit_bytes);
    void set_warpcc_cuda_paths(const std::string& ptx_bin, const std::string& lib_path);
    void clear_caches();

    // Execute a certified CudaPlanSpec. Returns std::nullopt on recoverable fallback (overflow/OOM/error)
    // when mode == GpuMode::Auto; throws on error when mode == GpuMode::On.
    std::optional<JitRunOutcome> execute(
        const CudaPlanSpec& spec,
        const QueryPlan& plan,
        const std::vector<DiskTableRef>& disk_tables,
        const std::map<int32_t, ParamValue>& raw_params,
        bool use_cache,
        GpuMode mode,
        volatile uint32_t* cancel_flag,
        MmapCache& mmap_cache);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace warpdb
