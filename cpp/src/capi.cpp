#include "warpdb/warpdb_c.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "warpdb/german_string.hpp"
#include "warpdb/json_mini.hpp"
#include "warpdb/runtime.hpp"
#include "warpdb/storage.hpp"
#include "warpdb/types.hpp"

struct warpdb_session {
    std::unique_ptr<warpdb::Session> impl;
    std::string backend_buf;
};

struct warpdb_result {
    warpdb::ExecResult impl;
    std::string stats_json;
};

namespace {

thread_local std::string g_last_error;
thread_local std::string g_last_diag_json = "[]";

void set_error(const std::string& msg, const std::string& diag = "[]") {
    g_last_error = msg;
    g_last_diag_json = diag;
}

void clear_error() {
    g_last_error.clear();
    g_last_diag_json = "[]";
}

char* dup_cstr(const std::string& s) {
    char* p = static_cast<char*>(std::malloc(s.size() + 1));
    if (p) {
        std::memcpy(p, s.data(), s.size());
        p[s.size()] = '\0';
    }
    return p;
}

std::string build_stats_json(const warpdb::ExecStats& st) {
    std::ostringstream oss;
    oss << "{\"backend\":" << warpdb::json_escape(st.backend)
        << ",\"parse_plan_codegen_ms\":" << st.parse_plan_codegen_ms
        << ",\"compile_ms\":" << st.compile_ms
        << ",\"exec_ms\":" << st.exec_ms
        << ",\"wall_exec_ms\":" << st.wall_exec_ms
        << ",\"cold_total_ms\":" << (st.compile_ms + st.exec_ms)
        << ",\"cache_hit\":" << (st.cache_hit ? "true" : "false")
        << ",\"binary_bytes\":" << st.binary_bytes
        << ",\"rows_returned\":" << st.rows_returned
        << ",\"row_groups_total\":" << st.row_groups_total
        << ",\"row_groups_scanned\":" << st.row_groups_scanned
        << ",\"row_groups_pruned\":" << st.row_groups_pruned
        << ",\"num_stages\":" << st.num_stages
        << ",\"num_compiles\":" << st.num_compiles
        << ",\"temp_dirs_used\":" << st.temp_dirs_used
        << ",\"spilled_bytes\":" << st.spilled_bytes
        << ",\"spill_files\":" << st.spill_files
        << ",\"http_requests\":" << st.http_requests
        << ",\"http_bytes_read\":" << st.http_bytes_read
        << ",\"use_radix_agg\":" << (st.use_radix_agg ? "true" : "false")
        << ",\"facts\":" << (st.facts_json.empty() ? "null" : st.facts_json)
        << "}";
    return oss.str();
}

// Arrow C Data Interface schema/array holders with clean ownership transfer
struct ArrowSchemaPriv {
    std::string format;
    std::string name;
    std::vector<std::unique_ptr<ArrowSchema>> children;
    std::vector<ArrowSchema*> child_ptrs;
};

void release_arrow_schema(struct ArrowSchema* s) {
    if (!s || !s->release) return;
    if (s->children) {
        for (int64_t i = 0; i < s->n_children; ++i) {
            if (s->children[i] && s->children[i]->release) s->children[i]->release(s->children[i]);
        }
    }
    auto* priv = static_cast<ArrowSchemaPriv*>(s->private_data);
    delete priv;
    s->private_data = nullptr;
    s->release = nullptr;
}

struct ArrowArrayPriv {
    std::vector<uint8_t> validity_bitmap;
    std::vector<uint8_t> owned_data;     // for bool bit-packing or string bytes
    std::vector<int64_t> offsets64;      // for large_string (U)
    std::vector<int32_t> offsets32;      // for string (u)
    std::vector<const void*> buffers;
    std::vector<std::unique_ptr<ArrowArray>> children;
    std::vector<ArrowArray*> child_ptrs;
};

void release_arrow_array(struct ArrowArray* a) {
    if (!a || !a->release) return;
    if (a->children) {
        for (int64_t i = 0; i < a->n_children; ++i) {
            if (a->children[i] && a->children[i]->release) a->children[i]->release(a->children[i]);
        }
    }
    auto* priv = static_cast<ArrowArrayPriv*>(a->private_data);
    delete priv;
    a->private_data = nullptr;
    a->release = nullptr;
}

std::string arrow_format_for(const warpdb::ResultColumn& col, bool large_str) {
    switch (col.dtype) {
        case warpdb::WarpType::INT32: return "i";
        case warpdb::WarpType::INT64: return "l";
        case warpdb::WarpType::FLOAT32: return "f";
        case warpdb::WarpType::FLOAT64: return "g";
        case warpdb::WarpType::BOOL: return "b";
        case warpdb::WarpType::DATE32: return "tdD";
        case warpdb::WarpType::TIMESTAMP: return "tsu:";
        case warpdb::WarpType::TIMESTAMPTZ: return "tsu:UTC";
        case warpdb::WarpType::TIME: return "ttu";
        case warpdb::WarpType::DECIMAL64:
        case warpdb::WarpType::DECIMAL128: {
            int32_t p = col.decimal_precision > 0 ? col.decimal_precision : (col.dtype == warpdb::WarpType::DECIMAL128 ? 38 : 18);
            int32_t s = col.decimal_scale;
            return "d:" + std::to_string(p) + "," + std::to_string(s);
        }
        case warpdb::WarpType::DICT_STRING:
        case warpdb::WarpType::GERMAN_STRING:
            return large_str ? "U" : "u";
        case warpdb::WarpType::LIST: return "+l";
        case warpdb::WarpType::STRUCT: return "+s";
        case warpdb::WarpType::MAP: return "+m";
    }
    return "l";
}

void import_arrow_column_recursive(
    const struct ArrowSchema* cs,
    const struct ArrowArray* ca,
    int64_t slice_off,
    int64_t slice_len,
    const std::string& fallback_name,
    warpdb::ResultColumn& rc) {
    if (!cs || !ca || !cs->format) throw std::runtime_error("Invalid Arrow column");
    if (slice_len < 0 || slice_off < 0 || ca->length < 0 || ca->offset < 0 ||
        slice_off > ca->length || slice_len > ca->length - slice_off) {
        throw std::runtime_error("Arrow C array slice bounds invalid");
    }
    if (ca->n_buffers < 0 || (ca->n_buffers > 0 && !ca->buffers)) {
        throw std::runtime_error("Arrow C array buffers pointer null");
    }
    std::string_view fmt(cs->format);
    int64_t n = slice_len;
    int64_t off = ca->offset + slice_off;
    rc.name = (cs->name && *cs->name) ? cs->name : fallback_name;
    rc.num_values = n;
    rc.nullable = false;
    rc.valid.clear();

    if (ca->n_buffers >= 1 && ca->buffers && ca->buffers[0] != nullptr && ca->null_count != 0 && n > 0) {
        const auto* bm = static_cast<const uint8_t*>(ca->buffers[0]);
        rc.valid.resize(static_cast<size_t>(n), 1);
        bool any_n = false;
        for (int64_t i = 0; i < n; ++i) {
            int64_t bi = off + i;
            uint8_t bit = (bm[static_cast<size_t>(bi >> 3)] >> (bi & 7)) & 1U;
            rc.valid[static_cast<size_t>(i)] = bit;
            if (!bit) any_n = true;
        }
        if (any_n) rc.nullable = true;
        else rc.valid.clear();
    }

    auto require_buf = [&](int64_t idx) {
        if (n == 0) return;
        if (ca->n_buffers <= idx || !ca->buffers || !ca->buffers[idx]) {
            throw std::runtime_error("Arrow C array missing required buffer " + std::to_string(idx));
        }
    };

    if (fmt == "+l" || fmt == "+L" || fmt == "+m") {
        if (cs->n_children < 1 || ca->n_children < 1 || !cs->children || !ca->children || !cs->children[0] || !ca->children[0]) {
            throw std::runtime_error("Arrow LIST/MAP missing child schema/array");
        }
        require_buf(1);
        rc.dtype = (fmt == "+m") ? warpdb::WarpType::MAP : warpdb::WarpType::LIST;
        rc.data.resize(static_cast<size_t>(n + 1) * sizeof(int32_t), 0);
        auto* dst_offs = reinterpret_cast<int32_t*>(rc.data.data());
        int64_t base_child = 0;
        int64_t end_child = 0;
        if (n > 0) {
            if (fmt == "+L") {
                const auto* src_offs = static_cast<const int64_t*>(ca->buffers[1]) + off;
                base_child = src_offs[0];
                end_child = src_offs[n];
                if (base_child < 0 || end_child < base_child || end_child > ca->children[0]->length) {
                    throw std::runtime_error("Arrow LargeList offsets out of bounds");
                }
                for (int64_t i = 0; i <= n; ++i) {
                    if (i > 0 && src_offs[i] < src_offs[i - 1]) throw std::runtime_error("Arrow LargeList non-monotonic offsets");
                    dst_offs[i] = static_cast<int32_t>(src_offs[i] - base_child);
                }
            } else {
                const auto* src_offs = static_cast<const int32_t*>(ca->buffers[1]) + off;
                base_child = src_offs[0];
                end_child = src_offs[n];
                if (base_child < 0 || end_child < base_child || end_child > ca->children[0]->length) {
                    throw std::runtime_error("Arrow LIST/MAP offsets out of bounds");
                }
                for (int64_t i = 0; i <= n; ++i) {
                    if (i > 0 && src_offs[i] < src_offs[i - 1]) throw std::runtime_error("Arrow LIST/MAP non-monotonic offsets");
                    dst_offs[i] = src_offs[i] - static_cast<int32_t>(base_child);
                }
            }
        }
        rc.children.resize(1);
        import_arrow_column_recursive(
            cs->children[0], ca->children[0],
            base_child, std::max<int64_t>(0, end_child - base_child),
            (fmt == "+m") ? "entries" : "item",
            rc.children[0]);
        return;
    }

    if (fmt == "+s") {
        if (cs->n_children < 0 || ca->n_children != cs->n_children) {
            throw std::runtime_error("Arrow STRUCT child count mismatch");
        }
        if (cs->n_children > 0 && (!cs->children || !ca->children)) {
            throw std::runtime_error("Arrow STRUCT missing children array");
        }
        rc.dtype = warpdb::WarpType::STRUCT;
        rc.children.resize(static_cast<size_t>(cs->n_children));
        for (int64_t k = 0; k < cs->n_children; ++k) {
            import_arrow_column_recursive(
                cs->children[k], ca->children[k],
                off, n,
                "f" + std::to_string(k),
                rc.children[static_cast<size_t>(k)]);
        }
        return;
    }

    if (fmt == "i") {
        require_buf(1);
        rc.dtype = warpdb::WarpType::INT32;
        rc.data.resize(static_cast<size_t>(n) * 4);
        if (n > 0) std::memcpy(rc.data.data(), static_cast<const int32_t*>(ca->buffers[1]) + off, static_cast<size_t>(n) * 4);
    } else if (fmt == "c" || fmt == "s" || fmt == "C" || fmt == "S") {
        require_buf(1);
        rc.dtype = warpdb::WarpType::INT32;
        rc.data.resize(static_cast<size_t>(n) * 4);
        if (n > 0) {
            auto* dst = reinterpret_cast<int32_t*>(rc.data.data());
            if (fmt == "c") { const auto* src = static_cast<const int8_t*>(ca->buffers[1]) + off; for (int64_t i = 0; i < n; ++i) dst[i] = src[i]; }
            else if (fmt == "s") { const auto* src = static_cast<const int16_t*>(ca->buffers[1]) + off; for (int64_t i = 0; i < n; ++i) dst[i] = src[i]; }
            else if (fmt == "C") { const auto* src = static_cast<const uint8_t*>(ca->buffers[1]) + off; for (int64_t i = 0; i < n; ++i) dst[i] = src[i]; }
            else { const auto* src = static_cast<const uint16_t*>(ca->buffers[1]) + off; for (int64_t i = 0; i < n; ++i) dst[i] = src[i]; }
        }
    } else if (fmt == "l") {
        require_buf(1);
        rc.dtype = warpdb::WarpType::INT64;
        rc.data.resize(static_cast<size_t>(n) * 8);
        if (n > 0) std::memcpy(rc.data.data(), static_cast<const int64_t*>(ca->buffers[1]) + off, static_cast<size_t>(n) * 8);
    } else if (fmt == "I" || fmt == "L") {
        require_buf(1);
        rc.dtype = warpdb::WarpType::INT64;
        rc.data.resize(static_cast<size_t>(n) * 8);
        if (n > 0) {
            auto* dst = reinterpret_cast<int64_t*>(rc.data.data());
            if (fmt == "I") { const auto* src = static_cast<const uint32_t*>(ca->buffers[1]) + off; for (int64_t i = 0; i < n; ++i) dst[i] = static_cast<int64_t>(src[i]); }
            else { const auto* src = static_cast<const uint64_t*>(ca->buffers[1]) + off; for (int64_t i = 0; i < n; ++i) dst[i] = static_cast<int64_t>(src[i]); }
        }
    } else if (fmt == "f") {
        require_buf(1);
        rc.dtype = warpdb::WarpType::FLOAT32;
        rc.data.resize(static_cast<size_t>(n) * 4);
        if (n > 0) std::memcpy(rc.data.data(), static_cast<const float*>(ca->buffers[1]) + off, static_cast<size_t>(n) * 4);
    } else if (fmt == "g") {
        require_buf(1);
        rc.dtype = warpdb::WarpType::FLOAT64;
        rc.data.resize(static_cast<size_t>(n) * 8);
        if (n > 0) std::memcpy(rc.data.data(), static_cast<const double*>(ca->buffers[1]) + off, static_cast<size_t>(n) * 8);
    } else if (fmt == "b") {
        require_buf(1);
        rc.dtype = warpdb::WarpType::BOOL;
        rc.data.resize(static_cast<size_t>(n), 0);
        if (n > 0) {
            const auto* bm = static_cast<const uint8_t*>(ca->buffers[1]);
            for (int64_t i = 0; i < n; ++i) {
                int64_t bi = off + i;
                rc.data[static_cast<size_t>(i)] = (bm[static_cast<size_t>(bi >> 3)] >> (bi & 7)) & 1U;
            }
        }
    } else if (fmt == "tdD") {
        require_buf(1);
        rc.dtype = warpdb::WarpType::DATE32;
        rc.data.resize(static_cast<size_t>(n) * 4);
        if (n > 0) std::memcpy(rc.data.data(), static_cast<const int32_t*>(ca->buffers[1]) + off, static_cast<size_t>(n) * 4);
    } else if (fmt == "tdm") {
        require_buf(1);
        rc.dtype = warpdb::WarpType::DATE32;
        rc.data.resize(static_cast<size_t>(n) * 4);
        if (n > 0) {
            const auto* src = static_cast<const int64_t*>(ca->buffers[1]) + off;
            auto* dst = reinterpret_cast<int32_t*>(rc.data.data());
            for (int64_t i = 0; i < n; ++i) dst[i] = static_cast<int32_t>(src[i] / 86400000LL);
        }
    } else if (fmt.size() >= 4 && fmt[0] == 't' && fmt[1] == 's' && fmt[3] == ':') {
        require_buf(1);
        char unit = fmt[2];
        rc.dtype = (fmt.size() > 4) ? warpdb::WarpType::TIMESTAMPTZ : warpdb::WarpType::TIMESTAMP;
        rc.data.resize(static_cast<size_t>(n) * 8);
        if (n > 0) {
            const auto* src = static_cast<const int64_t*>(ca->buffers[1]) + off;
            auto* dst = reinterpret_cast<int64_t*>(rc.data.data());
            if (unit == 'u') std::memcpy(dst, src, static_cast<size_t>(n) * 8);
            else if (unit == 's') for (int64_t i = 0; i < n; ++i) dst[i] = src[i] * 1000000LL;
            else if (unit == 'm') for (int64_t i = 0; i < n; ++i) dst[i] = src[i] * 1000LL;
            else if (unit == 'n') for (int64_t i = 0; i < n; ++i) dst[i] = src[i] / 1000LL;
            else throw std::runtime_error("Unsupported Arrow timestamp unit: " + std::string(fmt));
        }
    } else if (fmt.size() == 3 && fmt[0] == 't' && fmt[1] == 't') {
        require_buf(1);
        char unit = fmt[2];
        rc.dtype = warpdb::WarpType::TIME;
        rc.data.resize(static_cast<size_t>(n) * 8);
        if (n > 0) {
            auto* dst = reinterpret_cast<int64_t*>(rc.data.data());
            if (unit == 'u') std::memcpy(dst, static_cast<const int64_t*>(ca->buffers[1]) + off, static_cast<size_t>(n) * 8);
            else if (unit == 'n') { const auto* src = static_cast<const int64_t*>(ca->buffers[1]) + off; for (int64_t i = 0; i < n; ++i) dst[i] = src[i] / 1000LL; }
            else if (unit == 's') { const auto* src = static_cast<const int32_t*>(ca->buffers[1]) + off; for (int64_t i = 0; i < n; ++i) dst[i] = static_cast<int64_t>(src[i]) * 1000000LL; }
            else if (unit == 'm') { const auto* src = static_cast<const int32_t*>(ca->buffers[1]) + off; for (int64_t i = 0; i < n; ++i) dst[i] = static_cast<int64_t>(src[i]) * 1000LL; }
            else throw std::runtime_error("Unsupported Arrow time unit: " + std::string(fmt));
        }
    } else if (fmt.size() >= 5 && fmt[0] == 'd' && fmt[1] == ':') {
        require_buf(1);
        int p = 18, s = 0;
        std::string ftmp(fmt.substr(2));
        if (std::sscanf(ftmp.c_str(), "%d,%d", &p, &s) < 2) {
            throw std::runtime_error("Invalid Arrow decimal format: " + std::string(fmt));
        }
        rc.decimal_precision = p;
        rc.decimal_scale = s;
        if (p <= 18) {
            rc.dtype = warpdb::WarpType::DECIMAL64;
            rc.data.resize(static_cast<size_t>(n) * 8);
            if (n > 0) {
                const auto* src128 = static_cast<const __int128*>(ca->buffers[1]) + off;
                auto* dst = reinterpret_cast<int64_t*>(rc.data.data());
                for (int64_t i = 0; i < n; ++i) dst[i] = static_cast<int64_t>(src128[i]);
            }
        } else {
            rc.dtype = warpdb::WarpType::DECIMAL128;
            rc.data.resize(static_cast<size_t>(n) * 16);
            if (n > 0) {
                const auto* src128 = static_cast<const __int128*>(ca->buffers[1]) + off;
                std::memcpy(rc.data.data(), src128, static_cast<size_t>(n) * 16);
            }
        }
    } else if (fmt == "u" || fmt == "U") {
        require_buf(1);
        if (n > 0 && ca->n_buffers < 3) throw std::runtime_error("Arrow string array missing data buffer");
        rc.dtype = warpdb::WarpType::GERMAN_STRING;
        rc.data.resize(static_cast<size_t>(n) * sizeof(warpdb::GermanString));
        if (n > 0) {
            auto* dst = reinterpret_cast<warpdb::GermanString*>(rc.data.data());
            const char* bytes = static_cast<const char*>(ca->buffers[2]);
            if (fmt == "u") {
                const auto* offs = static_cast<const int32_t*>(ca->buffers[1]) + off;
                for (int64_t i = 0; i < n; ++i) {
                    if (rc.nullable && rc.valid[static_cast<size_t>(i)] == 0) { dst[i] = warpdb::GermanString{}; continue; }
                    int32_t o0 = offs[i], o1 = offs[i + 1];
                    if (o0 < 0 || o1 < o0) throw std::runtime_error("Arrow string offsets invalid");
                    size_t ln = static_cast<size_t>(o1 - o0);
                    if (ln > 0 && !bytes) throw std::runtime_error("Arrow string data buffer null");
                    dst[i] = (ln > 0) ? warpdb::gs_encode(std::string_view(bytes + o0, ln), rc.blob) : warpdb::GermanString{};
                }
            } else {
                const auto* offs = static_cast<const int64_t*>(ca->buffers[1]) + off;
                for (int64_t i = 0; i < n; ++i) {
                    if (rc.nullable && rc.valid[static_cast<size_t>(i)] == 0) { dst[i] = warpdb::GermanString{}; continue; }
                    int64_t o0 = offs[i], o1 = offs[i + 1];
                    if (o0 < 0 || o1 < o0) throw std::runtime_error("Arrow large_string offsets invalid");
                    size_t ln = static_cast<size_t>(o1 - o0);
                    if (ln > 0 && !bytes) throw std::runtime_error("Arrow large_string data buffer null");
                    dst[i] = (ln > 0) ? warpdb::gs_encode(std::string_view(bytes + o0, ln), rc.blob) : warpdb::GermanString{};
                }
            }
        }
    } else if (fmt == "n") {
        // Null array (e.g. empty list element type)
        rc.dtype = warpdb::WarpType::INT64;
        rc.data.assign(static_cast<size_t>(n) * 8, 0);
        if (n > 0) { rc.nullable = true; rc.valid.assign(static_cast<size_t>(n), 0); }
    } else {
        throw std::runtime_error("Unsupported Arrow C Data Interface format: " + std::string(fmt));
    }
}

void export_arrow_column_recursive(
    const warpdb::ResultColumn& col,
    int64_t n_rows,
    struct ArrowSchema* cs,
    struct ArrowArray* ca,
    bool force_non_nullable = false) {
    std::memset(cs, 0, sizeof(ArrowSchema));
    std::memset(ca, 0, sizeof(ArrowArray));
    auto c_spriv = std::make_unique<ArrowSchemaPriv>();
    auto c_apriv = std::make_unique<ArrowArrayPriv>();

    int64_t null_cnt = 0;
    if (!force_non_nullable && col.nullable && n_rows > 0 && !col.valid.empty()) {
        size_t nb = static_cast<size_t>((n_rows + 7) / 8);
        c_apriv->validity_bitmap.assign(nb, 0);
        for (int64_t i = 0; i < n_rows; ++i) {
            if (col.valid[static_cast<size_t>(i)] != 0) {
                c_apriv->validity_bitmap[static_cast<size_t>(i >> 3)] |= static_cast<uint8_t>(1U << (i & 7));
            } else {
                ++null_cnt;
            }
        }
    }

    bool use_large_str = false;
    if (col.dtype == warpdb::WarpType::LIST || col.dtype == warpdb::WarpType::MAP) {
        c_apriv->offsets32.assign(static_cast<size_t>(n_rows + 1), 0);
        int64_t child_n = 0;
        if (col.data.size() >= static_cast<size_t>(n_rows + 1) * sizeof(int32_t)) {
            std::memcpy(c_apriv->offsets32.data(), col.data.data(), static_cast<size_t>(n_rows + 1) * sizeof(int32_t));
            child_n = std::max<int64_t>(0, c_apriv->offsets32[static_cast<size_t>(n_rows)]);
        }
        c_apriv->buffers = {
            null_cnt > 0 ? c_apriv->validity_bitmap.data() : nullptr,
            c_apriv->offsets32.data(),
        };
        if (!col.children.empty()) {
            auto ch_s = std::make_unique<ArrowSchema>();
            auto ch_a = std::make_unique<ArrowArray>();
            int64_t cn = (col.children[0].num_values >= 0) ? col.children[0].num_values : child_n;
            export_arrow_column_recursive(col.children[0], cn, ch_s.get(), ch_a.get(), col.dtype == warpdb::WarpType::MAP);
            c_spriv->child_ptrs.push_back(ch_s.get());
            c_spriv->children.push_back(std::move(ch_s));
            c_apriv->child_ptrs.push_back(ch_a.get());
            c_apriv->children.push_back(std::move(ch_a));
        }
    } else if (col.dtype == warpdb::WarpType::STRUCT) {
        c_apriv->buffers = {null_cnt > 0 ? c_apriv->validity_bitmap.data() : nullptr};
        for (size_t k = 0; k < col.children.size(); ++k) {
            auto ch_s = std::make_unique<ArrowSchema>();
            auto ch_a = std::make_unique<ArrowArray>();
            int64_t cn = (col.children[k].num_values >= 0) ? col.children[k].num_values : n_rows;
            // Inside MAP entries struct, key (k==0) must be non-nullable per Arrow spec
            bool non_null_child = (force_non_nullable && k == 0);
            export_arrow_column_recursive(col.children[k], cn, ch_s.get(), ch_a.get(), non_null_child);
            c_spriv->child_ptrs.push_back(ch_s.get());
            c_spriv->children.push_back(std::move(ch_s));
            c_apriv->child_ptrs.push_back(ch_a.get());
            c_apriv->children.push_back(std::move(ch_a));
        }
    } else if (col.dtype == warpdb::WarpType::GERMAN_STRING || col.dtype == warpdb::WarpType::DICT_STRING) {
        uint64_t tot_bytes = 0;
        if (col.dtype == warpdb::WarpType::GERMAN_STRING) {
            const auto* dgs = reinterpret_cast<const warpdb::GermanString*>(col.data.data());
            for (int64_t i = 0; i < n_rows; ++i) {
                if (!col.nullable || col.valid.empty() || col.valid[static_cast<size_t>(i)] != 0) {
                    tot_bytes += dgs[i].len;
                }
            }
        } else {
            const auto* codes = reinterpret_cast<const int32_t*>(col.data.data());
            for (int64_t i = 0; i < n_rows; ++i) {
                if (!col.nullable || col.valid.empty() || col.valid[static_cast<size_t>(i)] != 0) {
                    int32_t code = codes[i];
                    if (code >= 0 && static_cast<size_t>(code) < col.dict_values.size()) {
                        tot_bytes += col.dict_values[static_cast<size_t>(code)].size();
                    }
                }
            }
        }
        use_large_str = (tot_bytes > 1500000000ULL);
        c_apriv->owned_data.resize(static_cast<size_t>(tot_bytes));
        if (use_large_str) c_apriv->offsets64.resize(static_cast<size_t>(n_rows + 1));
        else c_apriv->offsets32.resize(static_cast<size_t>(n_rows + 1));

        uint64_t cur = 0;
        if (col.dtype == warpdb::WarpType::GERMAN_STRING) {
            const auto* dgs = reinterpret_cast<const warpdb::GermanString*>(col.data.data());
            const char* blob = col.blob.data();
            for (int64_t i = 0; i < n_rows; ++i) {
                if (use_large_str) c_apriv->offsets64[static_cast<size_t>(i)] = static_cast<int64_t>(cur);
                else c_apriv->offsets32[static_cast<size_t>(i)] = static_cast<int32_t>(cur);
                if (!col.nullable || col.valid.empty() || col.valid[static_cast<size_t>(i)] != 0) {
                    const auto& g = dgs[i];
                    if (g.len > 0) {
                        if (g.len <= 12) {
                            uint8_t* dst = c_apriv->owned_data.data() + cur;
                            if (g.len >= 1) dst[0] = static_cast<uint8_t>((g.prefix >> 24) & 0xFFU);
                            if (g.len >= 2) dst[1] = static_cast<uint8_t>((g.prefix >> 16) & 0xFFU);
                            if (g.len >= 3) dst[2] = static_cast<uint8_t>((g.prefix >> 8) & 0xFFU);
                            if (g.len >= 4) dst[3] = static_cast<uint8_t>(g.prefix & 0xFFU);
                            if (g.len > 4) std::memcpy(dst + 4, g.inline_tail, g.len - 4);
                        } else {
                            std::memcpy(c_apriv->owned_data.data() + cur, blob + g.offset, g.len);
                        }
                        cur += g.len;
                    }
                }
            }
        } else {
            const auto* codes = reinterpret_cast<const int32_t*>(col.data.data());
            for (int64_t i = 0; i < n_rows; ++i) {
                if (use_large_str) c_apriv->offsets64[static_cast<size_t>(i)] = static_cast<int64_t>(cur);
                else c_apriv->offsets32[static_cast<size_t>(i)] = static_cast<int32_t>(cur);
                if (!col.nullable || col.valid.empty() || col.valid[static_cast<size_t>(i)] != 0) {
                    int32_t code = codes[i];
                    if (code >= 0 && static_cast<size_t>(code) < col.dict_values.size()) {
                        const auto& s = col.dict_values[static_cast<size_t>(code)];
                        if (!s.empty()) {
                            std::memcpy(c_apriv->owned_data.data() + cur, s.data(), s.size());
                            cur += s.size();
                        }
                    }
                }
            }
        }
        if (use_large_str) c_apriv->offsets64[static_cast<size_t>(n_rows)] = static_cast<int64_t>(cur);
        else c_apriv->offsets32[static_cast<size_t>(n_rows)] = static_cast<int32_t>(cur);

        c_apriv->buffers = {
            null_cnt > 0 ? c_apriv->validity_bitmap.data() : nullptr,
            use_large_str ? static_cast<const void*>(c_apriv->offsets64.data()) : static_cast<const void*>(c_apriv->offsets32.data()),
            c_apriv->owned_data.data(),
        };
    } else if (col.dtype == warpdb::WarpType::BOOL) {
        size_t nb = static_cast<size_t>((n_rows + 7) / 8);
        c_apriv->owned_data.assign(nb, 0);
        for (int64_t i = 0; i < n_rows; ++i) {
            if (col.data[static_cast<size_t>(i)] != 0) {
                c_apriv->owned_data[static_cast<size_t>(i >> 3)] |= static_cast<uint8_t>(1U << (i & 7));
            }
        }
        c_apriv->buffers = {
            null_cnt > 0 ? c_apriv->validity_bitmap.data() : nullptr,
            c_apriv->owned_data.data(),
        };
    } else if (col.dtype == warpdb::WarpType::DECIMAL64) {
        c_apriv->owned_data.resize(static_cast<size_t>(n_rows) * 16);
        const auto* src = reinterpret_cast<const int64_t*>(col.data.data());
        auto* dst = reinterpret_cast<__int128*>(c_apriv->owned_data.data());
        for (int64_t i = 0; i < n_rows; ++i) dst[i] = static_cast<__int128>(src[i]);
        c_apriv->buffers = {
            null_cnt > 0 ? c_apriv->validity_bitmap.data() : nullptr,
            c_apriv->owned_data.data(),
        };
    } else {
        c_apriv->owned_data = col.data;
        c_apriv->buffers = {
            null_cnt > 0 ? c_apriv->validity_bitmap.data() : nullptr,
            c_apriv->owned_data.data(),
        };
    }

    c_spriv->format = arrow_format_for(col, use_large_str);
    c_spriv->name = col.name;
    cs->format = c_spriv->format.c_str();
    cs->name = c_spriv->name.c_str();
    cs->flags = (!force_non_nullable && (col.nullable || null_cnt > 0)) ? ARROW_FLAG_NULLABLE : 0;
    cs->n_children = static_cast<int64_t>(c_spriv->child_ptrs.size());
    cs->children = c_spriv->child_ptrs.empty() ? nullptr : c_spriv->child_ptrs.data();
    cs->release = release_arrow_schema;
    cs->private_data = c_spriv.release();

    ca->length = n_rows;
    ca->null_count = null_cnt;
    ca->offset = 0;
    ca->n_buffers = static_cast<int64_t>(c_apriv->buffers.size());
    ca->buffers = c_apriv->buffers.data();
    ca->n_children = static_cast<int64_t>(c_apriv->child_ptrs.size());
    ca->children = c_apriv->child_ptrs.empty() ? nullptr : c_apriv->child_ptrs.data();
    ca->release = release_arrow_array;
    ca->private_data = c_apriv.release();
}

template <typename OffT>
int32_t encode_german_col_impl(
    int64_t n_rows,
    const OffT* offsets,
    const char* bytes,
    const uint8_t* valid,
    const char* data_path,
    const char* blob_path,
    int64_t rg_size,
    char** out_zones_json) {
    try {
        std::vector<warpdb::GermanString> dgs(static_cast<size_t>(n_rows));
        std::vector<char> blob;
        if (n_rows > 0) {
            int64_t total_b = static_cast<int64_t>(offsets[n_rows] - offsets[0]);
            if (total_b > 0) blob.reserve(static_cast<size_t>(total_b));
        }
        for (int64_t i = 0; i < n_rows; ++i) {
            if (valid && valid[i] == 0) {
                dgs[static_cast<size_t>(i)] = warpdb::GermanString{};
                continue;
            }
            OffT s0 = offsets[i];
            OffT s1 = offsets[i + 1];
            size_t len = (s1 > s0) ? static_cast<size_t>(s1 - s0) : 0U;
            const char* p = bytes + s0;
            dgs[static_cast<size_t>(i)] = warpdb::gs_encode(std::string_view(p, len), blob);
        }
        warpdb::write_file_bytes_aligned(data_path, dgs.data(), dgs.size() * sizeof(warpdb::GermanString));
        warpdb::write_file_bytes_aligned(blob_path, blob.data(), blob.size());

        // Compute 4-byte prefix zone maps
        std::ostringstream zos;
        zos << "[";
        int64_t n_rg = (n_rows > 0) ? ((n_rows + rg_size - 1) / rg_size) : 0;
        for (int64_t g = 0; g < n_rg; ++g) {
            if (g > 0) zos << ",";
            int64_t lo = g * rg_size;
            int64_t hi = std::min(n_rows, lo + rg_size);
            bool any = false;
            uint32_t pmin = 0xFFFFFFFFU, pmax = 0;
            int64_t nulls = 0;
            for (int64_t i = lo; i < hi; ++i) {
                if (valid && valid[i] == 0) { ++nulls; continue; }
                uint32_t p = dgs[static_cast<size_t>(i)].prefix;
                if (!any) { pmin = pmax = p; any = true; }
                else { if (p < pmin) pmin = p; if (p > pmax) pmax = p; }
            }
            if (!any) zos << "[null,null," << nulls << "]";
            else zos << "[" << pmin << "," << pmax << "," << nulls << "]";
        }
        zos << "]";
        if (out_zones_json) *out_zones_json = dup_cstr(zos.str());
        clear_error();
        return 0;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return -1;
    }
}

}  // namespace

