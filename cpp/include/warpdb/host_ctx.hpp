#pragma once

#include <cstddef>
#include <cstdint>

namespace warpdb {

constexpr uint32_t kWarpHostAbiVersion = 2U;

extern "C" {
#ifdef __FTLC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-field"
#endif

struct WarpHostCol {
    const void*           data;
    size_t                data_bytes;
    const char*           blob;
    size_t                blob_bytes;
    const uint8_t*        valid;
    size_t                valid_bytes;
    const uint8_t* const* parent_valid;
    uint32_t              n_parent_valid;
    uint32_t              n_children;
    const WarpHostCol*    children;
};

struct WarpHostTable {
    int64_t            num_rows;
    int64_t            row_group_size;
    const uint64_t*    tombstone;
    const WarpHostCol* cols;
    uint32_t           n_cols;
    uint32_t           _pad;
};

struct WarpHostParam {
    int32_t     id;
    int32_t     kind; // 0=int64, 1=double, 2=string, 3=int128, 4=uuid, 5=interval
    int64_t     ival;
    double      dval;
    const char* sval;
    size_t      slen;
    uint64_t    i128_lo;
    int64_t     i128_hi;
};

struct WarpHostCtx {
    uint32_t             abi_version;
    uint32_t             threads;
    uint64_t             memory_limit_bytes;
    const char*          spill_dir;
    volatile uint32_t*   cancel_flag;
    const WarpHostTable* tables;
    uint32_t             n_tables;
    uint32_t             n_params;
    const WarpHostParam* params;
    const int32_t*       active_rgs;
    size_t               active_rgs_len;
    uint32_t             has_active_rgs;
    uint32_t             _pad;
    void*                out_handle;
};
#ifdef __FTLC__
#pragma GCC diagnostic pop
#endif

typedef int32_t (*WarpExecEntryFn)(WarpHostCtx* ctx);

} // extern "C"

inline const char* warp_host_ctx_kernel_decl(bool include_stdlib_alloc_shims = true) {
    static const char* const kBase = R"(extern "C" {
#ifdef __FTLC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-field"
#endif
struct WarpHostCol {
    const void*           data;
    size_t                data_bytes;
    const char*           blob;
    size_t                blob_bytes;
    const uint8_t*        valid;
    size_t                valid_bytes;
    const uint8_t* const* parent_valid;
    uint32_t              n_parent_valid;
    uint32_t              n_children;
    const WarpHostCol*    children;
};
struct WarpHostTable {
    int64_t            num_rows;
    int64_t            row_group_size;
    const uint64_t*    tombstone;
    const WarpHostCol* cols;
    uint32_t           n_cols;
    uint32_t           _pad;
};
struct WarpHostParam {
    int32_t     id;
    int32_t     kind;
    int64_t     ival;
    double      dval;
    const char* sval;
    size_t      slen;
    uint64_t    i128_lo;
    int64_t     i128_hi;
};
struct WarpHostCtx {
    uint32_t             abi_version;
    uint32_t             threads;
    uint64_t             memory_limit_bytes;
    const char*          spill_dir;
    volatile uint32_t*   cancel_flag;
    const WarpHostTable* tables;
    uint32_t             n_tables;
    uint32_t             n_params;
    const WarpHostParam* params;
    const int32_t*       active_rgs;
    size_t               active_rgs_len;
    uint32_t             has_active_rgs;
    uint32_t             _pad;
    void*                out_handle;
};
#ifdef __FTLC__
#pragma GCC diagnostic pop
#endif
void warpdb_host_emit_col(void*, int32_t, const void*, size_t, const uint8_t*, size_t, const char*, size_t);
void warpdb_host_emit_nested_col(void*, int32_t, const void*, size_t);
void warpdb_host_set_meta(void*, int64_t, double, int64_t, int32_t);
void warpdb_host_set_error(void*, const char*);
const int32_t* warpdb_host_stage_active_rgs(void*, int32_t, size_t*, uint32_t*);
void warpdb_host_parallel(uint32_t, void*);
uint32_t warpdb_host_worker_tid(void);
double warpdb_host_now_ms(void);
void* warpdb_host_scratch_alloc(void*, uint32_t, size_t, size_t);
void* warpdb_host_scratch_calloc(void*, uint32_t, size_t, size_t);
void* warpdb_host_malloc(size_t);
void  warpdb_host_free(void*);
void* warpdb_host_calloc(size_t, size_t);
void* warpdb_host_realloc(void*, size_t);
void* warpdb_host_aligned_alloc(size_t, size_t);
int   warpdb_host_posix_memalign(void**, size_t, size_t);
const void* warpdb_host_regex_acquire(const char*, size_t, int32_t, void*);
const void* warpdb_host_regex_acquire_dyn(const char*, size_t, void*);
uint8_t     warpdb_host_regex_match(const void*, const char*, size_t);
int64_t     warpdb_host_regex_count(const void*, const char*, size_t);
int32_t     warpdb_host_regex_extract(const void*, const char*, size_t, int32_t, const char**, size_t*);
int32_t     warpdb_host_regex_replace(const void*, const char*, size_t, const char*, size_t, int32_t, const char**, size_t*);
}
)";
    static const char* const kWithShims = R"(extern "C" {
