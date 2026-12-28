#define NAPI_VERSION 8
#include <node_api.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

#include "warpdb/warpdb_c.h"

namespace {

static constexpr napi_type_tag kWarpConnTypeTag = {
    0x776172706462636fULL,
    0x6e6e5f76315f7461ULL,
};

static constexpr int kMaxArrowDepth = 64;
static constexpr int64_t kJsMaxSafeInt = 9007199254740991LL;
static constexpr int64_t kJsMinSafeInt = -9007199254740991LL;

struct NodeConnWrap {
    warpdb_session_t* sess = nullptr;
};

void throw_if_not_pending(napi_env env, const char* msg, bool is_type_err = false) {
    bool pending = false;
    if (napi_is_exception_pending(env, &pending) == napi_ok && pending) return;
    if (is_type_err) napi_throw_type_error(env, nullptr, msg);
    else napi_throw_error(env, nullptr, msg);
}

void throw_warp_err(napi_env env, const std::string& fallback) {
    const char* em = warpdb_last_error();
    std::string msg = (em && *em) ? std::string(em) : fallback;
    throw_if_not_pending(env, msg.c_str(), false);
}

bool check_status(napi_env env, napi_status st, const char* ctx) {
    if (st == napi_ok) return true;
    throw_if_not_pending(env, ctx, false);
    return false;
}

NodeConnWrap* unwrap_conn_raw(napi_env env, napi_value val) {
    napi_valuetype vt = napi_undefined;
    if (napi_typeof(env, val, &vt) != napi_ok || vt != napi_external) {
        throw_if_not_pending(env, "Invalid WarpDB connection handle", true);
        return nullptr;
    }
    bool tagged = false;
    if (napi_check_object_type_tag(env, val, &kWarpConnTypeTag, &tagged) != napi_ok || !tagged) {
        throw_if_not_pending(env, "Invalid WarpDB connection handle (type tag mismatch)", true);
        return nullptr;
    }
    void* ptr = nullptr;
    if (napi_get_value_external(env, val, &ptr) != napi_ok || !ptr) {
        throw_if_not_pending(env, "Invalid WarpDB connection handle", true);
        return nullptr;
    }
    return static_cast<NodeConnWrap*>(ptr);
}

NodeConnWrap* unwrap_conn(napi_env env, size_t argc, napi_value* argv, size_t min_args) {
    if (argc < min_args) {
        throw_if_not_pending(env, "Too few arguments", true);
        return nullptr;
    }
    NodeConnWrap* wrap = unwrap_conn_raw(env, argv[0]);
    if (!wrap) return nullptr;
    if (!wrap->sess) {
        throw_if_not_pending(env, "Connection closed", false);
        return nullptr;
    }
    return wrap;
}

bool require_utf8(napi_env env, napi_value v, std::string& out, const char* arg_name) {
    napi_valuetype vt = napi_undefined;
    if (napi_typeof(env, v, &vt) != napi_ok || vt != napi_string) {
        std::string msg = std::string("Expected string argument for ") + arg_name;
        throw_if_not_pending(env, msg.c_str(), true);
        return false;
    }
    size_t len = 0;
    if (!check_status(env, napi_get_value_string_utf8(env, v, nullptr, 0, &len), "Failed to measure UTF-8 string")) {
        return false;
    }
    out.assign(len, '\0');
    if (len > 0) {
        size_t copied = 0;
        if (!check_status(env, napi_get_value_string_utf8(env, v, out.data(), len + 1, &copied), "Failed to read UTF-8 string")) {
            return false;
        }
        out.resize(copied);
    }
    return true;
}

bool optional_utf8(napi_env env, napi_value v, std::string& out, const char* arg_name) {
    napi_valuetype vt = napi_undefined;
    if (!check_status(env, napi_typeof(env, v, &vt), "Failed to inspect argument type")) return false;
    if (vt == napi_undefined || vt == napi_null) {
        out.clear();
        return true;
    }
    return require_utf8(env, v, out, arg_name);
}

bool optional_int32(napi_env env, napi_value v, int32_t& out, int32_t default_val, const char* arg_name) {
    napi_valuetype vt = napi_undefined;
    if (!check_status(env, napi_typeof(env, v, &vt), "Failed to inspect argument type")) return false;
    if (vt == napi_undefined || vt == napi_null) {
        out = default_val;
        return true;
    }
    if (vt != napi_number) {
        std::string msg = std::string("Expected integer argument for ") + arg_name;
        throw_if_not_pending(env, msg.c_str(), true);
        return false;
    }
    return check_status(env, napi_get_value_int32(env, v, &out), "Failed to read int32 argument");
}

bool require_bool_flag(napi_env env, napi_value v, bool& out, const char* arg_name) {
    napi_valuetype vt = napi_undefined;
    if (!check_status(env, napi_typeof(env, v, &vt), "Failed to inspect argument type")) return false;
    if (vt == napi_boolean) {
        return check_status(env, napi_get_value_bool(env, v, &out), "Failed to read boolean argument");
    }
    if (vt == napi_number) {
        int32_t iv = 0;
        if (!check_status(env, napi_get_value_int32(env, v, &iv), "Failed to read integer flag")) return false;
        out = (iv != 0);
        return true;
    }
    std::string msg = std::string("Expected boolean argument for ") + arg_name;
    throw_if_not_pending(env, msg.c_str(), true);
    return false;
}

bool define_own_data_prop(napi_env env, napi_value obj, napi_value key_val, napi_value val) {
    napi_valuetype kvt = napi_undefined;
    if (!check_status(env, napi_typeof(env, key_val, &kvt), "Failed to inspect property key type")) return false;
    napi_value prop_key = key_val;
    if (kvt != napi_string && kvt != napi_symbol) {
        if (!check_status(env, napi_coerce_to_string(env, key_val, &prop_key), "Failed to coerce map key to string")) {
            return false;
        }
    }
    napi_property_descriptor pd{};
    pd.utf8name = nullptr;
    pd.name = prop_key;
    pd.value = val;
    pd.attributes = static_cast<napi_property_attributes>(napi_writable | napi_enumerable | napi_configurable);
    return check_status(env, napi_define_properties(env, obj, 1, &pd), "Failed to define own property");
}

bool create_js_int64_exact(napi_env env, int64_t v, napi_value* out) {
    if (v > kJsMaxSafeInt || v < kJsMinSafeInt) {
        return check_status(env, napi_create_bigint_int64(env, v, out), "Failed to create BigInt");
    }
    return check_status(env, napi_create_int64(env, v, out), "Failed to create int64 Number");
}

bool arrow_is_valid(const ArrowArray* arr, int64_t idx) {
    if (idx < 0 || !arr || !arr->buffers || arr->n_buffers <= 0 || !arr->buffers[0] || arr->null_count == 0) {
        return idx >= 0;
    }
    const auto* bm = static_cast<const uint8_t*>(arr->buffers[0]);
    return ((bm[static_cast<size_t>(idx >> 3)] >> (idx & 7)) & 1U) != 0U;
}

bool checked_add_i64(int64_t a, int64_t b, int64_t& out) {
    __int128 sum = static_cast<__int128>(a) + static_cast<__int128>(b);
    if (sum < std::numeric_limits<int64_t>::min() || sum > std::numeric_limits<int64_t>::max()) return false;
    out = static_cast<int64_t>(sum);
    return true;
}

bool arrow_cell_to_js(napi_env env, const ArrowSchema* sc, const ArrowArray* ar, int64_t row, int depth, napi_value* out) {
    if (depth > kMaxArrowDepth) {
        throw_if_not_pending(env, "Maximum Arrow nesting depth exceeded", false);
        return false;
    }
    if (!sc || !ar || row < 0 || ar->length < 0 || ar->offset < 0 || row >= ar->length) {
        return check_status(env, napi_get_null(env, out), "Failed to create null");
    }
    int64_t idx = 0;
    if (!checked_add_i64(row, ar->offset, idx) || idx < 0) {
        throw_if_not_pending(env, "Arrow index overflow", false);
        return false;
    }
    if (!arrow_is_valid(ar, idx)) {
        return check_status(env, napi_get_null(env, out), "Failed to create null");
    }
    if (ar->n_buffers < 0 || (ar->n_buffers > 0 && !ar->buffers)) {
        throw_if_not_pending(env, "Invalid Arrow array buffers", false);
        return false;
    }

    auto require_buf = [&](int64_t bi) -> const void* {
        if (bi < 0 || bi >= ar->n_buffers || !ar->buffers || !ar->buffers[bi]) {
            throw_if_not_pending(env, "Arrow array missing required buffer", false);
            return nullptr;
        }
        return ar->buffers[bi];
    };

    std::string_view fmt = sc->format ? std::string_view(sc->format) : std::string_view{};
    if (fmt == "b") {
        const auto* bm = static_cast<const uint8_t*>(require_buf(1));
        if (!bm) return false;
        bool v = ((bm[static_cast<size_t>(idx >> 3)] >> (idx & 7)) & 1U) != 0U;
        return check_status(env, napi_get_boolean(env, v, out), "Failed to create boolean");
    }
    if (fmt == "i" || fmt == "tdD") {
        const auto* p = static_cast<const int32_t*>(require_buf(1));
        if (!p) return false;
        return check_status(env, napi_create_int32(env, p[idx], out), "Failed to create int32");
    }
    if (fmt == "l" || fmt == "ttu" || fmt.starts_with("tsu:")) {
        const auto* p = static_cast<const int64_t*>(require_buf(1));
        if (!p) return false;
        return create_js_int64_exact(env, p[idx], out);
    }
    if (fmt == "f") {
        const auto* p = static_cast<const float*>(require_buf(1));
        if (!p) return false;
        return check_status(env, napi_create_double(env, static_cast<double>(p[idx]), out), "Failed to create double");
    }
    if (fmt == "g") {
        const auto* p = static_cast<const double*>(require_buf(1));
        if (!p) return false;
        return check_status(env, napi_create_double(env, p[idx], out), "Failed to create double");
    }
    if (fmt == "u") {
        const auto* offs = static_cast<const int32_t*>(require_buf(1));
        if (!offs) return false;
        if (ar->n_buffers < 3) {
            throw_if_not_pending(env, "Arrow string array missing data buffer", false);
            return false;
        }
        const auto* ch = static_cast<const char*>(ar->buffers[2]);
        int32_t a = offs[idx], b = offs[idx + 1];
        if (a < 0 || b < a) {
            throw_if_not_pending(env, "Arrow string offsets invalid", false);
            return false;
        }
        size_t n = static_cast<size_t>(static_cast<int64_t>(b) - static_cast<int64_t>(a));
        if (n == 0) return check_status(env, napi_create_string_utf8(env, "", 0, out), "Failed to create empty string");
        if (!ch) {
            throw_if_not_pending(env, "Arrow string data buffer null", false);
            return false;
        }
        return check_status(env, napi_create_string_utf8(env, ch + a, n, out), "Failed to create string");
    }
    if (fmt == "U") {
        const auto* offs = static_cast<const int64_t*>(require_buf(1));
        if (!offs) return false;
        if (ar->n_buffers < 3) {
            throw_if_not_pending(env, "Arrow large_string array missing data buffer", false);
            return false;
        }
        const auto* ch = static_cast<const char*>(ar->buffers[2]);
        int64_t a = offs[idx], b = offs[idx + 1];
        if (a < 0 || b < a) {
            throw_if_not_pending(env, "Arrow large_string offsets invalid", false);
            return false;
        }
        uint64_t un = static_cast<uint64_t>(b) - static_cast<uint64_t>(a);
        if (un > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
            throw_if_not_pending(env, "Arrow large_string size overflow", false);
            return false;
        }
        size_t n = static_cast<size_t>(un);
        if (n == 0) return check_status(env, napi_create_string_utf8(env, "", 0, out), "Failed to create empty string");
        if (!ch) {
            throw_if_not_pending(env, "Arrow large_string data buffer null", false);
            return false;
        }
        return check_status(env, napi_create_string_utf8(env, ch + a, n, out), "Failed to create string");
    }
    if (fmt.starts_with("d:")) {
        std::string_view body = fmt.substr(2);
        size_t c1 = body.find(',');
        if (c1 == std::string_view::npos) {
            return check_status(env, napi_get_null(env, out), "Failed to create null");
        }
        std::string_view rest = body.substr(c1 + 1);
        size_t c2 = rest.find(',');
        if (c2 != std::string_view::npos) {
            std::string_view bw_sv = rest.substr(c2 + 1);
            if (bw_sv != "128") {
                throw_if_not_pending(env, "Unsupported non-128-bit Arrow decimal", false);
                return false;
            }
            rest = rest.substr(0, c2);
        }
        int scale = std::atoi(std::string(rest).c_str());
        const auto* raw_bytes = static_cast<const uint8_t*>(require_buf(1));
        if (!raw_bytes) return false;
        __int128 raw = 0;
        std::memcpy(&raw, raw_bytes + static_cast<size_t>(idx) * 16, 16);
        double dv = static_cast<double>(raw) / std::pow(10.0, static_cast<double>(scale));
        return check_status(env, napi_create_double(env, dv, out), "Failed to create decimal double");
    }
    if (fmt == "+l" || fmt == "+L") {
        if (sc->n_children < 1 || ar->n_children < 1 || !sc->children || !ar->children ||
            !sc->children[0] || !ar->children[0]) {
            throw_if_not_pending(env, "Arrow LIST missing child", false);
            return false;
        }
        int64_t a = 0, b = 0;
        if (fmt == "+l") {
            const auto* offs = static_cast<const int32_t*>(require_buf(1));
            if (!offs) return false;
            a = offs[idx]; b = offs[idx + 1];
        } else {
            const auto* offs = static_cast<const int64_t*>(require_buf(1));
            if (!offs) return false;
            a = offs[idx]; b = offs[idx + 1];
        }
        if (a < 0 || b < a || b > ar->children[0]->length) {
            throw_if_not_pending(env, "Arrow LIST offsets out of bounds", false);
            return false;
        }
        size_t len = static_cast<size_t>(b - a);
        if (!check_status(env, napi_create_array_with_length(env, len, out), "Failed to create JS array")) return false;
        for (int64_t k = a; k < b; ++k) {
            napi_value el = nullptr;
            if (!arrow_cell_to_js(env, sc->children[0], ar->children[0], k, depth + 1, &el)) return false;
            if (!check_status(env, napi_set_element(env, *out, static_cast<uint32_t>(k - a), el), "Failed to set JS array element")) {
                return false;
            }
        }
        return true;
    }
    if (fmt == "+s") {
        if (sc->n_children < 0 || ar->n_children < sc->n_children ||
            (sc->n_children > 0 && (!sc->children || !ar->children))) {
            throw_if_not_pending(env, "Arrow STRUCT children invalid", false);
            return false;
        }
        if (!check_status(env, napi_create_object(env, out), "Failed to create JS struct object")) return false;
        for (int64_t f = 0; f < sc->n_children; ++f) {
            const char* fn = (sc->children[f] && sc->children[f]->name) ? sc->children[f]->name : "";
            napi_value key_val = nullptr;
            if (!check_status(env, napi_create_string_utf8(env, fn, NAPI_AUTO_LENGTH, &key_val), "Failed to create struct field name")) {
                return false;
            }
            napi_value fv = nullptr;
            if (!arrow_cell_to_js(env, sc->children[f], ar->children[f], idx, depth + 1, &fv)) return false;
            if (!define_own_data_prop(env, *out, key_val, fv)) return false;
        }
        return true;
    }
    if (fmt == "+m") {
        if (sc->n_children < 1 || ar->n_children < 1 || !sc->children || !ar->children ||
            !sc->children[0] || !ar->children[0]) {
            throw_if_not_pending(env, "Arrow MAP missing entries child", false);
            return false;
        }
        const ArrowSchema* es = sc->children[0];
        const ArrowArray* ea = ar->children[0];
        if (es->n_children < 2 || ea->n_children < 2 || !es->children || !ea->children ||
            !es->children[0] || !es->children[1] || !ea->children[0] || !ea->children[1]) {
            throw_if_not_pending(env, "Arrow MAP entries struct invalid", false);
            return false;
        }
        const auto* offs = static_cast<const int32_t*>(require_buf(1));
        if (!offs) return false;
        int32_t a = offs[idx], b = offs[idx + 1];
        if (a < 0 || b < a || static_cast<int64_t>(b) > ea->length || ea->offset < 0) {
            throw_if_not_pending(env, "Arrow MAP offsets out of bounds", false);
            return false;
        }
        if (!check_status(env, napi_create_object(env, out), "Failed to create JS map object")) return false;
        for (int32_t k = a; k < b; ++k) {
            int64_t entry_idx = 0;
            if (!checked_add_i64(static_cast<int64_t>(k), ea->offset, entry_idx)) {
                throw_if_not_pending(env, "Arrow MAP entry index overflow", false);
                return false;
            }
            napi_value kv = nullptr, vv = nullptr;
            if (!arrow_cell_to_js(env, es->children[0], ea->children[0], entry_idx, depth + 1, &kv)) return false;
            if (!arrow_cell_to_js(env, es->children[1], ea->children[1], entry_idx, depth + 1, &vv)) return false;
            if (!define_own_data_prop(env, *out, kv, vv)) return false;
        }
        return true;
    }
    return check_status(env, napi_get_null(env, out), "Failed to create null");
}

void finalize_conn(napi_env env, void* data, void* hint) {
    (void)env; (void)hint;
    auto* wrap = static_cast<NodeConnWrap*>(data);
    if (!wrap) return;
    if (wrap->sess) {
        warpdb_close(wrap->sess);
        wrap->sess = nullptr;
    }
    delete wrap;
}

napi_value js_open(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value argv[5];
    if (!check_status(env, napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr), "Failed to get arguments")) {
        return nullptr;
    }

