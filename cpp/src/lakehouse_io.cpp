#include "warpdb/lakehouse_io.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "warpdb/avro_mini.hpp"
#include "warpdb/json_mini.hpp"

namespace warpdb {

namespace {

std::string trim_slash(std::string s) {
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

std::string extract_uri_scheme(std::string_view uri) {
    size_t sc = uri.find("://");
    if (sc == std::string_view::npos || sc == 0) return "";
    if (!std::isalpha(static_cast<unsigned char>(uri[0]))) return "";
    for (size_t i = 1; i < sc; ++i) {
        unsigned char ch = static_cast<unsigned char>(uri[i]);
        if (!(std::isalnum(ch) || ch == '+' || ch == '-' || ch == '.')) return "";
    }
    return to_lower(uri.substr(0, sc));
}

bool has_file_scheme(std::string_view p) {
    return extract_uri_scheme(p) == "file";
}

std::string strip_file_scheme(const std::string& p) {
    if (has_file_scheme(p)) return p.substr(7);
    return p;
}

std::string url_decode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return -1;
            };
            int h1 = hex(s[i + 1]);
            int h2 = hex(s[i + 2]);
            if (h1 >= 0 && h2 >= 0) {
                char decoded = static_cast<char>((h1 << 4) | h2);
                if (decoded == '\0') {
                    throw std::runtime_error("Lakehouse manifest path contains percent-encoded NUL byte");
                }
                out.push_back(decoded);
                i += 2;
                continue;
            }
        }
        if (s[i] == '\0') {
            throw std::runtime_error("Lakehouse manifest path contains NUL byte");
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string validate_contained_local_path(const std::string& root, const std::string& resolved) {
    if (resolved.contains('\0')) {
        throw std::runtime_error("Lakehouse manifest path contains NUL byte");
    }
    std::string scheme = extract_uri_scheme(resolved);
    if (!scheme.empty() && scheme != "file") {
        throw std::runtime_error("Lakehouse manifest entry '" + resolved + "' cannot redirect a local table to a remote URI");
    }
    if (is_remote_url(resolved)) {
        throw std::runtime_error("Lakehouse manifest entry '" + resolved + "' cannot redirect a local table to a remote URL");
    }
    std::string local_root = strip_file_scheme(root);
    std::string local_res = strip_file_scheme(resolved);
    // Reject percent-encoded traversal tricks even if passed raw to local containment check
    std::string dec_check = url_decode(local_res);
    if (dec_check.contains('\0')) {
        throw std::runtime_error("Lakehouse manifest path contains NUL byte");
    }
    std::error_code ec1, ec2;
    std::filesystem::path croot = std::filesystem::weakly_canonical(std::filesystem::path(local_root), ec1);
    std::filesystem::path cres = std::filesystem::weakly_canonical(std::filesystem::path(local_res), ec2);
    if (ec1 || ec2) {
        throw std::runtime_error("Invalid lakehouse path: " + local_res);
    }
    std::string rs = croot.string();
    std::string ts = cres.string();
    while (rs.size() > 1 && rs.back() == '/') rs.pop_back();
    bool contained = (ts == rs) || (rs == "/" ? (!ts.empty() && ts[0] == '/') : (ts.rfind(rs + "/", 0) == 0));
    if (!contained) {
        throw std::runtime_error("Lakehouse path traversal blocked: '" + resolved + "' escapes table root");
    }
    return local_res;
}

std::pair<std::string, std::string> extract_remote_origin(std::string_view uri) {
    size_t sc = uri.find("://");
    if (sc == std::string_view::npos) return {"", ""};
    std::string scheme = to_lower(uri.substr(0, sc));
    size_t pos = sc + 3;
    size_t end = uri.find_first_of("/?#", pos);
    std::string auth = to_lower((end == std::string_view::npos) ? uri.substr(pos) : uri.substr(pos, end - pos));
    return {std::move(scheme), std::move(auth)};
}

std::string_view extract_remote_path_part(std::string_view uri) {
    size_t sc = uri.find("://");
    if (sc == std::string_view::npos) return {};
    size_t path_start = uri.find('/', sc + 3);
    if (path_start == std::string_view::npos) return {};
    size_t qm = uri.find_first_of("?#", path_start);
    return (qm == std::string_view::npos) ? uri.substr(path_start) : uri.substr(path_start, qm - path_start);
}

std::vector<std::string> canonicalize_remote_path_segments(std::string_view path_part, std::string_view full_label) {
    if (path_part.contains('\0') || path_part.contains('\\')) {
        throw std::runtime_error("Remote lakehouse path contains forbidden byte/backslash: " + std::string(full_label));
    }
    std::vector<std::string> segs;
    size_t pos = 0;
    while (pos < path_part.size()) {
        size_t sl = path_part.find('/', pos);
        std::string_view raw_seg = (sl == std::string_view::npos)
                                       ? path_part.substr(pos)
                                       : path_part.substr(pos, sl - pos);
        if (!raw_seg.empty()) {
            // Iteratively URL-decode segment (catches %2e%2e, %252e%252e, %2f, %5c, %00)
            std::string cur(raw_seg);
            for (int round = 0; round < 4; ++round) {
                if (cur == "..") {
                    throw std::runtime_error("Remote lakehouse path traversal blocked: " + std::string(full_label));
                }
                if (cur.contains('/') || cur.contains('\\') || cur.contains('\0')) {
                    throw std::runtime_error("Remote lakehouse path separator smuggling blocked: " + std::string(full_label));
                }
                std::string next = url_decode(cur);
                if (next == cur) break;
                cur = std::move(next);
            }
            if (cur == "..") {
                throw std::runtime_error("Remote lakehouse path traversal blocked: " + std::string(full_label));
            }
            if (cur.contains('/') || cur.contains('\\') || cur.contains('\0')) {
                throw std::runtime_error("Remote lakehouse path separator smuggling blocked: " + std::string(full_label));
            }
            if (cur != ".") {
                segs.push_back(std::move(cur));
            }
        }
        if (sl == std::string_view::npos) break;
        pos = sl + 1;
    }
    return segs;
}

std::string validate_contained_remote_url(const std::string& root, const std::string& target) {
    if (target.contains('\0')) {
        throw std::runtime_error("Remote lakehouse URL contains NUL byte");
    }
    if (has_file_scheme(target)) {
        throw std::runtime_error("Remote lakehouse manifest cannot reference file:// URI: " + target);
    }
    auto ro = extract_remote_origin(root);
    auto to = extract_remote_origin(target);
    if (ro.first.empty() || ro.second.empty() || ro.first != to.first || ro.second != to.second) {
        throw std::runtime_error(
            "Remote lakehouse manifest cross-origin redirect blocked (expected " +
            ro.first + "://" + ro.second + ", got " + to.first + "://" + to.second + ")");
    }
    auto root_segs = canonicalize_remote_path_segments(extract_remote_path_part(root), root);
    auto tgt_segs = canonicalize_remote_path_segments(extract_remote_path_part(target), target);
    if (tgt_segs.size() < root_segs.size()) {
        throw std::runtime_error("Remote lakehouse path escapes table root prefix: " + target);
    }
    for (size_t i = 0; i < root_segs.size(); ++i) {
        if (tgt_segs[i] != root_segs[i]) {
            throw std::runtime_error("Remote lakehouse path escapes table root prefix: " + target);
        }
    }
    return target;
}

std::string join_uri(const std::string& root, const std::string& rel) {
    if (rel.empty()) return root;
    if (rel.contains('\0')) {
        throw std::runtime_error("Lakehouse manifest path contains NUL byte");
    }
    if (is_remote_url(root)) {
        if (is_remote_url(rel)) return validate_contained_remote_url(root, rel);
        std::string scheme = extract_uri_scheme(rel);
        if (!scheme.empty() || rel[0] == '/' || rel.contains('\\')) {
            throw std::runtime_error("Remote lakehouse manifest cannot reference local/external path: " + rel);
        }
        std::string joined = trim_slash(root) + "/" + rel;
        return validate_contained_remote_url(root, joined);
    }
    std::string scheme = extract_uri_scheme(rel);
    if (!scheme.empty() && scheme != "file") {
        throw std::runtime_error("Local lakehouse manifest cannot reference external URI: " + rel);
    }
    std::string cand;
    if (has_file_scheme(rel)) cand = strip_file_scheme(rel);
    else if (is_remote_url(rel) || rel[0] == '/') cand = rel;
    else cand = trim_slash(strip_file_scheme(root)) + "/" + rel;
    return validate_contained_local_path(root, cand);
}

std::string resolve_iceberg_uri(const std::string& root, const std::string& p) {
    if (p.empty()) return root;
    if (p.contains('\0')) {
        throw std::runtime_error("Iceberg manifest path contains NUL byte");
    }
    if (is_remote_url(root)) {
        if (is_remote_url(p)) return validate_contained_remote_url(root, p);
        if (has_file_scheme(p) || p[0] == '/') {
            std::string local_p = strip_file_scheme(p);
            size_t pos_m = local_p.find("/metadata/");
            if (pos_m != std::string::npos) return join_uri(root, local_p.substr(pos_m + 1));
            size_t pos_d = local_p.find("/data/");
            if (pos_d != std::string::npos) return join_uri(root, local_p.substr(pos_d + 1));
            throw std::runtime_error("Remote Iceberg manifest cannot reference local path: " + p);
        }
        return join_uri(root, p);
    }
    std::string scheme = extract_uri_scheme(p);
    if (!scheme.empty() && scheme != "file") {
        throw std::runtime_error("Local Iceberg manifest cannot reference external URI: " + p);
    }
    std::string cand;
    if (has_file_scheme(p)) cand = strip_file_scheme(p);
    else if (is_remote_url(p) || p[0] == '/') cand = p;
    else cand = trim_slash(strip_file_scheme(root)) + "/" + p;
    return validate_contained_local_path(root, cand);
}

bool fetch_bytes_optional(
    const std::string& uri,
    const HttpSessionContext* http_ctx,
    std::vector<uint8_t>& out) {
    out.clear();
    if (is_remote_url(uri)) {
        try {
            HttpSessionContext def_ctx;
            out = http_fetch_all(uri, http_ctx ? *http_ctx : def_ctx);
            return true;
        } catch (const std::exception& ex) {
            // Only HTTP 404 denotes a missing file / end of Delta commit log; propagate 5xx/403/TLS/transport errors!
            std::string_view msg(ex.what());
            if (msg.contains("(HTTP 404)")) {
                return false;
            }
            throw;
        }
    }
    std::string lp = strip_file_scheme(uri);
    std::error_code ec;
    if (!std::filesystem::exists(lp, ec)) {
        if (ec) {
            throw std::runtime_error("Failed checking lakehouse file '" + lp + "': " + ec.message());
        }
        return false;
    }
    std::ifstream ifs(lp, std::ios::binary | std::ios::ate);
    if (!ifs) {
        throw std::runtime_error("Failed opening lakehouse file: " + lp);
    }
    std::streamsize sz = ifs.tellg();
    if (sz < 0) {
        throw std::runtime_error("Failed sizing lakehouse file: " + lp);
    }
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (sz > 0) {
        ifs.read(reinterpret_cast<char*>(out.data()), sz);
        if (!ifs) {
            throw std::runtime_error("Failed reading lakehouse file: " + lp);
        }
    }
    return true;
}

std::vector<uint8_t> fetch_bytes_required(
    const std::string& uri,
    const HttpSessionContext* http_ctx) {
    std::vector<uint8_t> out;
    if (!fetch_bytes_optional(uri, http_ctx, out)) {
        throw std::runtime_error("Lakehouse metadata file not found: " + uri);
    }
    return out;
}

bool str_to_i64(std::string_view s, int64_t& out) {
    if (s.empty()) return false;
    size_t i = 0;
    bool neg = false;
    if (s[0] == '-') { neg = true; i = 1; }
    else if (s[0] == '+') { i = 1; }
    if (i >= s.size()) return false;
    constexpr uint64_t kAbsMin = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1ULL;
    const uint64_t limit = neg ? kAbsMin : static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    uint64_t acc = 0;
    for (; i < s.size(); ++i) {
        char c = s[i];
        if (c < '0' || c > '9') return false;
        uint64_t d = static_cast<uint64_t>(c - '0');
        if (acc > (limit - d) / 10ULL) return false;
        acc = acc * 10ULL + d;
    }
    if (neg) {
        out = (acc == kAbsMin) ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(acc);
    } else {
        out = static_cast<int64_t>(acc);
    }
    return true;
}

bool str_to_f64(const std::string& s, double& out) {
    if (s.empty()) return false;
    if (std::isspace(static_cast<unsigned char>(s.front())) || std::isspace(static_cast<unsigned char>(s.back()))) {
        return false;
    }
    char* ep = nullptr;
    double v = std::strtod(s.c_str(), &ep);
    if (ep == s.c_str() || *ep != '\0' || !std::isfinite(v)) return false;
    out = v;
    return true;
}

bool lh_range_match_i64(int64_t lo, int64_t hi, const PqFilterPred& pr) {
    if (pr.is_string) return true;
    double dlo = static_cast<double>(lo), dhi = static_cast<double>(hi);
    if (pr.is_float) {
        if (!std::isfinite(pr.dval)) return true;
        if (pr.op == "=") return pr.dval >= dlo && pr.dval <= dhi;
        if (pr.op == "!=") return !(lo == hi && dlo == pr.dval);
        if (pr.op == "<") return dlo < pr.dval;
        if (pr.op == "<=") return dlo <= pr.dval;
        if (pr.op == ">") return dhi > pr.dval;
        if (pr.op == ">=") return dhi >= pr.dval;
        return true;
    }
    if (pr.op == "=") return pr.ival >= lo && pr.ival <= hi;
    if (pr.op == "!=") return !(lo == hi && lo == pr.ival);
    if (pr.op == "<") return lo < pr.ival;
    if (pr.op == "<=") return lo <= pr.ival;
    if (pr.op == ">") return hi > pr.ival;
    if (pr.op == ">=") return hi >= pr.ival;
    if (pr.op == "IN") {
        for (int64_t v : pr.in_ints) {
            if (v >= lo && v <= hi) return true;
        }
        return false;
    }
    return true;
}

bool lh_range_match_f64(double lo, double hi, const PqFilterPred& pr) {
    // NaN / Inf stats bounds must NEVER prune data files
    if (!std::isfinite(lo) || !std::isfinite(hi) || pr.is_string) return true;
    double v = pr.is_float ? pr.dval : static_cast<double>(pr.ival);
    if (!std::isfinite(v)) return true;
    if (pr.op == "=") return v >= lo && v <= hi;
    if (pr.op == "!=") return !(lo == hi && lo == v);
    if (pr.op == "<") return lo < v;
    if (pr.op == "<=") return lo <= v;
    if (pr.op == ">") return hi > v;
    if (pr.op == ">=") return hi >= v;
    if (pr.op == "IN") {
        for (int64_t iv : pr.in_ints) {
            double dv = static_cast<double>(iv);
            if (dv >= lo && dv <= hi) return true;
        }
        return false;
    }
    return true;
}

bool lh_range_match_str(const std::string& lo, const std::string& hi, const PqFilterPred& pr) {
    if (!pr.is_string) return true;
    if (pr.op == "=") return pr.sval >= lo && pr.sval <= hi;
    if (pr.op == "!=") return !(lo == hi && lo == pr.sval);
    if (pr.op == "<") return lo < pr.sval;
    if (pr.op == "<=") return lo <= pr.sval;
    if (pr.op == ">") return hi > pr.sval;
    if (pr.op == ">=") return hi >= pr.sval;
    if (pr.op == "IN") {
        for (const auto& s : pr.in_strs) {
            if (s >= lo && s <= hi) return true;
        }
        return false;
    }
    return true;
}

bool partition_vals_match_preds(
    const std::map<std::string, std::string>& pvals,
    const std::vector<PqFilterPred>& preds) {
    for (const auto& pr : preds) {
        auto it = pvals.find(pr.col_lower);
        if (it == pvals.end()) continue;
        const std::string& val = it->second;
        if (pr.is_string) {
            if (!lh_range_match_str(val, val, pr)) return false;
        } else {
            int64_t iv = 0;
            double dv = 0.0;
            if (str_to_i64(val, iv)) {
                if (!lh_range_match_i64(iv, iv, pr)) return false;
            } else if (val.size() == 10 && val[4] == '-' && val[7] == '-') {
                try {
                    int32_t d = parse_date_literal(val);
                    if (!lh_range_match_i64(d, d, pr)) return false;
                } catch (...) {}
            } else if (str_to_f64(val, dv)) {
                if (!lh_range_match_f64(dv, dv, pr)) return false;
            }
        }
    }
    return true;
}

bool json_stats_match_preds(
    const std::string& stats_json,
    const std::vector<PqFilterPred>& preds) {
    if (stats_json.empty() || preds.empty()) return true;
    try {
        JsonValue sj = parse_json(stats_json);
        if (!sj.is_object()) return true;
        const JsonValue* mins = sj.has("minValues") && sj.at("minValues").is_object() ? &sj.at("minValues") : nullptr;
        const JsonValue* maxs = sj.has("maxValues") && sj.at("maxValues").is_object() ? &sj.at("maxValues") : nullptr;
        if (!mins || !maxs) return true;

        std::unordered_map<std::string, const JsonValue*> min_by_l, max_by_l;
        for (const auto& kv : mins->obj) min_by_l[to_lower(kv.first)] = &kv.second;
        for (const auto& kv : maxs->obj) max_by_l[to_lower(kv.first)] = &kv.second;

        for (const auto& pr : preds) {
            auto it_lo = min_by_l.find(pr.col_lower);
            auto it_hi = max_by_l.find(pr.col_lower);
            if (it_lo == min_by_l.end() || it_hi == max_by_l.end()) continue;
            const JsonValue& vlo = *it_lo->second;
            const JsonValue& vhi = *it_hi->second;
            if (vlo.is_null() || vhi.is_null()) continue;
            if (vlo.is_int() && vhi.is_int()) {
                if (!lh_range_match_i64(vlo.as_int(), vhi.as_int(), pr)) return false;
            } else if (vlo.is_number() && vhi.is_number()) {
                if (!lh_range_match_f64(vlo.as_double(), vhi.as_double(), pr)) return false;
            } else if (vlo.is_string() && vhi.is_string()) {
                if (pr.is_string) {
                    if (!lh_range_match_str(vlo.sval, vhi.sval, pr)) return false;
                } else if (vlo.sval.size() == 10 && vlo.sval[4] == '-' && vlo.sval[7] == '-' &&
                           vhi.sval.size() == 10 && vhi.sval[4] == '-' && vhi.sval[7] == '-') {
                    try {
                        int32_t dlo = parse_date_literal(vlo.sval);
                        int32_t dhi = parse_date_literal(vhi.sval);
                        if (!lh_range_match_i64(dlo, dhi, pr)) return false;
                    } catch (...) {}
                }
            }
        }
    } catch (...) {
        return true;
    }
    return true;
}

struct DeltaAddEntry {
    std::string raw_path;
    std::string full_uri;
    std::string stats_json;
    std::map<std::string, std::string> part_vals;
};

std::string delta_commit_filename(int64_t ver) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%020lld.json", static_cast<long long>(ver));
    return std::string(buf);
}

std::string delta_ckpt_filename(int64_t ver, int32_t part = 0, int32_t parts = 0) {
    char buf[96];
    if (parts > 0) {
        std::snprintf(buf, sizeof(buf), "%020lld.checkpoint.%010d.%010d.parquet",
                      static_cast<long long>(ver), part, parts);
    } else {
        std::snprintf(buf, sizeof(buf), "%020lld.checkpoint.parquet", static_cast<long long>(ver));
    }
    return std::string(buf);
}

bool col_row_is_valid(const ResultColumn& col, int64_t r) {
    if (!col.nullable) return true;
    if (static_cast<size_t>(r) >= col.valid.size()) return true;
    return col.valid[static_cast<size_t>(r)] != 0;
}

std::string col_row_str(const ResultColumn& col, int64_t r) {
    if (!col_row_is_valid(col, r)) return "";
    if (col.dtype == WarpType::GERMAN_STRING) {
        return gs_decode(reinterpret_cast<const GermanString*>(col.data.data())[r], col.blob.data());
    }
    if (col.dtype == WarpType::DICT_STRING) {
        int32_t code = reinterpret_cast<const int32_t*>(col.data.data())[r];
        if (code >= 0 && static_cast<size_t>(code) < col.dict_values.size()) return col.dict_values[static_cast<size_t>(code)];
    }
    return "";
}

const ResultColumn* find_struct_child(const ResultColumn& st, const std::string& name_lower) {
    for (const auto& ch : st.children) {
        if (to_lower(ch.name) == name_lower) return &ch;
    }
    return nullptr;
}

void validate_delta_min_reader_version(int64_t mrv, const char* source) {
    if (mrv > 3) {
        throw std::runtime_error(
            std::string("Unsupported Delta Lake ") + source + " protocol minReaderVersion=" + std::to_string(mrv) +
            " (WarpDB supports reader versions 1..3 without columnMapping/deletionVectors)");
    }
}

void validate_delta_reader_feature(std::string_view feat, const char* source) {
    std::string f = to_lower(feat);
    // Delta protocol v3 readerFeatures is an allowlist: reject any unsupported reader feature.
    if (f != "deletionvectors" && f != "timestampntz" && f != "invariants" && f != "checkconstraints") {
        throw std::runtime_error(
            std::string("Unsupported Delta Lake ") + source + " readerFeature '" + std::string(feat) +
            "'. WarpDB supports Delta reader versions 1..3 without columnMapping/v2Checkpoint/typeWidening/rowTracking.");
    }
}

void validate_delta_column_mapping_mode(std::string_view mode_raw, const char* source) {
    std::string mode = to_lower(mode_raw);
    if (!mode.empty() && mode != "none") {
        throw std::runtime_error(
            std::string("Unsupported Delta Lake delta.columnMapping.mode='") + mode +
            "' in " + source + ". Rewrite the table with columnMapping disabled.");
    }
}

void check_delta_protocol_and_metadata(const JsonValue& j) {
    if (j.has("protocol") && j.at("protocol").is_object()) {
        const auto& pj = j.at("protocol");
        if (pj.has("minReaderVersion") && pj.at("minReaderVersion").is_number()) {
            validate_delta_min_reader_version(pj.at("minReaderVersion").as_int(), "commit");
        }
        if (pj.has("readerFeatures") && pj.at("readerFeatures").is_array()) {
            for (const auto& rf : pj.at("readerFeatures").arr) {
                if (!rf.is_string()) {
                    throw std::runtime_error("Invalid non-string Delta Lake readerFeature entry");
                }
                validate_delta_reader_feature(rf.sval, "commit");
            }
        }
    }
    if (j.has("metaData") && j.at("metaData").is_object()) {
        const auto& mj = j.at("metaData");
        if (mj.has("configuration") && mj.at("configuration").is_object()) {
            const auto& cfg = mj.at("configuration");
            if (cfg.has("delta.columnMapping.mode") && cfg.at("delta.columnMapping.mode").is_string()) {
                validate_delta_column_mapping_mode(cfg.at("delta.columnMapping.mode").sval, "commit");
            }
        }
    }
}

void apply_delta_checkpoint_parquet(
    const std::string& ckpt_uri,
    const std::string& root_uri,
    const HttpSessionContext* http_ctx,
    std::map<std::string, DeltaAddEntry>& active) {
    ResultTable rt = read_parquet_files_to_result({ckpt_uri}, {}, {"add", "protocol", "metadata"}, {}, nullptr, http_ctx);
    const ResultColumn* add_col = nullptr;
    const ResultColumn* proto_col = nullptr;
    const ResultColumn* meta_col = nullptr;
    for (const auto& c : rt.columns) {
        std::string lo = to_lower(c.name);
        if (lo == "add" && c.dtype == WarpType::STRUCT) add_col = &c;
        else if (lo == "protocol" && c.dtype == WarpType::STRUCT) proto_col = &c;
        else if (lo == "metadata" && c.dtype == WarpType::STRUCT) meta_col = &c;
    }
    if (proto_col) {
        const ResultColumn* mrv_c = find_struct_child(*proto_col, "minreaderversion");
        const ResultColumn* rf_c = find_struct_child(*proto_col, "readerfeatures");
        for (int64_t r = 0; r < rt.num_rows; ++r) {
            if (!col_row_is_valid(*proto_col, r)) continue;
            if (mrv_c && col_row_is_valid(*mrv_c, r)) {
                int64_t mrv = 0;
                if (mrv_c->dtype == WarpType::INT32) mrv = reinterpret_cast<const int32_t*>(mrv_c->data.data())[r];
                else if (mrv_c->dtype == WarpType::INT64) mrv = reinterpret_cast<const int64_t*>(mrv_c->data.data())[r];
                validate_delta_min_reader_version(mrv, "checkpoint");
            }
            if (rf_c && col_row_is_valid(*rf_c, r)) {
                if (rf_c->dtype != WarpType::LIST || rf_c->children.empty()) {
                    throw std::runtime_error("Unsupported Delta Lake checkpoint protocol readerFeatures encoding");
                }
                const auto* offs = reinterpret_cast<const int32_t*>(rf_c->data.data());
                const auto& elem_c = rf_c->children[0];
                if (static_cast<size_t>(r + 1) * sizeof(int32_t) > rf_c->data.size()) {
                    throw std::runtime_error("Corrupt Delta Lake checkpoint readerFeatures offsets");
                }
                for (int32_t k = offs[r]; k < offs[r + 1]; ++k) {
                    if (col_row_is_valid(elem_c, k)) {
                        validate_delta_reader_feature(col_row_str(elem_c, k), "checkpoint");
                    }
                }
            }
        }
    }
    if (meta_col) {
        const ResultColumn* cfg_c = find_struct_child(*meta_col, "configuration");
        if (cfg_c && cfg_c->dtype == WarpType::MAP && !cfg_c->children.empty() && cfg_c->children[0].children.size() >= 2) {
            const auto* offs = reinterpret_cast<const int32_t*>(cfg_c->data.data());
            const auto& kc = cfg_c->children[0].children[0];
            const auto& vc = cfg_c->children[0].children[1];
            for (int64_t r = 0; r < rt.num_rows; ++r) {
                if (!col_row_is_valid(*meta_col, r) || !col_row_is_valid(*cfg_c, r)) continue;
                for (int32_t k = offs[r]; k < offs[r + 1]; ++k) {
                    if (to_lower(col_row_str(kc, k)) == "delta.columnmapping.mode" && col_row_is_valid(vc, k)) {
                        validate_delta_column_mapping_mode(col_row_str(vc, k), "checkpoint");
                    }
                }
            }
        }
    }
    if (!add_col) return;
    const ResultColumn* path_c = find_struct_child(*add_col, "path");
    const ResultColumn* stats_c = find_struct_child(*add_col, "stats");
    const ResultColumn* pv_c = find_struct_child(*add_col, "partitionvalues");
    const ResultColumn* dv_c = find_struct_child(*add_col, "deletionvector");
    if (!path_c) return;

    for (int64_t r = 0; r < rt.num_rows; ++r) {
        if (!col_row_is_valid(*add_col, r)) continue;
        if (!col_row_is_valid(*path_c, r)) continue;
        std::string raw_p = col_row_str(*path_c, r);
        if (raw_p.empty()) continue;
        if (dv_c && col_row_is_valid(*dv_c, r)) {
            throw std::runtime_error(
                "WarpDB Delta Lake reader does not yet support active deletionVectors (found in checkpoint for " +
                raw_p + "). Rewrite or compact the table without deletion vectors.");
        }
        std::string dec_p = url_decode(raw_p);
        DeltaAddEntry e;
        e.raw_path = raw_p;
        e.full_uri = join_uri(root_uri, dec_p);
        if (stats_c && col_row_is_valid(*stats_c, r)) e.stats_json = col_row_str(*stats_c, r);
        if (pv_c && pv_c->dtype == WarpType::MAP && col_row_is_valid(*pv_c, r) && !pv_c->children.empty() && pv_c->children[0].children.size() >= 2) {
            const auto* offs = reinterpret_cast<const int32_t*>(pv_c->data.data());
            int32_t a = offs[r], b = offs[r + 1];
            const auto& kc = pv_c->children[0].children[0];
            const auto& vc = pv_c->children[0].children[1];
            for (int32_t k = a; k < b; ++k) {
                std::string pk = to_lower(col_row_str(kc, k));
                if (col_row_is_valid(vc, k)) {
                    e.part_vals[pk] = col_row_str(vc, k);
                }
            }
        }
        active[dec_p] = std::move(e);
    }
}

void apply_delta_commit_json(
    const std::vector<uint8_t>& bytes,
    const std::string& root_uri,
    std::map<std::string, DeltaAddEntry>& active) {
    std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view line = text.substr(pos, nl - pos);
        pos = nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (line.empty()) continue;

        JsonValue j = parse_json(line);
        if (!j.is_object()) continue;
        check_delta_protocol_and_metadata(j);
        if (j.has("add") && j.at("add").is_object()) {
            const auto& aj = j.at("add");
            if (!aj.has("path") || !aj.at("path").is_string()) continue;
            std::string raw_p = aj.at("path").sval;
            if (aj.has("deletionVector") && !aj.at("deletionVector").is_null()) {
                throw std::runtime_error(
                    "WarpDB Delta Lake reader does not yet support active deletionVectors (found in " +
                    raw_p + "). Rewrite or compact the table without deletion vectors.");
            }
            std::string dec_p = url_decode(raw_p);
            DeltaAddEntry e;
            e.raw_path = raw_p;
            e.full_uri = join_uri(root_uri, dec_p);
            if (aj.has("stats") && aj.at("stats").is_string()) e.stats_json = aj.at("stats").sval;
            if (aj.has("partitionValues") && aj.at("partitionValues").is_object()) {
                for (const auto& kv : aj.at("partitionValues").obj) {
                    if (kv.second.is_string()) e.part_vals[to_lower(kv.first)] = kv.second.sval;
                    else if (kv.second.is_int()) e.part_vals[to_lower(kv.first)] = std::to_string(kv.second.as_int());
                    else if (kv.second.is_double()) e.part_vals[to_lower(kv.first)] = std::to_string(kv.second.as_double());
                    else if (kv.second.is_bool()) e.part_vals[to_lower(kv.first)] = kv.second.bval ? "true" : "false";
                }
            }
            active[dec_p] = std::move(e);
        } else if (j.has("remove") && j.at("remove").is_object()) {
            const auto& rj = j.at("remove");
            if (rj.has("path") && rj.at("path").is_string()) {
                std::string rp = rj.at("path").sval;
                active.erase(url_decode(rp));
                active.erase(rp);
            }
        }
    }
}

