/* MIT License, see LICENSE
 * Copyright (c) 2026 Charles Scott Bradley
 *
 * libwarpcc_cuda: Zero-disk in-process CUDA C++ -> PTX JIT compiler library
 * backed by warpcc-ptx (FTLC 0.6.1 CUDA PTX backend, sm_70 through sm_121).
 */

#ifndef WARPCC_CUDA_H
#define WARPCC_CUDA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WARPCC_CUDA_ABI_VERSION 1u

/* Optional bitmask flags for warpcc_cuda_compile_ptx(..., flags, ...). */
#define WARPCC_CUDA_FLAG_FAST_MATH (1u << 0)
#define WARPCC_CUDA_FLAG_FTZ       (1u << 1)

typedef struct WarpccCudaCtx WarpccCudaCtx;

#ifdef __FTLC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpadding"
#endif
typedef struct WarpccCudaOpts {
    const char* warpcc_ptx_bin;      /* NULL = auto-discover $WARPCC_PTX_BIN, sibling bin/warpcc-ptx, ~/.ftlc/bin/warpcc-ptx, PATH */
    int         opt_level;           /* 0 = -O0, 3 = -O3, negative = default (3) */
    int         compile_timeout_ms;  /* 0 = default (30000 ms) */
    int         max_workers;         /* 0 = default (2 concurrent PTX zygote workers) */
    int         allow_host_includes; /* 0 = embedded CUDA headers only (--no-host-includes); 1 = allow host includes */
} WarpccCudaOpts;
#ifdef __FTLC__
#pragma GCC diagnostic pop
#endif

#define WARPCC_CUDA_OPTS_INIT { NULL, 3, 30000, 2, 0 }

/* Return the runtime libwarpcc_cuda C ABI version (WARPCC_CUDA_ABI_VERSION). */
uint32_t warpcc_cuda_abi_version(void);

/* Populate opts with recommended defaults (opt_level=3, timeout=30s, workers=2, embedded headers). */
void warpcc_cuda_opts_init(WarpccCudaOpts* opts);

/* Initialize a CUDA PTX JIT context and pre-warmed warpcc-ptx zygote worker pool.
 * Returns NULL on error and allocates a human-readable string in *err_out (free with warpcc_cuda_free). */
WarpccCudaCtx* warpcc_cuda_create(const WarpccCudaOpts* opts, char** err_out);

/* Shut down all PTX zygote workers cleanly and release all context resources. */
void warpcc_cuda_destroy(WarpccCudaCtx* ctx);

/* Compile CUDA C++ device source in memory into null-terminated PTX text for sm_arch (70..121).
 * Zero disk writes.
 * Returns 0 on success and allocates null-terminated PTX in *ptx_out (free with warpcc_cuda_free).
 * Returns non-zero on error and sets *diag_out to compiler diagnostics (free with warpcc_cuda_free). */
int warpcc_cuda_compile_ptx(
    WarpccCudaCtx* ctx,
    const char*    cu_src,
    size_t         cu_len,
    uint32_t       sm_arch,
    uint32_t       flags,
    char**         ptx_out,
    size_t*        ptx_len_out,
    char**         diag_out);

/* Free memory returned by libwarpcc_cuda (*ptx_out, *err_out, *diag_out). */
void warpcc_cuda_free(void* p);

#ifdef __cplusplus
}
#endif

#endif /* WARPCC_CUDA_H */
