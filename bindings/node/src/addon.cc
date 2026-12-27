#define NAPI_VERSION 8
#include <node_api.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <unistd.h>
#include <vector>

#include "warpdb/warpdb_c.h"

namespace {

std::atomic<uint64_t> g_node_tmp_seq{1};

struct NodeConnWrap {
    warpdb_session_t* sess = nullptr;
    std::string owned_tmp_dir;
};

void throw_warp_err(napi_env env, const std::string& fallback) {
    const char* em = warpdb_last_error();
    std::string msg = (em && *em) ? std::string(em) : fallback;
    napi_throw_error(env, nullptr, msg.c_str());
}

std::string get_utf8(napi_env env, napi_value v) {
    size_t len = 0;
    napi_get_value_string_utf8(env, v, nullptr, 0, &len);
    std::string out(len, '\0');
    if (len > 0) napi_get_value_string_utf8(env, v, out.data(), len + 1, &len);
    return out;
}

bool arrow_is_valid(const ArrowArray* arr, int64_t idx) {
    if (!arr || !arr->buffers || arr->n_buffers == 0 || !arr->buffers[0]) return true;
    const auto* bm = static_cast<const uint8_t*>(arr->buffers[0]);
    return ((bm[idx >> 3] >> (idx & 7)) & 1U) != 0U;
}

napi_value arrow_cell_to_js(napi_env env, const ArrowSchema* sc, const ArrowArray* ar, int64_t row) {
    napi_value out = nullptr;
    if (!sc || !ar) {
        napi_get_null(env, &out);
        return out;
    }
    int64_t idx = row + ar->offset;
    if (!arrow_is_valid(ar, idx)) {
        napi_get_null(env, &out);
        return out;
    }
    std::string fmt = sc->format ? sc->format : "";
    if (fmt == "b") {
        const auto* bm = static_cast<const uint8_t*>(ar->buffers[1]);
        bool v = ((bm[idx >> 3] >> (idx & 7)) & 1U) != 0U;
        napi_get_boolean(env, v, &out);
        return out;
    }
    if (fmt == "i" || fmt == "tdD") {
        int32_t v = static_cast<const int32_t*>(ar->buffers[1])[idx];
        napi_create_int32(env, v, &out);
        return out;
    }
    if (fmt == "l" || fmt == "ttu" || fmt.rfind("tsu:", 0) == 0) {
        int64_t v = static_cast<const int64_t*>(ar->buffers[1])[idx];
        napi_create_int64(env, v, &out);
        return out;
    }
    if (fmt == "f") {
        float v = static_cast<const float*>(ar->buffers[1])[idx];
        napi_create_double(env, static_cast<double>(v), &out);
        return out;
    }
    if (fmt == "g") {
        double v = static_cast<const double*>(ar->buffers[1])[idx];
        napi_create_double(env, v, &out);
        return out;
    }
    if (fmt == "u") {
        const auto* offs = static_cast<const int32_t*>(ar->buffers[1]);
        const auto* ch = static_cast<const char*>(ar->buffers[2]);
        napi_create_string_utf8(env, ch + offs[idx], static_cast<size_t>(offs[idx + 1] - offs[idx]), &out);
        return out;
    }
    if (fmt == "U") {
        const auto* offs = static_cast<const int64_t*>(ar->buffers[1]);
        const auto* ch = static_cast<const char*>(ar->buffers[2]);
        napi_create_string_utf8(env, ch + offs[idx], static_cast<size_t>(offs[idx + 1] - offs[idx]), &out);
        return out;
    }
    if (fmt.rfind("d:", 0) == 0) {
        size_t comma = fmt.find(',');
        int scale = (comma != std::string::npos) ? std::atoi(fmt.c_str() + comma + 1) : 0;
        __int128 raw = static_cast<const __int128*>(ar->buffers[1])[idx];
        double dv = static_cast<double>(raw) / std::pow(10.0, static_cast<double>(scale));
        napi_create_double(env, dv, &out);
        return out;
    }
    if (fmt == "+l") {
        const auto* offs = static_cast<const int32_t*>(ar->buffers[1]);
        int32_t a = offs[idx], b = offs[idx + 1];
        napi_create_array_with_length(env, static_cast<size_t>(b > a ? b - a : 0), &out);
        for (int32_t k = a; k < b; ++k) {
            napi_value el = arrow_cell_to_js(env, sc->children[0], ar->children[0], k);
            napi_set_element(env, out, static_cast<uint32_t>(k - a), el);
        }
        return out;
    }
    if (fmt == "+s") {
        napi_create_object(env, &out);
        for (int64_t f = 0; f < sc->n_children; ++f) {
            const char* fn = (sc->children[f] && sc->children[f]->name) ? sc->children[f]->name : "";
            napi_value fv = arrow_cell_to_js(env, sc->children[f], ar->children[f], idx);
            napi_set_named_property(env, out, fn, fv);
        }
        return out;
    }
    if (fmt == "+m") {
        const auto* offs = static_cast<const int32_t*>(ar->buffers[1]);
        int32_t a = offs[idx], b = offs[idx + 1];
        const ArrowSchema* es = sc->children[0];
        const ArrowArray* ea = ar->children[0];
        napi_create_object(env, &out);
        for (int32_t k = a; k < b; ++k) {
            napi_value kv = arrow_cell_to_js(env, es->children[0], ea->children[0], k);
            napi_value vv = arrow_cell_to_js(env, es->children[1], ea->children[1], k);
            napi_set_property(env, out, kv, vv);
        }
        return out;
    }
    napi_get_null(env, &out);
    return out;
}

void finalize_conn(napi_env env, void* data, void* hint) {
    (void)env; (void)hint;
    auto* wrap = static_cast<NodeConnWrap*>(data);
    if (!wrap) return;
    if (wrap->sess) {
        warpdb_close(wrap->sess);
        wrap->sess = nullptr;
    }
    if (!wrap->owned_tmp_dir.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(wrap->owned_tmp_dir, ec);
    }
    delete wrap;
}

napi_value js_open(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value argv[5];
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);