struct IcebergFieldInfo {
    std::string name_lower;
    std::string type_name;
};

bool iceberg_bounds_match_preds(
    const std::unordered_map<int32_t, std::vector<uint8_t>>& lowers,
    const std::unordered_map<int32_t, std::vector<uint8_t>>& uppers,
    const std::unordered_map<int32_t, IcebergFieldInfo>& fields,
    const std::vector<PqFilterPred>& preds) {
    if (preds.empty() || lowers.empty() || uppers.empty()) return true;
    std::unordered_map<std::string, int32_t> id_by_col;
    for (const auto& kv : fields) id_by_col[kv.second.name_lower] = kv.first;

    for (const auto& pr : preds) {
        auto id_it = id_by_col.find(pr.col_lower);
        if (id_it == id_by_col.end()) continue;
        int32_t fid = id_it->second;
        auto lo_it = lowers.find(fid);
        auto hi_it = uppers.find(fid);
        if (lo_it == lowers.end() || hi_it == uppers.end()) continue;
        const auto& lb = lo_it->second;
        const auto& hb = hi_it->second;
        const std::string& tn = fields.at(fid).type_name;

        if ((tn == "int" || tn == "date") && lb.size() == 4 && hb.size() == 4) {
            int32_t lo = 0, hi = 0;
            std::memcpy(&lo, lb.data(), 4);
            std::memcpy(&hi, hb.data(), 4);
            if (!lh_range_match_i64(lo, hi, pr)) return false;
        } else if ((tn == "long" || tn == "timestamp" || tn == "timestamptz" || tn == "time") && lb.size() == 8 && hb.size() == 8) {
            int64_t lo = 0, hi = 0;
            std::memcpy(&lo, lb.data(), 8);
            std::memcpy(&hi, hb.data(), 8);
            if (!lh_range_match_i64(lo, hi, pr)) return false;
        } else if (tn == "float" && lb.size() == 4 && hb.size() == 4) {
            float lo = 0.0f, hi = 0.0f;
            std::memcpy(&lo, lb.data(), 4);
            std::memcpy(&hi, hb.data(), 4);
            if (!lh_range_match_f64(lo, hi, pr)) return false;
        } else if (tn == "double" && lb.size() == 8 && hb.size() == 8) {
            double lo = 0.0, hi = 0.0;
            std::memcpy(&lo, lb.data(), 8);
            std::memcpy(&hi, hb.data(), 8);
            if (!lh_range_match_f64(lo, hi, pr)) return false;
        } else if (tn == "string") {
            std::string lo(reinterpret_cast<const char*>(lb.data()), lb.size());
            std::string hi(reinterpret_cast<const char*>(hb.data()), hb.size());
            if (!lh_range_match_str(lo, hi, pr)) return false;
        }
    }
    return true;
}