extern "C" {

warpdb_session_t* warpdb_open(
    const char* db_dir,
    const char* backend,
    const char* cache_dir,
    int32_t threads,
    int32_t persistent_workers) {
    try {
        clear_error();
        auto* s = new warpdb_session();
        s->impl = std::make_unique<warpdb::Session>(
            db_dir ? db_dir : "",
            backend ? backend : "",
            cache_dir ? cache_dir : "",
            threads,
            persistent_workers != 0);
        s->backend_buf = s->impl->default_backend();
        return s;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return nullptr;
    }
}

void warpdb_close(warpdb_session_t* sess) {
    delete sess;
}

int32_t warpdb_cancel(warpdb_session_t* sess) {
    if (!sess || !sess->impl) return -1;
    sess->impl->cancel();
    return 0;
}

int32_t warpdb_set_udf_policy(warpdb_session_t* sess, const char* policy) {
    if (!sess || !sess->impl || !policy) {
        set_error("Invalid session or policy");
        return -1;
    }
    try {
        clear_error();
        sess->impl->set_udf_policy(warpdb::parse_udf_policy(policy));
        return 0;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return -1;
    }
}

const char* warpdb_default_backend(warpdb_session_t* sess) {
    if (!sess || !sess->impl) return "";
    return sess->backend_buf.c_str();
}

int32_t warpdb_register_table(warpdb_session_t* sess, const char* name, const char* dir_path) {
    if (!sess || !sess->impl) { set_error("Null session"); return -1; }
    try {
        clear_error();
        sess->impl->register_table_dir(name ? name : "", dir_path ? dir_path : "");
        return 0;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return -1;
    }
}

int32_t warpdb_register_arrow(
    warpdb_session_t* sess,
    const char* name,
    struct ArrowSchema* schema,
    struct ArrowArray* array) {
    struct ArrowReleaseGuard {
        struct ArrowSchema* s;
        struct ArrowArray* a;
        ~ArrowReleaseGuard() {
            if (a && a->release) a->release(a);
            if (s && s->release) s->release(s);
        }
    } guard{schema, array};
    try {
        clear_error();
        if (!sess || !sess->impl || !name || !schema || !array) {
            set_error("Null argument to warpdb_register_arrow");
            return -1;
        }
        if (!schema->format || std::strcmp(schema->format, "+s") != 0) {
            set_error("warpdb_register_arrow expects a struct ArrowSchema ('+s')");
            return -1;
        }
        if (array->length < 0 || array->offset < 0) {
            set_error("Invalid ArrowArray length or offset");
            return -1;
        }
        if (schema->n_children < 0 || schema->n_children != array->n_children) {
            set_error("ArrowSchema and ArrowArray child count mismatch");
            return -1;
        }
        if (schema->n_children > 0 && (!schema->children || !array->children)) {
            set_error("ArrowSchema or ArrowArray missing children pointer");
            return -1;
        }

        warpdb::ResultTable rt;
        rt.num_rows = array->length;
        rt.columns.resize(static_cast<size_t>(schema->n_children));

        for (int64_t ci = 0; ci < schema->n_children; ++ci) {
            const struct ArrowSchema* cs = schema->children[ci];
            const struct ArrowArray* ca = array->children[ci];
            if (!cs || !ca || !cs->format) throw std::runtime_error("Invalid Arrow child column");
            if (ca->length < array->offset + rt.num_rows) throw std::runtime_error("Arrow child column length mismatch");
            import_arrow_column_recursive(
                cs, ca, array->offset, rt.num_rows, "c" + std::to_string(ci),
                rt.columns[static_cast<size_t>(ci)]);
        }

        sess->impl->register_arrow_table(name, rt);
        return 0;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return -1;
    }
}

int32_t warpdb_register_udf(
    warpdb_session_t* sess,
    const char* name,
    const char* args_json,
    const char* ret_type,
    const char* body,
    const char* helpers) {
    if (!sess || !sess->impl) { set_error("Null session"); return -1; }
    try {
        clear_error();
        std::vector<std::pair<std::string, warpdb::WarpType>> args;
        if (args_json && *args_json) {
            auto j = warpdb::parse_json(args_json);
            if (j.is_array()) {
                for (const auto& item : j.arr) {
                    if (item.is_array() && item.arr.size() >= 2) {
                        args.emplace_back(item.arr[0].sval, warpdb::sql_type_to_warp(item.arr[1].sval));
                    }
                }
            }
        }
        sess->impl->register_cpp_udf(
            name ? name : "",
            args,
            warpdb::sql_type_to_warp(ret_type ? ret_type : "DOUBLE"),
            body ? body : "",
            helpers ? helpers : "");
        return 0;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return -1;
    }
}

int32_t warpdb_register_udaf(
    warpdb_session_t* sess,
    const char* name,
    const char* args_json,
    const char* ret_type,
    const char* body,
    const char* helpers) {
    if (!sess || !sess->impl) { set_error("Null session"); return -1; }
    try {
        clear_error();
        std::vector<std::pair<std::string, warpdb::WarpType>> args;
        if (args_json && *args_json) {
            auto j = warpdb::parse_json(args_json);
            if (j.is_array()) {
                for (const auto& item : j.arr) {
                    if (item.is_array() && item.arr.size() >= 2) {
                        args.emplace_back(item.arr[0].sval, warpdb::sql_type_to_warp(item.arr[1].sval));
                    }
                }
            }
        }
        sess->impl->register_cpp_udaf(
            name ? name : "",
            args,
            warpdb::sql_type_to_warp(ret_type ? ret_type : "DOUBLE"),
            body ? body : "",
            helpers ? helpers : "");
        return 0;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return -1;
    }
}

warpdb_result_t* warpdb_execute(warpdb_session_t* sess, const char* sql, const char* options_json) {
    if (!sess || !sess->impl) { set_error("Null session"); return nullptr; }
    try {
        clear_error();
        warpdb::ExecOptions opts;
        if (options_json && *options_json) {
            auto j = warpdb::parse_json(options_json);
            if (j.is_object()) {
                if (j.has("backend") && j.at("backend").is_string()) opts.backend = j.at("backend").sval;
                if (j.has("use_cache") && j.at("use_cache").is_bool()) opts.use_cache = j.at("use_cache").bval;
                if (j.has("emit_facts") && j.at("emit_facts").is_bool()) opts.emit_facts = j.at("emit_facts").bval;
                if (j.has("threads") && j.at("threads").is_number()) opts.threads = static_cast<int32_t>(j.at("threads").as_int());
                if (j.has("use_worker") && j.at("use_worker").is_number()) opts.use_worker = static_cast<int32_t>(j.at("use_worker").as_int());
                if (j.has("params") && j.at("params").is_object()) {
                    for (const auto& kv : j.at("params").obj) {
                        int32_t pidx = static_cast<int32_t>(std::strtol(kv.first.c_str(), nullptr, 10));
                        warpdb::ParamValue pv;
                        const auto& v = kv.second;
                        if (v.is_null()) { pv.is_null = true; }
                        else if (v.is_bool()) { pv.dtype = warpdb::WarpType::BOOL; pv.ival = v.bval ? 1 : 0; }
                        else if (v.is_int()) { pv.dtype = warpdb::WarpType::INT64; pv.ival = v.ival; pv.dval = static_cast<double>(v.ival); }
                        else if (v.is_double()) { pv.dtype = warpdb::WarpType::FLOAT64; pv.dval = v.dval; pv.ival = static_cast<int64_t>(v.dval); }
                        else if (v.is_string()) { pv.dtype = warpdb::WarpType::GERMAN_STRING; pv.sval = v.sval; }
                        opts.params[pidx] = pv;
                    }
                }
            }
        }
        auto* r = new warpdb_result();
        r->impl = sess->impl->execute(sql ? sql : "", opts);
        r->stats_json = build_stats_json(r->impl.stats);
        return r;
    } catch (const warpdb::CompileError& cex) {
        set_error(cex.what(), cex.diagnostics_json);
        return nullptr;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return nullptr;
    }
}

int32_t warpdb_result_export_arrow(
    warpdb_result_t* res,
    struct ArrowSchema* out_schema,
    struct ArrowArray* out_array) {
    try {
        clear_error();
        if (!res || !out_schema || !out_array) { set_error("Null argument to warpdb_result_export_arrow"); return -1; }
        const auto& tbl = res->impl.table;
        int64_t n_rows = tbl.num_rows;
        size_t n_cols = tbl.columns.size();

        auto spriv = std::make_unique<ArrowSchemaPriv>();
        spriv->format = "+s";
        spriv->name = "";

        auto apriv = std::make_unique<ArrowArrayPriv>();
        apriv->buffers = {nullptr}; // struct array has 1 buffer (validity = null)

        for (size_t c = 0; c < n_cols; ++c) {
            const auto& col = tbl.columns[c];
            auto cs = std::make_unique<ArrowSchema>();
            auto ca = std::make_unique<ArrowArray>();
            export_arrow_column_recursive(col, n_rows, cs.get(), ca.get(), false);
            spriv->child_ptrs.push_back(cs.get());
            spriv->children.push_back(std::move(cs));
            apriv->child_ptrs.push_back(ca.get());
            apriv->children.push_back(std::move(ca));
        }

        std::memset(out_schema, 0, sizeof(ArrowSchema));
        out_schema->format = spriv->format.c_str();
        out_schema->name = spriv->name.c_str();
        out_schema->n_children = static_cast<int64_t>(n_cols);
        out_schema->children = spriv->child_ptrs.empty() ? nullptr : spriv->child_ptrs.data();
        out_schema->release = release_arrow_schema;
        out_schema->private_data = spriv.release();

        std::memset(out_array, 0, sizeof(ArrowArray));
        out_array->length = n_rows;
        out_array->null_count = 0;
        out_array->offset = 0;
        out_array->n_buffers = 1;
        out_array->buffers = apriv->buffers.data();
        out_array->n_children = static_cast<int64_t>(n_cols);
        out_array->children = apriv->child_ptrs.empty() ? nullptr : apriv->child_ptrs.data();
        out_array->release = release_arrow_array;
        out_array->private_data = apriv.release();

        return 0;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return -1;
    }
}

const char* warpdb_result_stats_json(warpdb_result_t* res) {
    if (!res) return "{}";
    return res->stats_json.c_str();
}

int64_t warpdb_result_num_rows(warpdb_result_t* res) {
    if (!res) return 0;
    return res->impl.table.num_rows;
}

void warpdb_result_free(warpdb_result_t* res) {
    delete res;
}

int64_t warpdb_compile_standalone(
    warpdb_session_t* sess,
    const char* sql,
    const char* out_bin_path,
    const char* backend,
    int32_t bake_table_paths) {
    if (!sess || !sess->impl) { set_error("Null session"); return -1; }
    try {
        clear_error();
        return sess->impl->compile_standalone(
            sql ? sql : "",
            out_bin_path ? out_bin_path : "",
            backend ? backend : "",
            bake_table_paths != 0);
    } catch (const warpdb::CompileError& cex) {
        set_error(cex.what(), cex.diagnostics_json);
        return -1;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return -1;
    }
}

char* warpdb_generate_cpp(warpdb_session_t* sess, const char* sql, int32_t bake_table_paths) {
    if (!sess || !sess->impl) { set_error("Null session"); return nullptr; }
    try {
        clear_error();
        std::string src = sess->impl->generate_cpp_for_sql(sql ? sql : "", bake_table_paths != 0);
        return dup_cstr(src);
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return nullptr;
    }
}

int32_t warpdb_diff_opt(
    warpdb_session_t* sess,
    const char* source_path,
    const char* run_args_json,
    char** out_msg) {
    if (!sess || !sess->impl) { set_error("Null session"); return -1; }
    try {
        clear_error();
        std::vector<std::string> args;
        if (run_args_json && *run_args_json) {
            auto j = warpdb::parse_json(run_args_json);
            if (j.is_array()) {
                for (const auto& it : j.arr) args.push_back(it.sval);
            }
        }
        auto [ok, msg] = sess->impl->verify_diff_opt(source_path ? source_path : "", args);
        if (out_msg) *out_msg = dup_cstr(msg);
        return ok ? 0 : 1;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        if (out_msg) *out_msg = dup_cstr(ex.what());
        return -1;
    }
}

int32_t warpdb_write_german_col(
    int64_t n_rows,
    const int32_t* offsets,
    const char* bytes,
    const uint8_t* valid,
    const char* data_path,
    const char* blob_path,
    int64_t row_group_size,
    char** out_zones_json) {
    return encode_german_col_impl<int32_t>(n_rows, offsets, bytes, valid, data_path, blob_path, row_group_size, out_zones_json);
}

int32_t warpdb_write_german_col64(
    int64_t n_rows,
    const int64_t* offsets,
    const char* bytes,
    const uint8_t* valid,
    const char* data_path,
    const char* blob_path,
    int64_t row_group_size,
    char** out_zones_json) {
    return encode_german_col_impl<int64_t>(n_rows, offsets, bytes, valid, data_path, blob_path, row_group_size, out_zones_json);
}

static std::string serialize_gs_zones_json(const std::vector<warpdb::ZoneMap>& zones) {
    std::ostringstream zos;
    zos << "[";
    for (size_t g = 0; g < zones.size(); ++g) {
        if (g) zos << ",";
        const auto& zm = zones[g];
        if (!zm.has_bounds) zos << "[null,null," << zm.null_count << "]";
        else zos << "[" << zm.min_prefix << "," << zm.max_prefix << "," << zm.null_count << "]";
    }
    zos << "]";
    return zos.str();
}

int32_t warpdb_write_str_lz4_col(
    int64_t n_rows,
    const int32_t* offsets,
    const char* bytes,
    const uint8_t* valid,
    const char* data_path,
    int64_t row_group_size,
    char** out_zones_json) {
    try {
        clear_error();
        auto zones = warpdb::write_str_lz4_from_offsets32(n_rows, offsets, bytes, valid, data_path ? data_path : "", row_group_size);
        if (out_zones_json) *out_zones_json = dup_cstr(serialize_gs_zones_json(zones));
        return 0;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return -1;
    }
}

int32_t warpdb_write_str_lz4_col64(
    int64_t n_rows,
    const int64_t* offsets,
    const char* bytes,
    const uint8_t* valid,
    const char* data_path,
    int64_t row_group_size,
    char** out_zones_json) {
    try {
        clear_error();
        auto zones = warpdb::write_str_lz4_from_offsets64(n_rows, offsets, bytes, valid, data_path ? data_path : "", row_group_size);
        if (out_zones_json) *out_zones_json = dup_cstr(serialize_gs_zones_json(zones));
        return 0;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return -1;
    }
}

int32_t warpdb_read_str_lz4_col(
    const char* data_path,
    int64_t n_rows,
    int64_t row_group_size,
    int64_t** out_offsets,
    char** out_bytes,
    int64_t* out_nbytes) {
    try {
        clear_error();
        std::vector<int64_t> offs;
        std::vector<char> chars;
        warpdb::read_str_lz4_to_offsets64(data_path ? data_path : "", n_rows, row_group_size, offs, chars);
        int64_t* ob = static_cast<int64_t*>(std::malloc(offs.size() * sizeof(int64_t)));
        char* cb = static_cast<char*>(std::malloc(std::max<size_t>(1, chars.size())));
        if (!ob || !cb) {
            std::free(ob);
            std::free(cb);
            throw std::bad_alloc();
        }
        if (!offs.empty()) std::memcpy(ob, offs.data(), offs.size() * sizeof(int64_t));
        if (!chars.empty()) std::memcpy(cb, chars.data(), chars.size());
        *out_offsets = ob;
        *out_bytes = cb;
        *out_nbytes = static_cast<int64_t>(chars.size());
        return 0;
    } catch (const std::exception& ex) {
        set_error(ex.what());
        return -1;
    }
}

void warpdb_free_buf(void* p) {
    std::free(p);
}

const char* warpdb_last_error(void) {
    return g_last_error.c_str();
}

const char* warpdb_last_diagnostics_json(void) {
    return g_last_diag_json.c_str();
}

void warpdb_free_string(char* s) {
    std::free(s);
}

}  // extern "C"
