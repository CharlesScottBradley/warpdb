#include "warpdb/adbc.h"
#include "warpdb/warpdb_c.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unistd.h>
#include <utility>
#include <vector>

#include "warpdb/json_mini.hpp"
#include "warpdb/parser.hpp"
#include "warpdb/types.hpp"
#include "warpdb/version.hpp"

namespace {

static constexpr int kMaxArrowSchemaDepth = 64;
static constexpr int64_t kMaxArrowSchemaChildren = 100000;
static constexpr size_t kMaxArrowMetadataBytes = 16ULL * 1024ULL * 1024ULL;
static constexpr int32_t kMaxArrowMetadataPairs = 65536;

std::atomic<uint64_t> g_adbc_tmp_seq{0};

void release_error_msg(struct AdbcError* error) {
    if (error && error->message) {
        std::free(error->message);
        error->message = nullptr;
        error->release = nullptr;
    }
}

void set_adbc_error(struct AdbcError* error, const std::string& msg) {
    if (!error) return;
    if (error->release) error->release(error);
    char* copy = static_cast<char*>(std::malloc(msg.size() + 1));
    if (copy) {
        std::memcpy(copy, msg.data(), msg.size());
        copy[msg.size()] = '\0';
    }
    error->message = copy;
    error->vendor_code = 0;
    std::memset(error->sqlstate, 0, sizeof(error->sqlstate));
    error->release = release_error_msg;
}

void set_not_impl(struct AdbcError* error, const char* fn_name) {
    set_adbc_error(error, std::string("WarpDB ADBC: ") + fn_name + " is not implemented");
}

int64_t checked_add_i64(int64_t a, int64_t b, const char* ctx) {
    __int128 sum = static_cast<__int128>(a) + static_cast<__int128>(b);
    if (sum < std::numeric_limits<int64_t>::min() || sum > std::numeric_limits<int64_t>::max()) {
        throw std::runtime_error(std::string("Integer overflow in ") + ctx);
    }
    return static_cast<int64_t>(sum);
}

int64_t checked_mul_i64(int64_t a, int64_t b, const char* ctx) {
    __int128 prod = static_cast<__int128>(a) * static_cast<__int128>(b);
    if (prod < std::numeric_limits<int64_t>::min() || prod > std::numeric_limits<int64_t>::max()) {
        throw std::runtime_error(std::string("Integer overflow in ") + ctx);
    }
    return static_cast<int64_t>(prod);
}

// -------------------------------------------------------------------------
// RAII ArrowSchema / ArrowArray ownership helpers
// -------------------------------------------------------------------------
struct ArrowSchemaDeleter {
    void operator()(ArrowSchema* s) const noexcept {
        if (s) {
            if (s->release) s->release(s);
            delete s;
        }
    }
};
using OwnedArrowSchema = std::unique_ptr<ArrowSchema, ArrowSchemaDeleter>;

struct ArrowArrayDeleter {
    void operator()(ArrowArray* a) const noexcept {
        if (a) {
            if (a->release) a->release(a);
            delete a;
        }
    }
};
using OwnedArrowArray = std::unique_ptr<ArrowArray, ArrowArrayDeleter>;

// -------------------------------------------------------------------------
// ArrowSchema deep-clone helper (bounds-checked metadata & cycle/depth safe)
// -------------------------------------------------------------------------
struct ClonedSchemaPriv {
    std::string format;
    std::string name;
    std::vector<char> metadata;
    std::vector<OwnedArrowSchema> children;
    std::vector<ArrowSchema*> child_ptrs;
    OwnedArrowSchema dict;
};

void release_cloned_schema(struct ArrowSchema* s) {
    if (!s || !s->release) return;
    if (s->children) {
        for (int64_t i = 0; i < s->n_children; ++i) {
            if (s->children[i] && s->children[i]->release) s->children[i]->release(s->children[i]);
        }
    }
    if (s->dictionary && s->dictionary->release) s->dictionary->release(s->dictionary);
    delete static_cast<ClonedSchemaPriv*>(s->private_data);
    s->private_data = nullptr;
    s->release = nullptr;
}

void clone_arrow_schema_impl(
    const struct ArrowSchema* src,
    struct ArrowSchema* dst,
    int depth,
    std::vector<const ArrowSchema*>& active) {
    std::memset(dst, 0, sizeof(*dst));
    if (!src || !src->release) return;
    if (depth > kMaxArrowSchemaDepth) {
        throw std::runtime_error("ArrowSchema nesting depth exceeds maximum (64)");
    }
    for (const ArrowSchema* p : active) {
        if (p == src) {
            throw std::runtime_error("Cyclic ArrowSchema detected");
        }
    }
    active.push_back(src);
    struct PopGuard {
        std::vector<const ArrowSchema*>& v;
        ~PopGuard() { v.pop_back(); }
    } pop_guard{active};

    if (src->n_children < 0 || src->n_children > kMaxArrowSchemaChildren) {
        throw std::runtime_error("Invalid ArrowSchema n_children");
    }
    if (src->n_children > 0 && !src->children) {
        throw std::runtime_error("Null ArrowSchema children pointer");
    }

    auto priv = std::make_unique<ClonedSchemaPriv>();
    priv->format = src->format ? src->format : "";
    priv->name = src->name ? src->name : "";
    if (src->metadata) {
        int32_t npairs = 0;
        std::memcpy(&npairs, src->metadata, 4);
        if (npairs < 0 || npairs > kMaxArrowMetadataPairs) {
            throw std::runtime_error("Invalid ArrowSchema metadata pair count");
        }
        size_t pos = 4;
        for (int32_t i = 0; i < npairs; ++i) {
            if (pos + 4 > kMaxArrowMetadataBytes) {
                throw std::runtime_error("ArrowSchema metadata exceeds size limit");
            }
            int32_t kl = 0;
            std::memcpy(&kl, src->metadata + pos, 4);
            pos += 4;
            if (kl < 0 || static_cast<size_t>(kl) > kMaxArrowMetadataBytes - pos) {
                throw std::runtime_error("Invalid ArrowSchema metadata key length");
            }
            pos += static_cast<size_t>(kl);

            if (pos + 4 > kMaxArrowMetadataBytes) {
                throw std::runtime_error("ArrowSchema metadata exceeds size limit");
            }
            int32_t vl = 0;
            std::memcpy(&vl, src->metadata + pos, 4);
            pos += 4;
            if (vl < 0 || static_cast<size_t>(vl) > kMaxArrowMetadataBytes - pos) {
                throw std::runtime_error("Invalid ArrowSchema metadata value length");
            }
            pos += static_cast<size_t>(vl);
        }
        priv->metadata.assign(src->metadata, src->metadata + pos);
    }

    if (src->n_children > 0) {
        priv->children.reserve(static_cast<size_t>(src->n_children));
        priv->child_ptrs.reserve(static_cast<size_t>(src->n_children));
        for (int64_t i = 0; i < src->n_children; ++i) {
            OwnedArrowSchema ch(new ArrowSchema{});
            clone_arrow_schema_impl(src->children[i], ch.get(), depth + 1, active);
            ArrowSchema* cp = ch.get();
            priv->children.push_back(std::move(ch));
            priv->child_ptrs.push_back(cp);
        }
    }
    if (src->dictionary) {
        priv->dict.reset(new ArrowSchema{});
        clone_arrow_schema_impl(src->dictionary, priv->dict.get(), depth + 1, active);
    }

    dst->format = priv->format.c_str();
    dst->name = src->name ? priv->name.c_str() : nullptr;
    dst->metadata = priv->metadata.empty() ? nullptr : priv->metadata.data();
    dst->flags = src->flags;
    dst->n_children = src->n_children;
    dst->children = priv->child_ptrs.empty() ? nullptr : priv->child_ptrs.data();
    dst->dictionary = priv->dict.get();
    dst->release = release_cloned_schema;
    dst->private_data = priv.release();
}

void clone_arrow_schema(const struct ArrowSchema* src, struct ArrowSchema* dst) {
    std::vector<const ArrowSchema*> active;
    active.reserve(16);
    clone_arrow_schema_impl(src, dst, 0, active);
}

// -------------------------------------------------------------------------
// Generic RAII Arrow C Data Interface builder (used for GetInfo & GetObjects)
// -------------------------------------------------------------------------
struct BuiltSchemaPriv {
    std::string format;
    std::string name;
    std::vector<OwnedArrowSchema> children;
    std::vector<ArrowSchema*> child_ptrs;
};

void release_built_schema(struct ArrowSchema* s) {
    if (!s || !s->release) return;
    if (s->children) {
        for (int64_t i = 0; i < s->n_children; ++i) {
            if (s->children[i] && s->children[i]->release) s->children[i]->release(s->children[i]);
        }
    }
    delete static_cast<BuiltSchemaPriv*>(s->private_data);
    s->private_data = nullptr;
    s->release = nullptr;
}

struct BuiltArrayPriv {
    std::vector<uint8_t> validity;
    std::vector<uint8_t> buf1;
    std::vector<uint8_t> buf2;
    std::vector<const void*> buffers;
    std::vector<OwnedArrowArray> children;
    std::vector<ArrowArray*> child_ptrs;
};

void release_built_array(struct ArrowArray* a) {
    if (!a || !a->release) return;
    if (a->children) {
        for (int64_t i = 0; i < a->n_children; ++i) {
            if (a->children[i] && a->children[i]->release) a->children[i]->release(a->children[i]);
        }
    }
    delete static_cast<BuiltArrayPriv*>(a->private_data);
    a->private_data = nullptr;
    a->release = nullptr;
}

OwnedArrowSchema make_schema_node(
    const std::string& format,
    const std::string& name,
    int64_t flags,
    std::vector<OwnedArrowSchema> children = {}) {
    OwnedArrowSchema s(new ArrowSchema{});
    auto priv = std::make_unique<BuiltSchemaPriv>();
    priv->format = format;
    priv->name = name;
    priv->child_ptrs.reserve(children.size());
    for (auto& ch : children) {
        priv->child_ptrs.push_back(ch.get());
    }
    priv->children = std::move(children);
    s->format = priv->format.c_str();
    s->name = priv->name.c_str();
    s->flags = flags;
    s->n_children = static_cast<int64_t>(priv->child_ptrs.size());
    s->children = priv->child_ptrs.empty() ? nullptr : priv->child_ptrs.data();
    s->release = release_built_schema;
    s->private_data = priv.release();
    return s;
}

OwnedArrowArray make_utf8_array(const std::vector<std::string>& vals, const std::vector<uint8_t>* valid_bits = nullptr) {
    OwnedArrowArray a(new ArrowArray{});
    auto priv = std::make_unique<BuiltArrayPriv>();
    int64_t n = static_cast<int64_t>(vals.size());
    int64_t null_cnt = 0;
    if (valid_bits && static_cast<int64_t>(valid_bits->size()) == n && n > 0) {
        priv->validity.assign(static_cast<size_t>((n + 7) / 8), 0);
        for (int64_t i = 0; i < n; ++i) {
            if ((*valid_bits)[static_cast<size_t>(i)]) {
                priv->validity[static_cast<size_t>(i >> 3)] |= static_cast<uint8_t>(1U << (i & 7));
            } else {
                ++null_cnt;
            }
        }
    }
    std::vector<int32_t> offs(static_cast<size_t>(n + 1), 0);
    size_t tot = 0;
    for (int64_t i = 0; i < n; ++i) {
        offs[static_cast<size_t>(i)] = static_cast<int32_t>(tot);
        if (!valid_bits || (*valid_bits)[static_cast<size_t>(i)]) {
            tot += vals[static_cast<size_t>(i)].size();
        }
    }
    offs[static_cast<size_t>(n)] = static_cast<int32_t>(tot);
    priv->buf1.resize(offs.size() * sizeof(int32_t));
    std::memcpy(priv->buf1.data(), offs.data(), priv->buf1.size());
    priv->buf2.resize(std::max<size_t>(1, tot), 0);
    size_t pos = 0;
    for (int64_t i = 0; i < n; ++i) {
        if (!valid_bits || (*valid_bits)[static_cast<size_t>(i)]) {
            const auto& s = vals[static_cast<size_t>(i)];
            if (!s.empty()) {
                std::memcpy(priv->buf2.data() + pos, s.data(), s.size());
                pos += s.size();
            }
        }
    }
    priv->buffers = {
        null_cnt > 0 ? priv->validity.data() : nullptr,
        priv->buf1.data(),
        priv->buf2.data(),
    };
    a->length = n;
    a->null_count = null_cnt;
    a->n_buffers = 3;
    a->buffers = priv->buffers.data();
    a->release = release_built_array;
    a->private_data = priv.release();
    return a;
}

template <typename T>
OwnedArrowArray make_prim_array(const std::vector<T>& vals, const std::vector<uint8_t>* valid_bits = nullptr) {
    OwnedArrowArray a(new ArrowArray{});
    auto priv = std::make_unique<BuiltArrayPriv>();
    int64_t n = static_cast<int64_t>(vals.size());
    int64_t null_cnt = 0;
    if (valid_bits && static_cast<int64_t>(valid_bits->size()) == n && n > 0) {
        priv->validity.assign(static_cast<size_t>((n + 7) / 8), 0);
        for (int64_t i = 0; i < n; ++i) {
            if ((*valid_bits)[static_cast<size_t>(i)]) {
                priv->validity[static_cast<size_t>(i >> 3)] |= static_cast<uint8_t>(1U << (i & 7));
            } else {
                ++null_cnt;
            }
        }
    }
    priv->buf1.resize(std::max<size_t>(sizeof(T), vals.size() * sizeof(T)), 0);
    if (!vals.empty()) std::memcpy(priv->buf1.data(), vals.data(), vals.size() * sizeof(T));
    priv->buffers = {
        null_cnt > 0 ? priv->validity.data() : nullptr,
        priv->buf1.data(),
    };
    a->length = n;
    a->null_count = null_cnt;
    a->n_buffers = 2;
    a->buffers = priv->buffers.data();
    a->release = release_built_array;
    a->private_data = priv.release();
    return a;
}

OwnedArrowArray make_bool_array(const std::vector<uint8_t>& vals, const std::vector<uint8_t>* valid_bits = nullptr) {
    OwnedArrowArray a(new ArrowArray{});
    auto priv = std::make_unique<BuiltArrayPriv>();
    int64_t n = static_cast<int64_t>(vals.size());
    int64_t null_cnt = 0;
    if (valid_bits && static_cast<int64_t>(valid_bits->size()) == n && n > 0) {
        priv->validity.assign(static_cast<size_t>((n + 7) / 8), 0);
        for (int64_t i = 0; i < n; ++i) {
            if ((*valid_bits)[static_cast<size_t>(i)]) {
                priv->validity[static_cast<size_t>(i >> 3)] |= static_cast<uint8_t>(1U << (i & 7));
            } else {
                ++null_cnt;
            }
        }
    }
    priv->buf1.assign(std::max<size_t>(1, static_cast<size_t>((n + 7) / 8)), 0);
    for (int64_t i = 0; i < n; ++i) {
        if (vals[static_cast<size_t>(i)]) {
            priv->buf1[static_cast<size_t>(i >> 3)] |= static_cast<uint8_t>(1U << (i & 7));
        }
    }
    priv->buffers = {
        null_cnt > 0 ? priv->validity.data() : nullptr,
        priv->buf1.data(),
    };
    a->length = n;
    a->null_count = null_cnt;
    a->n_buffers = 2;
    a->buffers = priv->buffers.data();
    a->release = release_built_array;
    a->private_data = priv.release();
    return a;
}

OwnedArrowArray make_all_null_prim(int64_t n, size_t elem_size) {
    OwnedArrowArray a(new ArrowArray{});
    auto priv = std::make_unique<BuiltArrayPriv>();
    priv->validity.assign(static_cast<size_t>((n + 7) / 8), 0);
    priv->buf1.assign(std::max<size_t>(elem_size, static_cast<size_t>(n) * elem_size), 0);
    priv->buffers = {
        n > 0 ? priv->validity.data() : nullptr,
        priv->buf1.data(),
    };
    a->length = n;
    a->null_count = n;
    a->n_buffers = 2;
    a->buffers = priv->buffers.data();
    a->release = release_built_array;
    a->private_data = priv.release();
    return a;
}

OwnedArrowArray make_all_null_utf8(int64_t n) {
    std::vector<std::string> empty_s(static_cast<size_t>(n));
    std::vector<uint8_t> zeros(static_cast<size_t>(n), 0);
    return make_utf8_array(empty_s, &zeros);
}

OwnedArrowArray make_all_null_bool(int64_t n) {
    std::vector<uint8_t> zeros(static_cast<size_t>(n), 0);
    return make_bool_array(zeros, &zeros);
}

OwnedArrowArray make_list_array(
    const std::vector<int32_t>& offs,
    OwnedArrowArray child,
    const std::vector<uint8_t>* valid_bits = nullptr) {
    OwnedArrowArray a(new ArrowArray{});
    auto priv = std::make_unique<BuiltArrayPriv>();
    int64_t n = offs.empty() ? 0 : static_cast<int64_t>(offs.size() - 1);
    int64_t null_cnt = 0;
    if (valid_bits && static_cast<int64_t>(valid_bits->size()) == n && n > 0) {
        priv->validity.assign(static_cast<size_t>((n + 7) / 8), 0);
        for (int64_t i = 0; i < n; ++i) {
            if ((*valid_bits)[static_cast<size_t>(i)]) {
                priv->validity[static_cast<size_t>(i >> 3)] |= static_cast<uint8_t>(1U << (i & 7));
            } else {
                ++null_cnt;
            }
        }
    }
    priv->buf1.resize(std::max<size_t>(sizeof(int32_t), offs.size() * sizeof(int32_t)), 0);
    if (!offs.empty()) std::memcpy(priv->buf1.data(), offs.data(), offs.size() * sizeof(int32_t));
    priv->buffers = {
        null_cnt > 0 ? priv->validity.data() : nullptr,
        priv->buf1.data(),
    };
    priv->child_ptrs.push_back(child.get());
    priv->children.push_back(std::move(child));
    a->length = n;
    a->null_count = null_cnt;
    a->n_buffers = 2;
    a->buffers = priv->buffers.data();
    a->n_children = 1;
    a->children = priv->child_ptrs.data();
    a->release = release_built_array;
    a->private_data = priv.release();
    return a;
}

OwnedArrowArray make_struct_array(
    int64_t n,
    std::vector<OwnedArrowArray> children,
    const std::vector<uint8_t>* valid_bits = nullptr) {
    OwnedArrowArray a(new ArrowArray{});
    auto priv = std::make_unique<BuiltArrayPriv>();
    int64_t null_cnt = 0;
    if (valid_bits && static_cast<int64_t>(valid_bits->size()) == n && n > 0) {
        priv->validity.assign(static_cast<size_t>((n + 7) / 8), 0);
        for (int64_t i = 0; i < n; ++i) {
            if ((*valid_bits)[static_cast<size_t>(i)]) {
                priv->validity[static_cast<size_t>(i >> 3)] |= static_cast<uint8_t>(1U << (i & 7));
            } else {
                ++null_cnt;
            }
        }
    }
    priv->buffers = {null_cnt > 0 ? priv->validity.data() : nullptr};
    priv->child_ptrs.reserve(children.size());
    for (auto& ch : children) {
        priv->child_ptrs.push_back(ch.get());
    }
    priv->children = std::move(children);
    a->length = n;
    a->null_count = null_cnt;
    a->n_buffers = 1;
    a->buffers = priv->buffers.data();
    a->n_children = static_cast<int64_t>(priv->child_ptrs.size());
    a->children = priv->child_ptrs.empty() ? nullptr : priv->child_ptrs.data();
    a->release = release_built_array;
    a->private_data = priv.release();
    return a;
}

// -------------------------------------------------------------------------
// Multi-batch ArrowArrayStream wrapper (zero-copy over warpdb_result_export_arrow)
// -------------------------------------------------------------------------
struct MultiBatchStreamPriv {
    ArrowSchema schema{};
    std::vector<ArrowArray> batches;
    std::string last_err;
    size_t next_idx = 0;