    std::string db_dir, backend, cache_dir;
    int32_t threads = 0, persistent = 1;
    if (argc >= 1 && !optional_utf8(env, argv[0], db_dir, "dbDir")) return nullptr;
    if (argc >= 2 && !optional_utf8(env, argv[1], backend, "backend")) return nullptr;
    if (argc >= 3 && !optional_utf8(env, argv[2], cache_dir, "cacheDir")) return nullptr;
    if (argc >= 4 && !optional_int32(env, argv[3], threads, 0, "threads")) return nullptr;
    if (argc >= 5 && !optional_int32(env, argv[4], persistent, 1, "persistentWorkers")) return nullptr;

    if (db_dir == ":memory:") db_dir.clear();
    std::error_code ec;
    if (!db_dir.empty()) std::filesystem::create_directories(db_dir, ec);
    if (!cache_dir.empty()) std::filesystem::create_directories(cache_dir, ec);

    warpdb_session_t* sess = warpdb_open(db_dir.c_str(), backend.c_str(), cache_dir.c_str(), threads, persistent);
    if (!sess) {
        throw_warp_err(env, "warpdb_open failed");
        return nullptr;
    }
    auto* wrap = new NodeConnWrap{sess};
    napi_value ext = nullptr;
    if (napi_create_external(env, wrap, finalize_conn, nullptr, &ext) != napi_ok) {
        warpdb_close(wrap->sess);
        delete wrap;
        throw_if_not_pending(env, "Failed to create connection handle", false);
        return nullptr;
    }
    if (!check_status(env, napi_type_tag_object(env, ext, &kWarpConnTypeTag), "Failed to tag connection handle")) {
        return nullptr;
    }
    return ext;
}

