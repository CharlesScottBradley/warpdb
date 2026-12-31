/* MIT License, see LICENSE
 * Copyright (c) 2026 Charles Scott Bradley
 *
 * libwarpcc: Zero-disk, W^X in-process C23/C++23 JIT library backed by warpcc (FTLC 0.5.10 base).
 */

#ifndef WARPCC_JIT_H
#define WARPCC_JIT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WarpccJitCtx WarpccJitCtx;
typedef struct WarpccJitMod WarpccJitMod;

typedef struct WarpccHostSym {
    const char* name;
    void*       addr;
} WarpccHostSym;

#define WARPCC_LANG_CXX23 0
#define WARPCC_LANG_C23   1

#ifdef __FTLC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpadding"
#endif
typedef struct WarpccJitOpts {
    const char*          warpcc_bin;          /* NULL = auto-discover $WARPCC_BIN, ~/.ftlc/bin/warpcc, PATH */
    int                  opt_level;           /* 0 = -O0, 3 = -O3, negative = default (3) */
    int                  enable_plugins;      /* non-zero = allow built-in compile-time plugins (default 1) */
    int                  march_native;        /* non-zero = pass -march=native on supported targets (default 1) */
    const WarpccHostSym* host_syms;           /* optional default host symbol bindings */
    size_t               n_host_syms;
    const char* const*   extra_flags;         /* optional extra compiler flags (strictly allowlisted) */
    size_t               n_extra_flags;
    /* v0.2 security, isolation & concurrency controls (zero-init gives secure defaults): */
    int                  allow_default_dlsym; /* 0 = closed-world (host_syms + runtime OS only); 1 = allow RTLD_DEFAULT */
    int                  allow_host_includes; /* 0 = embedded stdlib only (--no-host-includes); 1 = allow host #include */
    int                  compile_timeout_ms;  /* 0 = default (30000 ms), <0 = disable client wait (60s server safety cap) */
    int                  max_workers;         /* 0 = default (4 concurrent compiler zygote workers) */
    /* v0.3 language mode (trailing field, zero-init = WARPCC_LANG_CXX23): */
    int                  language;            /* WARPCC_LANG_CXX23 (0) or WARPCC_LANG_C23 (1) */
} WarpccJitOpts;
#ifdef __FTLC__
#pragma GCC diagnostic pop
#endif

#define WARPCC_JIT_OPTS_INIT { NULL, 3, 1, 1, NULL, 0, NULL, 0, 0, 0, 30000, 4, 0 }

#define WARPCC_JIT_ABI_VERSION 1u

/* Return the runtime libwarpcc C ABI version (WARPCC_JIT_ABI_VERSION). */
uint32_t warpcc_jit_abi_version(void);

/* Populate opts with recommended v0.2 defaults (opt_level=3, plugins=1, closed-world dlsym=0, timeout=30s). */
void warpcc_jit_opts_init(WarpccJitOpts* opts);

/* Initialize a JIT context and pre-warmed compiler zygote pool.
 * Returns NULL on error and allocates a human-readable string in *err_out (free with warpcc_jit_free). */
WarpccJitCtx* warpcc_jit_create(const WarpccJitOpts* opts, char** err_out);

/* Shut down all compiler zygotes cleanly and release all context resources. */
void warpcc_jit_destroy(WarpccJitCtx* ctx);

/* Compile C++23 source in memory into a relocatable WJIT0002 binary blob (0 disk writes).
 * Returns 0 on success (caller frees *blob_out with warpcc_jit_free).
 * Returns non-zero on error and sets *diag_json_out to compiler JSON diagnostics (free with warpcc_jit_free). */
int warpcc_jit_compile_blob(
    WarpccJitCtx* ctx,
    const char*   cpp_src,
    size_t        cpp_len,
    uint8_t**     blob_out,
    size_t*       blob_len_out,
    char**        diag_json_out);

/* Validate and load a WJIT0002 blob directly into W^X executable memory (< 0.1 ms).
 * Extra host symbols override ctx->host_syms. Ambient dlsym(RTLD_DEFAULT) for user imports
 * is disabled unless ctx was created with allow_default_dlsym != 0.
 * Returns NULL on error and populates *err_out (free with warpcc_jit_free). */
WarpccJitMod* warpcc_jit_load_blob(
    WarpccJitCtx*        ctx,
    const uint8_t*       blob,
    size_t               blob_len,
    const WarpccHostSym* extra_syms,
    size_t               n_extra_syms,
    char**               err_out);

/* One-shot compile + load into executable memory.
 * Returns NULL on error and populates *diag_json_out (free with warpcc_jit_free). */
WarpccJitMod* warpcc_jit_compile_and_load(
    WarpccJitCtx*        ctx,
    const char*          cpp_src,
    size_t               cpp_len,
    const WarpccHostSym* extra_syms,
    size_t               n_extra_syms,
    char**               diag_json_out);

/* Look up an exported function or global data symbol in a loaded module. Returns NULL if not found. */
void* warpcc_jit_sym(const WarpccJitMod* mod, const char* name);

/* Unload a module, running module static destructors/atexit handlers, reclaiming per-thread TLS, and unmapping W^X slabs. */
void warpcc_jit_unload(WarpccJitMod* mod);

/* Free memory returned by libwarpcc (*blob_out, *err_out, *diag_json_out). */
void warpcc_jit_free(void* p);

#ifdef __cplusplus
}
#endif

#endif /* WARPCC_JIT_H */
