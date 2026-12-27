#include "warpdb/adbc.h"
#include "warpdb/warpdb_c.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unistd.h>
#include <utility>
#include <vector>

#include "warpdb/json_mini.hpp"

namespace {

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

// -------------------------------------------------------------------------
// ArrowSchema deep-clone helper (so get_schema can be called independently of get_next)
// -------------------------------------------------------------------------
struct ClonedSchemaPriv {
    std::string format;
    std::string name;
    std::vector<char> metadata;
    std::vector<std::unique_ptr<ArrowSchema>> children;
    std::vector<ArrowSchema*> child_ptrs;
    std::unique_ptr<ArrowSchema> dict;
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

void clone_arrow_schema(const struct ArrowSchema* src, struct ArrowSchema* dst) {
    std::memset(dst, 0, sizeof(*dst));
    if (!src || !src->release) return;
    auto priv = std::make_unique<ClonedSchemaPriv>();
    priv->format = src->format ? src->format : "";
    priv->name = src->name ? src->name : "";
    dst->format = priv->format.c_str();
    dst->name = src->name ? priv->name.c_str() : nullptr;
    dst->flags = src->flags;
    dst->n_children = src->n_children;
    if (src->metadata) {
        int32_t npairs = 0;
        std::memcpy(&npairs, src->metadata, 4);
        size_t pos = 4;
        for (int32_t i = 0; i < npairs; ++i) {
            int32_t kl = 0; std::memcpy(&kl, src->metadata + pos, 4); pos += 4 + static_cast<size_t>(kl);
            int32_t vl = 0; std::memcpy(&vl, src->metadata + pos, 4); pos += 4 + static_cast<size_t>(vl);
        }
        priv->metadata.assign(src->metadata, src->metadata + pos);
        dst->metadata = priv->metadata.data();
    }
    if (src->n_children > 0 && src->children) {
        priv->children.reserve(static_cast<size_t>(src->n_children));
        priv->child_ptrs.reserve(static_cast<size_t>(src->n_children));
        for (int64_t i = 0; i < src->n_children; ++i) {
            auto ch = std::make_unique<ArrowSchema>();
            clone_arrow_schema(src->children[i], ch.get());
            priv->child_ptrs.push_back(ch.get());
            priv->children.push_back(std::move(ch));
        }
        dst->children = priv->child_ptrs.data();
    }
    if (src->dictionary) {
        priv->dict = std::make_unique<ArrowSchema>();
        clone_arrow_schema(src->dictionary, priv->dict.get());
        dst->dictionary = priv->dict.get();
    }
    dst->release = release_cloned_schema;
    dst->private_data = priv.release();
}

// -------------------------------------------------------------------------
// Single-batch ArrowArrayStream wrapper (zero-copy over warpdb_result_export_arrow)
// -------------------------------------------------------------------------
struct SingleBatchStreamPriv {
    ArrowSchema schema{};
    ArrowArray array{};
    std::string last_err;
    bool emitted = false;
};

int single_stream_get_schema(struct ArrowArrayStream* stream, struct ArrowSchema* out) {
    if (!stream || !stream->private_data || !out) return 22;
    auto* p = static_cast<SingleBatchStreamPriv*>(stream->private_data);
    clone_arrow_schema(&p->schema, out);
    return 0;
}

int single_stream_get_next(struct ArrowArrayStream* stream, struct ArrowArray* out) {
    if (!stream || !stream->private_data || !out) return 22;
    auto* p = static_cast<SingleBatchStreamPriv*>(stream->private_data);
    std::memset(out, 0, sizeof(*out));
    if (p->emitted || !p->array.release) return 0;
    *out = p->array;
    p->array.release = nullptr;
    p->emitted = true;
    return 0;
}

const char* single_stream_get_last_error(struct ArrowArrayStream* stream) {
    if (!stream || !stream->private_data) return nullptr;
    auto* p = static_cast<SingleBatchStreamPriv*>(stream->private_data);
    return p->last_err.empty() ? nullptr : p->last_err.c_str();
}

void single_stream_release(struct ArrowArrayStream* stream) {
    if (!stream || !stream->release) return;
    auto* p = static_cast<SingleBatchStreamPriv*>(stream->private_data);
    if (p) {
        if (p->array.release) p->array.release(&p->array);
        if (p->schema.release) p->schema.release(&p->schema);
        delete p;
    }
    stream->private_data = nullptr;
    stream->release = nullptr;
}

void init_single_batch_stream(struct ArrowArrayStream* out, ArrowSchema&& schema, ArrowArray&& array) {
    auto priv = std::make_unique<SingleBatchStreamPriv>();
    priv->schema = schema;
    priv->array = array;
    priv->emitted = false;
    out->get_schema = single_stream_get_schema;
    out->get_next = single_stream_get_next;
    out->get_last_error = single_stream_get_last_error;
    out->release = single_stream_release;
    out->private_data = priv.release();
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

// Convert `?` positional placeholders (outside quotes) to `$1, $2, ...`
std::string rewrite_qmark_params(const std::string& sql) {
    std::string out;
    out.reserve(sql.size() + 16);
    bool in_sq = false, in_dq = false;
    int pnum = 0;
    for (size_t i = 0; i < sql.size(); ++i) {
        char c = sql[i];
        if (c == '\'' && !in_dq) {
            in_sq = !in_sq;
            out.push_back(c);
        } else if (c == '"' && !in_sq) {
            in_dq = !in_dq;
            out.push_back(c);
        } else if (c == '?' && !in_sq && !in_dq) {
            out.push_back('$');
            out += std::to_string(++pnum);
        } else {
            out.push_back(c);
        }
    }
    return out;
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

// Extract row `r` of a bound Arrow struct batch into WarpDB options_json `{"params": {"1": ..., ...}}`
std::string arrow_row_to_params_json(const ArrowSchema& schema, const ArrowArray& array, int64_t r) {
    std::ostringstream oss;
    oss << "{\"params\":{";
    for (int64_t c = 0; c < schema.n_children && c < array.n_children; ++c) {
        if (c > 0) oss << ",";
        oss << "\"" << (c + 1) << "\":";
        const ArrowSchema* cs = schema.children[c];
        const ArrowArray* ca = array.children[c];
        int64_t idx = r + ca->offset;
        bool is_null = false;
        if (ca->buffers && ca->buffers[0]) {
            const auto* bm = static_cast<const uint8_t*>(ca->buffers[0]);
            if (((bm[idx >> 3] >> (idx & 7)) & 1U) == 0U) is_null = true;
        }
        if (is_null || !cs || !cs->format) {
            oss << "null";
            continue;
        }
        std::string fmt = cs->format;
        if (fmt == "b") {
            const auto* bm = static_cast<const uint8_t*>(ca->buffers[1]);
            bool v = ((bm[idx >> 3] >> (idx & 7)) & 1U) != 0U;
            oss << (v ? "true" : "false");
        } else if (fmt == "c") {
            oss << static_cast<int>(static_cast<const int8_t*>(ca->buffers[1])[idx]);
        } else if (fmt == "s") {
            oss << static_cast<int>(static_cast<const int16_t*>(ca->buffers[1])[idx]);
        } else if (fmt == "i") {
            oss << static_cast<const int32_t*>(ca->buffers[1])[idx];
        } else if (fmt == "l") {
            oss << static_cast<long long>(static_cast<const int64_t*>(ca->buffers[1])[idx]);
        } else if (fmt == "C") {
            oss << static_cast<unsigned>(static_cast<const uint8_t*>(ca->buffers[1])[idx]);
        } else if (fmt == "S") {
            oss << static_cast<unsigned>(static_cast<const uint16_t*>(ca->buffers[1])[idx]);
        } else if (fmt == "I") {
            oss << static_cast<const uint32_t*>(ca->buffers[1])[idx];
        } else if (fmt == "L") {
            oss << static_cast<unsigned long long>(static_cast<const uint64_t*>(ca->buffers[1])[idx]);
        } else if (fmt == "f") {
            char b[64];
            std::snprintf(b, sizeof(b), "%.9g", static_cast<double>(static_cast<const float*>(ca->buffers[1])[idx]));
            oss << b;
        } else if (fmt == "g") {
            char b[64];
            std::snprintf(b, sizeof(b), "%.17g", static_cast<const double*>(ca->buffers[1])[idx]);
            oss << b;
        } else if (fmt == "u") {
            const auto* offs = static_cast<const int32_t*>(ca->buffers[1]);
            const auto* chars = static_cast<const char*>(ca->buffers[2]);
            std::string sv(chars + offs[idx], static_cast<size_t>(offs[idx + 1] - offs[idx]));
            oss << warpdb::json_escape(sv);
        } else if (fmt == "U") {
            const auto* offs = static_cast<const int64_t*>(ca->buffers[1]);
            const auto* chars = static_cast<const char*>(ca->buffers[2]);
            std::string sv(chars + offs[idx], static_cast<size_t>(offs[idx + 1] - offs[idx]));
            oss << warpdb::json_escape(sv);
        } else {
            oss << "null";
        }
    }
    oss << "}}";
    return oss.str();
}

// -------------------------------------------------------------------------
// Core ADBC Objects: Database, Connection, Statement
// -------------------------------------------------------------------------

struct WarpAdbcDatabase {
    std::string db_dir;
    std::string backend;
    std::string cache_dir;
    std::string udf_policy;
    std::unordered_map<std::string, std::string> options;
    std::mutex mu;
    warpdb_session_t* sess = nullptr;
    int32_t threads = 0;
    bool owns_tmp_dir = false;
    bool initialized = false;
};

struct WarpAdbcConnection {
    WarpAdbcDatabase* db = nullptr;
    std::unordered_map<std::string, std::string> options;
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
    WarpAdbcConnection* conn = nullptr;
    std::string sql;
    std::string ingest_target;
    std::string ingest_mode = ADBC_INGEST_OPTION_MODE_CREATE;
    std::unordered_map<std::string, std::string> options;
    std::vector<BoundBatch> bound_batches;
    bool prepared = false;
};

// -------------------------------------------------------------------------
// Database methods
// -------------------------------------------------------------------------
AdbcStatusCode warp_db_new(struct AdbcDatabase* database, struct AdbcError* error) {
    if (!database) { set_adbc_error(error, "Null AdbcDatabase"); return ADBC_STATUS_INVALID_ARGUMENT; }
    database->private_data = new WarpAdbcDatabase();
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
    auto* db = static_cast<WarpAdbcDatabase*>(database->private_data);
    std::string k(key);
    std::string v = value ? std::string(value) : "";
    db->options[k] = v;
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
    }
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_db_init(struct AdbcDatabase* database, struct AdbcError* error) {
    if (!database || !database->private_data) {
        set_adbc_error(error, "Uninitialized AdbcDatabase");
        return ADBC_STATUS_INVALID_STATE;
    }
    auto* db = static_cast<WarpAdbcDatabase*>(database->private_data);
    if (db->db_dir.empty()) {
        char tmpl[] = "/tmp/warpdb_adbc_XXXXXX";
        char* d = ::mkdtemp(tmpl);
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

    db->sess = warpdb_open(db->db_dir.c_str(), db->backend.c_str(), db->cache_dir.c_str(), db->threads, 1);
    if (!db->sess) {
        const char* em = warpdb_last_error();
        set_adbc_error(error, em && *em ? em : "Failed to open WarpDB session");
        return ADBC_STATUS_INTERNAL;
    }
    if (!db->udf_policy.empty()) {
        if (warpdb_set_udf_policy(db->sess, db->udf_policy.c_str()) != 0) {
            set_adbc_error(error, warpdb_last_error());
            return ADBC_STATUS_INVALID_ARGUMENT;
        }
    }
    db->initialized = true;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_db_release(struct AdbcDatabase* database, struct AdbcError* error) {
    (void)error;
    if (!database || !database->private_data) return ADBC_STATUS_OK;
    auto* db = static_cast<WarpAdbcDatabase*>(database->private_data);
    if (db->sess) {
        warpdb_close(db->sess);
        db->sess = nullptr;
    }
    if (db->owns_tmp_dir && !db->db_dir.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(db->db_dir, ec);
    }
    delete db;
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
    std::string k(key);
    std::string v = value ? std::string(value) : "";
    c->options[k] = v;
    if (k == ADBC_CONNECTION_OPTION_AUTOCOMMIT) {
        bool enable = (v == ADBC_OPTION_VALUE_ENABLED || v == "1" || v == "TRUE");
        if (c->db && c->db->sess) {
            std::lock_guard<std::mutex> lk(c->db->mu);
            if (!enable && !c->in_tx) {
                warpdb_result_t* r = exec_sql_checked(c->db->sess, "BEGIN", "{}", error);
                if (!r) return ADBC_STATUS_INTERNAL;
                warpdb_result_free(r);
                c->in_tx = true;
            } else if (enable && c->in_tx) {
                warpdb_result_t* r = exec_sql_checked(c->db->sess, "COMMIT", "{}", error);
                if (!r) return ADBC_STATUS_INTERNAL;
                warpdb_result_free(r);
                c->in_tx = false;
            }
        }
        c->autocommit = enable;
        return ADBC_STATUS_OK;
    }
    return ADBC_STATUS_OK;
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
    auto* db = static_cast<WarpAdbcDatabase*>(database->private_data);
    if (!db->initialized || !db->sess) {
        set_adbc_error(error, "Database must be initialized before ConnectionInit");
        return ADBC_STATUS_INVALID_STATE;
    }
    c->db = db;
    if (!c->autocommit && !c->in_tx) {
        std::lock_guard<std::mutex> lk(db->mu);
        warpdb_result_t* r = exec_sql_checked(db->sess, "BEGIN", "{}", error);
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
    if (c->db && c->db->sess && c->in_tx) {
        std::lock_guard<std::mutex> lk(c->db->mu);
        warpdb_result_t* r = warpdb_execute(c->db->sess, "ROLLBACK", "{}");
        if (r) warpdb_result_free(r);
        c->in_tx = false;
    }
    delete c;
    connection->private_data = nullptr;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_conn_commit(struct AdbcConnection* connection, struct AdbcError* error) {
    if (!connection || !connection->private_data) return ADBC_STATUS_INVALID_STATE;
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    if (c->autocommit) {
        set_adbc_error(error, "Cannot commit when autocommit is enabled");
        return ADBC_STATUS_INVALID_STATE;
    }
    std::lock_guard<std::mutex> lk(c->db->mu);
    warpdb_result_t* r = exec_sql_checked(c->db->sess, "COMMIT", "{}", error);
    if (!r) return ADBC_STATUS_INTERNAL;
    warpdb_result_free(r);
    warpdb_result_t* b = exec_sql_checked(c->db->sess, "BEGIN", "{}", error);
    if (!b) { c->in_tx = false; return ADBC_STATUS_INTERNAL; }
    warpdb_result_free(b);
    c->in_tx = true;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_conn_rollback(struct AdbcConnection* connection, struct AdbcError* error) {
    if (!connection || !connection->private_data) return ADBC_STATUS_INVALID_STATE;
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    if (c->autocommit) {
        set_adbc_error(error, "Cannot rollback when autocommit is enabled");
        return ADBC_STATUS_INVALID_STATE;
    }
    std::lock_guard<std::mutex> lk(c->db->mu);
    warpdb_result_t* r = exec_sql_checked(c->db->sess, "ROLLBACK", "{}", error);
    if (!r) return ADBC_STATUS_INTERNAL;
    warpdb_result_free(r);
    warpdb_result_t* b = exec_sql_checked(c->db->sess, "BEGIN", "{}", error);
    if (!b) { c->in_tx = false; return ADBC_STATUS_INTERNAL; }
    warpdb_result_free(b);
    c->in_tx = true;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_conn_cancel(struct AdbcConnection* connection, struct AdbcError* error) {
    (void)error;
    if (!connection || !connection->private_data) return ADBC_STATUS_INVALID_STATE;
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    if (c->db && c->db->sess) warpdb_cancel(c->db->sess);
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
    std::lock_guard<std::mutex> lk(c->db->mu);
    warpdb_result_t* r = exec_sql_checked(c->db->sess, "SELECT 'TABLE' AS table_type UNION ALL SELECT 'VIEW' AS table_type", "{}", error);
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
    std::lock_guard<std::mutex> lk(c->db->mu);
    std::string q = "SELECT * FROM " + quote_sql_ident(table_name) + " LIMIT 0";
    warpdb_result_t* r = exec_sql_checked(c->db->sess, q, "{}", error);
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
    // Return vendor metadata cleanly as Arrow table
    std::vector<std::pair<uint32_t, std::string>> all_info = {
        {ADBC_INFO_VENDOR_NAME, "WarpDB"},
        {ADBC_INFO_VENDOR_VERSION, "1.4.1"},
        {ADBC_INFO_DRIVER_NAME, "WarpDB ADBC Driver"},
        {ADBC_INFO_DRIVER_VERSION, "1.4.1"},
        {ADBC_INFO_DRIVER_ARROW_VERSION, "1.1.0"},
    };
    std::ostringstream sql;
    bool first = true;
    for (const auto& kv : all_info) {
        if (info_codes && info_codes_length > 0) {
            bool wanted = false;
            for (size_t i = 0; i < info_codes_length; ++i) {
                if (info_codes[i] == kv.first) { wanted = true; break; }
            }
            if (!wanted) continue;
        }
        if (!first) sql << " UNION ALL ";
        first = false;
        sql << "SELECT CAST(" << kv.first << " AS BIGINT) AS info_name, '" << kv.second << "' AS info_value";
    }
    if (first) {
        sql << "SELECT CAST(0 AS BIGINT) AS info_name, '' AS info_value WHERE 1 = 0";
    }
    std::lock_guard<std::mutex> lk(c->db->mu);
    warpdb_result_t* r = exec_sql_checked(c->db->sess, sql.str(), "{}", error);
    if (!r) return ADBC_STATUS_INTERNAL;
    ArrowSchema sc{}; ArrowArray ar{};
    int rc = warpdb_result_export_arrow(r, &sc, &ar);
    warpdb_result_free(r);
    if (rc != 0) { set_adbc_error(error, warpdb_last_error()); return ADBC_STATUS_INTERNAL; }
    init_single_batch_stream(out, std::move(sc), std::move(ar));
    return ADBC_STATUS_OK;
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
    (void)depth; (void)catalog; (void)db_schema; (void)table_type; (void)column_name;
    if (!connection || !connection->private_data || !out) {
        set_adbc_error(error, "Invalid GetObjects arguments");
        return ADBC_STATUS_INVALID_ARGUMENT;
    }
    auto* c = static_cast<WarpAdbcConnection*>(connection->private_data);
    std::lock_guard<std::mutex> lk(c->db->mu);
    warpdb_result_t* tr = exec_sql_checked(c->db->sess, "SHOW TABLES", "{}", error);
    if (!tr) return ADBC_STATUS_INTERNAL;
    ArrowSchema tsc{}; ArrowArray tar{};
    int rc = warpdb_result_export_arrow(tr, &tsc, &tar);
    warpdb_result_free(tr);
    if (rc != 0) { set_adbc_error(error, warpdb_last_error()); return ADBC_STATUS_INTERNAL; }

    // Collect table names from SHOW TABLES result
    std::vector<std::string> tnames;
    if (tar.length > 0 && tar.n_children > 0 && tar.children[0]) {
        const ArrowArray* ca = tar.children[0];
        const ArrowSchema* cs = tsc.children[0];
        std::string fmt = (cs && cs->format) ? cs->format : "";
        for (int64_t i = 0; i < tar.length; ++i) {
            std::string nm;
            if (fmt == "u") {
                const auto* offs = static_cast<const int32_t*>(ca->buffers[1]);
                const auto* ch = static_cast<const char*>(ca->buffers[2]);
                nm.assign(ch + offs[i], static_cast<size_t>(offs[i + 1] - offs[i]));
            } else if (fmt == "U") {
                const auto* offs = static_cast<const int64_t*>(ca->buffers[1]);
                const auto* ch = static_cast<const char*>(ca->buffers[2]);
                nm.assign(ch + offs[i], static_cast<size_t>(offs[i + 1] - offs[i]));
            }
            if (!nm.empty() && (!table_name || std::strcmp(table_name, "%") == 0 || nm == table_name)) {
                tnames.push_back(std::move(nm));
            }
        }
    }
    if (tar.release) tar.release(&tar);
    if (tsc.release) tsc.release(&tsc);

    // Build nested ADBC GetObjects Arrow structure using WarpDB's native nested LIST/STRUCT compiler!
    std::ostringstream q;
    q << "SELECT 'warpdb' AS catalog_name, [{'db_schema_name': 'main', 'db_schema_tables': [";
    for (size_t i = 0; i < tnames.size(); ++i) {
        if (i > 0) q << ", ";
        std::string esc;
        for (char ch : tnames[i]) { if (ch == '\'') esc += "''"; else esc.push_back(ch); }
        q << "{'table_name': '" << esc << "', 'table_type': 'TABLE'}";
    }
    if (tnames.empty()) {
        q << "{'table_name': '', 'table_type': 'TABLE'}";
    }
    q << "]}] AS catalog_db_schemas";

    // Handle empty catalog cleanly by emitting empty table list via LIST_DISTINCT / empty struct array
    std::string final_q = tnames.empty()
        ? "SELECT 'warpdb' AS catalog_name, [{'db_schema_name': 'main', 'db_schema_tables': []}] AS catalog_db_schemas"
        : q.str();
    warpdb_result_t* r = exec_sql_checked(c->db->sess, final_q, "{}", error);
    if (!r) return ADBC_STATUS_INTERNAL;
    ArrowSchema sc{}; ArrowArray ar{};
    rc = warpdb_result_export_arrow(r, &sc, &ar);
    warpdb_result_free(r);
    if (rc != 0) { set_adbc_error(error, warpdb_last_error()); return ADBC_STATUS_INTERNAL; }
    init_single_batch_stream(out, std::move(sc), std::move(ar));
    return ADBC_STATUS_OK;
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
    auto* st = new WarpAdbcStatement();
    st->conn = static_cast<WarpAdbcConnection*>(connection->private_data);
    statement->private_data = st;
    return ADBC_STATUS_OK;
}

AdbcStatusCode warp_stmt_release(struct AdbcStatement* statement, struct AdbcError* error) {
    (void)error;
    if (!statement || !statement->private_data) return ADBC_STATUS_OK;
    delete static_cast<WarpAdbcStatement*>(statement->private_data);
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
    st->options[k] = v;
    if (k == ADBC_INGEST_OPTION_TARGET_TABLE) {
        st->ingest_target = v;
        return ADBC_STATUS_OK;
    }
    if (k == ADBC_INGEST_OPTION_MODE) {
        if (v != ADBC_INGEST_OPTION_MODE_CREATE && v != ADBC_INGEST_OPTION_MODE_APPEND &&
            v != ADBC_INGEST_OPTION_MODE_REPLACE && v != ADBC_INGEST_OPTION_MODE_CREATE_APPEND) {
            set_adbc_error(error, "Unsupported adbc.ingest.mode: " + v);
            return ADBC_STATUS_INVALID_ARGUMENT;
        }
        st->ingest_mode = v;
        return ADBC_STATUS_OK;
    }
    return ADBC_STATUS_OK;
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
    for (;;) {
        ArrowArray arr{};
        if (stream->get_next(stream, &arr) != 0) {
            const char* em = stream->get_last_error ? stream->get_last_error(stream) : nullptr;
            set_adbc_error(error, em && *em ? em : "Failed to read batch from bound ArrowArrayStream");
            if (root_sc.release) root_sc.release(&root_sc);
            stream->release(stream);
            return ADBC_STATUS_IO;
        }
        if (!arr.release) break;
        BoundBatch bb;
        clone_arrow_schema(&root_sc, &bb.schema);
        bb.array = arr;
        st->bound_batches.push_back(std::move(bb));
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
    auto* db = st->conn->db;
    std::lock_guard<std::mutex> lk(db->mu);

    // Path 1: Bulk Arrow Ingestion (ADBC_INGEST_OPTION_TARGET_TABLE)
    if (!st->ingest_target.empty()) {
        if (st->bound_batches.empty()) {
            set_adbc_error(error, "Bulk ingest requires bound Arrow data via Bind or BindStream");
            return ADBC_STATUS_INVALID_STATE;
        }
        bool exists = table_exists_in_session(db->sess, st->ingest_target);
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
        for (size_t bi = 0; bi < st->bound_batches.size(); ++bi) {
            auto& bb = st->bound_batches[bi];
            int64_t blen = bb.array.length;
            std::string tmp_name = "__adbc_ing_tmp";
            if (warpdb_register_arrow(db->sess, tmp_name.c_str(), &bb.schema, &bb.array) != 0) {
                set_adbc_error(error, warpdb_last_error());
                return ADBC_STATUS_INTERNAL;
            }
            std::string sql;
            if (bi == 0 && (st->ingest_mode == ADBC_INGEST_OPTION_MODE_REPLACE ||
                            st->ingest_mode == ADBC_INGEST_OPTION_MODE_CREATE ||
                            (st->ingest_mode == ADBC_INGEST_OPTION_MODE_CREATE_APPEND && !exists))) {
                sql = "CREATE OR REPLACE TABLE " + target_q + " AS SELECT * FROM " + tmp_name;
            } else {
                sql = "INSERT INTO " + target_q + " SELECT * FROM " + tmp_name;
            }
            warpdb_result_t* r = exec_sql_checked(db->sess, sql, "{}", error);
            if (!r) return ADBC_STATUS_INTERNAL;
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

    // Path 2: Parameterized execution with bound Arrow batch
    if (!st->bound_batches.empty()) {
        const auto& bb = st->bound_batches[0];
        if (out == nullptr && bb.array.length > 0) {
            // DML / multi-row executemany
            int64_t total = 0;
            for (int64_t r = 0; r < bb.array.length; ++r) {
                std::string opts_j = arrow_row_to_params_json(bb.schema, bb.array, r);
                warpdb_result_t* res = exec_sql_checked(db->sess, exec_sql, opts_j, error);
                if (!res) return ADBC_STATUS_INTERNAL;
                total += warpdb_result_num_rows(res);
                warpdb_result_free(res);
            }
            st->bound_batches.clear();
            if (rows_affected) *rows_affected = total;
            return ADBC_STATUS_OK;
        }
        std::string opts_j = (bb.array.length > 0) ? arrow_row_to_params_json(bb.schema, bb.array, 0) : "{}";
        warpdb_result_t* res = exec_sql_checked(db->sess, exec_sql, opts_j, error);
        st->bound_batches.clear();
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

    // Path 3: Direct SQL execution
    warpdb_result_t* res = exec_sql_checked(db->sess, exec_sql, "{}", error);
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
    std::lock_guard<std::mutex> lk(st->conn->db->mu);
    std::string q = "SELECT * FROM (" + rewrite_qmark_params(st->sql) + ") AS _adbc_sc LIMIT 0";
    warpdb_result_t* res = exec_sql_checked(st->conn->db->sess, q, "{}", error);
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
    if (st->conn && st->conn->db && st->conn->db->sess) warpdb_cancel(st->conn->db->sess);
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
    return copy_str_opt(static_cast<WarpAdbcDatabase*>(d->private_data)->options, k, v, l, e);
}
AdbcStatusCode warp_conn_get_opt(struct AdbcConnection* c, const char* k, char* v, size_t* l, struct AdbcError* e) {
    if (!c || !c->private_data) return ADBC_STATUS_INVALID_STATE;
    auto* cn = static_cast<WarpAdbcConnection*>(c->private_data);
    if (k && std::strcmp(k, ADBC_CONNECTION_OPTION_AUTOCOMMIT) == 0) {
        std::string val = cn->autocommit ? ADBC_OPTION_VALUE_ENABLED : ADBC_OPTION_VALUE_DISABLED;
        size_t need = val.size() + 1;
        if (v && l && *l >= need) std::memcpy(v, val.c_str(), need);
        if (l) *l = need;
        return ADBC_STATUS_OK;
    }
    return copy_str_opt(cn->options, k, v, l, e);
}
AdbcStatusCode warp_stmt_get_opt(struct AdbcStatement* s, const char* k, char* v, size_t* l, struct AdbcError* e) {
    if (!s || !s->private_data) return ADBC_STATUS_INVALID_STATE;
    return copy_str_opt(static_cast<WarpAdbcStatement*>(s->private_data)->options, k, v, l, e);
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
        drv->ConnectionCancel = warp_conn_cancel;
        drv->ConnectionGetOption = warp_conn_get_opt;
        drv->StatementCancel = warp_stmt_cancel;
        drv->StatementExecuteSchema = warp_stmt_execute_schema;
        drv->StatementGetOption = warp_stmt_get_opt;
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