napi_value js_close(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    if (!check_status(env, napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr), "Failed to get arguments")) {
        return nullptr;
    }
    if (argc < 1) {
        throw_if_not_pending(env, "Too few arguments", true);
        return nullptr;
    }
    NodeConnWrap* wrap = unwrap_conn_raw(env, argv[0]);
    if (!wrap) return nullptr;
    if (wrap->sess) {
        warpdb_close(wrap->sess);
        wrap->sess = nullptr;
    }
    napi_value undef = nullptr;
    if (!check_status(env, napi_get_undefined(env, &undef), "Failed to get undefined")) return nullptr;
    return undef;
}

napi_value js_cancel(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    if (!check_status(env, napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr), "Failed to get arguments")) {
        return nullptr;
    }
    if (argc < 1) {
        throw_if_not_pending(env, "Too few arguments", true);
        return nullptr;
    }
    NodeConnWrap* wrap = unwrap_conn_raw(env, argv[0]);
    if (!wrap) return nullptr;
    if (wrap->sess) {
        (void)warpdb_cancel(wrap->sess);
    }
    napi_value undef = nullptr;
    if (!check_status(env, napi_get_undefined(env, &undef), "Failed to get undefined")) return nullptr;
    return undef;
}

napi_value js_set_udf_policy(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2];
    if (!check_status(env, napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr), "Failed to get arguments")) {
        return nullptr;
    }
    auto* wrap = unwrap_conn(env, argc, argv, 2);
    if (!wrap) return nullptr;
    std::string policy;
    if (!require_utf8(env, argv[1], policy, "policy")) return nullptr;
    if (warpdb_set_udf_policy(wrap->sess, policy.c_str()) != 0) {
        throw_warp_err(env, "warpdb_set_udf_policy failed");
        return nullptr;
    }
    napi_value undef = nullptr;
    if (!check_status(env, napi_get_undefined(env, &undef), "Failed to get undefined")) return nullptr;
    return undef;
}