void extract_avro_bounds_map(
    const avro_mini::AvroVal* val,
    std::unordered_map<int32_t, std::vector<uint8_t>>& out) {
    if (!val || val->is_null()) return;
    if (val->is_array()) {
        for (const auto& entry : val->arr) {
            const auto* k = entry.field("key");
            const auto* v = entry.field("value");
            if (k && v && !k->is_null() && !v->is_null() && v->kind == avro_mini::AvroVal::Kind::Bytes) {
                out[static_cast<int32_t>(k->as_i64())] = v->bytes;
            }
        }
    } else if (val->is_map()) {
        for (const auto& kv : val->obj) {
            int64_t fid = 0;
            if (str_to_i64(kv.first, fid) && kv.second.kind == avro_mini::AvroVal::Kind::Bytes) {
                out[static_cast<int32_t>(fid)] = kv.second.bytes;
            }
        }
    }
}

std::string find_iceberg_metadata_uri(
    const std::string& table_uri,
    const HttpSessionContext* http_ctx) {
    std::string root = trim_slash(table_uri);
    if (root.size() >= 14 && root.substr(root.size() - 14) == ".metadata.json") {
        return root;
    }
    std::string meta_dir = join_uri(root, "metadata");
    std::vector<uint8_t> vh_bytes;
    if (fetch_bytes_optional(join_uri(meta_dir, "version-hint.text"), http_ctx, vh_bytes) && !vh_bytes.empty()) {
        std::string hint(reinterpret_cast<const char*>(vh_bytes.data()), vh_bytes.size());
        while (!hint.empty() && std::isspace(static_cast<unsigned char>(hint.back()))) hint.pop_back();
        while (!hint.empty() && std::isspace(static_cast<unsigned char>(hint.front()))) hint.erase(hint.begin());
        if (!hint.empty()) {
            if (hint.ends_with(".metadata.json")) return join_uri(meta_dir, hint);
            std::string cand = join_uri(meta_dir, "v" + hint + ".metadata.json");
            std::vector<uint8_t> probe;
            if (fetch_bytes_optional(cand, http_ctx, probe)) return cand;
            // PyIceberg / Spark numbered format: 00001-<uuid>.metadata.json (local scan)
            if (!is_remote_url(meta_dir)) {
                int64_t hv = 0;
                if (str_to_i64(hint, hv)) {
                    char pfx[32];
                    std::snprintf(pfx, sizeof(pfx), "%05lld-", static_cast<long long>(hv));
                    std::string pfx_s(pfx);
                    for (const auto& de : std::filesystem::directory_iterator(strip_file_scheme(meta_dir))) {
                        std::string fn = de.path().filename().string();
                        if (fn.rfind(pfx_s, 0) == 0 && fn.ends_with(".metadata.json")) return de.path().string();
                    }
                }
            }
        }
    }
    if (!is_remote_url(meta_dir)) {
        std::string lp = strip_file_scheme(meta_dir);
        if (!std::filesystem::exists(lp) || !std::filesystem::is_directory(lp)) {
            throw std::runtime_error("Iceberg metadata directory not found: " + lp);
        }
        int64_t best_ver = -1;
        std::string best_path;
        std::filesystem::file_time_type best_mtime{};
        bool has_any = false;
        for (const auto& de : std::filesystem::directory_iterator(lp)) {
            if (!de.is_regular_file()) continue;
            std::string fn = de.path().filename().string();
            if (!fn.ends_with(".metadata.json")) continue;
            int64_t ver = -1;
            if (fn.size() > 15 && fn[0] == 'v') {
                std::string num = fn.substr(1, fn.size() - 15);
                int64_t tmp = 0;
                if (str_to_i64(num, tmp)) ver = tmp;
            } else {
                size_t dash = fn.find('-');
                if (dash != std::string::npos) {
                    int64_t tmp = 0;
                    if (str_to_i64(fn.substr(0, dash), tmp)) ver = tmp;
                }
            }
            if (ver >= 0) {
                if (ver > best_ver) { best_ver = ver; best_path = de.path().string(); has_any = true; }
            } else if (best_ver < 0) {
                auto mt = de.last_write_time();
                if (!has_any || mt > best_mtime) { best_mtime = mt; best_path = de.path().string(); has_any = true; }
            }
        }
        if (has_any) return best_path;
    }
    // Remote fallback probe v1..v100 if no version-hint.text exists
    std::string last_found;
    for (int64_t v = 1; v <= 100; ++v) {
        std::string cand = join_uri(meta_dir, "v" + std::to_string(v) + ".metadata.json");
        std::vector<uint8_t> probe;
        if (fetch_bytes_optional(cand, http_ctx, probe)) last_found = cand;
        else if (!last_found.empty()) break;
    }
    if (!last_found.empty()) return last_found;
    throw std::runtime_error("Could not locate Apache Iceberg metadata.json under: " + table_uri);
}

}  // namespace