#ifdef __FTLC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-field"
#endif
struct WarpHostCol {
    const void*           data;
    size_t                data_bytes;
    const char*           blob;
    size_t                blob_bytes;
    const uint8_t*        valid;
    size_t                valid_bytes;
    const uint8_t* const* parent_valid;
    uint32_t              n_parent_valid;
    uint32_t              n_children;
    const WarpHostCol*    children;
};
struct WarpHostTable {
    int64_t            num_rows;
    int64_t            row_group_size;
    const uint64_t*    tombstone;
    const WarpHostCol* cols;
    uint32_t           n_cols;
    uint32_t           _pad;
};
struct WarpHostParam {
    int32_t     id;
    int32_t     kind;
    int64_t     ival;
    double      dval;
    const char* sval;
    size_t      slen;
    uint64_t    i128_lo;
    int64_t     i128_hi;
};
struct WarpHostCtx {
    uint32_t             abi_version;
    uint32_t             threads;
    uint64_t             memory_limit_bytes;
    const char*          spill_dir;
    volatile uint32_t*   cancel_flag;
    const WarpHostTable* tables;
    uint32_t             n_tables;
    uint32_t             n_params;
    const WarpHostParam* params;
    const int32_t*       active_rgs;
    size_t               active_rgs_len;
    uint32_t             has_active_rgs;
    uint32_t             _pad;
    void*                out_handle;
};
#ifdef __FTLC__
#pragma GCC diagnostic pop
#endif
void warpdb_host_emit_col(void*, int32_t, const void*, size_t, const uint8_t*, size_t, const char*, size_t);
void warpdb_host_emit_nested_col(void*, int32_t, const void*, size_t);
void warpdb_host_set_meta(void*, int64_t, double, int64_t, int32_t);
void warpdb_host_set_error(void*, const char*);
const int32_t* warpdb_host_stage_active_rgs(void*, int32_t, size_t*, uint32_t*);
void warpdb_host_parallel(uint32_t, void*);
uint32_t warpdb_host_worker_tid(void);
double warpdb_host_now_ms(void);
void* warpdb_host_scratch_alloc(void*, uint32_t, size_t, size_t);
void* warpdb_host_scratch_calloc(void*, uint32_t, size_t, size_t);
void* warpdb_host_malloc(size_t);
void  warpdb_host_free(void*);
void* warpdb_host_calloc(size_t, size_t);
void* warpdb_host_realloc(void*, size_t);
void* warpdb_host_aligned_alloc(size_t, size_t);
int   warpdb_host_posix_memalign(void**, size_t, size_t);
const void* warpdb_host_regex_acquire(const char*, size_t, int32_t, void*);
const void* warpdb_host_regex_acquire_dyn(const char*, size_t, void*);
uint8_t     warpdb_host_regex_match(const void*, const char*, size_t);
int64_t     warpdb_host_regex_count(const void*, const char*, size_t);
int32_t     warpdb_host_regex_extract(const void*, const char*, size_t, int32_t, const char**, size_t*);
int32_t     warpdb_host_regex_replace(const void*, const char*, size_t, const char*, size_t, int32_t, const char**, size_t*);
void* malloc(size_t n) noexcept { return warpdb_host_malloc(n); }
void  free(void* p) noexcept { warpdb_host_free(p); }
void* calloc(size_t nm, size_t sz) noexcept { return warpdb_host_calloc(nm, sz); }
void* realloc(void* p, size_t n) noexcept { return warpdb_host_realloc(p, n); }
void* aligned_alloc(size_t a, size_t n) noexcept { return warpdb_host_aligned_alloc(a, n); }
int   posix_memalign(void** m, size_t a, size_t s) noexcept { return warpdb_host_posix_memalign(m, a, s); }
char* __ftl_alloc(long n) { return static_cast<char*>(warpdb_host_calloc(1, n > 0 ? static_cast<size_t>(n) : 1)); }
char* __ftl_alloc_raw(long n) { return static_cast<char*>(warpdb_host_malloc(n > 0 ? static_cast<size_t>(n) : 1)); }
void* __ftl_alloc_aligned(unsigned long al, unsigned long n) { return warpdb_host_aligned_alloc(al, n); }
void* __ftl_operator_new(unsigned long n) { return warpdb_host_malloc(n > 0 ? n : 1); }
void  __ftl_operator_delete(void* p) { warpdb_host_free(p); }
char* __ftl_node_take(long n) { return static_cast<char*>(warpdb_host_calloc(1, n > 0 ? static_cast<size_t>(n) : 1)); }
char* __ftl_node_alloc(long n) { return static_cast<char*>(warpdb_host_calloc(1, n > 0 ? static_cast<size_t>(n) : 1)); }
void  __ftl_node_free(char* p, long) { warpdb_host_free(p); }
char* __ftl_alloc_exc(long n) { return static_cast<char*>(warpdb_host_calloc(1, n > 0 ? static_cast<size_t>(n) : 1)); }
char* __ftl_um_alloc(long n) { return static_cast<char*>(warpdb_host_calloc(1, n > 0 ? static_cast<size_t>(n) : 1)); }
void  __ftl_um_node_free(char* p, long) { warpdb_host_free(p); }
void* __ftl_um_calloc(unsigned long n, unsigned long m) { return warpdb_host_calloc(n, m); }
char* __ftl_um_alloc_exc(long n) { return static_cast<char*>(warpdb_host_calloc(1, n > 0 ? static_cast<size_t>(n) : 1)); }
}
)";
    return include_stdlib_alloc_shims ? kWithShims : kBase;
}

} // namespace warpdb
