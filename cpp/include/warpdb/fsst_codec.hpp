#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "warpdb/storage.hpp"

namespace warpdb {

constexpr uint64_t kWarpFsstMagic = 0x3130303054534657ULL;  // "WFST0001"
constexpr uint8_t  kWarpFsstEscape = 0xFFU;
constexpr size_t   kWarpFsstHeaderSize = 40ULL + 256ULL * 8ULL + 256ULL; // 2344 bytes

struct FsstSymbolTable {
    uint64_t sym_val[256] = {};
    uint8_t  sym_len[256] = {};
    uint32_t n_syms = 0;

    // Fast O(1) encoder tables (built on demand by build_encoder())
    int16_t  single_code[256];
    uint16_t short_code[65536];   // 0xFFFF = absent; else (len<<8)|code for len 2
    struct HashSlot {
        uint64_t val = 0;
        uint16_t code = 0xFFFFU;
        uint8_t  len = 0;
    };
    static constexpr size_t kHashSize = 4096U; // power of 2
    HashSlot htab[kHashSize];

    FsstSymbolTable();
    void build_encoder();

    // Deterministic greedy longest-match encoder (appends to `out`).
    void encode_one(const uint8_t* src, size_t len, std::vector<uint8_t>& out) const;
    size_t encode_one_buf(const uint8_t* src, size_t len, uint8_t* dst) const;
};

// Train a 255-symbol FSST table over a sample of strings.
FsstSymbolTable fsst_train_from_offsets64(
    int64_t n_rows,
    const int64_t* offsets,
    const char* bytes,
    const uint8_t* valid);

FsstSymbolTable fsst_train_from_offsets32(
    int64_t n_rows,
    const int32_t* offsets,
    const char* bytes,
    const uint8_t* valid);

// Write a STR_FSST column file (WFST0001) and return per-RG ZoneMaps.
// Returns false (leaving no file behind) if compressed size does not beat
// `max_allowed_bytes` (0 = always write).
bool write_str_fsst_from_offsets64(
    int64_t n_rows,
    const int64_t* offsets,
    const char* bytes,
    const uint8_t* valid,
    const std::string& data_path,
    int64_t row_group_size,
    std::vector<ZoneMap>& out_zones,
    uint64_t max_allowed_bytes = 0);

bool write_str_fsst_from_offsets32(
    int64_t n_rows,
    const int32_t* offsets,
    const char* bytes,
    const uint8_t* valid,
    const std::string& data_path,
    int64_t row_group_size,
    std::vector<ZoneMap>& out_zones,
    uint64_t max_allowed_bytes = 0);

// Validate a WFST0001 memory buffer (header, symbol lengths <= 8, RG bounds, block payloads).
bool fsst_validate_buffer(
    const uint8_t* raw,
    size_t raw_bytes,
    int64_t expected_rows);

// Decode a full STR_FSST file into 64-bit offsets + contiguous UTF-8/byte buffer.
void read_str_fsst_to_offsets64(
    const std::string& data_path,
    int64_t n_rows,
    int64_t row_group_size,
    std::vector<int64_t>& out_offsets,
    std::vector<char>& out_bytes);

// O(1) random-access single-row decode from an mmapped WFST0001 buffer.
bool fsst_decode_single_from_mem(
    const uint8_t* raw,
    size_t raw_bytes,
    int64_t row_idx,
    std::string& out_str);

// Decode a contiguous range [start_row, start_row + count) from a WFST0001 file
// into GermanStrings + blob (for slice_disk_column / runtime_eval).
bool fsst_slice_file_to_gs(
    const std::string& data_path,
    int64_t n_rows,
    int64_t row_group_size,
    int64_t start_row,
    int64_t count,
    const uint8_t* valid_slice,
    std::vector<uint8_t>& out_gs_bytes,
    std::vector<char>& out_blob);

}  // namespace warpdb