    ~MultiBatchStreamPriv() {
        for (auto& a : batches) {
            if (a.release) a.release(&a);
        }
        if (schema.release) schema.release(&schema);
    }
};

int multi_stream_get_schema(struct ArrowArrayStream* stream, struct ArrowSchema* out) {
    if (!stream || !stream->private_data || !out) return 22;
    auto* p = static_cast<MultiBatchStreamPriv*>(stream->private_data);
    try {
        clone_arrow_schema(&p->schema, out);
        return 0;
    } catch (const std::exception& ex) {
        p->last_err = ex.what();
        return 22;
    }
}

int multi_stream_get_next(struct ArrowArrayStream* stream, struct ArrowArray* out) {
    if (!stream || !stream->private_data || !out) return 22;
    auto* p = static_cast<MultiBatchStreamPriv*>(stream->private_data);
    std::memset(out, 0, sizeof(*out));
    while (p->next_idx < p->batches.size()) {
        ArrowArray& cur = p->batches[p->next_idx++];
        if (cur.release) {
            *out = cur;
            cur.release = nullptr;
            return 0;
        }
    }
    return 0;
}

const char* multi_stream_get_last_error(struct ArrowArrayStream* stream) {
    if (!stream || !stream->private_data) return nullptr;
    auto* p = static_cast<MultiBatchStreamPriv*>(stream->private_data);
    return p->last_err.empty() ? nullptr : p->last_err.c_str();
}

void multi_stream_release(struct ArrowArrayStream* stream) {
    if (!stream || !stream->release) return;
    auto* p = static_cast<MultiBatchStreamPriv*>(stream->private_data);
    delete p;
    stream->private_data = nullptr;
    stream->release = nullptr;
}

void init_multi_batch_stream(
    struct ArrowArrayStream* out,
    ArrowSchema&& schema,
    std::vector<ArrowArray>&& batches) {
    auto priv = std::make_unique<MultiBatchStreamPriv>();
    priv->schema = schema;
    schema.release = nullptr;
    priv->batches = std::move(batches);
    priv->next_idx = 0;
    out->get_schema = multi_stream_get_schema;
    out->get_next = multi_stream_get_next;
    out->get_last_error = multi_stream_get_last_error;
    out->release = multi_stream_release;
    out->private_data = priv.release();
}

void init_single_batch_stream(struct ArrowArrayStream* out, ArrowSchema&& schema, ArrowArray&& array) {
    std::vector<ArrowArray> v;
    v.push_back(array);
    array.release = nullptr;
    init_multi_batch_stream(out, std::move(schema), std::move(v));
}

// -------------------------------------------------------------------------
// Helper: execute SQL and return warpdb_result_t* or populate AdbcError
// -------------------------------------------------------------------------
warpdb_result_t* exec_sql_checked(
    warpdb_session_t* sess,
    const std::string& sql,
    const std::string& opts_json,
    struct AdbcError* error) {
    warpdb_result_t* res = warpdb_execute(sess, sql.c_str(), opts_json.empty() ? "{}" : opts_json.c_str());
    if (!res) {
        const char* em = warpdb_last_error();
        set_adbc_error(error, em && *em ? em : "WarpDB query execution failed");
    }
    return res;
}

// Try to parse a PostgreSQL dollar-quote delimiter ($tag$ or $$) starting at sql[pos] == '$'.
bool try_parse_dollar_tag(const std::string& sql, size_t pos, std::string& out_tag) {
    const size_t n = sql.size();
    if (pos >= n || sql[pos] != '$') return false;
    if (pos + 1 < n && sql[pos + 1] == '$') {
        out_tag = "$$";
        return true;
    }
    if (pos + 1 < n && (std::isalpha(static_cast<unsigned char>(sql[pos + 1])) || sql[pos + 1] == '_')) {
        size_t j = pos + 2;
        while (j < n && (std::isalnum(static_cast<unsigned char>(sql[j])) || sql[j] == '_')) {
            ++j;
        }
        if (j < n && sql[j] == '$') {
            out_tag = sql.substr(pos, j - pos + 1);
            return true;
        }
    }
    return false;
}

// Convert `?` positional placeholders (outside quotes, tagged dollar-quotes, and SQL comments) to `$1, $2, ...`
// Also computes the highest positional parameter index referenced (`?` or `$N`).
std::string rewrite_qmark_params(const std::string& sql, int32_t* out_max_param = nullptr) {
    std::string out;
    out.reserve(sql.size() + 16);
    bool in_sq = false, in_dq = false;
    std::string dollar_tag;
    int32_t comment_depth = 0;
    int32_t pnum = 0;
    int32_t max_p = 0;
    const size_t n = sql.size();
    for (size_t i = 0; i < n; ++i) {
        char c = sql[i];
        if (comment_depth > 0) {
            if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
                ++comment_depth;
                out += "/*";
                ++i;
            } else if (c == '*' && i + 1 < n && sql[i + 1] == '/') {
                --comment_depth;
                out += "*/";
                ++i;
            } else {
                out.push_back(c);
            }
            continue;
        }
        if (!dollar_tag.empty()) {
            if (c == '$' && i + dollar_tag.size() <= n && sql.compare(i, dollar_tag.size(), dollar_tag) == 0) {
                out += dollar_tag;
                i += dollar_tag.size() - 1;
                dollar_tag.clear();
            } else {
                out.push_back(c);
            }
            continue;
        }
        if (in_sq) {
            out.push_back(c);
            if (c == '\'') {
                if (i + 1 < n && sql[i + 1] == '\'') {
                    out.push_back('\'');
                    ++i;
                } else {
                    in_sq = false;
                }
            }
            continue;
        }
        if (in_dq) {
            out.push_back(c);
            if (c == '"') {
                if (i + 1 < n && sql[i + 1] == '"') {
                    out.push_back('"');
                    ++i;
                } else {
                    in_dq = false;
                }
            }
            continue;
        }
        if (c == '-' && i + 1 < n && sql[i + 1] == '-') {
            size_t nl = sql.find('\n', i);
            if (nl == std::string::npos) {
                out.append(sql, i, n - i);
                break;
            }
            out.append(sql, i, nl - i + 1);
            i = nl;
            continue;
        }
        if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
            comment_depth = 1;
            out += "/*";
            ++i;
            continue;
        }
        if (c == '$') {
            std::string tag;
            if (try_parse_dollar_tag(sql, i, tag)) {
                out += tag;
                i += tag.size() - 1;
                dollar_tag = std::move(tag);
                continue;
            }
            if (i + 1 < n && std::isdigit(static_cast<unsigned char>(sql[i + 1]))) {
                size_t j = i + 1;
                int64_t val = 0;
                while (j < n && std::isdigit(static_cast<unsigned char>(sql[j]))) {
                    if (val < 1000000) val = val * 10 + (sql[j] - '0');
                    ++j;
                }
                if (val > max_p && val <= 1000000) max_p = static_cast<int32_t>(val);
                out.append(sql, i, j - i);
                i = j - 1;
                continue;
            }
            out.push_back(c);
            continue;
        }
        if (c == '\'') {
            in_sq = true;
            out.push_back(c);
        } else if (c == '"') {
            in_dq = true;
            out.push_back(c);
        } else if (c == '?') {
            ++pnum;
            if (pnum > max_p) max_p = pnum;
            out.push_back('$');
            out += std::to_string(pnum);
        } else {
            out.push_back(c);
        }
    }
    if (out_max_param) *out_max_param = max_p;
    return out;
}

bool match_sql_like(std::string_view text, const char* pat) {
    if (!pat) return true;
    std::string_view p(pat);
    size_t ti = 0, pi = 0, star_p = std::string_view::npos, star_t = 0;
    while (ti < text.size()) {
        if (pi < p.size() && (p[pi] == '_' || std::tolower(static_cast<unsigned char>(p[pi])) == std::tolower(static_cast<unsigned char>(text[ti])))) {
            ++ti; ++pi;
        } else if (pi < p.size() && p[pi] == '%') {
            star_p = pi++;
            star_t = ti;
        } else if (star_p != std::string_view::npos) {
            pi = star_p + 1;
            ti = ++star_t;
        } else {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == '%') ++pi;
    return pi == p.size();
}

std::string quote_sql_ident(const std::string& name) {
    std::string out = "\"";
    for (char c : name) {
        if (c == '"') out += "\"\"";
        else out.push_back(c);
    }
    out.push_back('"');
    return out;
}

bool parse_strict_i32(std::string_view sv, int32_t& out) {
    if (sv.empty()) return false;
    size_t i = 0;
    bool neg = false;
    if (sv[0] == '-') { neg = true; i = 1; }
    if (i >= sv.size()) return false;
    int64_t acc = 0;
    for (; i < sv.size(); ++i) {
        char c = sv[i];
        if (c < '0' || c > '9') return false;
        acc = acc * 10 + (c - '0');
        if (acc > 2147483648LL) return false;
    }
    int64_t val = neg ? -acc : acc;
    if (val < std::numeric_limits<int32_t>::min() || val > std::numeric_limits<int32_t>::max()) return false;
    out = static_cast<int32_t>(val);
    return true;
}

void parse_arrow_decimal_fmt(std::string_view fmt, int32_t& out_prec, int32_t& out_scale) {
    if (fmt.size() < 5 || fmt[0] != 'd' || fmt[1] != ':') {
        throw std::runtime_error("Invalid Arrow decimal format: " + std::string(fmt));
    }
    std::string_view body = fmt.substr(2);
    size_t c1 = body.find(',');
    if (c1 == std::string_view::npos) {
        throw std::runtime_error("Invalid Arrow decimal format: " + std::string(fmt));
    }
    std::string_view p_sv = body.substr(0, c1);
    std::string_view rest = body.substr(c1 + 1);
    size_t c2 = rest.find(',');
    std::string_view s_sv = (c2 == std::string_view::npos) ? rest : rest.substr(0, c2);
    int32_t p = 0, s = 0, bw = 128;
    if (!parse_strict_i32(p_sv, p) || !parse_strict_i32(s_sv, s)) {
        throw std::runtime_error("Invalid Arrow decimal precision/scale: " + std::string(fmt));
    }
    if (c2 != std::string_view::npos) {
        std::string_view bw_sv = rest.substr(c2 + 1);
        if (bw_sv.contains(',') || !parse_strict_i32(bw_sv, bw)) {
            throw std::runtime_error("Invalid Arrow decimal bitwidth: " + std::string(fmt));
        }
        if (bw != 128) {
            throw std::runtime_error("Unsupported Arrow decimal bitwidth " + std::to_string(bw) + " (only 128-bit DECIMAL is supported)");
        }
    }
    if (p < 1 || p > 38 || s < 0 || s > p) {
        throw std::runtime_error("Unsupported Arrow decimal precision/scale: " + std::string(fmt));
    }
    out_prec = p;
    out_scale = s;
}

std::string hex_encode(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[(data[i] >> 4) & 0x0FU];
        out[i * 2 + 1] = kHex[data[i] & 0x0FU];
    }
    return out;
}

