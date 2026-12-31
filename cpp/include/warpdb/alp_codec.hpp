#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace warpdb {

constexpr uint64_t kWarpAlpMagic = 0x31303030504C4157ULL;  // "WALP0001"
constexpr uint32_t kWarpAlpVecSize = 1024U;

// Encode a FLOAT64 column into self-describing WALP0001 binary format.
// Preserves exact IEEE-754 bit identity (including -0.0, subnormals, NaN payloads, +/-Inf).
// Returns false if ALP cannot achieve at least `min_ratio` compression vs `baseline_bytes`.
bool alp_encode_f64(
    const double* data,
    const uint8_t* valid,
    int64_t n_rows,
    std::vector<uint8_t>& out_buf,
    double min_ratio = 1.25,
    uint64_t baseline_bytes = 0);

// Encode a FLOAT32 column into self-describing WALP0001 binary format.
// Preserves exact IEEE-754 bit identity (including -0.0, subnormals, NaN payloads, +/-Inf).
bool alp_encode_f32(
    const float* data,
    const uint8_t* valid,
    int64_t n_rows,
    std::vector<uint8_t>& out_buf,
    double min_ratio = 1.25,
    uint64_t baseline_bytes = 0);

// Validate a WALP0001 memory buffer (header, vector offset table, bitwidths, exception positions).
bool alp_validate_buffer(
    const uint8_t* raw,
    size_t raw_bytes,
    int64_t expected_rows,
    bool is_f64);

// Decode a slice [start_row, start_row + count) from WALP0001 memory buffer.
bool alp_decode_range_f64(
    const uint8_t* raw,
    size_t raw_bytes,
    int64_t start_row,
    int64_t count,
    double* out);

bool alp_decode_range_f32(
    const uint8_t* raw,
    size_t raw_bytes,
    int64_t start_row,
    int64_t count,
    float* out);

// Decode an entire WALP0001 file on disk into out_vals (length n_rows).
bool alp_read_file_f64(
    const std::string& path,
    int64_t start_row,
    int64_t count,
    std::vector<double>& out_vals);

bool alp_read_file_f32(
    const std::string& path,
    int64_t start_row,
    int64_t count,
    std::vector<float>& out_vals);

}  // namespace warpdb
