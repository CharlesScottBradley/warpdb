#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace warpdb {

// Zero-dependency linear-time Thompson Bitset NFA + Slot-Tracked PikeVM regex engine
// with literal-prefix prefiltering and transparent std::regex fallback for non-regular syntax.
struct WarpRegexImpl;

class WarpRegex {
public:
    WarpRegex();
    ~WarpRegex();
    WarpRegex(WarpRegex&&) noexcept;
    WarpRegex& operator=(WarpRegex&&) noexcept;
    WarpRegex(const WarpRegex&) = delete;
    WarpRegex& operator=(const WarpRegex&) = delete;

    static std::shared_ptr<WarpRegex> compile(std::string_view pattern, bool icase);

    bool valid() const noexcept;
    bool using_std_fallback() const noexcept;
    uint32_t num_groups() const noexcept;

    bool search(const char* s, size_t slen) const;
    int64_t count(const char* s, size_t slen) const;
    bool extract(const char* s, size_t slen, int32_t group_idx, const char*& out_ptr, size_t& out_len) const;
    // Writes replacement result into a thread-local scratch buffer when modified.
    // Returns 1 if replaced (out_ptr/out_len point to thread-local scratch),
    // 0 if unmatched (caller can reuse original string zero-copy), -1 if invalid regex.
    int32_t replace(
        const char* s,
        size_t slen,
        const char* repl,
        size_t rlen,
        bool global_flag,
        const char*& out_ptr,
        size_t& out_len) const;

private:
    std::unique_ptr<WarpRegexImpl> impl_;
};

// Process-wide lock-free/LRU compiled regex handle cache (returns immutable pointer
// valid for process lifetime once acquired, safe to cache in per-kernel statics).
const WarpRegex* warpdb_regex_get_or_compile(const char* pat, size_t plen, bool icase);

} // namespace warpdb

extern "C" {

// Additive WarpHostCtx ABI v2 host callbacks (zero-header WJIT safe).
const void* warpdb_jit_regex_acquire_cb(const char* pat, size_t plen, int32_t icase, void* out_handle);
const void* warpdb_jit_regex_acquire_dyn_cb(const char* pat, size_t plen, void* out_handle);
uint8_t     warpdb_jit_regex_match_cb(const void* rx, const char* s, size_t slen);
int64_t     warpdb_jit_regex_count_cb(const void* rx, const char* s, size_t slen);
int32_t     warpdb_jit_regex_extract_cb(const void* rx, const char* s, size_t slen, int32_t group_idx, const char** out_ptr, size_t* out_len);
int32_t     warpdb_jit_regex_replace_cb(const void* rx, const char* s, size_t slen, const char* repl, size_t rlen, int32_t global_flag, const char** out_ptr, size_t* out_len);

} // extern "C"