    std::string db_dir = (argc >= 1) ? get_utf8(env, argv[0]) : "";
    std::string backend = (argc >= 2) ? get_utf8(env, argv[1]) : "";
    std::string cache_dir = (argc >= 3) ? get_utf8(env, argv[2]) : "";
    int32_t threads = 0;
    if (argc >= 4) napi_get_value_int32(env, argv[3], &threads);
    int32_t persistent = 1;
    if (argc >= 5) napi_get_value_int32(env, argv[4], &persistent);

    std::string owned_tmp;
    if (db_dir.empty() || db_dir == ":memory:") {
        uint64_t seq = g_node_tmp_seq.fetch_add(1, std::memory_order_relaxed);
        db_dir = "/tmp/warpdb_node_" + std::to_string(static_cast<unsigned long long>(::getpid())) + "_" + std::to_string(seq);
        owned_tmp = db_dir;
    }
    std::error_code ec;
    std::filesystem::create_directories(db_dir, ec);
    if (cache_dir.empty()) cache_dir = db_dir + "/_cache";
    std::filesystem::create_directories(cache_dir, ec);

    warpdb_session_t* sess = warpdb_open(db_dir.c_str(), backend.c_str(), cache_dir.c_str(), threads, persistent);
    if (!sess) {
        if (!owned_tmp.empty()) std::filesystem::remove_all(owned_tmp, ec);
        throw_warp_err(env, "warpdb_open failed");
        return nullptr;
    }
    auto* wrap = new NodeConnWrap{sess, std::move(owned_tmp)};
    napi_value ext = nullptr;
    napi_create_external(env, wrap, finalize_conn, nullptr, &ext);
    return ext;
}