napi_value js_set_allow_local_io(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2];
    if (!check_status(env, napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr), "Failed to get arguments")) {
        return nullptr;
    }
    auto* wrap = unwrap_conn(env, argc, argv, 2);
    if (!wrap) return nullptr;
    bool allow = true;
    if (!require_bool_flag(env, argv[1], allow, "allowLocalIo")) return nullptr;
    if (warpdb_set_allow_local_io(wrap->sess, allow ? 1 : 0) != 0) {
        throw_warp_err(env, "warpdb_set_allow_local_io failed");
        return nullptr;
    }
    napi_value undef = nullptr;
    if (!check_status(env, napi_get_undefined(env, &undef), "Failed to get undefined")) return nullptr;
    return undef;
}

napi_value js_get_allow_local_io(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    if (!check_status(env, napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr), "Failed to get arguments")) {
        return nullptr;
    }
    auto* wrap = unwrap_conn(env, argc, argv, 1);
    if (!wrap) return nullptr;
    int32_t v = warpdb_get_allow_local_io(wrap->sess);
    if (v < 0) {
        throw_warp_err(env, "warpdb_get_allow_local_io failed");
        return nullptr;
    }
    napi_value out = nullptr;
    if (!check_status(env, napi_get_boolean(env, v != 0, &out), "Failed to create boolean")) return nullptr;
    return out;
}