// Extract row `r` of a bound Arrow struct batch into WarpDB options_json `{"params": {"1": ..., ...}}`
// Honors BOTH parent `array.offset` AND child `ca->offset` with strict bounds checks and typed temporal/decimal/float encoding.
std::string arrow_row_to_params_json(const ArrowSchema& schema, const ArrowArray& array, int64_t r) {
    if (array.length < 0 || array.offset < 0 || r < 0 || r >= array.length) {
        throw std::runtime_error("Bound ArrowArray row index out of bounds");
    }
    if (schema.n_children < 0 || array.n_children < 0 || schema.n_children != array.n_children) {
        throw std::runtime_error("Bound ArrowSchema and ArrowArray child count mismatch");
    }
    if (schema.n_children > 0 && (!schema.children || !array.children)) {
        throw std::runtime_error("Bound ArrowSchema or ArrowArray missing children pointer");
    }

    int64_t parent_idx = checked_add_i64(array.offset, r, "ADBC bound parent row index");
    bool parent_null = false;
    if (array.n_buffers >= 1 && array.buffers && array.buffers[0] && array.null_count != 0) {
        const auto* pbm = static_cast<const uint8_t*>(array.buffers[0]);
        if (((pbm[static_cast<size_t>(parent_idx >> 3)] >> (parent_idx & 7)) & 1U) == 0U) {
            parent_null = true;
        }
    }

    std::ostringstream oss;
    oss << "{\"params\":{";
    for (int64_t c = 0; c < schema.n_children; ++c) {
        if (c > 0) oss << ",";
        oss << "\"" << (c + 1) << "\":";
        const ArrowSchema* cs = schema.children[c];
        const ArrowArray* ca = array.children[c];
        if (!cs || !ca || !cs->format) {
            throw std::runtime_error("Invalid bound Arrow child column at index " + std::to_string(c));
        }
        if (ca->length < 0 || ca->offset < 0 || ca->n_buffers < 0 || (ca->n_buffers > 0 && !ca->buffers)) {
            throw std::runtime_error("Invalid bound Arrow child array metadata at index " + std::to_string(c));
        }
        if (parent_idx >= ca->length) {
            throw std::runtime_error("Bound Arrow child array shorter than parent slice at column " + std::to_string(c));
        }
        int64_t idx = checked_add_i64(ca->offset, parent_idx, "ADBC bound child element index");

        bool is_null = parent_null;
        if (!is_null && ca->n_buffers >= 1 && ca->buffers && ca->buffers[0] && ca->null_count != 0) {
            const auto* bm = static_cast<const uint8_t*>(ca->buffers[0]);
            if (((bm[static_cast<size_t>(idx >> 3)] >> (idx & 7)) & 1U) == 0U) is_null = true;
        }
        std::string_view fmt(cs->format);
        if (is_null || fmt == "n") {
            oss << "null";
            continue;
        }

        auto require_buf = [&](int64_t bi) -> const void* {
            if (ca->n_buffers <= bi || !ca->buffers || !ca->buffers[bi]) {
                throw std::runtime_error("Bound Arrow array missing buffer " + std::to_string(bi) + " for format '" + std::string(fmt) + "'");
            }
            return ca->buffers[bi];
        };

        if (fmt == "b") {
            const auto* bm = static_cast<const uint8_t*>(require_buf(1));
            bool v = ((bm[static_cast<size_t>(idx >> 3)] >> (idx & 7)) & 1U) != 0U;
            oss << (v ? "true" : "false");
        } else if (fmt == "c") {
            oss << static_cast<int>(static_cast<const int8_t*>(require_buf(1))[idx]);
        } else if (fmt == "s") {
            oss << static_cast<int>(static_cast<const int16_t*>(require_buf(1))[idx]);
        } else if (fmt == "i") {
            oss << static_cast<const int32_t*>(require_buf(1))[idx];
        } else if (fmt == "l") {
            oss << static_cast<long long>(static_cast<const int64_t*>(require_buf(1))[idx]);
        } else if (fmt == "C") {
            oss << static_cast<unsigned>(static_cast<const uint8_t*>(require_buf(1))[idx]);
        } else if (fmt == "S") {
            oss << static_cast<unsigned>(static_cast<const uint16_t*>(require_buf(1))[idx]);
        } else if (fmt == "I") {
            oss << static_cast<const uint32_t*>(require_buf(1))[idx];
        } else if (fmt == "L") {
            uint64_t uv = static_cast<const uint64_t*>(require_buf(1))[idx];
            if (uv > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                throw std::runtime_error("Bound UINT64 parameter exceeds signed INT64 range");
            }
            oss << static_cast<long long>(uv);
        } else if (fmt == "f" || fmt == "g") {
            double dv = (fmt == "f")
                            ? static_cast<double>(static_cast<const float*>(require_buf(1))[idx])
                            : static_cast<const double*>(require_buf(1))[idx];
            if (std::isnan(dv)) {
                oss << "{\"__warp_type__\":\"float64\",\"v\":\"nan\"}";
            } else if (std::isinf(dv)) {
                oss << "{\"__warp_type__\":\"float64\",\"v\":\"" << (dv < 0 ? "-inf" : "inf") << "\"}";
            } else {
                char b[64];
                std::snprintf(b, sizeof(b), (fmt == "f") ? "%.9g" : "%.17g", dv);
                oss << b;
            }
        } else if (fmt == "tdD") {
            int32_t days = static_cast<const int32_t*>(require_buf(1))[idx];
            oss << "{\"__warp_type__\":\"date32\",\"v\":" << days << "}";
        } else if (fmt == "tdm") {
            int64_t ms = static_cast<const int64_t*>(require_buf(1))[idx];
            int64_t days = ms / 86400000LL;
            if (ms < 0 && (ms % 86400000LL) != 0) --days;
            if (days < std::numeric_limits<int32_t>::min() || days > std::numeric_limits<int32_t>::max()) {
                throw std::runtime_error("Bound DATE64 parameter out of DATE32 range");
            }
            oss << "{\"__warp_type__\":\"date32\",\"v\":" << days << "}";
        } else if (fmt.size() >= 4 && fmt[0] == 't' && fmt[1] == 's' && fmt[3] == ':') {
            char unit = fmt[2];
            bool has_tz = fmt.size() > 4;
            int64_t raw = static_cast<const int64_t*>(require_buf(1))[idx];
            int64_t us = 0;
            if (unit == 'u') us = raw;
            else if (unit == 's') us = checked_mul_i64(raw, 1000000LL, "ADBC timestamp(s) param");
            else if (unit == 'm') us = checked_mul_i64(raw, 1000LL, "ADBC timestamp(ms) param");
            else if (unit == 'n') us = raw / 1000LL;
            else throw std::runtime_error("Unsupported Arrow timestamp unit: " + std::string(fmt));
            oss << "{\"__warp_type__\":\"" << (has_tz ? "timestamptz" : "timestamp") << "\",\"v\":" << static_cast<long long>(us) << "}";
        } else if (fmt.size() == 3 && fmt[0] == 't' && fmt[1] == 't') {
            char unit = fmt[2];
            int64_t us = 0;
            if (unit == 'u') us = static_cast<const int64_t*>(require_buf(1))[idx];
            else if (unit == 'n') us = static_cast<const int64_t*>(require_buf(1))[idx] / 1000LL;
            else if (unit == 's') us = static_cast<int64_t>(static_cast<const int32_t*>(require_buf(1))[idx]) * 1000000LL;
            else if (unit == 'm') us = static_cast<int64_t>(static_cast<const int32_t*>(require_buf(1))[idx]) * 1000LL;
            else throw std::runtime_error("Unsupported Arrow time unit: " + std::string(fmt));
            oss << "{\"__warp_type__\":\"time\",\"v\":" << static_cast<long long>(us) << "}";
        } else if (fmt.size() >= 5 && fmt[0] == 'd' && fmt[1] == ':') {
            int32_t prec = 18, scale = 0;
            parse_arrow_decimal_fmt(fmt, prec, scale);
            const auto* raw_bytes = static_cast<const uint8_t*>(require_buf(1));
            __int128 raw = 0;
            std::memcpy(&raw, raw_bytes + static_cast<size_t>(idx) * 16, 16);
            std::string ds = warpdb::format_decimal_i128(raw, scale);
            oss << "{\"__warp_type__\":\"decimal\",\"v\":" << warpdb::json_escape(ds)
                << ",\"precision\":" << prec << ",\"scale\":" << scale << "}";
        } else if (fmt == "u") {
            const auto* offs = static_cast<const int32_t*>(require_buf(1));
            if (ca->n_buffers < 3) throw std::runtime_error("Bound Arrow string missing data buffer");
            const auto* chars = static_cast<const char*>(ca->buffers[2]);
            int32_t o0 = offs[idx], o1 = offs[idx + 1];
            if (o0 < 0 || o1 < o0) throw std::runtime_error("Bound Arrow string offsets invalid");
            size_t ln = static_cast<size_t>(static_cast<int64_t>(o1) - static_cast<int64_t>(o0));
            if (ln > 0 && !chars) throw std::runtime_error("Bound Arrow string data buffer null");
            std::string sv = (ln > 0) ? std::string(chars + o0, ln) : std::string();
            oss << warpdb::json_escape(sv);
        } else if (fmt == "U") {
            const auto* offs = static_cast<const int64_t*>(require_buf(1));
            if (ca->n_buffers < 3) throw std::runtime_error("Bound Arrow large_string missing data buffer");
            const auto* chars = static_cast<const char*>(ca->buffers[2]);
            int64_t o0 = offs[idx], o1 = offs[idx + 1];
            if (o0 < 0 || o1 < o0) throw std::runtime_error("Bound Arrow large_string offsets invalid");
            uint64_t uln = static_cast<uint64_t>(o1) - static_cast<uint64_t>(o0);
            if (uln > std::numeric_limits<uint32_t>::max()) throw std::runtime_error("Bound Arrow large_string exceeds 4GB limit");
            size_t ln = static_cast<size_t>(uln);
            if (ln > 0 && !chars) throw std::runtime_error("Bound Arrow large_string data buffer null");
            std::string sv = (ln > 0) ? std::string(chars + o0, ln) : std::string();
            oss << warpdb::json_escape(sv);
        } else if (fmt == "z" || fmt == "Z") {
            if (ca->n_buffers < 3) throw std::runtime_error("Bound Arrow binary missing data buffer");
            const auto* bytes = static_cast<const uint8_t*>(ca->buffers[2]);
            int64_t o0 = 0, o1 = 0;
            if (fmt == "z") {
                const auto* offs = static_cast<const int32_t*>(require_buf(1));
                o0 = offs[idx]; o1 = offs[idx + 1];
            } else {
                const auto* offs = static_cast<const int64_t*>(require_buf(1));
                o0 = offs[idx]; o1 = offs[idx + 1];
            }
            if (o0 < 0 || o1 < o0) throw std::runtime_error("Bound Arrow binary offsets invalid");
            uint64_t uln = static_cast<uint64_t>(o1) - static_cast<uint64_t>(o0);
            if (uln > std::numeric_limits<uint32_t>::max()) throw std::runtime_error("Bound Arrow binary exceeds 4GB limit");
            size_t ln = static_cast<size_t>(uln);
            if (ln > 0 && !bytes) throw std::runtime_error("Bound Arrow binary data buffer null");
            oss << "{\"__warp_type__\":\"bytes\",\"hex\":\"" << (ln > 0 ? hex_encode(bytes + o0, ln) : std::string()) << "\"}";
        } else {
            throw std::runtime_error("Unsupported bound Arrow parameter format: " + std::string(fmt));
        }
    }
    oss << "}}";
    return oss.str();
}

std::string arrow_fmt_to_sql_type_name(std::string_view fmt) {
    if (fmt == "b") return "BOOLEAN";
    if (fmt == "c") return "TINYINT";
    if (fmt == "s") return "SMALLINT";
    if (fmt == "i") return "INTEGER";
    if (fmt == "l") return "BIGINT";
    if (fmt == "f") return "FLOAT";
    if (fmt == "g") return "DOUBLE";
    if (fmt == "u" || fmt == "U") return "VARCHAR";
    if (fmt == "tdD" || fmt == "tdm") return "DATE";
    if (fmt.size() >= 4 && fmt[0] == 't' && fmt[1] == 's') return (fmt.size() > 4) ? "TIMESTAMPTZ" : "TIMESTAMP";
    if (fmt.size() == 3 && fmt[0] == 't' && fmt[1] == 't') return "TIME";
    if (fmt.size() >= 2 && fmt[0] == 'd' && fmt[1] == ':') return "DECIMAL";
    if (fmt == "+l" || fmt == "+L") return "LIST";
    if (fmt == "+s") return "STRUCT";
    if (fmt == "+m") return "MAP";
    return std::string(fmt);
}

// -------------------------------------------------------------------------
// Core ADBC Objects: Refcounted Database, Connection, Statement
// -------------------------------------------------------------------------
struct WarpAdbcDatabase {
    std::string db_dir;
    std::string backend;
    std::string cache_dir;
    std::string udf_policy;
    std::unordered_map<std::string, std::string> options;
    int32_t threads = 0;
    int32_t allow_local_io = 1;
    bool owns_tmp_dir = false;
    bool initialized = false;

    ~WarpAdbcDatabase() {
        if (owns_tmp_dir && !db_dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(db_dir, ec);
        }
    }
};

