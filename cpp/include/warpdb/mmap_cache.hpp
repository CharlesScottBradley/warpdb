#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "warpdb/host_ctx.hpp"
#include "warpdb/storage.hpp"

namespace warpdb {

struct MappedSpan {
    const void* ptr = nullptr;
    size_t      bytes = 0;
};

// Lifetime-pinned binding arrays for one WarpHostCtx invocation (keeps mmap refs & pointer tables alive)
struct BoundHostTables {
    struct OwnedMapping;
    std::vector<std::shared_ptr<const OwnedMapping>> pins;
    std::deque<std::vector<WarpHostCol>> col_pools;
    std::deque<std::vector<const uint8_t*>> parent_valid_pools;
    std::vector<WarpHostTable> tables;
};

class MmapCache {
public:
    explicit MmapCache(size_t max_entries = 512);
    ~MmapCache();

    MmapCache(const MmapCache&) = delete;
    MmapCache& operator=(const MmapCache&) = delete;

    // Map a regular file or @shmfd:<fd>/<ci><kind> path read-only (cached by path+dev+ino+mtime+size or shmfd+gen_id).
    MappedSpan map_ro(const std::string& full_path, BoundHostTables& pin_owner, uint64_t shm_gen_id = 0);

    // Populate WarpHostTable for a TableMeta, binding only columns listed in `used_col_indices`
    // (or all columns if `used_col_indices` is empty).
    void bind_table(
        const TableMeta& tm,
        const std::vector<ColumnMeta>& used_cols,
        bool bind_tombstone,
        BoundHostTables& out);

    // Invalidate all cached disk mappings whose path starts with `dir_prefix` (call on DML/DDL/v4 write).
    void invalidate_prefix(const std::string& dir_prefix);

    // Invalidate cached @shmfd mapping for a closed fd/gen_id (call inside unlink_table_shm).
    void invalidate_shm_fd(int fd, uint64_t shm_gen_id = 0);

    void clear();
    size_t size() const;

private:
    struct DiskEntry {
        std::string path;
        uint64_t dev = 0;
        uint64_t ino = 0;
        int64_t mtime_ns = 0;
        size_t size = 0;
        std::shared_ptr<const BoundHostTables::OwnedMapping> mapping;
    };

    struct ShmEntry {
        int fd = -1;
        uint64_t gen_id = 0;
        uint64_t dev = 0;
        uint64_t ino = 0;
        size_t size = 0;
        std::shared_ptr<const BoundHostTables::OwnedMapping> mapping;
    };

    void bind_col_recursive(
        const std::string& dir_path,
        const ColumnMeta& cm,
        int64_t expected_rows,
        WarpHostCol& dst,
        BoundHostTables& out,
        uint64_t shm_gen_id);

    size_t max_entries_ = 512;
    mutable std::mutex mu_;
    std::list<DiskEntry> lru_;
    std::unordered_map<std::string, std::list<DiskEntry>::iterator> by_path_;
    std::unordered_map<uint64_t, ShmEntry> shm_by_key_;
};

} // namespace warpdb