napi_value js_default_backend(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    if (!check_status(env, napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr), "Failed to get arguments")) {
        return nullptr;
    }
    auto* wrap = unwrap_conn(env, argc, argv, 1);
    if (!wrap) return nullptr;
    const char* b = warpdb_default_backend(wrap->sess);
    napi_value out = nullptr;
    if (!check_status(env, napi_create_string_utf8(env, b ? b : "ftlc", NAPI_AUTO_LENGTH, &out), "Failed to create backend string")) {
        return nullptr;
    }
    return out;
}

napi_value js_register_table(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    if (!check_status(env, napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr), "Failed to get arguments")) {
        return nullptr;
    }
    auto* wrap = unwrap_conn(env, argc, argv, 3);
    if (!wrap) return nullptr;
    std::string name, dir;
    if (!require_utf8(env, argv[1], name, "name")) return nullptr;
    if (!require_utf8(env, argv[2], dir, "dirPath")) return nullptr;
    if (warpdb_register_table(wrap->sess, name.c_str(), dir.c_str()) != 0) {
        throw_warp_err(env, "warpdb_register_table failed");
        return nullptr;
    }
    napi_value undef = nullptr;
    if (!check_status(env, napi_get_undefined(env, &undef), "Failed to get undefined")) return nullptr;
    return undef;
}