std::shared_ptr<TableMeta> import_delta_to_warpdb(
    const std::string& table_uri,
    const std::string& dest_dir,
    const std::string& table_name,
    int64_t target_version,
    const std::set<std::string>& projected_cols_lower,
    const std::vector<PqFilterPred>& preds,
    LakehouseReadStats* out_stats,
    const HttpSessionContext* http_ctx) {
    std::string root = trim_slash(table_uri);
    std::string log_uri = join_uri(root, "_delta_log");

    int64_t ckpt_ver = -1;
    int32_t ckpt_parts = 0;
    std::vector<uint8_t> lc_bytes;
    if (fetch_bytes_optional(join_uri(log_uri, "_last_checkpoint"), http_ctx, lc_bytes) && !lc_bytes.empty()) {
        try {
            JsonValue lcj = parse_json(std::string_view(reinterpret_cast<const char*>(lc_bytes.data()), lc_bytes.size()));
            if (lcj.is_object() && lcj.has("version")) {
                int64_t v = lcj.at("version").as_int();
                if (target_version < 0 || v <= target_version) {
                    ckpt_ver = v;
                    if (lcj.has("parts") && lcj.at("parts").is_number()) {
                        ckpt_parts = static_cast<int32_t>(lcj.at("parts").as_int());
                    }
                }
            }
        } catch (...) {}
    }

    // If local and target_version >= 0 is earlier than _last_checkpoint, check if an earlier checkpoint exists
    if (!is_remote_url(log_uri) && ckpt_ver < 0) {
        std::string lp = strip_file_scheme(log_uri);
        if (std::filesystem::exists(lp) && std::filesystem::is_directory(lp)) {
            for (const auto& de : std::filesystem::directory_iterator(lp)) {
                std::string fn = de.path().filename().string();
                if (fn.size() == 39 && fn.ends_with(".checkpoint.parquet")) {
                    int64_t v = -1;
                    if (str_to_i64(fn.substr(0, 20), v) && (target_version < 0 || v <= target_version) && v > ckpt_ver) {
                        ckpt_ver = v;
                        ckpt_parts = 0;
                    }
                }
            }
        }
    }

    std::map<std::string, DeltaAddEntry> active;
    int64_t start_ver = 0;
    int64_t resolved_ver = -1;

    if (ckpt_ver >= 0) {
        if (ckpt_parts > 0) {
            for (int32_t p = 1; p <= ckpt_parts; ++p) {
                apply_delta_checkpoint_parquet(
                    join_uri(log_uri, delta_ckpt_filename(ckpt_ver, p, ckpt_parts)),
                    root, http_ctx, active);
            }
        } else {
            apply_delta_checkpoint_parquet(
                join_uri(log_uri, delta_ckpt_filename(ckpt_ver)),
                root, http_ctx, active);
        }
        start_ver = ckpt_ver + 1;
        resolved_ver = ckpt_ver;
    }

    // Replay commit JSON logs from start_ver up to target_version (or latest)
    for (int64_t ver = start_ver; ; ++ver) {
        if (target_version >= 0 && ver > target_version) break;
        std::vector<uint8_t> cbytes;
        if (!fetch_bytes_optional(join_uri(log_uri, delta_commit_filename(ver)), http_ctx, cbytes)) {
            break;
        }
        apply_delta_commit_json(cbytes, root, active);
        resolved_ver = ver;
    }

    if (resolved_ver < 0) {
        throw std::runtime_error("Delta Lake log not found at: " + log_uri);
    }
    if (target_version >= 0 && resolved_ver < target_version) {
        throw std::runtime_error("Delta Lake version " + std::to_string(target_version) +
                                 " not found (latest version: " + std::to_string(resolved_ver) + ")");
    }

    LakehouseReadStats lstats;
    lstats.resolved_version = resolved_ver;
    lstats.files_total = static_cast<int32_t>(active.size());

    std::vector<std::string> kept_files;
    std::vector<std::map<std::string, std::string>> kept_parts;
    std::string fallback_schema_file;
    std::map<std::string, std::string> fallback_parts;

    for (const auto& kv : active) {
        const auto& e = kv.second;
        if (fallback_schema_file.empty()) {
            fallback_schema_file = e.full_uri;
            fallback_parts = e.part_vals;
        }
        if (!partition_vals_match_preds(e.part_vals, preds) ||
            !json_stats_match_preds(e.stats_json, preds)) {
            ++lstats.files_pruned;
            continue;
        }
        kept_files.push_back(e.full_uri);
        kept_parts.push_back(e.part_vals);
    }

    ParquetReadStats pstats;
    std::shared_ptr<TableMeta> tm;
    if (!kept_files.empty()) {
        tm = import_parquet_files_to_warpdb(
            kept_files, kept_parts, dest_dir, table_name, projected_cols_lower, preds, &pstats, http_ctx);
        lstats.files_pruned += pstats.files_pruned;
        lstats.row_groups_total = pstats.row_groups_total;
        lstats.row_groups_pruned = pstats.row_groups_pruned;
    } else if (!fallback_schema_file.empty()) {
        // All files pruned by stats/partitions: read footer metadata only (0 data pages)
        ResultTable empty_rt = read_parquet_schema_empty(
            fallback_schema_file, fallback_parts, projected_cols_lower, http_ctx);
        tm = write_result_as_table(empty_rt, dest_dir, table_name);
    } else {
        ResultTable empty_rt;
        empty_rt.num_rows = 0;
        tm = write_result_as_table(empty_rt, dest_dir, table_name);
    }

    if (out_stats) *out_stats = lstats;
    return tm;
}