napi_value js_close(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    void* ptr = nullptr;
    if (argc >= 1 && napi_get_value_external(env, argv[0], &ptr) == napi_ok && ptr) {
        auto* wrap = static_cast<NodeConnWrap*>(ptr);
        if (wrap->sess) {
            warpdb_close(wrap->sess);
            wrap->sess = nullptr;
        }
        if (!wrap->owned_tmp_dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(wrap->owned_tmp_dir, ec);
            wrap->owned_tmp_dir.clear();
        }
    }
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value js_default_backend(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    void* ptr = nullptr;
    napi_get_value_external(env, argv[0], &ptr);
    auto* wrap = static_cast<NodeConnWrap*>(ptr);
    const char* b = (wrap && wrap->sess) ? warpdb_default_backend(wrap->sess) : "ftlc";
    napi_value out = nullptr;
    napi_create_string_utf8(env, b ? b : "ftlc", NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value js_register_table(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    void* ptr = nullptr;
    napi_get_value_external(env, argv[0], &ptr);
    auto* wrap = static_cast<NodeConnWrap*>(ptr);
    if (!wrap || !wrap->sess) { napi_throw_error(env, nullptr, "Connection closed"); return nullptr; }
    std::string name = get_utf8(env, argv[1]);
    std::string dir = get_utf8(env, argv[2]);
    if (warpdb_register_table(wrap->sess, name.c_str(), dir.c_str()) != 0) {
        throw_warp_err(env, "warpdb_register_table failed");
        return nullptr;
    }
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value js_register_udf(napi_env env, napi_callback_info info) {
    size_t argc = 6;
    napi_value argv[6];
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    void* ptr = nullptr;
    napi_get_value_external(env, argv[0], &ptr);
    auto* wrap = static_cast<NodeConnWrap*>(ptr);
    if (!wrap || !wrap->sess) { napi_throw_error(env, nullptr, "Connection closed"); return nullptr; }
    std::string name = get_utf8(env, argv[1]);
    std::string args_j = get_utf8(env, argv[2]);
    std::string ret_t = get_utf8(env, argv[3]);
    std::string body = get_utf8(env, argv[4]);
    std::string helpers = (argc >= 6) ? get_utf8(env, argv[5]) : "";
    if (warpdb_register_udf(wrap->sess, name.c_str(), args_j.c_str(), ret_t.c_str(), body.c_str(), helpers.c_str()) != 0) {
        throw_warp_err(env, "warpdb_register_udf failed");
        return nullptr;
    }
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value js_execute(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    void* ptr = nullptr;
    napi_get_value_external(env, argv[0], &ptr);
    auto* wrap = static_cast<NodeConnWrap*>(ptr);
    if (!wrap || !wrap->sess) { napi_throw_error(env, nullptr, "Connection closed"); return nullptr; }
    std::string sql = get_utf8(env, argv[1]);
    std::string opts = (argc >= 3) ? get_utf8(env, argv[2]) : "{}";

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
    if (rc != 0) {
        throw_warp_err(env, "warpdb_result_export_arrow failed");
        return nullptr;
    }

    napi_value cols_arr = nullptr;
    napi_create_array_with_length(env, static_cast<size_t>(sc.n_children), &cols_arr);
    std::vector<std::string> col_names;
    col_names.reserve(static_cast<size_t>(sc.n_children));
    for (int64_t c = 0; c < sc.n_children; ++c) {
        std::string cn = (sc.children[c] && sc.children[c]->name) ? sc.children[c]->name : ("col_" + std::to_string(c));
        col_names.push_back(cn);
        napi_value jcn = nullptr;
        napi_create_string_utf8(env, cn.data(), cn.size(), &jcn);
        napi_set_element(env, cols_arr, static_cast<uint32_t>(c), jcn);
    }

    napi_value rows_arr = nullptr;
    napi_create_array_with_length(env, static_cast<size_t>(nrows > 0 ? nrows : 0), &rows_arr);
    for (int64_t r = 0; r < nrows; ++r) {
        napi_value row_v = nullptr;
        napi_create_array_with_length(env, static_cast<size_t>(sc.n_children), &row_v);
        for (int64_t c = 0; c < sc.n_children; ++c) {
            napi_value cv = arrow_cell_to_js(env, sc.children[c], ar.children[c], r);
            napi_set_element(env, row_v, static_cast<uint32_t>(c), cv);
        }
        napi_set_element(env, rows_arr, static_cast<uint32_t>(r), row_v);
    }

    if (ar.release) ar.release(&ar);
    if (sc.release) sc.release(&sc);

    napi_value out = nullptr;
    napi_create_object(env, &out);
    napi_value jnrows = nullptr, jstats = nullptr;
    napi_create_int64(env, nrows, &jnrows);
    napi_create_string_utf8(env, stats_str.data(), stats_str.size(), &jstats);
    napi_set_named_property(env, out, "numRows", jnrows);
    napi_set_named_property(env, out, "columns", cols_arr);
    napi_set_named_property(env, out, "rows", rows_arr);
    napi_set_named_property(env, out, "statsJson", jstats);
    return out;
}

napi_value init_addon(napi_env env, napi_value exports) {
    napi_property_descriptor props[] = {
        {"open", nullptr, js_open, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"close", nullptr, js_close, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"defaultBackend", nullptr, js_default_backend, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"registerTable", nullptr, js_register_table, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"registerUdf", nullptr, js_register_udf, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"execute", nullptr, js_execute, nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    napi_define_properties(env, exports, sizeof(props) / sizeof(props[0]), props);
    return exports;
}

}  // namespace

NAPI_MODULE(NODE_GYP_MODULE_NAME, init_addon)