struct WarpAdbcDatabaseHandle {
    std::shared_ptr<WarpAdbcDatabase> db;
};

struct SharedAdbcSession {
    std::mutex cancel_mu;
    warpdb_session_t* sess = nullptr;

    void cancel() {
        std::lock_guard<std::mutex> lk(cancel_mu);
        if (sess) warpdb_cancel(sess);
    }

    void close() {
        warpdb_session_t* to_close = nullptr;
        {
            std::lock_guard<std::mutex> lk(cancel_mu);
            to_close = sess;
            sess = nullptr;
        }
        if (to_close) warpdb_close(to_close);
    }

    ~SharedAdbcSession() { close(); }
};

struct WarpAdbcConnection {
    std::shared_ptr<WarpAdbcDatabase> db;
    std::shared_ptr<SharedAdbcSession> shared_sess;
    std::mutex mu;
    std::mutex sess_slot_mu;
    std::unordered_map<std::string, std::string> options;
    warpdb_session_t* sess = nullptr;
    bool autocommit = true;
    bool in_tx = false;
};

struct BoundBatch {
    ArrowSchema schema{};
    ArrowArray array{};

    ~BoundBatch() {
        if (array.release) array.release(&array);
        if (schema.release) schema.release(&schema);
    }
    BoundBatch() = default;
    BoundBatch(BoundBatch&& o) noexcept : schema(o.schema), array(o.array) {
        o.schema.release = nullptr;
        o.array.release = nullptr;
    }
    BoundBatch(const BoundBatch&) = delete;
    BoundBatch& operator=(const BoundBatch&) = delete;
};

struct WarpAdbcStatement {
    std::shared_ptr<SharedAdbcSession> shared_sess;
    std::string sql;
    std::string ingest_target;
    std::string ingest_mode = ADBC_INGEST_OPTION_MODE_CREATE;
    std::unordered_map<std::string, std::string> options;
    std::vector<BoundBatch> bound_batches;
    WarpAdbcConnection* conn = nullptr;
    std::mutex cancel_mu;
    bool prepared = false;
};

bool parse_bool_opt_ci(const std::string& v, bool& out_val) {
    std::string lo = warpdb::to_lower(v);
    if (lo == "true" || lo == "1") {
        out_val = true;
        return true;
    }
    if (lo == "false" || lo == "0") {
        out_val = false;
        return true;
    }
    return false;
}