napi_value js_register_udf(napi_env env, napi_callback_info info) {
    size_t argc = 6;
    napi_value argv[6];
    if (!check_status(env, napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr), "Failed to get arguments")) {
        return nullptr;
    }
    auto* wrap = unwrap_conn(env, argc, argv, 5);
    if (!wrap) return nullptr;
    std::string name, args_j, ret_t, body, helpers;
    if (!require_utf8(env, argv[1], name, "name")) return nullptr;
    if (!require_utf8(env, argv[2], args_j, "argsJson")) return nullptr;
    if (!require_utf8(env, argv[3], ret_t, "retType")) return nullptr;
    if (!require_utf8(env, argv[4], body, "body")) return nullptr;
    if (argc >= 6 && !optional_utf8(env, argv[5], helpers, "helpers")) return nullptr;
    if (warpdb_register_udf(wrap->sess, name.c_str(), args_j.c_str(), ret_t.c_str(), body.c_str(), helpers.c_str()) != 0) {
        throw_warp_err(env, "warpdb_register_udf failed");
        return nullptr;
    }
    napi_value undef = nullptr;
    if (!check_status(env, napi_get_undefined(env, &undef), "Failed to get undefined")) return nullptr;
    return undef;
}

napi_value js_execute(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    if (!check_status(env, napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr), "Failed to get arguments")) {
        return nullptr;
    }
    auto* wrap = unwrap_conn(env, argc, argv, 2);
    if (!wrap) return nullptr;
    std::string sql, opts = "{}";
    if (!require_utf8(env, argv[1], sql, "sql")) return nullptr;
    if (argc >= 3) {
        if (!optional_utf8(env, argv[2], opts, "optionsJson")) return nullptr;
        if (opts.empty()) opts = "{}";
    }

    warpdb_result_t* res = warpdb_execute(wrap->sess, sql.c_str(), opts.c_str());
    if (!res) {
        throw_warp_err(env, "warpdb_execute failed");
        return nullptr;
    }
    int64_t nrows = warpdb_result_num_rows(res);
    const char* sjson = warpdb_result_stats_json(res);
    std::string stats_str = sjson ? std::string(sjson) : "{}";

    ArrowSchema sc{};
    ArrowArray ar{};
    int rc = warpdb_result_export_arrow(res, &sc, &ar);
    warpdb_result_free(res);
    struct ArrowReleaseGuard {
        ArrowSchema* s;
        ArrowArray* a;
        ~ArrowReleaseGuard() {
            if (a && a->release) a->release(a);
            if (s && s->release) s->release(s);
        }
    } guard{&sc, &ar};
    if (rc != 0) {
        throw_warp_err(env, "warpdb_result_export_arrow failed");
        return nullptr;
    }

    if (sc.n_children < 0 || ar.n_children < sc.n_children ||
        (sc.n_children > 0 && (!sc.children || !ar.children))) {
        throw_if_not_pending(env, "Exported Arrow table has invalid column metadata", false);
        return nullptr;
    }

    napi_value cols_arr = nullptr;
    if (!check_status(env, napi_create_array_with_length(env, static_cast<size_t>(sc.n_children), &cols_arr), "Failed to create columns array")) {
        return nullptr;
    }
    for (int64_t c = 0; c < sc.n_children; ++c) {
        std::string cn = (sc.children[c] && sc.children[c]->name) ? sc.children[c]->name : ("col_" + std::to_string(c));
        napi_value jcn = nullptr;
        if (!check_status(env, napi_create_string_utf8(env, cn.data(), cn.size(), &jcn), "Failed to create column name")) {
            return nullptr;
        }
        if (!check_status(env, napi_set_element(env, cols_arr, static_cast<uint32_t>(c), jcn), "Failed to store column name")) {
            return nullptr;
        }
    }

    napi_value rows_arr = nullptr;
    if (!check_status(env, napi_create_array_with_length(env, static_cast<size_t>(nrows > 0 ? nrows : 0), &rows_arr), "Failed to create rows array")) {
        return nullptr;
    }
    for (int64_t r = 0; r < nrows; ++r) {
        napi_handle_scope scope = nullptr;
        if (!check_status(env, napi_open_handle_scope(env, &scope), "Failed to open handle scope")) return nullptr;
        struct ScopeCloser {
            napi_env e;
            napi_handle_scope s;
            ~ScopeCloser() { if (s) napi_close_handle_scope(e, s); }
        } scope_guard{env, scope};

        napi_value row_v = nullptr;
        if (!check_status(env, napi_create_array_with_length(env, static_cast<size_t>(sc.n_children), &row_v), "Failed to create row array")) {
            return nullptr;
        }
        for (int64_t c = 0; c < sc.n_children; ++c) {
            napi_value cv = nullptr;
            if (!arrow_cell_to_js(env, sc.children[c], ar.children[c], r, 0, &cv)) {
                return nullptr;
            }
            if (!check_status(env, napi_set_element(env, row_v, static_cast<uint32_t>(c), cv), "Failed to set row cell")) {
                return nullptr;
            }
        }
        if (!check_status(env, napi_set_element(env, rows_arr, static_cast<uint32_t>(r), row_v), "Failed to append row")) {
            return nullptr;
        }
    }

    napi_value out = nullptr;
    if (!check_status(env, napi_create_object(env, &out), "Failed to create result object")) return nullptr;
    napi_value jnrows = nullptr, jstats = nullptr;
    if (!create_js_int64_exact(env, nrows, &jnrows)) return nullptr;
    if (!check_status(env, napi_create_string_utf8(env, stats_str.data(), stats_str.size(), &jstats), "Failed to create stats string")) {
        return nullptr;
    }
    if (!check_status(env, napi_set_named_property(env, out, "numRows", jnrows), "Failed to set numRows")) return nullptr;
    if (!check_status(env, napi_set_named_property(env, out, "columns", cols_arr), "Failed to set columns")) return nullptr;
    if (!check_status(env, napi_set_named_property(env, out, "rows", rows_arr), "Failed to set rows")) return nullptr;
    if (!check_status(env, napi_set_named_property(env, out, "statsJson", jstats), "Failed to set statsJson")) return nullptr;
    return out;
}

napi_value init_addon(napi_env env, napi_value exports) {
    napi_property_descriptor props[] = {
        {"open", nullptr, js_open, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"close", nullptr, js_close, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cancel", nullptr, js_cancel, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setUdfPolicy", nullptr, js_set_udf_policy, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"setAllowLocalIo", nullptr, js_set_allow_local_io, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"getAllowLocalIo", nullptr, js_get_allow_local_io, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"defaultBackend", nullptr, js_default_backend, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"registerTable", nullptr, js_register_table, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"registerUdf", nullptr, js_register_udf, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"execute", nullptr, js_execute, nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    if (!check_status(env, napi_define_properties(env, exports, sizeof(props) / sizeof(props[0]), props), "Failed to define addon exports")) {
        return nullptr;
    }
    return exports;
}

}  // namespace

NAPI_MODULE(NODE_GYP_MODULE_NAME, init_addon)
