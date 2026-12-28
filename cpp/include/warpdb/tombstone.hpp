// Copyright (c) 2026 Charles Scott Bradley
// SPDX-License-Identifier: LicenseRef-MITNC-1.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace warpdb {

inline size_t tombstone_word_count(int64_t num_rows) noexcept {
    if (num_rows <= 0) return 0;
    return static_cast<size_t>((static_cast<uint64_t>(num_rows) + 63ULL) >> 6);
}

inline bool is_row_tombstoned(const uint64_t* words, size_t n_words, int64_t row_idx) noexcept {
    if (!words || row_idx < 0) return false;
    uint64_t u = static_cast<uint64_t>(row_idx);
    size_t wi = static_cast<size_t>(u >> 6);
    if (wi >= n_words) return false;
    return ((words[wi] >> (u & 63ULL)) & 1ULL) != 0ULL;
}

class TombstoneBitmap {
public:
    bool load_file(const std::string& path, int64_t num_rows) {
        words_.clear();
        if (num_rows <= 0) return true;
        size_t need_words = tombstone_word_count(num_rows);
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return false;
        words_.assign(need_words, 0ULL);
        size_t got = std::fread(words_.data(), sizeof(uint64_t), need_words, f);
        std::fclose(f);
        if (got != need_words) {
            words_.clear();
            return false;
        }
        return true;
    }

    bool empty() const noexcept { return words_.empty(); }
    const uint64_t* data() const noexcept { return words_.data(); }
    size_t word_count() const noexcept { return words_.size(); }

    bool is_deleted(int64_t row_idx) const noexcept {
        return is_row_tombstoned(words_.data(), words_.size(), row_idx);
    }

private:
    std::vector<uint64_t> words_;
};

}  // namespace warpdb