// -------------------------------------------------------------------------
// Database methods
// -------------------------------------------------------------------------
AdbcStatusCode warp_db_new(struct AdbcDatabase* database, struct AdbcError* error) {
    if (!database) { set_adbc_error(error, "Null AdbcDatabase"); return ADBC_STATUS_INVALID_ARGUMENT; }
    auto* h = new WarpAdbcDatabaseHandle{std::make_shared<WarpAdbcDatabase>()};
    database->private_data = h;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_db_set_option(
    struct AdbcDatabase* database,
    const char* key,
    const char* value,
    struct AdbcError* error) {
    if (!database || !database->private_data || !key) {
        set_adbc_error(error, "Invalid database option call");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* db = static_cast<WarpAdbcDatabaseHandle*>(database->private_data)->db.get();
    std::string k(key);
    std::string v = value ? std::string(value) : "";
    if (k == "path" || k == "uri") {
        if (v == ":memory:") db->db_dir.clear();
        else db->db_dir = v;
    } else if (k == "backend") {
        db->backend = v;
    } else if (k == "cache_dir") {
        db->cache_dir = v;
    } else if (k == "udf_policy") {
        db->udf_policy = v;
    } else if (k == "threads") {
        db->threads = static_cast<int32_t>(std::strtol(v.c_str(), nullptr, 10));
    } else if (k == "allow_local_io") {
        bool bval = true;
        if (!parse_bool_opt_ci(v, bval)) {
            set_adbc_error(error, "Invalid allow_local_io option value: " + v);
            return ADBC_STATUS_INVALID_ARGUMENT;
        }
        db->allow_local_io = bval ? 1 : 0;
    } else {
        set_adbc_error(error, "Unsupported database option: " + k);
        return ADBC_STATUS_NOT_IMPLEMENTED;
    }
    db->options[k] = v;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_db_init(struct AdbcDatabase* database, struct AdbcError* error) {
    if (!database || !database->private_data) {
        set_adbc_error(error, "Uninitialized AdbcDatabase");
        return ADBC_STATUS_INVALID_STATE;
    }
    auto* db = static_cast<WarpAdbcDatabaseHandle*>(database->private_data)->db.get();
    if (db->db_dir.empty()) {
        const char* env_tmp = std::getenv("TMPDIR");
        std::string base = (env_tmp && *env_tmp) ? std::string(env_tmp) : std::string("/tmp");
        while (base.size() > 1 && base.back() == '/') base.pop_back();
        std::string tmpl_str = base + "/warpdb_adbc_XXXXXX";
        std::vector<char> tmpl(tmpl_str.begin(), tmpl_str.end());
        tmpl.push_back('\0');
        char* d = ::mkdtemp(tmpl.data());
        if (!d) {
            set_adbc_error(error, "Failed to create private temporary directory for ADBC database");
            return ADBC_STATUS_INTERNAL;
        }
        db->db_dir = d;
        db->owns_tmp_dir = true;
    }
    std::error_code ec;
    std::filesystem::create_directories(db->db_dir, ec);
    if (db->cache_dir.empty()) db->cache_dir = db->db_dir + "/_cache";
    std::filesystem::create_directories(db->cache_dir, ec);

    // Validate database config & udf_policy upfront using a short probe session
    warpdb_session_t* probe = warpdb_open(db->db_dir.c_str(), db->backend.c_str(), db->cache_dir.c_str(), db->threads, 0);
    if (!probe) {
        const char* em = warpdb_last_error();
        set_adbc_error(error, em && *em ? em : "Failed to open WarpDB session");
        return ADBC_STATUS_INTERNAL;
    }
    if (!db->udf_policy.empty()) {
        if (warpdb_set_udf_policy(probe, db->udf_policy.c_str()) != 0) {
            std::string em = warpdb_last_error() ? warpdb_last_error() : "Invalid udf_policy";
            warpdb_close(probe);
            set_adbc_error(error, em);
            return ADBC_STATUS_INVALID_ARGUMENT;
        }
    }
    warpdb_set_allow_local_io(probe, db->allow_local_io);
    warpdb_close(probe);
    db->initialized = true;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_db_release(struct AdbcDatabase* database, struct AdbcError* error) {
    (void)error;
    if (!database || !database->private_data) return ADBC_STATUS_OK;
    auto* h = static_cast<WarpAdbcDatabaseHandle*>(database->private_data);
    delete h;  // Decrements refcount; tmp dir removed only when last Connection also releases
    database->private_data = nullptr;
    return ADBC_STATUS_OK;
}

// -------------------------------------------------------------------------
// Connection methods
// -------------------------------------------------------------------------
AdbcStatusCode warp_conn_new(struct AdbcConnection* connection, struct AdbcError* error) {
    if (!connection) { set_adbc_error(error, "Null AdbcConnection"); return ADBC_STATUS_INVALID_ARGUMENT; }
    connection->private_data = new WarpAdbcConnection();
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_conn_set_option(
    struct AdbcConnection* connection,
    const char* key,
    const char* value,
    struct AdbcError* error) {
    if (!connection || !connection->private_data || !key) {
        set_adbc_error(error, "Invalid connection option call");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    std::lock_guard<std::mutex> lk(c->mu);
    std::string k(key);
    std::string v = value ? std::string(value) : "";
    if (k == ADBC_CONNECTION_OPTION_AUTOCOMMIT) {
        bool enable = true;
        if (!parse_bool_opt_ci(v, enable)) {
            set_adbc_error(error, "Invalid autocommit option value: " + v);
            return ADBC_STATUS_INVALID_ARGUMENT;
        }
        if (c->sess) {
            if (!enable && !c->in_tx) {
                warpdb_result_t* r = exec_sql_checked(c->sess, "BEGIN", "{}", error);
                if (!r) return ADBC_STATUS_INTERNAL;
                warpdb_result_free(r);
                c->in_tx = true;
            } else if (enable && c->in_tx) {
                warpdb_result_t* r = exec_sql_checked(c->sess, "COMMIT", "{}", error);
                if (!r) return ADBC_STATUS_INTERNAL;
                warpdb_result_free(r);
                c->in_tx = false;
            }
        }
        c->autocommit = enable;
        c->options[k] = enable ? ADBC_OPTION_VALUE_ENABLED : ADBC_OPTION_VALUE_DISABLED;
        return ADBC_STATUS_OK;
    }
    set_adbc_error(error, "Unsupported connection option: " + k);
    return ADBC_STATUS_NOT_IMPLEMENTED;
}

AdbcStatusCode warp_conn_init(
    struct AdbcConnection* connection,
    struct AdbcDatabase* database,
    struct AdbcError* error) {
    if (!connection || !connection->private_data || !database || !database->private_data) {
        set_adbc_error(error, "Invalid AdbcConnectionInit arguments");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    auto db = static_cast<WarpAdbcDatabaseHandle*>(database->private_data)->db;
    if (!db || !db->initialized) {
        set_adbc_error(error, "Database must be initialized before ConnectionInit");
        return ADBC_STATUS_INVALID_STATE;
    }
    std::lock_guard<std::mutex> lk(c->mu);
    warpdb_session_t* s = warpdb_open(db->db_dir.c_str(), db->backend.c_str(), db->cache_dir.c_str(), db->threads, 1);
    if (!s) {
        const char* em = warpdb_last_error();
        set_adbc_error(error, em && *em ? em : "Failed to open WarpDB connection session");
        return ADBC_STATUS_INTERNAL;
    }
    if (!db->udf_policy.empty()) {
        if (warpdb_set_udf_policy(s, db->udf_policy.c_str()) != 0) {
            std::string em = warpdb_last_error() ? warpdb_last_error() : "Invalid udf_policy";
            warpdb_close(s);
            set_adbc_error(error, em);
            return ADBC_STATUS_INVALID_ARGUMENT;
        }
    }
    warpdb_set_allow_local_io(s, db->allow_local_io);

    auto shared_s = std::make_shared<SharedAdbcSession>();
    shared_s->sess = s;
    c->db = std::move(db);
    c->sess = s;
    {
        std::lock_guard<std::mutex> slk(c->sess_slot_mu);
        c->shared_sess = std::move(shared_s);
    }
    if (!c->autocommit && !c->in_tx) {
        warpdb_result_t* r = exec_sql_checked(c->sess, "BEGIN", "{}", error);
        if (!r) return ADBC_STATUS_INTERNAL;
        warpdb_result_free(r);
        c->in_tx = true;
    }
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_conn_release(struct AdbcConnection* connection, struct AdbcError* error) {
    (void)error;
    if (!connection || !connection->private_data) return ADBC_STATUS_OK;
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    {
        std::lock_guard<std::mutex> lk(c->mu);
        if (c->sess && c->in_tx) {
            warpdb_result_t* r = warpdb_execute(c->sess, "ROLLBACK", "{}");
            if (r) warpdb_result_free(r);
            c->in_tx = false;
        }
        std::shared_ptr<SharedAdbcSession> old_s;
        {
            std::lock_guard<std::mutex> slk(c->sess_slot_mu);
            old_s = std::move(c->shared_sess);
        }
        c->sess = nullptr;
        if (old_s) old_s->close();
    }
    delete c;
    connection->private_data = nullptr;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_conn_commit(struct AdbcConnection* connection, struct AdbcError* error) {
    if (!connection || !connection->private_data) return ADBC_STATUS_INVALID_STATE;
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    std::lock_guard<std::mutex> lk(c->mu);
    if (!c->sess) { set_adbc_error(error, "Connection is not initialized"); return ADBC_STATUS_INVALID_STATE; }
    if (c->autocommit) {
        set_adbc_error(error, "Cannot commit when autocommit is enabled");
        return ADBC_STATUS_INVALID_STATE;
    }
    warpdb_result_t* r = exec_sql_checked(c->sess, "COMMIT", "{}", error);
    if (!r) return ADBC_STATUS_INTERNAL;
    warpdb_result_free(r);
    warpdb_result_t* b = exec_sql_checked(c->sess, "BEGIN", "{}", error);
    if (!b) { c->in_tx = false; return ADBC_STATUS_INTERNAL; }
    warpdb_result_free(b);
    c->in_tx = true;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_conn_rollback(struct AdbcConnection* connection, struct AdbcError* error) {
    if (!connection || !connection->private_data) return ADBC_STATUS_INVALID_STATE;
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    std::lock_guard<std::mutex> lk(c->mu);
    if (!c->sess) { set_adbc_error(error, "Connection is not initialized"); return ADBC_STATUS_INVALID_STATE; }
    if (c->autocommit) {
        set_adbc_error(error, "Cannot rollback when autocommit is enabled");
        return ADBC_STATUS_INVALID_STATE;
    }
    warpdb_result_t* r = exec_sql_checked(c->sess, "ROLLBACK", "{}", error);
    if (!r) return ADBC_STATUS_INTERNAL;
    warpdb_result_free(r);
    warpdb_result_t* b = exec_sql_checked(c->sess, "BEGIN", "{}", error);
    if (!b) { c->in_tx = false; return ADBC_STATUS_INTERNAL; }
    warpdb_result_free(b);
    c->in_tx = true;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_conn_cancel(struct AdbcConnection* connection, struct AdbcError* error) {
    (void)error;
    if (!connection || !connection->private_data) return ADBC_STATUS_INVALID_STATE;
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    std::shared_ptr<SharedAdbcSession> s;
    {
        std::lock_guard<std::mutex> slk(c->sess_slot_mu);
        s = c->shared_sess;
    }
    if (s) s->cancel();
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_conn_get_table_types(
    struct AdbcConnection* connection,
    struct ArrowArrayStream* out,
    struct AdbcError* error) {
    if (!connection || !connection->private_data || !out) {
        set_adbc_error(error, "Invalid GetTableTypes arguments");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    std::lock_guard<std::mutex> lk(c->mu);
    if (!c->sess) { set_adbc_error(error, "Connection is not initialized"); return ADBC_STATUS_INVALID_STATE; }
    warpdb_result_t* r = exec_sql_checked(c->sess, "SELECT 'TABLE' AS table_type UNION ALL SELECT 'VIEW' AS table_type", "{}", error);
    if (!r) return ADBC_STATUS_INTERNAL;
    ArrowSchema sc{}; ArrowArray ar{};
    int rc = warpdb_result_export_arrow(r, &sc, &ar);
    warpdb_result_free(r);
    if (rc != 0) {
        set_adbc_error(error, warpdb_last_error());
        return ADBC_STATUS_INTERNAL;
    }
    init_single_batch_stream(out, std::move(sc), std::move(ar));
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_conn_get_table_schema(
    struct AdbcConnection* connection,
    const char* catalog,
    const char* db_schema,
    const char* table_name,
    struct ArrowSchema* schema,
    struct AdbcError* error) {
    (void)catalog;
    (void)db_schema;
    if (!connection || !connection->private_data || !table_name || !schema) {
        set_adbc_error(error, "Invalid GetTableSchema arguments");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    std::lock_guard<std::mutex> lk(c->mu);
    if (!c->sess) { set_adbc_error(error, "Connection is not initialized"); return ADBC_STATUS_INVALID_STATE; }
    std::string q = "SELECT * FROM " + quote_sql_ident(table_name) + " LIMIT 0";
    warpdb_result_t* r = exec_sql_checked(c->sess, q, "{}", error);
    if (!r) return ADBC_STATUS_NOT_FOUND;
    ArrowSchema sc{}; ArrowArray ar{};
    int rc = warpdb_result_export_arrow(r, &sc, &ar);
    warpdb_result_free(r);
    if (ar.release) ar.release(&ar);
    if (rc != 0) {
        if (sc.release) sc.release(&sc);
        set_adbc_error(error, warpdb_last_error());
        return ADBC_STATUS_INTERNAL;
    }
    *schema = sc;
    return ADBC_STATUS_OK;
}

// Strict ADBC 1.1.0 GetInfo schema:
//   info_name: uint32 not null
//   info_value: dense_union<0:string_value(utf8), 1:bool_value(bool), 2:int64_value(int64),
//                           3:int32_bitmask(int32), 4:string_list(list<utf8>),
//                           5:int32_to_int32_list_map(map<int32, list<int32>>)>
AdbcStatusCode warp_conn_get_info(
    struct AdbcConnection* connection,
    const uint32_t* info_codes,
    size_t info_codes_length,
    struct ArrowArrayStream* out,
    struct AdbcError* error) {
    if (!connection || !connection->private_data || !out) {
        set_adbc_error(error, "Invalid GetInfo arguments");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    std::lock_guard<std::mutex> lk(c->mu);
    if (!c->sess) { set_adbc_error(error, "Connection is not initialized"); return ADBC_STATUS_INVALID_STATE; }

    try {
        struct InfoRow {
            std::string sval;
            int64_t ival;
            uint32_t code;
            int8_t type_id;  // 0=utf8, 1=bool, 2=int64
            bool bval;
        };
        std::vector<InfoRow> all_info = {
            {"WarpDB", 0, ADBC_INFO_VENDOR_NAME, 0, false},
            {WARPDB_VERSION, 0, ADBC_INFO_VENDOR_VERSION, 0, false},
            {"", 0, ADBC_INFO_VENDOR_SQL, 1, true},
            {"", 0, ADBC_INFO_VENDOR_SUBSTRAIT, 1, false},
            {"WarpDB ADBC Driver", 0, ADBC_INFO_DRIVER_NAME, 0, false},
            {WARPDB_VERSION, 0, ADBC_INFO_DRIVER_VERSION, 0, false},
            {"1.1.0", 0, ADBC_INFO_DRIVER_ARROW_VERSION, 0, false},
            {"", ADBC_VERSION_1_1_0, ADBC_INFO_DRIVER_ADBC_VERSION, 2, false},
        };

        std::vector<uint32_t> codes_col;
        std::vector<int8_t> union_types;
        std::vector<int32_t> union_offs;
        std::vector<std::string> str_vals;
        std::vector<uint8_t> bool_vals;
        std::vector<int64_t> i64_vals;

        for (const auto& item : all_info) {
            if (info_codes && info_codes_length > 0) {
                bool wanted = false;
                for (size_t i = 0; i < info_codes_length; ++i) {
                    if (info_codes[i] == item.code) { wanted = true; break; }
                }
                if (!wanted) continue;
            }
            codes_col.push_back(item.code);
            union_types.push_back(item.type_id);
            if (item.type_id == 0) {
                union_offs.push_back(static_cast<int32_t>(str_vals.size()));
                str_vals.push_back(item.sval);
            } else if (item.type_id == 1) {
                union_offs.push_back(static_cast<int32_t>(bool_vals.size()));
                bool_vals.push_back(item.bval ? 1 : 0);
            } else {
                union_offs.push_back(static_cast<int32_t>(i64_vals.size()));
                i64_vals.push_back(item.ival);
            }
        }

        // Build INFO_SCHEMA dense union schema
        std::vector<OwnedArrowSchema> str_list_ch;
        str_list_ch.push_back(make_schema_node("u", "item", ARROW_FLAG_NULLABLE));
        std::vector<OwnedArrowSchema> i32_list_ch;
        i32_list_ch.push_back(make_schema_node("i", "item", ARROW_FLAG_NULLABLE));
        std::vector<OwnedArrowSchema> map_entry_ch;
        map_entry_ch.push_back(make_schema_node("i", "key", 0));
        map_entry_ch.push_back(make_schema_node("+l", "value", ARROW_FLAG_NULLABLE, std::move(i32_list_ch)));
        std::vector<OwnedArrowSchema> map_ch;
        map_ch.push_back(make_schema_node("+s", "entries", 0, std::move(map_entry_ch)));

        std::vector<OwnedArrowSchema> union_fields;
        union_fields.push_back(make_schema_node("u", "string_value", ARROW_FLAG_NULLABLE));
        union_fields.push_back(make_schema_node("b", "bool_value", ARROW_FLAG_NULLABLE));
        union_fields.push_back(make_schema_node("l", "int64_value", ARROW_FLAG_NULLABLE));
        union_fields.push_back(make_schema_node("i", "int32_bitmask", ARROW_FLAG_NULLABLE));
        union_fields.push_back(make_schema_node("+l", "string_list", ARROW_FLAG_NULLABLE, std::move(str_list_ch)));
        union_fields.push_back(make_schema_node("+m", "int32_to_int32_list_map", ARROW_FLAG_NULLABLE, std::move(map_ch)));

        std::vector<OwnedArrowSchema> root_fields;
        root_fields.push_back(make_schema_node("I", "info_name", 0));
        root_fields.push_back(make_schema_node("+ud:0,1,2,3,4,5", "info_value", ARROW_FLAG_NULLABLE, std::move(union_fields)));
        OwnedArrowSchema root_sc = make_schema_node("+s", "", 0, std::move(root_fields));

        // Build dense union array (2 buffers: type_ids, offsets; NO validity bitmap!)
        OwnedArrowArray union_arr(new ArrowArray{});
        {
            auto upriv = std::make_unique<BuiltArrayPriv>();
            int64_t n = static_cast<int64_t>(codes_col.size());
            upriv->buf1.resize(std::max<size_t>(1, union_types.size()), 0);
            if (!union_types.empty()) std::memcpy(upriv->buf1.data(), union_types.data(), union_types.size());
            upriv->buf2.resize(std::max<size_t>(sizeof(int32_t), union_offs.size() * sizeof(int32_t)), 0);
            if (!union_offs.empty()) std::memcpy(upriv->buf2.data(), union_offs.data(), union_offs.size() * sizeof(int32_t));
            upriv->buffers = {upriv->buf1.data(), upriv->buf2.data()};

            std::vector<OwnedArrowArray> uch;
            uch.push_back(make_utf8_array(str_vals));
            uch.push_back(make_bool_array(bool_vals));
            uch.push_back(make_prim_array<int64_t>(i64_vals));
            uch.push_back(make_prim_array<int32_t>({}));
            uch.push_back(make_list_array({0}, make_utf8_array({})));
            // Empty map<int32, list<int32>>
            std::vector<OwnedArrowArray> map_entry_arrs;
            map_entry_arrs.push_back(make_prim_array<int32_t>({}));
            map_entry_arrs.push_back(make_list_array({0}, make_prim_array<int32_t>({})));
            uch.push_back(make_list_array({0}, make_struct_array(0, std::move(map_entry_arrs))));

            upriv->child_ptrs.reserve(uch.size());
            for (auto& ch : uch) upriv->child_ptrs.push_back(ch.get());
            upriv->children = std::move(uch);

            union_arr->length = n;
            union_arr->null_count = 0;
            union_arr->n_buffers = 2;
            union_arr->buffers = upriv->buffers.data();
            union_arr->n_children = static_cast<int64_t>(upriv->child_ptrs.size());
            union_arr->children = upriv->child_ptrs.data();
            union_arr->release = release_built_array;
            union_arr->private_data = upriv.release();
        }

        std::vector<OwnedArrowArray> root_cols;
        root_cols.push_back(make_prim_array<uint32_t>(codes_col));
        root_cols.push_back(std::move(union_arr));
        OwnedArrowArray root_arr = make_struct_array(static_cast<int64_t>(codes_col.size()), std::move(root_cols));

        ArrowSchema sc_out = *root_sc;
        root_sc->release = nullptr;
        ArrowArray arr_out = *root_arr;
        root_arr->release = nullptr;
        init_single_batch_stream(out, std::move(sc_out), std::move(arr_out));
        return ADBC_STATUS_OK;
    } catch (const std::exception& ex) {
        set_adbc_error(error, ex.what());
        return ADBC_STATUS_INTERNAL;
    }
}

OwnedArrowSchema build_get_objects_schema() {
    // USAGE_SCHEMA
    std::vector<OwnedArrowSchema> usage_fields;
    usage_fields.push_back(make_schema_node("u", "fk_catalog", ARROW_FLAG_NULLABLE));
    usage_fields.push_back(make_schema_node("u", "fk_db_schema", ARROW_FLAG_NULLABLE));
    usage_fields.push_back(make_schema_node("u", "fk_table", 0));
    usage_fields.push_back(make_schema_node("u", "fk_column_name", 0));
    std::vector<OwnedArrowSchema> usage_list_ch;
    usage_list_ch.push_back(make_schema_node("+s", "item", ARROW_FLAG_NULLABLE, std::move(usage_fields)));

    // CONSTRAINT_SCHEMA
    std::vector<OwnedArrowSchema> c_col_names_ch;
    c_col_names_ch.push_back(make_schema_node("u", "item", ARROW_FLAG_NULLABLE));
    std::vector<OwnedArrowSchema> constraint_fields;
    constraint_fields.push_back(make_schema_node("u", "constraint_name", ARROW_FLAG_NULLABLE));
    constraint_fields.push_back(make_schema_node("u", "constraint_type", 0));
    constraint_fields.push_back(make_schema_node("+l", "constraint_column_names", 0, std::move(c_col_names_ch)));
    constraint_fields.push_back(make_schema_node("+l", "constraint_column_usage", ARROW_FLAG_NULLABLE, std::move(usage_list_ch)));
    std::vector<OwnedArrowSchema> constraint_list_ch;
    constraint_list_ch.push_back(make_schema_node("+s", "item", ARROW_FLAG_NULLABLE, std::move(constraint_fields)));

    // COLUMN_SCHEMA (all 19 ADBC 1.1.0 fields)
    std::vector<OwnedArrowSchema> col_fields;
    col_fields.push_back(make_schema_node("u", "column_name", 0));
    col_fields.push_back(make_schema_node("i", "ordinal_position", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("u", "remarks", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("s", "xdbc_data_type", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("u", "xdbc_type_name", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("i", "xdbc_column_size", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("s", "xdbc_decimal_digits", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("s", "xdbc_num_prec_radix", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("s", "xdbc_nullable", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("u", "xdbc_column_def", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("s", "xdbc_sql_data_type", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("s", "xdbc_datetime_sub", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("i", "xdbc_char_octet_length", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("u", "xdbc_is_nullable", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("u", "xdbc_scope_catalog", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("u", "xdbc_scope_schema", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("u", "xdbc_scope_table", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("b", "xdbc_is_autoincrement", ARROW_FLAG_NULLABLE));
    col_fields.push_back(make_schema_node("b", "xdbc_is_generatedcolumn", ARROW_FLAG_NULLABLE));
    std::vector<OwnedArrowSchema> col_list_ch;
    col_list_ch.push_back(make_schema_node("+s", "item", ARROW_FLAG_NULLABLE, std::move(col_fields)));

    // TABLE_SCHEMA
    std::vector<OwnedArrowSchema> table_fields;
    table_fields.push_back(make_schema_node("u", "table_name", 0));
    table_fields.push_back(make_schema_node("u", "table_type", 0));
    table_fields.push_back(make_schema_node("+l", "table_columns", ARROW_FLAG_NULLABLE, std::move(col_list_ch)));
    table_fields.push_back(make_schema_node("+l", "table_constraints", ARROW_FLAG_NULLABLE, std::move(constraint_list_ch)));
    std::vector<OwnedArrowSchema> table_list_ch;
    table_list_ch.push_back(make_schema_node("+s", "item", ARROW_FLAG_NULLABLE, std::move(table_fields)));

    // DB_SCHEMA_SCHEMA
    std::vector<OwnedArrowSchema> schema_fields;
    schema_fields.push_back(make_schema_node("u", "db_schema_name", ARROW_FLAG_NULLABLE));
    schema_fields.push_back(make_schema_node("+l", "db_schema_tables", ARROW_FLAG_NULLABLE, std::move(table_list_ch)));
    std::vector<OwnedArrowSchema> schema_list_ch;
    schema_list_ch.push_back(make_schema_node("+s", "item", ARROW_FLAG_NULLABLE, std::move(schema_fields)));

    // Root
    std::vector<OwnedArrowSchema> root_fields;
    root_fields.push_back(make_schema_node("u", "catalog_name", ARROW_FLAG_NULLABLE));
    root_fields.push_back(make_schema_node("+l", "catalog_db_schemas", ARROW_FLAG_NULLABLE, std::move(schema_list_ch)));
    return make_schema_node("+s", "", 0, std::move(root_fields));
}

AdbcStatusCode warp_conn_get_objects(
    struct AdbcConnection* connection,
    int depth,
    const char* catalog,
    const char* db_schema,
    const char* table_name,
    const char** table_type,
    const char* column_name,
    struct ArrowArrayStream* out,
    struct AdbcError* error) {
    if (!connection || !connection->private_data || !out) {
        set_adbc_error(error, "Invalid GetObjects arguments");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    std::lock_guard<std::mutex> lk(c->mu);
    if (!c->sess) { set_adbc_error(error, "Connection is not initialized"); return ADBC_STATUS_INVALID_STATE; }

    try {
        bool cat_match = match_sql_like("warpdb", catalog);
        bool sch_match = match_sql_like("main", db_schema);

        auto read_str_cell = [](const ArrowSchema* cs, const ArrowArray* ca, int64_t i) -> std::string {
            if (!cs || !cs->format || !ca || !ca->buffers || ca->n_buffers < 3) return "";
            int64_t idx = i + ca->offset;
            std::string_view fmt(cs->format);
            const auto* ch = static_cast<const char*>(ca->buffers[2]);
            if (fmt == "u") {
                const auto* offs = static_cast<const int32_t*>(ca->buffers[1]);
                int32_t o0 = offs[idx], o1 = offs[idx + 1];
                return (o0 >= 0 && o1 > o0 && ch) ? std::string(ch + o0, static_cast<size_t>(o1 - o0)) : std::string();
            }
            if (fmt == "U") {
                const auto* offs = static_cast<const int64_t*>(ca->buffers[1]);
                int64_t o0 = offs[idx], o1 = offs[idx + 1];
                return (o0 >= 0 && o1 > o0 && ch) ? std::string(ch + o0, static_cast<size_t>(o1 - o0)) : std::string();
            }
            return "";
        };

        struct ColMetaRow {
            std::string name;
            std::string type_name;
            int32_t ordinal = 1;
            int16_t nullable = 1;
        };
        struct TableMetaRow {
            std::string name;
            std::string type;
            std::vector<ColMetaRow> cols;
        };

        std::vector<TableMetaRow> tables;
        if (cat_match && sch_match && depth != ADBC_OBJECT_DEPTH_CATALOGS && depth != ADBC_OBJECT_DEPTH_DB_SCHEMAS) {
            warpdb_result_t* tr = exec_sql_checked(c->sess, "SHOW TABLES", "{}", error);
            if (!tr) return ADBC_STATUS_INTERNAL;
            ArrowSchema tsc{}; ArrowArray tar{};
            int rc = warpdb_result_export_arrow(tr, &tsc, &tar);
            warpdb_result_free(tr);
            if (rc != 0) { set_adbc_error(error, warpdb_last_error()); return ADBC_STATUS_INTERNAL; }

            if (tar.length > 0 && tar.n_children > 0 && tar.children && tar.children[0]) {
                for (int64_t i = 0; i < tar.length; ++i) {
                    std::string nm = read_str_cell(tsc.children[0], tar.children[0], i);
                    std::string tp = (tar.n_children > 1 && tar.children[1])
                                         ? read_str_cell(tsc.children[1], tar.children[1], i)
                                         : "TABLE";
                    if (nm.empty()) continue;
                    if (!match_sql_like(nm, table_name)) continue;
                    if (table_type && table_type[0]) {
                        bool ok_tp = false;
                        for (size_t k = 0; table_type[k]; ++k) {
                            if (match_sql_like(tp, table_type[k])) { ok_tp = true; break; }
                        }
                        if (!ok_tp) continue;
                    }
                    tables.push_back(TableMetaRow{std::move(nm), std::move(tp), {}});
                }
            }
            if (tar.release) tar.release(&tar);
            if (tsc.release) tsc.release(&tsc);

            // At DEPTH_ALL (0), inspect each table's columns via LIMIT 0 schema query
            if (depth == ADBC_OBJECT_DEPTH_ALL) {
                for (auto& tb : tables) {
                    std::string q = "SELECT * FROM " + quote_sql_ident(tb.name) + " LIMIT 0";
                    warpdb_result_t* sr = warpdb_execute(c->sess, q.c_str(), "{}");
                    if (!sr) continue;
                    ArrowSchema ssc{}; ArrowArray sar{};
                    int src = warpdb_result_export_arrow(sr, &ssc, &sar);
                    warpdb_result_free(sr);
                    if (sar.release) sar.release(&sar);
                    if (src == 0) {
                        for (int64_t ci = 0; ci < ssc.n_children; ++ci) {
                            const ArrowSchema* cs = ssc.children[ci];
                            if (!cs) continue;
                            std::string cn = cs->name ? cs->name : ("col_" + std::to_string(ci));
                            if (!match_sql_like(cn, column_name)) continue;
                            ColMetaRow cm;
                            cm.name = std::move(cn);
                            cm.type_name = cs->format ? arrow_fmt_to_sql_type_name(cs->format) : "";
                            cm.ordinal = static_cast<int32_t>(ci + 1);
                            cm.nullable = (cs->flags & ARROW_FLAG_NULLABLE) ? 1 : 0;
                            tb.cols.push_back(std::move(cm));
                        }
                        if (ssc.release) ssc.release(&ssc);
                    }
                }
            }
        }

        // Flatten columns, tables, schemas, catalogs into ADBC Arrow arrays
        std::vector<std::string> col_names, col_type_names, col_is_null_strs;
        std::vector<int32_t> col_ordinals;
        std::vector<int16_t> col_nullables;
        std::vector<int32_t> tbl_col_offs = {0};
        std::vector<uint8_t> tbl_col_valid;
        std::vector<int32_t> tbl_con_offs = {0};
        std::vector<uint8_t> tbl_con_valid;
        std::vector<std::string> tbl_names, tbl_types;

        bool include_cols = (depth == ADBC_OBJECT_DEPTH_ALL);
        for (const auto& tb : tables) {
            tbl_names.push_back(tb.name);
            tbl_types.push_back(tb.type);
            if (include_cols) {
                for (const auto& cm : tb.cols) {
                    col_names.push_back(cm.name);
                    col_ordinals.push_back(cm.ordinal);
                    col_type_names.push_back(cm.type_name);
                    col_nullables.push_back(cm.nullable);
                    col_is_null_strs.push_back(cm.nullable ? "YES" : "NO");
                }
                tbl_col_valid.push_back(1);
                tbl_con_valid.push_back(1);
            } else {
                tbl_col_valid.push_back(0);
                tbl_con_valid.push_back(0);
            }
            tbl_col_offs.push_back(static_cast<int32_t>(col_names.size()));
            tbl_con_offs.push_back(0);
        }

        int64_t n_cols = static_cast<int64_t>(col_names.size());
        std::vector<OwnedArrowArray> col_arrs;
        col_arrs.push_back(make_utf8_array(col_names));
        col_arrs.push_back(make_prim_array<int32_t>(col_ordinals));
        col_arrs.push_back(make_all_null_utf8(n_cols));           // remarks
        col_arrs.push_back(make_all_null_prim(n_cols, 2));        // xdbc_data_type
        col_arrs.push_back(make_utf8_array(col_type_names));      // xdbc_type_name
        col_arrs.push_back(make_all_null_prim(n_cols, 4));        // xdbc_column_size
        col_arrs.push_back(make_all_null_prim(n_cols, 2));        // xdbc_decimal_digits
        col_arrs.push_back(make_all_null_prim(n_cols, 2));        // xdbc_num_prec_radix
        col_arrs.push_back(make_prim_array<int16_t>(col_nullables)); // xdbc_nullable
        col_arrs.push_back(make_all_null_utf8(n_cols));           // xdbc_column_def
        col_arrs.push_back(make_all_null_prim(n_cols, 2));        // xdbc_sql_data_type
        col_arrs.push_back(make_all_null_prim(n_cols, 2));        // xdbc_datetime_sub
        col_arrs.push_back(make_all_null_prim(n_cols, 4));        // xdbc_char_octet_length
        col_arrs.push_back(make_utf8_array(col_is_null_strs));    // xdbc_is_nullable
        col_arrs.push_back(make_all_null_utf8(n_cols));           // xdbc_scope_catalog
        col_arrs.push_back(make_all_null_utf8(n_cols));           // xdbc_scope_schema
        col_arrs.push_back(make_all_null_utf8(n_cols));           // xdbc_scope_table
        col_arrs.push_back(make_all_null_bool(n_cols));           // xdbc_is_autoincrement
        col_arrs.push_back(make_all_null_bool(n_cols));           // xdbc_is_generatedcolumn
        OwnedArrowArray col_struct_arr = make_struct_array(n_cols, std::move(col_arrs));

        // Empty constraints struct array (0 rows)
        std::vector<OwnedArrowArray> usage_arrs;
        usage_arrs.push_back(make_utf8_array({}));
        usage_arrs.push_back(make_utf8_array({}));
        usage_arrs.push_back(make_utf8_array({}));
        usage_arrs.push_back(make_utf8_array({}));
        OwnedArrowArray usage_struct_arr = make_struct_array(0, std::move(usage_arrs));
        std::vector<OwnedArrowArray> con_arrs;
        con_arrs.push_back(make_utf8_array({}));
        con_arrs.push_back(make_utf8_array({}));
        con_arrs.push_back(make_list_array({0}, make_utf8_array({})));
        con_arrs.push_back(make_list_array({0}, std::move(usage_struct_arr)));
        OwnedArrowArray con_struct_arr = make_struct_array(0, std::move(con_arrs));

        int64_t n_tbls = static_cast<int64_t>(tbl_names.size());
        std::vector<OwnedArrowArray> tbl_arrs;
        tbl_arrs.push_back(make_utf8_array(tbl_names));
        tbl_arrs.push_back(make_utf8_array(tbl_types));
        tbl_arrs.push_back(make_list_array(tbl_col_offs, std::move(col_struct_arr), &tbl_col_valid));
        tbl_arrs.push_back(make_list_array(tbl_con_offs, std::move(con_struct_arr), &tbl_con_valid));
        OwnedArrowArray tbl_struct_arr = make_struct_array(n_tbls, std::move(tbl_arrs));

        // DB_SCHEMA rows
        std::vector<std::string> sch_names;
        std::vector<int32_t> sch_tbl_offs = {0};
        std::vector<uint8_t> sch_tbl_valid;
        std::vector<std::string> cat_names;
        std::vector<int32_t> cat_sch_offs = {0};
        std::vector<uint8_t> cat_sch_valid;

        if (cat_match) {
            cat_names.push_back("warpdb");
            if (depth == ADBC_OBJECT_DEPTH_CATALOGS) {
                cat_sch_valid.push_back(0);
            } else {
                cat_sch_valid.push_back(1);
                if (sch_match) {
                    sch_names.push_back("main");
                    if (depth == ADBC_OBJECT_DEPTH_DB_SCHEMAS) {
                        sch_tbl_valid.push_back(0);
                        sch_tbl_offs.push_back(0);
                    } else {
                        sch_tbl_valid.push_back(1);
                        sch_tbl_offs.push_back(static_cast<int32_t>(n_tbls));
                    }
                }
            }
            cat_sch_offs.push_back(static_cast<int32_t>(sch_names.size()));
        }

        int64_t n_schs = static_cast<int64_t>(sch_names.size());
        std::vector<OwnedArrowArray> sch_arrs;
        sch_arrs.push_back(make_utf8_array(sch_names));
        sch_arrs.push_back(make_list_array(sch_tbl_offs, std::move(tbl_struct_arr), &sch_tbl_valid));
        OwnedArrowArray sch_struct_arr = make_struct_array(n_schs, std::move(sch_arrs));

        int64_t n_cats = static_cast<int64_t>(cat_names.size());
        std::vector<OwnedArrowArray> root_arrs;
        root_arrs.push_back(make_utf8_array(cat_names));
        root_arrs.push_back(make_list_array(cat_sch_offs, std::move(sch_struct_arr), &cat_sch_valid));
        OwnedArrowArray root_arr = make_struct_array(n_cats, std::move(root_arrs));
        OwnedArrowSchema root_sc = build_get_objects_schema();

        ArrowSchema sc_out = *root_sc;
        root_sc->release = nullptr;
        ArrowArray arr_out = *root_arr;
        root_arr->release = nullptr;
        init_single_batch_stream(out, std::move(sc_out), std::move(arr_out));
        return ADBC_STATUS_OK;
    } catch (const std::exception& ex) {
        set_adbc_error(error, ex.what());
        return ADBC_STATUS_INTERNAL;
    }
}

AdbcStatusCode warp_conn_read_partition(
    struct AdbcConnection* connection,
    const uint8_t* serialized_partition,
    size_t serialized_length,
    struct ArrowArrayStream* out,
    struct AdbcError* error) {
    (void)connection; (void)serialized_partition; (void)serialized_length; (void)out;
    set_not_impl(error, "ConnectionReadPartition");
    return ADBC_STATUS_NOT_IMPLEMENTED;
}

// -------------------------------------------------------------------------
// Statement methods
// -------------------------------------------------------------------------
AdbcStatusCode warp_stmt_new(
    struct AdbcConnection* connection,
    struct AdbcStatement* statement,
    struct AdbcError* error) {
    if (!connection || !connection->private_data || !statement) {
        set_adbc_error(error, "Invalid AdbcStatementNew arguments");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* conn = static_cast<WarpAdbcConnection*>(connection->private_data);
    auto* st = new WarpAdbcStatement();
    st->conn = conn;
    {
        std::lock_guard<std::mutex> slk(conn->sess_slot_mu);
        st->shared_sess = conn->shared_sess;
    }
    statement->private_data = st;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_stmt_release(struct AdbcStatement* statement, struct AdbcError* error) {
    (void)error;
    if (!statement || !statement->private_data) return ADBC_STATUS_OK;
    auto* st = static_cast<WarpAdbcStatement*>(statement->private_data);
    {
        std::lock_guard<std::mutex> clk(st->cancel_mu);
        st->shared_sess.reset();
    }
    delete st;
    statement->private_data = nullptr;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_stmt_set_sql_query(
    struct AdbcStatement* statement,
    const char* query,
    struct AdbcError* error) {
    if (!statement || !statement->private_data || !query) {
        set_adbc_error(error, "Invalid AdbcStatementSetSqlQuery arguments");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* st = static_cast<WarpAdbcStatement*>(statement->private_data);
    st->sql = query;
    st->ingest_target.clear();
    st->prepared = false;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_stmt_set_option(
    struct AdbcStatement* statement,
    const char* key,
    const char* value,
    struct AdbcError* error) {
    if (!statement || !statement->private_data || !key) {
        set_adbc_error(error, "Invalid AdbcStatementSetOption arguments");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* st = static_cast<WarpAdbcStatement*>(statement->private_data);
    std::string k(key);
    std::string v = value ? std::string(value) : "";
    if (k == ADBC_INGEST_OPTION_TARGET_TABLE) {
        st->ingest_target = v;
        st->options[k] = v;
        return ADBC_STATUS_OK;
    }
    if (k == ADBC_INGEST_OPTION_MODE) {
        if (v != ADBC_INGEST_OPTION_MODE_CREATE && v != ADBC_INGEST_OPTION_MODE_APPEND &&
            v != ADBC_INGEST_OPTION_MODE_REPLACE && v != ADBC_INGEST_OPTION_MODE_CREATE_APPEND) {
            set_adbc_error(error, "Unsupported adbc.ingest.mode: " + v);
            return ADBC_STATUS_INVALID_ARGUMENT;
        }
        st->ingest_mode = v;
        st->options[k] = v;
        return ADBC_STATUS_OK;
    }
    if (k == ADBC_INGEST_OPTION_TARGET_CATALOG || k == ADBC_INGEST_OPTION_TARGET_DB_SCHEMA) {
        st->options[k] = v;
        return ADBC_STATUS_OK;
    }
    set_adbc_error(error, "Unsupported statement option: " + k);
    return ADBC_STATUS_NOT_IMPLEMENTED;
}

AdbcStatusCode warp_stmt_prepare(struct AdbcStatement* statement, struct AdbcError* error) {
    if (!statement || !statement->private_data) {
        set_adbc_error(error, "Invalid AdbcStatementPrepare");
        return ADBC_STATUS_INVALID_STATE;
    }
    auto* st = static_cast<WarpAdbcStatement*>(statement->private_data);
    if (st->sql.empty()) {
        set_adbc_error(error, "Cannot prepare empty SQL statement");
        return ADBC_STATUS_INVALID_STATE;
    }
    try {
        auto parts = warpdb::split_sql_statements(rewrite_qmark_params(st->sql));
        if (parts.empty()) {
            set_adbc_error(error, "Cannot prepare empty SQL statement");
            return ADBC_STATUS_INVALID_ARGUMENT;
        }
        for (const auto& s : parts) {
            (void)warpdb::parse_sql(s);
        }
    } catch (const std::exception& ex) {
        set_adbc_error(error, ex.what());
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    st->prepared = true;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_stmt_bind(
    struct AdbcStatement* statement,
    struct ArrowArray* values,
    struct ArrowSchema* schema,
    struct AdbcError* error) {
    if (!statement || !statement->private_data || !values || !schema) {
        set_adbc_error(error, "Invalid AdbcStatementBind arguments");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* st = static_cast<WarpAdbcStatement*>(statement->private_data);
    st->bound_batches.clear();
    BoundBatch bb;
    bb.schema = *schema;
    bb.array = *values;
    schema->release = nullptr;
    values->release = nullptr;
    st->bound_batches.push_back(std::move(bb));
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_stmt_bind_stream(
    struct AdbcStatement* statement,
    struct ArrowArrayStream* stream,
    struct AdbcError* error) {
    if (!statement || !statement->private_data || !stream || !stream->release) {
        set_adbc_error(error, "Invalid AdbcStatementBindStream arguments");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* st = static_cast<WarpAdbcStatement*>(statement->private_data);
    st->bound_batches.clear();
    ArrowSchema root_sc{};
    if (stream->get_schema(stream, &root_sc) != 0) {
        const char* em = stream->get_last_error ? stream->get_last_error(stream) : nullptr;
        set_adbc_error(error, em && *em ? em : "Failed to read schema from bound ArrowArrayStream");
        stream->release(stream);
        return ADBC_STATUS_IO;
    }
    try {
        for (;;) {
            ArrowArray arr{};
            if (stream->get_next(stream, &arr) != 0) {
                const char* em = stream->get_last_error ? stream->get_last_error(stream) : nullptr;
                set_adbc_error(error, em && *em ? em : "Failed to read batch from bound ArrowArrayStream");
                if (root_sc.release) root_sc.release(&root_sc);
                stream->release(stream);
                st->bound_batches.clear();
                return ADBC_STATUS_IO;
            }
            if (!arr.release) break;
            BoundBatch bb;
            bb.array = arr;  // take ownership before clone so arr is released if clone throws
            clone_arrow_schema(&root_sc, &bb.schema);
            st->bound_batches.push_back(std::move(bb));
        }
    } catch (const std::exception& ex) {
        set_adbc_error(error, ex.what());
        if (root_sc.release) root_sc.release(&root_sc);
        stream->release(stream);
        st->bound_batches.clear();
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    if (root_sc.release) root_sc.release(&root_sc);
    stream->release(stream);
    return ADBC_STATUS_OK;
}

bool table_exists_in_session(warpdb_session_t* sess, const std::string& tname) {
    std::string q = "SELECT * FROM " + quote_sql_ident(tname) + " LIMIT 0";
    warpdb_result_t* r = warpdb_execute(sess, q.c_str(), "{}");
    if (r) { warpdb_result_free(r); return true; }
    return false;
}

AdbcStatusCode warp_stmt_execute_query(
    struct AdbcStatement* statement,
    struct ArrowArrayStream* out,
    int64_t* rows_affected,
    struct AdbcError* error) {
    if (!statement || !statement->private_data) {
        set_adbc_error(error, "Uninitialized AdbcStatement");
        return ADBC_STATUS_INVALID_STATE;
    }
    auto* st = static_cast<WarpAdbcStatement*>(statement->private_data);
    if (!st->conn) {
        set_adbc_error(error, "Connection is not initialized");
        return ADBC_STATUS_INVALID_STATE;
    }
    auto* conn = st->conn;
    std::lock_guard<std::mutex> lk(conn->mu);
    if (!conn->sess) {
        set_adbc_error(error, "Connection is not initialized");
        return ADBC_STATUS_INVALID_STATE;
    }

    // Refresh statement cancel handle if connection was initialized after stmt_new
    {
        std::lock_guard<std::mutex> clk(st->cancel_mu);
        if (!st->shared_sess) {
            std::lock_guard<std::mutex> slk(conn->sess_slot_mu);
            st->shared_sess = conn->shared_sess;
        }
    }

    // Path 1: Bulk Arrow Ingestion (ADBC_INGEST_OPTION_TARGET_TABLE)
    if (!st->ingest_target.empty()) {
        if (st->bound_batches.empty()) {
            set_adbc_error(error, "Bulk ingest requires bound Arrow data via Bind or BindStream");
            return ADBC_STATUS_INVALID_STATE;
        }
        bool exists = table_exists_in_session(conn->sess, st->ingest_target);
        if (st->ingest_mode == ADBC_INGEST_OPTION_MODE_CREATE && exists) {
            set_adbc_error(error, "Target table already exists: " + st->ingest_target);
            return ADBC_STATUS_ALREADY_EXISTS;
        }
        if (st->ingest_mode == ADBC_INGEST_OPTION_MODE_APPEND && !exists) {
            set_adbc_error(error, "Target table does not exist: " + st->ingest_target);
            return ADBC_STATUS_NOT_FOUND;
        }

        int64_t total_rows = 0;
        std::string target_q = quote_sql_ident(st->ingest_target);
        std::string tmp_name = "__adbc_ing_" + std::to_string(static_cast<long long>(::getpid())) +
                               "_" + std::to_string(++g_adbc_tmp_seq);
        struct DropTmpGuard {
            warpdb_session_t* s;
            std::string nm;
            ~DropTmpGuard() {
                if (s) {
                    std::string dq = "DROP TABLE IF EXISTS " + quote_sql_ident(nm);
                    warpdb_result_t* dr = warpdb_execute(s, dq.c_str(), "{}");
                    if (dr) warpdb_result_free(dr);
                }
            }
        } drop_guard{conn->sess, tmp_name};

        for (size_t bi = 0; bi < st->bound_batches.size(); ++bi) {
            auto& bb = st->bound_batches[bi];
            int64_t blen = bb.array.length;
            if (warpdb_register_arrow(conn->sess, tmp_name.c_str(), &bb.schema, &bb.array) != 0) {
                set_adbc_error(error, warpdb_last_error());
                st->bound_batches.clear();
                return ADBC_STATUS_INTERNAL;
            }
            std::string sql;
            if (bi == 0 && (st->ingest_mode == ADBC_INGEST_OPTION_MODE_REPLACE ||
                            st->ingest_mode == ADBC_INGEST_OPTION_MODE_CREATE ||
                            (st->ingest_mode == ADBC_INGEST_OPTION_MODE_CREATE_APPEND && !exists))) {
                sql = "CREATE OR REPLACE TABLE " + target_q + " AS SELECT * FROM " + quote_sql_ident(tmp_name);
            } else {
                sql = "INSERT INTO " + target_q + " SELECT * FROM " + quote_sql_ident(tmp_name);
            }
            warpdb_result_t* r = exec_sql_checked(conn->sess, sql, "{}", error);
            if (!r) {
                st->bound_batches.clear();
                return ADBC_STATUS_INTERNAL;
            }
            warpdb_result_free(r);
            total_rows += blen;
        }
        st->bound_batches.clear();
        if (rows_affected) *rows_affected = total_rows;
        return ADBC_STATUS_OK;
    }

    if (st->sql.empty()) {
        set_adbc_error(error, "Statement has no SQL query set");
        return ADBC_STATUS_INVALID_STATE;
    }

    std::string exec_sql = rewrite_qmark_params(st->sql);

    // Path 2: Parameterized execution consuming ALL bound Arrow batches and rows
    if (!st->bound_batches.empty()) {
        struct ClearBoundGuard {
            std::vector<BoundBatch>& v;
            ~ClearBoundGuard() { v.clear(); }
        } clear_guard{st->bound_batches};

        int64_t total_bound_rows = 0;
        for (const auto& bb : st->bound_batches) {
            if (bb.array.length < 0) {
                set_adbc_error(error, "Bound ArrowArray has negative length");
                return ADBC_STATUS_INVALID_ARGUMENT;
            }
            total_bound_rows += bb.array.length;
        }

        if (out == nullptr) {
            int64_t total_affected = 0;
            if (total_bound_rows == 0) {
                warpdb_result_t* res = exec_sql_checked(conn->sess, exec_sql, "{}", error);
                if (!res) return ADBC_STATUS_INTERNAL;
                total_affected = warpdb_result_num_rows(res);
                warpdb_result_free(res);
            } else {
                for (const auto& bb : st->bound_batches) {
                    for (int64_t r = 0; r < bb.array.length; ++r) {
                        std::string opts_j;
                        try {
                            opts_j = arrow_row_to_params_json(bb.schema, bb.array, r);
                        } catch (const std::exception& ex) {
                            set_adbc_error(error, ex.what());
                            return ADBC_STATUS_INVALID_ARGUMENT;
                        }
                        warpdb_result_t* res = exec_sql_checked(conn->sess, exec_sql, opts_j, error);
                        if (!res) return ADBC_STATUS_INTERNAL;
                        total_affected += warpdb_result_num_rows(res);
                        warpdb_result_free(res);
                    }
                }
            }
            if (rows_affected) *rows_affected = total_affected;
            return ADBC_STATUS_OK;
        }

        // out != nullptr: execute across all bound rows and emit all result batches via stream
        if (total_bound_rows == 0) {
            warpdb_result_t* res = exec_sql_checked(conn->sess, exec_sql, "{}", error);
            if (!res) return ADBC_STATUS_INTERNAL;
            int64_t nrows = warpdb_result_num_rows(res);
            if (rows_affected) *rows_affected = nrows;
            ArrowSchema sc{}; ArrowArray ar{};
            int rc = warpdb_result_export_arrow(res, &sc, &ar);
            warpdb_result_free(res);
            if (rc != 0) { set_adbc_error(error, warpdb_last_error()); return ADBC_STATUS_INTERNAL; }
            init_single_batch_stream(out, std::move(sc), std::move(ar));
            return ADBC_STATUS_OK;
        }

        ArrowSchema stream_sc{};
        std::vector<ArrowArray> result_batches;
        auto cleanup_partial = [&]() {
            for (auto& a : result_batches) {
                if (a.release) a.release(&a);
            }
            result_batches.clear();
            if (stream_sc.release) stream_sc.release(&stream_sc);
        };

        int64_t total_rows_out = 0;
        for (const auto& bb : st->bound_batches) {
            for (int64_t r = 0; r < bb.array.length; ++r) {
                std::string opts_j;
                try {
                    opts_j = arrow_row_to_params_json(bb.schema, bb.array, r);
                } catch (const std::exception& ex) {
                    cleanup_partial();
                    set_adbc_error(error, ex.what());
                    return ADBC_STATUS_INVALID_ARGUMENT;
                }
                warpdb_result_t* res = exec_sql_checked(conn->sess, exec_sql, opts_j, error);
                if (!res) {
                    cleanup_partial();
                    return ADBC_STATUS_INTERNAL;
                }
                total_rows_out += warpdb_result_num_rows(res);
                ArrowSchema sc{}; ArrowArray ar{};
                int rc = warpdb_result_export_arrow(res, &sc, &ar);
                warpdb_result_free(res);
                if (rc != 0) {
                    if (ar.release) ar.release(&ar);
                    if (sc.release) sc.release(&sc);
                    cleanup_partial();
                    set_adbc_error(error, warpdb_last_error());
                    return ADBC_STATUS_INTERNAL;
                }
                if (!stream_sc.release) {
                    stream_sc = sc;
                } else if (sc.release) {
                    sc.release(&sc);
                }
                result_batches.push_back(ar);
            }
        }
        if (rows_affected) *rows_affected = total_rows_out;
        init_multi_batch_stream(out, std::move(stream_sc), std::move(result_batches));
        return ADBC_STATUS_OK;
    }

    // Path 3: Direct SQL execution
    warpdb_result_t* res = exec_sql_checked(conn->sess, exec_sql, "{}", error);
    if (!res) return ADBC_STATUS_INTERNAL;
    int64_t nrows = warpdb_result_num_rows(res);
    if (rows_affected) *rows_affected = nrows;
    if (out) {
        ArrowSchema sc{}; ArrowArray ar{};
        int rc = warpdb_result_export_arrow(res, &sc, &ar);
        warpdb_result_free(res);
        if (rc != 0) { set_adbc_error(error, warpdb_last_error()); return ADBC_STATUS_INTERNAL; }
        init_single_batch_stream(out, std::move(sc), std::move(ar));
    } else {
        warpdb_result_free(res);
    }
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_stmt_execute_schema(
    struct AdbcStatement* statement,
    struct ArrowSchema* schema,
    struct AdbcError* error) {
    if (!statement || !statement->private_data || !schema) {
        set_adbc_error(error, "Invalid StatementExecuteSchema arguments");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* st = static_cast<WarpAdbcStatement*>(statement->private_data);
    if (!st->conn) {
        set_adbc_error(error, "Connection is not initialized");
        return ADBC_STATUS_INVALID_STATE;
    }
    std::lock_guard<std::mutex> lk(st->conn->mu);
    if (!st->conn->sess) {
        set_adbc_error(error, "Connection is not initialized");
        return ADBC_STATUS_INVALID_STATE;
    }
    if (st->sql.empty()) {
        set_adbc_error(error, "Statement has no SQL query set");
        return ADBC_STATUS_INVALID_STATE;
    }

    int32_t max_param = 0;
    std::string rewritten = rewrite_qmark_params(st->sql, &max_param);
    std::vector<std::string> parts;
    try {
        parts = warpdb::split_sql_statements(rewritten);
    } catch (const std::exception& ex) {
        set_adbc_error(error, ex.what());
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    if (parts.empty()) {
        set_adbc_error(error, "Statement has no SQL query set");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    if (parts.size() > 1) {
        set_adbc_error(error, "StatementExecuteSchema requires a single SQL statement");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }

    std::string opts_j = "{}";
    bool used_bound = false;
    for (const auto& bb : st->bound_batches) {
        if (bb.array.length > 0) {
            try {
                opts_j = arrow_row_to_params_json(bb.schema, bb.array, 0);
                used_bound = true;
            } catch (const std::exception& ex) {
                set_adbc_error(error, ex.what());
                return ADBC_STATUS_INVALID_ARGUMENT;
            }
            break;
        }
    }
    if (!used_bound && max_param > 0) {
        std::ostringstream poss;
        poss << "{\"params\":{";
        for (int32_t pi = 1; pi <= max_param; ++pi) {
            if (pi > 1) poss << ",";
            poss << "\"" << pi << "\":null";
        }
        poss << "}}";
        opts_j = poss.str();
    }

    // Trailing newline before ')' ensures trailing `--` SQL comments cannot swallow the closing paren
    std::string q = "SELECT * FROM (\n" + parts[0] + "\n) AS _adbc_sc LIMIT 0";
    warpdb_result_t* res = exec_sql_checked(st->conn->sess, q, opts_j, error);
    if (!res) return ADBC_STATUS_INTERNAL;
    ArrowSchema sc{}; ArrowArray ar{};
    int rc = warpdb_result_export_arrow(res, &sc, &ar);
    warpdb_result_free(res);
    if (ar.release) ar.release(&ar);
    if (rc != 0) { if (sc.release) sc.release(&sc); set_adbc_error(error, warpdb_last_error()); return ADBC_STATUS_INTERNAL; }
    *schema = sc;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_stmt_cancel(struct AdbcStatement* statement, struct AdbcError* error) {
    (void)error;
    if (!statement || !statement->private_data) return ADBC_STATUS_INVALID_STATE;
    auto* st = static_cast<WarpAdbcStatement*>(statement->private_data);
    std::shared_ptr<SharedAdbcSession> s;
    {
        std::lock_guard<std::mutex> clk(st->cancel_mu);
        s = st->shared_sess;
    }
    if (s) s->cancel();
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_stmt_execute_partitions(
    struct AdbcStatement* statement,
    struct ArrowSchema* schema,
    struct AdbcPartitions* partitions,
    int64_t* rows_affected,
    struct AdbcError* error) {
    (void)statement; (void)schema; (void)partitions; (void)rows_affected;
    set_not_impl(error, "StatementExecutePartitions");
    return ADBC_STATUS_NOT_IMPLEMENTED;
}

AdbcStatusCode warp_stmt_get_param_schema(
    struct AdbcStatement* statement,
    struct ArrowSchema* schema,
    struct AdbcError* error) {
    (void)statement; (void)schema;
    set_not_impl(error, "StatementGetParameterSchema");
    return ADBC_STATUS_NOT_IMPLEMENTED;
}

AdbcStatusCode warp_stmt_set_substrait(
    struct AdbcStatement* statement,
    const uint8_t* plan,
    size_t length,
    struct AdbcError* error) {
    (void)statement; (void)plan; (void)length;
    set_not_impl(error, "StatementSetSubstraitPlan");
    return ADBC_STATUS_NOT_IMPLEMENTED;
}

// -------------------------------------------------------------------------
// ADBC 1.1.0 option getters & helpers
// -------------------------------------------------------------------------
AdbcStatusCode copy_str_opt(
    const std::unordered_map<std::string, std::string>& opts,
    const char* key,
    char* value,
    size_t* length,
    struct AdbcError* error) {
    if (!key || !length) { set_adbc_error(error, "Invalid GetOption arguments"); return ADBC_STATUS_INVALID_ARGUMENT; }
    auto it = opts.find(key);
    if (it == opts.end()) {
        set_adbc_error(error, std::string("Option not found: ") + key);
        return ADBC_STATUS_NOT_FOUND;
    }
    size_t need = it->second.size() + 1;
    if (value && *length >= need) {
        std::memcpy(value, it->second.c_str(), need);
    }
    *length = need;
    return ADBC_STATUS_OK;
}

int warp_error_get_detail_count(const struct AdbcError* error) { (void)error; return 0; }
struct AdbcErrorDetail warp_error_get_detail(const struct AdbcError* error, int index) {
    (void)error; (void)index;
    return AdbcErrorDetail{nullptr, nullptr, 0};
}
const struct AdbcError* warp_error_from_stream(struct ArrowArrayStream* stream, AdbcStatusCode* status) {
    (void)stream;
    if (status) *status = ADBC_STATUS_OK;
    return nullptr;
}

AdbcStatusCode warp_db_get_opt(struct AdbcDatabase* d, const char* k, char* v, size_t* l, struct AdbcError* e) {
    if (!d || !d->private_data) return ADBC_STATUS_INVALID_STATE;
    auto* db = static_cast<WarpAdbcDatabaseHandle*>(d->private_data)->db.get();
    return copy_str_opt(db->options, k, v, l, e);
}
AdbcStatusCode warp_conn_get_opt(struct AdbcConnection* c, const char* k, char* v, size_t* l, struct AdbcError* e) {
    if (!c || !c->private_data) return ADBC_STATUS_INVALID_STATE;
    auto* cn = static_cast<WarpAdbcConnection*>(c->private_data);
    std::lock_guard<std::mutex> lk(cn->mu);
    if (k && std::strcmp(k, ADBC_CONNECTION_OPTION_AUTOCOMMIT) == 0) {
        if (!l) { set_adbc_error(e, "Invalid GetOption arguments"); return ADBC_STATUS_INVALID_ARGUMENT; }
        std::string val = cn->autocommit ? ADBC_OPTION_VALUE_ENABLED : ADBC_OPTION_VALUE_DISABLED;
        size_t need = val.size() + 1;
        if (v && *l >= need) std::memcpy(v, val.c_str(), need);
        *l = need;
        return ADBC_STATUS_OK;
    }
    return copy_str_opt(cn->options, k, v, l, e);
}
AdbcStatusCode warp_stmt_get_opt(struct AdbcStatement* s, const char* k, char* v, size_t* l, struct AdbcError* e) {
    if (!s || !s->private_data) return ADBC_STATUS_INVALID_STATE;
    return copy_str_opt(static_cast<WarpAdbcStatement*>(s->private_data)->options, k, v, l, e);
}

AdbcStatusCode warp_db_get_opt_bytes(struct AdbcDatabase*, const char*, uint8_t*, size_t*, struct AdbcError* e) {
    set_not_impl(e, "DatabaseGetOptionBytes"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_db_get_opt_double(struct AdbcDatabase*, const char*, double*, struct AdbcError* e) {
    set_not_impl(e, "DatabaseGetOptionDouble"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_db_get_opt_int(struct AdbcDatabase*, const char*, int64_t*, struct AdbcError* e) {
    set_not_impl(e, "DatabaseGetOptionInt"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_db_set_opt_bytes(struct AdbcDatabase*, const char*, const uint8_t*, size_t, struct AdbcError* e) {
    set_not_impl(e, "DatabaseSetOptionBytes"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_db_set_opt_double(struct AdbcDatabase*, const char*, double, struct AdbcError* e) {
    set_not_impl(e, "DatabaseSetOptionDouble"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_db_set_opt_int(struct AdbcDatabase*, const char*, int64_t, struct AdbcError* e) {
    set_not_impl(e, "DatabaseSetOptionInt"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_conn_get_opt_bytes(struct AdbcConnection*, const char*, uint8_t*, size_t*, struct AdbcError* e) {
    set_not_impl(e, "ConnectionGetOptionBytes"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_conn_get_opt_double(struct AdbcConnection*, const char*, double*, struct AdbcError* e) {
    set_not_impl(e, "ConnectionGetOptionDouble"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_conn_get_opt_int(struct AdbcConnection*, const char*, int64_t*, struct AdbcError* e) {
    set_not_impl(e, "ConnectionGetOptionInt"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_conn_get_stats(struct AdbcConnection*, const char*, const char*, const char*, char, struct ArrowArrayStream*, struct AdbcError* e) {
    set_not_impl(e, "ConnectionGetStatistics"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_conn_get_stat_names(struct AdbcConnection*, struct ArrowArrayStream*, struct AdbcError* e) {
    set_not_impl(e, "ConnectionGetStatisticNames"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_conn_set_opt_bytes(struct AdbcConnection*, const char*, const uint8_t*, size_t, struct AdbcError* e) {
    set_not_impl(e, "ConnectionSetOptionBytes"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_conn_set_opt_double(struct AdbcConnection*, const char*, double, struct AdbcError* e) {
    set_not_impl(e, "ConnectionSetOptionDouble"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_conn_set_opt_int(struct AdbcConnection*, const char*, int64_t, struct AdbcError* e) {
    set_not_impl(e, "ConnectionSetOptionInt"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_stmt_get_opt_bytes(struct AdbcStatement*, const char*, uint8_t*, size_t*, struct AdbcError* e) {
    set_not_impl(e, "StatementGetOptionBytes"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_stmt_get_opt_double(struct AdbcStatement*, const char*, double*, struct AdbcError* e) {
    set_not_impl(e, "StatementGetOptionDouble"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_stmt_get_opt_int(struct AdbcStatement*, const char*, int64_t*, struct AdbcError* e) {
    set_not_impl(e, "StatementGetOptionInt"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_stmt_set_opt_bytes(struct AdbcStatement*, const char*, const uint8_t*, size_t, struct AdbcError* e) {
    set_not_impl(e, "StatementSetOptionBytes"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_stmt_set_opt_double(struct AdbcStatement*, const char*, double, struct AdbcError* e) {
    set_not_impl(e, "StatementSetOptionDouble"); return ADBC_STATUS_NOT_IMPLEMENTED;
}
AdbcStatusCode warp_stmt_set_opt_int(struct AdbcStatement*, const char*, int64_t, struct AdbcError* e) {
    set_not_impl(e, "StatementSetOptionInt"); return ADBC_STATUS_NOT_IMPLEMENTED;
}

AdbcStatusCode warp_driver_release(struct AdbcDriver* driver, struct AdbcError* error) {
    (void)error;
    if (driver) driver->private_data = nullptr;
    return ADBC_STATUS_OK;
}

}  // namespace

extern "C" {

ADBC_EXPORT AdbcStatusCode WarpdbAdbcDriverInit(
    int version,
    void* raw_driver,
    struct AdbcError* error) {
    if (!raw_driver) {
        set_adbc_error(error, "Null AdbcDriver pointer");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    if (version != ADBC_VERSION_1_0_0 && version != ADBC_VERSION_1_1_0) {
        set_adbc_error(error, "Unsupported ADBC version: " + std::to_string(version));
        return ADBC_STATUS_NOT_IMPLEMENTED;
    }
    auto* drv = static_cast<struct AdbcDriver*>(raw_driver);
    if (version == ADBC_VERSION_1_0_0) {
        std::memset(drv, 0, ADBC_DRIVER_1_0_0_SIZE);
    } else {
        std::memset(drv, 0, ADBC_DRIVER_1_1_0_SIZE);
    }

    drv->release = warp_driver_release;

    drv->DatabaseNew = warp_db_new;
    drv->DatabaseSetOption = warp_db_set_option;
    drv->DatabaseInit = warp_db_init;
    drv->DatabaseRelease = warp_db_release;

    drv->ConnectionNew = warp_conn_new;
    drv->ConnectionSetOption = warp_conn_set_option;
    drv->ConnectionInit = warp_conn_init;
    drv->ConnectionRelease = warp_conn_release;
    drv->ConnectionCommit = warp_conn_commit;
    drv->ConnectionRollback = warp_conn_rollback;
    drv->ConnectionGetInfo = warp_conn_get_info;
    drv->ConnectionGetObjects = warp_conn_get_objects;
    drv->ConnectionGetTableSchema = warp_conn_get_table_schema;
    drv->ConnectionGetTableTypes = warp_conn_get_table_types;
    drv->ConnectionReadPartition = warp_conn_read_partition;

    drv->StatementNew = warp_stmt_new;
    drv->StatementRelease = warp_stmt_release;
    drv->StatementSetSqlQuery = warp_stmt_set_sql_query;
    drv->StatementSetOption = warp_stmt_set_option;
    drv->StatementPrepare = warp_stmt_prepare;
    drv->StatementBind = warp_stmt_bind;
    drv->StatementBindStream = warp_stmt_bind_stream;
    drv->StatementExecuteQuery = warp_stmt_execute_query;
    drv->StatementExecutePartitions = warp_stmt_execute_partitions;
    drv->StatementGetParameterSchema = warp_stmt_get_param_schema;
    drv->StatementSetSubstraitPlan = warp_stmt_set_substrait;

    if (version >= ADBC_VERSION_1_1_0) {
        drv->ErrorGetDetailCount = warp_error_get_detail_count;
        drv->ErrorGetDetail = warp_error_get_detail;
        drv->ErrorFromArrayStream = warp_error_from_stream;
        drv->DatabaseGetOption = warp_db_get_opt;
        drv->DatabaseGetOptionBytes = warp_db_get_opt_bytes;
        drv->DatabaseGetOptionDouble = warp_db_get_opt_double;
        drv->DatabaseGetOptionInt = warp_db_get_opt_int;
        drv->DatabaseSetOptionBytes = warp_db_set_opt_bytes;
        drv->DatabaseSetOptionDouble = warp_db_set_opt_double;
        drv->DatabaseSetOptionInt = warp_db_set_opt_int;
        drv->ConnectionCancel = warp_conn_cancel;
        drv->ConnectionGetOption = warp_conn_get_opt;
        drv->ConnectionGetOptionBytes = warp_conn_get_opt_bytes;
        drv->ConnectionGetOptionDouble = warp_conn_get_opt_double;
        drv->ConnectionGetOptionInt = warp_conn_get_opt_int;
        drv->ConnectionGetStatistics = warp_conn_get_stats;
        drv->ConnectionGetStatisticNames = warp_conn_get_stat_names;
        drv->ConnectionSetOptionBytes = warp_conn_set_opt_bytes;
        drv->ConnectionSetOptionDouble = warp_conn_set_opt_double;
        drv->ConnectionSetOptionInt = warp_conn_set_opt_int;
        drv->StatementCancel = warp_stmt_cancel;
        drv->StatementExecuteSchema = warp_stmt_execute_schema;
        drv->StatementGetOption = warp_stmt_get_opt;
        drv->StatementGetOptionBytes = warp_stmt_get_opt_bytes;
        drv->StatementGetOptionDouble = warp_stmt_get_opt_double;
        drv->StatementGetOptionInt = warp_stmt_get_opt_int;
        drv->StatementSetOptionBytes = warp_stmt_set_opt_bytes;
        drv->StatementSetOptionDouble = warp_stmt_set_opt_double;
        drv->StatementSetOptionInt = warp_stmt_set_opt_int;
    }
    return ADBC_STATUS_OK;
}

ADBC_EXPORT AdbcStatusCode AdbcDriverInit(
    int version,
    void* raw_driver,
    struct AdbcError* error) {
    return WarpdbAdbcDriverInit(version, raw_driver, error);
}

}  // extern "C"