std::shared_ptr<TableMeta> import_iceberg_to_warpdb(
    const std::string& table_uri,
    const std::string& dest_dir,
    const std::string& table_name,
    int64_t target_snapshot_id,
    const std::set<std::string>& projected_cols_lower,
    const std::vector<PqFilterPred>& preds,
    LakehouseReadStats* out_stats,
    const HttpSessionContext* http_ctx) {
    std::string root = trim_slash(table_uri);
    if (root.size() >= 14 && root.substr(root.size() - 14) == ".metadata.json") {
        size_t pos_m = root.rfind("/metadata/");
        if (pos_m != std::string::npos) root = root.substr(0, pos_m);
    }

    std::string meta_uri = find_iceberg_metadata_uri(table_uri, http_ctx);
    std::vector<uint8_t> mbytes = fetch_bytes_required(meta_uri, http_ctx);
    JsonValue mj = parse_json(std::string_view(reinterpret_cast<const char*>(mbytes.data()), mbytes.size()));
    if (!mj.is_object()) throw std::runtime_error("Invalid Apache Iceberg metadata JSON");

    // Extract field_id -> (name_lower, type_name) for Iceberg binary bounds decoding
    std::unordered_map<int32_t, IcebergFieldInfo> field_info;
    auto parse_schema_fields = [&](const JsonValue& sc) {
        if (!sc.is_object() || !sc.has("fields") || !sc.at("fields").is_array()) return;
        for (const auto& f : sc.at("fields").arr) {
            if (!f.is_object() || !f.has("id") || !f.has("name")) continue;
            IcebergFieldInfo fi;
            fi.name_lower = to_lower(f.at("name").sval);
            if (f.has("type") && f.at("type").is_string()) fi.type_name = to_lower(f.at("type").sval);
            field_info[static_cast<int32_t>(f.at("id").as_int())] = std::move(fi);
        }
    };
    if (mj.has("schemas") && mj.at("schemas").is_array()) {
        int64_t cur_sid = mj.has("current-schema-id") ? mj.at("current-schema-id").as_int() : 0;
        bool matched = false;
        for (const auto& sc : mj.at("schemas").arr) {
            if (sc.is_object() && sc.has("schema-id") && sc.at("schema-id").as_int() == cur_sid) {
                parse_schema_fields(sc);
                matched = true;
                break;
            }
        }
        if (!matched && !mj.at("schemas").arr.empty()) parse_schema_fields(mj.at("schemas").arr.back());
    } else if (mj.has("schema")) {
        parse_schema_fields(mj.at("schema"));
    }

    // Parse partition-specs so partition pruning ONLY applies to identity-transformed fields
    // Maps partition_field_name_lower -> source column name_lower (only for transform == "identity")
    std::unordered_map<std::string, std::string> identity_part_fields;
    bool has_partition_specs = false;
    auto parse_pspec = [&](const JsonValue& ps) {
        if (!ps.is_object() || !ps.has("fields") || !ps.at("fields").is_array()) return;
        has_partition_specs = true;
        for (const auto& pf : ps.at("fields").arr) {
            if (!pf.is_object() || !pf.has("name") || !pf.has("transform")) continue;
            std::string tr = pf.at("transform").is_string() ? to_lower(pf.at("transform").sval) : "";
            if (tr != "identity") continue;
            std::string pname = to_lower(pf.at("name").sval);
            std::string src_col = pname;
            if (pf.has("source-id") && pf.at("source-id").is_number()) {
                auto fit = field_info.find(static_cast<int32_t>(pf.at("source-id").as_int()));
                if (fit != field_info.end()) src_col = fit->second.name_lower;
            }
            identity_part_fields[pname] = src_col;
        }
    };
    if (mj.has("partition-specs") && mj.at("partition-specs").is_array()) {
        for (const auto& ps : mj.at("partition-specs").arr) parse_pspec(ps);
    } else if (mj.has("partition-spec") && mj.at("partition-spec").is_array()) {
        JsonValue wrap;
        wrap.kind = JsonValue::Kind::Object;
        wrap.obj["fields"] = mj.at("partition-spec");
        parse_pspec(wrap);
    }

    int64_t snap_id = target_snapshot_id;
    if (snap_id < 0) {
        if (!mj.has("current-snapshot-id") || mj.at("current-snapshot-id").is_null()) {
            throw std::runtime_error("Apache Iceberg table has no current snapshot: " + table_uri);
        }
        snap_id = mj.at("current-snapshot-id").as_int();
    }

    const JsonValue* snap_obj = nullptr;
    if (mj.has("snapshots") && mj.at("snapshots").is_array()) {
        for (const auto& s : mj.at("snapshots").arr) {
            if (s.is_object() && s.has("snapshot-id") && s.at("snapshot-id").as_int() == snap_id) {
                snap_obj = &s;
                break;
            }
        }
    }
    if (!snap_obj) {
        throw std::runtime_error("Apache Iceberg snapshot_id " + std::to_string(snap_id) + " not found");
    }

    std::string mlist_uri;
    if (snap_obj->has("manifest-list") && snap_obj->at("manifest-list").is_string()) {
        mlist_uri = resolve_iceberg_uri(root, snap_obj->at("manifest-list").sval);
    }

    std::vector<std::string> manifest_uris;
    if (!mlist_uri.empty()) {
        std::vector<uint8_t> ml_bytes = fetch_bytes_required(mlist_uri, http_ctx);
        auto ocf = avro_mini::read_avro_ocf(ml_bytes.data(), ml_bytes.size());
        for (const auto& rec : ocf.records) {
            const auto* content_f = rec.field("content");
            int64_t content = (content_f && !content_f->is_null()) ? content_f->as_i64(0) : 0;
            const auto* added_f = rec.field("added_files_count");
            const auto* exist_f = rec.field("existing_files_count");
            int64_t live_cnt = (added_f ? added_f->as_i64(0) : 0) + (exist_f ? exist_f->as_i64(0) : 0);
            if (content == 1 && (live_cnt > 0 || (!added_f && !exist_f))) {
                throw std::runtime_error(
                    "WarpDB Apache Iceberg reader does not yet support equality or position delete files (manifest content=1). "
                    "Compact the table to a copy-on-write snapshot.");
            }
            const auto* mp_f = rec.field("manifest_path");
            if (mp_f && !mp_f->is_null()) {
                manifest_uris.push_back(resolve_iceberg_uri(root, mp_f->as_str()));
            }
        }
    } else if (snap_obj->has("manifests") && snap_obj->at("manifests").is_array()) {
        for (const auto& mf : snap_obj->at("manifests").arr) {
            if (mf.is_string()) manifest_uris.push_back(resolve_iceberg_uri(root, mf.sval));
        }
    }

    LakehouseReadStats lstats;
    lstats.resolved_snapshot_id = snap_id;

    std::vector<std::string> kept_files;
    std::vector<std::map<std::string, std::string>> kept_parts;
    std::string fallback_schema_file;
    std::map<std::string, std::string> fallback_parts;

    for (const auto& muri : manifest_uris) {
        std::vector<uint8_t> mf_bytes = fetch_bytes_required(muri, http_ctx);
        auto mocf = avro_mini::read_avro_ocf(mf_bytes.data(), mf_bytes.size());
        for (const auto& entry : mocf.records) {
            const auto* status_f = entry.field("status");
            int64_t status = (status_f && !status_f->is_null()) ? status_f->as_i64(1) : 1;
            if (status == 2) continue; // DELETED

            const auto* df = entry.field("data_file");
            if (!df || !df->is_record()) continue;

            const auto* content_f = df->field("content");
            int64_t content = (content_f && !content_f->is_null()) ? content_f->as_i64(0) : 0;
            if (content == 1 || content == 2) {
                throw std::runtime_error(
                    "WarpDB Apache Iceberg reader does not yet support equality or position delete files (data_file content=" +
                    std::to_string(content) + "). Compact the table to a copy-on-write snapshot.");
            }

            const auto* fmt_f = df->field("file_format");
            if (fmt_f && !fmt_f->is_null()) {
                std::string fmt_u = to_upper(fmt_f->as_str());
                if (!fmt_u.empty() && fmt_u != "PARQUET") {
                    throw std::runtime_error(
                        "WarpDB Apache Iceberg reader currently supports PARQUET data files only (found file_format='" +
                        fmt_u + "').");
                }
            }

            const auto* fp_f = df->field("file_path");
            if (!fp_f || fp_f->is_null()) continue;
            std::string furi = resolve_iceberg_uri(root, fp_f->as_str());
            ++lstats.files_total;

            std::map<std::string, std::string> pvals;
            if (const auto* part_f = df->field("partition"); part_f && part_f->is_record()) {
                for (const auto& kv : part_f->obj) {
                    if (kv.second.is_null()) continue;
                    std::string pk = to_lower(kv.first);
                    std::string target_col = pk;
                    if (has_partition_specs) {
                        auto pit = identity_part_fields.find(pk);
                        if (pit == identity_part_fields.end()) continue; // skip non-identity transform (bucket/truncate/year/etc.)
                        target_col = pit->second;
                    }
                    if (kv.second.kind == avro_mini::AvroVal::Kind::String) pvals[target_col] = kv.second.sval;
                    else if (kv.second.kind == avro_mini::AvroVal::Kind::Int64) pvals[target_col] = std::to_string(kv.second.ival);
                    else if (kv.second.kind == avro_mini::AvroVal::Kind::Double) pvals[target_col] = std::to_string(kv.second.dval);
                    else if (kv.second.kind == avro_mini::AvroVal::Kind::Bool) pvals[target_col] = kv.second.bval ? "true" : "false";
                }
            }

            if (fallback_schema_file.empty()) {
                fallback_schema_file = furi;
                fallback_parts = pvals;
            }

            std::unordered_map<int32_t, std::vector<uint8_t>> lowers, uppers;
            extract_avro_bounds_map(df->field("lower_bounds"), lowers);
            extract_avro_bounds_map(df->field("upper_bounds"), uppers);

            if (!partition_vals_match_preds(pvals, preds) ||
                !iceberg_bounds_match_preds(lowers, uppers, field_info, preds)) {
                ++lstats.files_pruned;
                continue;
            }

            kept_files.push_back(std::move(furi));
            kept_parts.push_back(std::move(pvals));
        }
    }

    ParquetReadStats pstats;
    std::shared_ptr<TableMeta> tm;
    if (!kept_files.empty()) {
        tm = import_parquet_files_to_warpdb(
            kept_files, kept_parts, dest_dir, table_name, projected_cols_lower, preds, &pstats, http_ctx);
        lstats.files_pruned += pstats.files_pruned;
        lstats.row_groups_total = pstats.row_groups_total;
        lstats.row_groups_pruned = pstats.row_groups_pruned;
    } else if (!fallback_schema_file.empty()) {
        ResultTable empty_rt = read_parquet_schema_empty(
            fallback_schema_file, fallback_parts, projected_cols_lower, http_ctx);
        tm = write_result_as_table(empty_rt, dest_dir, table_name);
    } else {
        ResultTable empty_rt;
        empty_rt.num_rows = 0;
        tm = write_result_as_table(empty_rt, dest_dir, table_name);
    }

    if (out_stats) *out_stats = lstats;
    return tm;
}

}  // namespace warpdb
