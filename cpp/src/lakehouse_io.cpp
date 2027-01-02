#include "warpdb/lakehouse_io.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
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

void enforce_local_io_allowed(const std::string& uri, const HttpSessionContext* http_ctx) {
    if (!is_remote_url(uri) && http_ctx && !http_ctx->allow_local_io) {
        throw std::runtime_error(
            "insufficient_privilege: local filesystem I/O is disabled for lakehouse URI '" +
            redact_url_for_error(uri) + "'");
    }
}

void ensure_local_subdir_no_symlink(const std::string& root_dir, const std::string& sub) {
    struct stat st{};
    if (::lstat(root_dir.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
        throw std::runtime_error("Lakehouse target directory cannot be a symlink");
    }
    if (!sub.empty()) {
        std::string child = trim_slash(root_dir) + "/" + sub;
        if (::lstat(child.c_str(), &st) == 0) {
            if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
                throw std::runtime_error("Lakehouse subdirectory '" + sub + "' cannot be a symlink or non-directory");
            }
        }
    }
}

bool fetch_bytes_optional(
    const std::string& uri,
    const HttpSessionContext* http_ctx,
    std::vector<uint8_t>& out) {
    out.clear();
    enforce_local_io_allowed(uri, http_ctx);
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
    std::vector<uint8_t> mbytes;

    std::string rest_cat, rest_ns, rest_tbl;
    if (parse_iceberg_rest_uri(table_uri, rest_cat, rest_ns, rest_tbl)) {
        HttpSessionContext def_ctx;
        auto loaded = iceberg_rest_load_table(rest_cat, rest_ns, rest_tbl, http_ctx ? *http_ctx : def_ctx);
        if (!loaded.table_location.empty()) {
            enforce_local_io_allowed(loaded.table_location, http_ctx);
            root = trim_slash(loaded.table_location);
        } else if (!loaded.metadata_location.empty()) {
            enforce_local_io_allowed(loaded.metadata_location, http_ctx);
            root = trim_slash(loaded.metadata_location);
            size_t pos_m = root.rfind("/metadata/");
            if (pos_m != std::string::npos) root = root.substr(0, pos_m);
        }
        if (!loaded.metadata_json.empty()) {
            mbytes.assign(loaded.metadata_json.begin(), loaded.metadata_json.end());
        } else if (!loaded.metadata_location.empty()) {
            enforce_local_io_allowed(loaded.metadata_location, http_ctx);
            mbytes = fetch_bytes_required(loaded.metadata_location, http_ctx);
        } else {
            throw std::runtime_error("Iceberg REST catalog load_table returned neither metadata nor metadata-location");
        }
        enforce_local_io_allowed(root, http_ctx);
    } else {
        if (root.size() >= 14 && root.substr(root.size() - 14) == ".metadata.json") {
            size_t pos_m = root.rfind("/metadata/");
            if (pos_m != std::string::npos) root = root.substr(0, pos_m);
        }
        std::string meta_uri = find_iceberg_metadata_uri(table_uri, http_ctx);
        mbytes = fetch_bytes_required(meta_uri, http_ctx);
    }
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

namespace {

std::atomic<uint64_t> g_iceberg_nonce{1};

std::string gen_iceberg_uuid() {
    uint64_t t = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    uint64_t n = g_iceberg_nonce.fetch_add(1, std::memory_order_relaxed);
    uint64_t a = (t ^ (n * 0x9e3779b97f4a7c15ULL)) * 0xbf58476d1ce4e5b9ULL;
    uint64_t b = ((t >> 17) ^ (static_cast<uint64_t>(::getpid()) << 32) ^ (n * 0x94d049bb133111ebULL)) * 0x94d049bb133111ebULL;
    a = (a & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
    b = (b & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%08x-%04x-%04x-%04x-%012llx",
                  static_cast<unsigned>((a >> 32) & 0xFFFFFFFFU),
                  static_cast<unsigned>((a >> 16) & 0xFFFFU),
                  static_cast<unsigned>(a & 0xFFFFU),
                  static_cast<unsigned>((b >> 48) & 0xFFFFU),
                  static_cast<unsigned long long>(b & 0xFFFFFFFFFFFFULL));
    return std::string(buf);
}

std::string iceberg_json_str(std::string_view s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\b') out += "\\b";
        else if (c == '\f') out += "\\f";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20U) {
            char b[8];
            std::snprintf(b, sizeof(b), "\\u%04x", static_cast<unsigned>(c));
            out += b;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    out.push_back('"');
    return out;
}

std::string iceberg_json_serialize(const JsonValue& v) {
    switch (v.kind) {
        case JsonValue::Kind::Null: return "null";
        case JsonValue::Kind::Bool: return v.bval ? "true" : "false";
        case JsonValue::Kind::Int: return std::to_string(v.ival);
        case JsonValue::Kind::Double: {
            char b[64];
            std::snprintf(b, sizeof(b), "%.17g", v.dval);
            return std::string(b);
        }
        case JsonValue::Kind::String: return iceberg_json_str(v.sval);
        case JsonValue::Kind::Array: {
            std::string out = "[";
            for (size_t i = 0; i < v.arr.size(); ++i) {
                if (i > 0) out.push_back(',');
                out += iceberg_json_serialize(v.arr[i]);
            }
            out.push_back(']');
            return out;
        }
        case JsonValue::Kind::Object: {
            std::string out = "{";
            bool first = true;
            for (const auto& kv : v.obj) {
                if (!first) out.push_back(',');
                first = false;
                out += iceberg_json_str(kv.first) + ":" + iceberg_json_serialize(kv.second);
            }
            out.push_back('}');
            return out;
        }
    }
    return "null";
}

std::string warp_type_to_iceberg_type(const ResultColumn& col) {
    switch (col.dtype) {
        case WarpType::BOOL: return "boolean";
        case WarpType::INT32: return "int";
        case WarpType::INT64: return "long";
        case WarpType::FLOAT32: return "float";
        case WarpType::FLOAT64: return "double";
        case WarpType::DATE32: return "date";
        case WarpType::TIMESTAMP: return "timestamp";
        case WarpType::TIMESTAMPTZ: return "timestamptz";
        case WarpType::TIME: return "time";
        case WarpType::UUID: return "uuid";
        case WarpType::BYTEA: return "binary";
        case WarpType::DECIMAL64:
        case WarpType::DECIMAL128: {
            int p = (col.decimal_precision > 0) ? col.decimal_precision : (col.dtype == WarpType::DECIMAL64 ? 18 : 38);
            int s = (col.decimal_scale >= 0) ? col.decimal_scale : 0;
            return "decimal(" + std::to_string(p) + ", " + std::to_string(s) + ")";
        }
        default: return "string";
    }
}

std::string build_iceberg_schema_json(const ResultTable& rt, int schema_id = 0) {
    std::ostringstream oss;
    oss << "{\"type\":\"struct\",\"schema-id\":" << schema_id << ",\"fields\":[";
    for (size_t i = 0; i < rt.columns.size(); ++i) {
        if (i > 0) oss << ",";
        oss << "{\"id\":" << (i + 1)
            << ",\"name\":" << iceberg_json_str(rt.columns[i].name)
            << ",\"required\":false"
            << ",\"type\":" << iceberg_json_str(warp_type_to_iceberg_type(rt.columns[i])) << "}";
    }
    oss << "]}";
    return oss.str();
}

void write_bytes_local_atomic(const std::string& path, const void* data, size_t nbytes, bool exclusive_create) {
    std::filesystem::path p(path);
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path());
    if (exclusive_create) {
        int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0644);
        if (fd < 0) {
            throw std::runtime_error("Iceberg atomic create failed (possible concurrent commit conflict) for: " + path);
        }
        size_t off = 0;
        const auto* ptr = static_cast<const uint8_t*>(data);
        while (off < nbytes) {
            ssize_t n = ::write(fd, ptr + off, nbytes - off);
            if (n < 0) { if (errno == EINTR) continue; ::close(fd); ::unlink(path.c_str()); throw std::runtime_error("Iceberg write failed: " + path); }
            off += static_cast<size_t>(n);
        }
        if (::close(fd) != 0) { ::unlink(path.c_str()); throw std::runtime_error("Iceberg close failed: " + path); }
        return;
    }
    std::string tmp = path + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(g_iceberg_nonce.fetch_add(1));
    int fd = ::open(tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0644);
    if (fd < 0) throw std::runtime_error("Iceberg temp open failed: " + tmp);
    size_t off = 0;
    const auto* ptr = static_cast<const uint8_t*>(data);
    while (off < nbytes) {
        ssize_t n = ::write(fd, ptr + off, nbytes - off);
        if (n < 0) { if (errno == EINTR) continue; ::close(fd); ::unlink(tmp.c_str()); throw std::runtime_error("Iceberg temp write failed: " + tmp); }
        off += static_cast<size_t>(n);
    }
    if (::close(fd) != 0 || ::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        throw std::runtime_error("Iceberg atomic rename failed: " + path);
    }
}

void put_iceberg_bytes(
    const std::string& uri,
    const void* data,
    size_t nbytes,
    const std::string& content_type,
    bool if_none_match,
    const HttpSessionContext* http_ctx) {
    enforce_local_io_allowed(uri, http_ctx);
    if (is_remote_url(uri)) {
        HttpSessionContext def_ctx;
        std::vector<std::pair<std::string, std::string>> hdrs;
        if (!content_type.empty()) hdrs.emplace_back("Content-Type", content_type);
        if (if_none_match) hdrs.emplace_back("If-None-Match", "*");
        HttpResponse rep = http_request(
            "PUT", uri, hdrs,
            std::string_view(static_cast<const char*>(data), nbytes),
            http_ctx ? *http_ctx : def_ctx, false);
        if (rep.status < 200 || rep.status >= 300) {
            throw std::runtime_error(
                "Iceberg remote PUT failed (HTTP " + std::to_string(rep.status) + ") for: " +
                redact_url_for_error(uri));
        }
        return;
    }
    write_bytes_local_atomic(strip_file_scheme(uri), data, nbytes, if_none_match);
}

std::string uri_encode_component(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '_' || c == '-' || c == '~' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xFU]);
            out.push_back(kHex[c & 0xFU]);
        }
    }
    return out;
}

IcebergRestTableLoad parse_rest_table_load_json(const std::vector<uint8_t>& body) {
    JsonValue j = parse_json(std::string_view(reinterpret_cast<const char*>(body.data()), body.size()));
    if (!j.is_object()) throw std::runtime_error("Iceberg REST catalog returned non-object JSON");
    IcebergRestTableLoad res;
    if (j.has("metadata-location") && j.at("metadata-location").is_string()) {
        res.metadata_location = j.at("metadata-location").sval;
    }
    if (j.has("metadata") && j.at("metadata").is_object()) {
        const auto& m = j.at("metadata");
        if (m.has("location") && m.at("location").is_string()) {
            res.table_location = m.at("location").sval;
        }
        res.metadata_json = iceberg_json_serialize(m);
    }
    return res;
}

}  // namespace

bool parse_iceberg_rest_uri(
    const std::string& uri,
    std::string& out_catalog_url,
    std::string& out_namespace,
    std::string& out_table) {
    std::string low = to_lower(uri);
    if (low.rfind("rest+http://", 0) != 0 && low.rfind("rest+https://", 0) != 0) return false;
    std::string http_u = uri.substr(5); // strip "rest+"
    size_t v1 = http_u.find("/v1/namespaces/");
    if (v1 == std::string::npos) {
        throw std::runtime_error("Invalid Iceberg REST URI (expected rest+http(s)://host/v1/namespaces/<ns>/tables/<tbl>): " + uri);
    }
    out_catalog_url = trim_slash(http_u.substr(0, v1));
    std::string rest = http_u.substr(v1 + 15);
    size_t tpos = rest.find("/tables/");
    if (tpos == std::string::npos || tpos == 0 || tpos + 8 >= rest.size()) {
        throw std::runtime_error("Invalid Iceberg REST URI (missing /tables/<name>): " + uri);
    }
    out_namespace = url_decode(rest.substr(0, tpos));
    std::string tbl = rest.substr(tpos + 8);
    size_t qm = tbl.find_first_of("?#/");
    if (qm != std::string::npos) tbl.resize(qm);
    out_table = url_decode(tbl);
    if (out_namespace.empty() || out_table.empty()) {
        throw std::runtime_error("Invalid Iceberg REST URI (empty namespace or table): " + uri);
    }
    return true;
}

std::string iceberg_rest_get_config(
    const std::string& catalog_url,
    const HttpSessionContext& ctx) {
    std::string url = trim_slash(catalog_url) + "/v1/config";
    HttpResponse rep = http_request("GET", url, {{"Accept", "application/json"}}, "", ctx, true);
    if (rep.status < 200 || rep.status >= 300) {
        throw std::runtime_error("Iceberg REST GET /v1/config failed (HTTP " + std::to_string(rep.status) + ")");
    }
    return std::string(reinterpret_cast<const char*>(rep.body.data()), rep.body.size());
}

IcebergRestTableLoad iceberg_rest_load_table(
    const std::string& catalog_url,
    const std::string& ns,
    const std::string& table,
    const HttpSessionContext& ctx) {
    std::string url = trim_slash(catalog_url) + "/v1/namespaces/" +
                      uri_encode_component(ns) + "/tables/" + uri_encode_component(table);
    HttpResponse rep = http_request("GET", url, {{"Accept", "application/json"}}, "", ctx, true);
    if (rep.status < 200 || rep.status >= 300) {
        throw std::runtime_error("Iceberg REST load_table failed (HTTP " + std::to_string(rep.status) + ") for " + ns + "." + table);
    }
    return parse_rest_table_load_json(rep.body);
}

IcebergRestTableLoad iceberg_rest_create_table(
    const std::string& catalog_url,
    const std::string& ns,
    const std::string& table,
    const std::string& schema_json,
    const HttpSessionContext& ctx) {
    std::string url = trim_slash(catalog_url) + "/v1/namespaces/" + uri_encode_component(ns) + "/tables";
    std::string body = "{\"name\":" + iceberg_json_str(table) + ",\"schema\":" + schema_json + "}";
    HttpResponse rep = http_request(
        "POST", url,
        {{"Content-Type", "application/json"}, {"Accept", "application/json"}},
        body, ctx, false);
    if (rep.status < 200 || rep.status >= 300) {
        throw std::runtime_error("Iceberg REST create_table failed (HTTP " + std::to_string(rep.status) + ") for " + ns + "." + table);
    }
    return parse_rest_table_load_json(rep.body);
}

IcebergRestTableLoad iceberg_rest_commit_table(
    const std::string& catalog_url,
    const std::string& ns,
    const std::string& table,
    const std::string& commit_body_json,
    const HttpSessionContext& ctx) {
    std::string url = trim_slash(catalog_url) + "/v1/namespaces/" +
                      uri_encode_component(ns) + "/tables/" + uri_encode_component(table);
    HttpResponse rep = http_request(
        "POST", url,
        {{"Content-Type", "application/json"}, {"Accept", "application/json"}},
        commit_body_json, ctx, false);
    if (rep.status < 200 || rep.status >= 300) {
        throw std::runtime_error("Iceberg REST commit_table failed (HTTP " + std::to_string(rep.status) + ") for " + ns + "." + table);
    }
    return parse_rest_table_load_json(rep.body);
}

int64_t export_iceberg_append(
    const ResultTable& rt,
    const std::string& table_uri,
    const HttpSessionContext* http_ctx,
    const std::string& temp_dir) {
    HttpSessionContext def_ctx;
    const HttpSessionContext& ctx = http_ctx ? *http_ctx : def_ctx;

    std::string rest_cat, rest_ns, rest_tbl;
    bool is_rest = parse_iceberg_rest_uri(table_uri, rest_cat, rest_ns, rest_tbl);

    std::string root = trim_slash(table_uri);
    JsonValue existing_meta;
    bool have_existing = false;
    int64_t prev_ver = 0;

    if (is_rest) {
        try {
            auto loaded = iceberg_rest_load_table(rest_cat, rest_ns, rest_tbl, ctx);
            if (!loaded.table_location.empty()) root = trim_slash(loaded.table_location);
            if (!loaded.metadata_json.empty()) {
                existing_meta = parse_json(loaded.metadata_json);
                have_existing = existing_meta.is_object();
            }
        } catch (const std::exception& ex) {
            if (!std::string_view(ex.what()).contains("(HTTP 404)")) throw;
            auto created = iceberg_rest_create_table(rest_cat, rest_ns, rest_tbl, build_iceberg_schema_json(rt, 0), ctx);
            if (!created.table_location.empty()) root = trim_slash(created.table_location);
            if (!created.metadata_json.empty()) {
                existing_meta = parse_json(created.metadata_json);
                have_existing = existing_meta.is_object();
            }
        }
        if (root.empty() || root.rfind("rest+", 0) == 0) {
            throw std::runtime_error("Iceberg REST catalog did not provide a valid table location");
        }
        enforce_local_io_allowed(root, http_ctx);
    } else {
        enforce_local_io_allowed(root, http_ctx);
        try {
            std::string meta_uri = find_iceberg_metadata_uri(table_uri, http_ctx);
            std::vector<uint8_t> mb = fetch_bytes_required(meta_uri, http_ctx);
            existing_meta = parse_json(std::string_view(reinterpret_cast<const char*>(mb.data()), mb.size()));
            have_existing = existing_meta.is_object();
            size_t sl = meta_uri.rfind('/');
            std::string fn = (sl == std::string::npos) ? meta_uri : meta_uri.substr(sl + 1);
            if (fn.size() > 15 && fn[0] == 'v' && fn.ends_with(".metadata.json")) {
                int64_t v = 0;
                if (str_to_i64(fn.substr(1, fn.size() - 15), v)) prev_ver = v;
            } else if (fn.ends_with(".metadata.json")) {
                size_t dash = fn.find('-');
                int64_t v = 0;
                if (dash != std::string::npos && str_to_i64(fn.substr(0, dash), v)) prev_ver = v;
            }
        } catch (const std::exception& ex) {
            std::string_view msg(ex.what());
            bool not_found =
                msg.contains("Iceberg metadata directory not found:") ||
                msg.contains("Could not locate Apache Iceberg metadata.json under:");
            if (!not_found) throw;
            have_existing = false;
            prev_ver = 0;
        }
    }

    if (have_existing) {
        // Reject appending into partitioned tables (v1.0 writer writes unpartitioned data files)
        if (existing_meta.has("partition-specs") && existing_meta.at("partition-specs").is_array()) {
            int64_t def_spec = existing_meta.has("default-spec-id") ? existing_meta.at("default-spec-id").as_int() : 0;
            for (const auto& ps : existing_meta.at("partition-specs").arr) {
                if (ps.is_object() && ps.has("spec-id") && ps.at("spec-id").as_int() == def_spec &&
                    ps.has("fields") && ps.at("fields").is_array() && !ps.at("fields").arr.empty()) {
                    throw std::runtime_error(
                        "Iceberg append writer does not support partitioned tables (non-empty partition-spec)");
                }
            }
        }
        // Verify schema column count & names match current schema before appending
        if (existing_meta.has("schemas") && existing_meta.at("schemas").is_array()) {
            int64_t cur_sid = existing_meta.has("current-schema-id") ? existing_meta.at("current-schema-id").as_int() : 0;
            for (const auto& sc : existing_meta.at("schemas").arr) {
                if (sc.is_object() && sc.has("schema-id") && sc.at("schema-id").as_int() == cur_sid &&
                    sc.has("fields") && sc.at("fields").is_array()) {
                    const auto& flds = sc.at("fields").arr;
                    if (flds.size() != rt.columns.size()) {
                        throw std::runtime_error(
                            "Iceberg append schema mismatch: existing table has " + std::to_string(flds.size()) +
                            " columns, query produced " + std::to_string(rt.columns.size()));
                    }
                    for (size_t i = 0; i < flds.size(); ++i) {
                        if (flds[i].is_object() && flds[i].has("name") && flds[i].at("name").is_string() &&
                            to_lower(flds[i].at("name").sval) != to_lower(rt.columns[i].name)) {
                            throw std::runtime_error(
                                "Iceberg append schema mismatch at column " + std::to_string(i + 1) +
                                ": expected '" + flds[i].at("name").sval + "', got '" + rt.columns[i].name + "'");
                        }
                    }
                    break;
                }
            }
        }
    }

    if (!is_remote_url(root)) {
        std::string lroot = strip_file_scheme(root);
        ensure_local_subdir_no_symlink(lroot, "data");
        ensure_local_subdir_no_symlink(lroot, "metadata");
    }

    // 1. Write Parquet data file (local or temp + remote upload)
    std::string data_uuid = gen_iceberg_uuid();
    std::string data_rel = "data/" + data_uuid + ".parquet";
    std::string data_uri = join_uri(root, data_rel);
    int64_t data_file_size = 0;

    if (is_remote_url(data_uri)) {
        std::string tdir = temp_dir.empty() ? "/tmp" : temp_dir;
        std::string tmp_pq = tdir + "/warp_ice_" + data_uuid + ".parquet";
        struct TmpClean { std::string p; ~TmpClean() { if (!p.empty()) ::unlink(p.c_str()); } } tc{tmp_pq};
        write_result_to_parquet(rt, tmp_pq);
        data_file_size = static_cast<int64_t>(std::filesystem::file_size(tmp_pq));
        http_put_file(data_uri, tmp_pq, "application/octet-stream", {}, ctx);
    } else {
        std::string lp = strip_file_scheme(data_uri);
        std::filesystem::path pp(lp);
        if (pp.has_parent_path()) std::filesystem::create_directories(pp.parent_path());
        write_result_to_parquet(rt, lp);
        data_file_size = static_cast<int64_t>(std::filesystem::file_size(lp));
    }

    // 2. Compute per-column Iceberg v2 bounds & counts
    std::vector<avro_mini::AvroVal> val_counts_arr;
    std::vector<avro_mini::AvroVal> null_counts_arr;
    std::vector<avro_mini::AvroVal> lower_bounds_arr;
    std::vector<avro_mini::AvroVal> upper_bounds_arr;

    auto kv_entry = [](int32_t fid, avro_mini::AvroVal val) {
        return avro_mini::AvroVal::make_record({
            {"key", avro_mini::AvroVal::make_i64(fid)},
            {"value", std::move(val)},
        });
    };

    for (size_t ci = 0; ci < rt.columns.size(); ++ci) {
        const auto& col = rt.columns[ci];
        int32_t fid = static_cast<int32_t>(ci + 1);
        int64_t nulls = 0;
        for (int64_t r = 0; r < rt.num_rows; ++r) {
            if (!col_row_is_valid(col, r)) ++nulls;
        }
        val_counts_arr.push_back(kv_entry(fid, avro_mini::AvroVal::make_i64(rt.num_rows)));
        null_counts_arr.push_back(kv_entry(fid, avro_mini::AvroVal::make_i64(nulls)));

        if (rt.num_rows == nulls) continue;
        if (col.dtype == WarpType::INT32 || col.dtype == WarpType::DATE32) {
            const auto* p = reinterpret_cast<const int32_t*>(col.data.data());
            int32_t lo = std::numeric_limits<int32_t>::max(), hi = std::numeric_limits<int32_t>::min();
            for (int64_t r = 0; r < rt.num_rows; ++r) {
                if (!col_row_is_valid(col, r)) continue;
                if (p[r] < lo) lo = p[r];
                if (p[r] > hi) hi = p[r];
            }
            std::vector<uint8_t> lb(4), hb(4);
            std::memcpy(lb.data(), &lo, 4); std::memcpy(hb.data(), &hi, 4);
            lower_bounds_arr.push_back(kv_entry(fid, avro_mini::AvroVal::make_bytes(std::move(lb))));
            upper_bounds_arr.push_back(kv_entry(fid, avro_mini::AvroVal::make_bytes(std::move(hb))));
        } else if (col.dtype == WarpType::INT64 || col.dtype == WarpType::TIMESTAMP ||
                   col.dtype == WarpType::TIMESTAMPTZ || col.dtype == WarpType::TIME) {
            const auto* p = reinterpret_cast<const int64_t*>(col.data.data());
            int64_t lo = std::numeric_limits<int64_t>::max(), hi = std::numeric_limits<int64_t>::min();
            for (int64_t r = 0; r < rt.num_rows; ++r) {
                if (!col_row_is_valid(col, r)) continue;
                if (p[r] < lo) lo = p[r];
                if (p[r] > hi) hi = p[r];
            }
            std::vector<uint8_t> lb(8), hb(8);
            std::memcpy(lb.data(), &lo, 8); std::memcpy(hb.data(), &hi, 8);
            lower_bounds_arr.push_back(kv_entry(fid, avro_mini::AvroVal::make_bytes(std::move(lb))));
            upper_bounds_arr.push_back(kv_entry(fid, avro_mini::AvroVal::make_bytes(std::move(hb))));
        } else if (col.dtype == WarpType::FLOAT32) {
            const auto* p = reinterpret_cast<const float*>(col.data.data());
            bool any = false; float lo = 0.0f, hi = 0.0f;
            for (int64_t r = 0; r < rt.num_rows; ++r) {
                if (!col_row_is_valid(col, r) || std::isnan(p[r])) continue;
                if (!any || p[r] < lo) lo = p[r];
                if (!any || p[r] > hi) hi = p[r];
                any = true;
            }
            if (any) {
                std::vector<uint8_t> lb(4), hb(4);
                std::memcpy(lb.data(), &lo, 4); std::memcpy(hb.data(), &hi, 4);
                lower_bounds_arr.push_back(kv_entry(fid, avro_mini::AvroVal::make_bytes(std::move(lb))));
                upper_bounds_arr.push_back(kv_entry(fid, avro_mini::AvroVal::make_bytes(std::move(hb))));
            }
        } else if (col.dtype == WarpType::FLOAT64) {
            const auto* p = reinterpret_cast<const double*>(col.data.data());
            bool any = false; double lo = 0.0, hi = 0.0;
            for (int64_t r = 0; r < rt.num_rows; ++r) {
                if (!col_row_is_valid(col, r) || std::isnan(p[r])) continue;
                if (!any || p[r] < lo) lo = p[r];
                if (!any || p[r] > hi) hi = p[r];
                any = true;
            }
            if (any) {
                std::vector<uint8_t> lb(8), hb(8);
                std::memcpy(lb.data(), &lo, 8); std::memcpy(hb.data(), &hi, 8);
                lower_bounds_arr.push_back(kv_entry(fid, avro_mini::AvroVal::make_bytes(std::move(lb))));
                upper_bounds_arr.push_back(kv_entry(fid, avro_mini::AvroVal::make_bytes(std::move(hb))));
            }
        } else if (col.dtype == WarpType::GERMAN_STRING || col.dtype == WarpType::DICT_STRING) {
            bool any = false; std::string lo, hi;
            for (int64_t r = 0; r < rt.num_rows; ++r) {
                if (!col_row_is_valid(col, r)) continue;
                std::string s = col_row_str(col, r);
                if (!any || s < lo) lo = s;
                if (!any || s > hi) hi = s;
                any = true;
            }
            if (any) {
                lower_bounds_arr.push_back(kv_entry(fid, avro_mini::AvroVal::make_bytes(std::vector<uint8_t>(lo.begin(), lo.end()))));
                upper_bounds_arr.push_back(kv_entry(fid, avro_mini::AvroVal::make_bytes(std::vector<uint8_t>(hi.begin(), hi.end()))));
            }
        }
    }

    // 3. Determine snapshot ID, sequence number, parent snapshot, and existing manifests
    int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    int64_t prev_snap_id = -1;
    int64_t prev_seq = 0;
    std::string table_uuid = gen_iceberg_uuid();
    std::vector<avro_mini::AvroVal> prev_manifest_records;

    if (have_existing) {
        if (existing_meta.has("table-uuid") && existing_meta.at("table-uuid").is_string()) {
            table_uuid = existing_meta.at("table-uuid").sval;
        }
        if (existing_meta.has("last-sequence-number") && existing_meta.at("last-sequence-number").is_number()) {
            prev_seq = existing_meta.at("last-sequence-number").as_int();
        }
        if (existing_meta.has("current-snapshot-id") && existing_meta.at("current-snapshot-id").is_number()) {
            prev_snap_id = existing_meta.at("current-snapshot-id").as_int();
            if (prev_snap_id >= 0 && existing_meta.has("snapshots") && existing_meta.at("snapshots").is_array()) {
                for (const auto& s : existing_meta.at("snapshots").arr) {
                    if (s.is_object() && s.has("snapshot-id") && s.at("snapshot-id").as_int() == prev_snap_id &&
                        s.has("manifest-list") && s.at("manifest-list").is_string()) {
                        std::string old_ml = resolve_iceberg_uri(root, s.at("manifest-list").sval);
                        std::vector<uint8_t> mlb = fetch_bytes_required(old_ml, http_ctx);
                        auto old_ocf = avro_mini::read_avro_ocf(mlb.data(), mlb.size());
                        prev_manifest_records = std::move(old_ocf.records);
                        break;
                    }
                }
            }
        }
    }

    int64_t snap_id = now_ms * 1000LL + static_cast<int64_t>(g_iceberg_nonce.fetch_add(1) % 1000ULL);
    if (snap_id <= prev_snap_id) snap_id = prev_snap_id + 1;
    int64_t seq_num = prev_seq + 1;

    // 4. Encode & write Iceberg v2 Avro manifest
    static constexpr const char* kManifestSchemaJson =
        R"({"type":"record","name":"manifest_entry","fields":[)"
        R"({"name":"status","type":"int"},)"
        R"({"name":"snapshot_id","type":["null","long"]},)"
        R"({"name":"sequence_number","type":["null","long"]},)"
        R"({"name":"file_sequence_number","type":["null","long"]},)"
        R"({"name":"data_file","type":{"type":"record","name":"r2","fields":[)"
        R"({"name":"content","type":"int"},)"
        R"({"name":"file_path","type":"string"},)"
        R"({"name":"file_format","type":"string"},)"
        R"({"name":"partition","type":{"type":"record","name":"r102","fields":[]}},)"
        R"({"name":"record_count","type":"long"},)"
        R"({"name":"file_size_in_bytes","type":"long"},)"
        R"({"name":"value_counts","type":["null",{"type":"array","items":{"type":"record","name":"k119_v120","fields":[{"name":"key","type":"int"},{"name":"value","type":"long"}]}}]},)"
        R"({"name":"null_value_counts","type":["null",{"type":"array","items":{"type":"record","name":"k121_v122","fields":[{"name":"key","type":"int"},{"name":"value","type":"long"}]}}]},)"
        R"({"name":"lower_bounds","type":["null",{"type":"array","items":{"type":"record","name":"k126_v127","fields":[{"name":"key","type":"int"},{"name":"value","type":"bytes"}]}}]},)"
        R"({"name":"upper_bounds","type":["null",{"type":"array","items":{"type":"record","name":"k129_v130","fields":[{"name":"key","type":"int"},{"name":"value","type":"bytes"}]}}]})"
        R"(]}}]})";

    avro_mini::AvroVal df_rec = avro_mini::AvroVal::make_record({
        {"content", avro_mini::AvroVal::make_i64(0)},
        {"file_path", avro_mini::AvroVal::make_str(data_uri)},
        {"file_format", avro_mini::AvroVal::make_str("PARQUET")},
        {"partition", avro_mini::AvroVal::make_record({})},
        {"record_count", avro_mini::AvroVal::make_i64(rt.num_rows)},
        {"file_size_in_bytes", avro_mini::AvroVal::make_i64(data_file_size)},
        {"value_counts", avro_mini::AvroVal::make_array(std::move(val_counts_arr))},
        {"null_value_counts", avro_mini::AvroVal::make_array(std::move(null_counts_arr))},
        {"lower_bounds", avro_mini::AvroVal::make_array(std::move(lower_bounds_arr))},
        {"upper_bounds", avro_mini::AvroVal::make_array(std::move(upper_bounds_arr))},
    });
    avro_mini::AvroVal mf_entry = avro_mini::AvroVal::make_record({
        {"status", avro_mini::AvroVal::make_i64(1)},
        {"snapshot_id", avro_mini::AvroVal::make_i64(snap_id)},
        {"sequence_number", avro_mini::AvroVal::make_i64(seq_num)},
        {"file_sequence_number", avro_mini::AvroVal::make_i64(seq_num)},
        {"data_file", std::move(df_rec)},
    });

    std::string schema_json = build_iceberg_schema_json(rt, 0);
    std::vector<uint8_t> mf_bytes = avro_mini::write_avro_ocf(
        kManifestSchemaJson, {mf_entry},
        {{"format-version", "2"}, {"content", "data"}, {"schema", schema_json}, {"schema-id", "0"}, {"partition-spec", "[]"}, {"partition-spec-id", "0"}});

    std::string mf_uuid = gen_iceberg_uuid();
    std::string mf_uri = join_uri(root, "metadata/" + mf_uuid + "-m0.avro");
    put_iceberg_bytes(mf_uri, mf_bytes.data(), mf_bytes.size(), "application/octet-stream", false, http_ctx);

    // 5. Encode & write Iceberg v2 Avro manifest-list (preserving parent snapshot manifests)
    static constexpr const char* kManifestListSchemaJson =
        R"({"type":"record","name":"manifest_file","fields":[)"
        R"({"name":"manifest_path","type":"string"},)"
        R"({"name":"manifest_length","type":"long"},)"
        R"({"name":"partition_spec_id","type":"int"},)"
        R"({"name":"content","type":"int"},)"
        R"({"name":"sequence_number","type":"long"},)"
        R"({"name":"min_sequence_number","type":"long"},)"
        R"({"name":"added_snapshot_id","type":"long"},)"
        R"({"name":"added_files_count","type":"int"},)"
        R"({"name":"existing_files_count","type":"int"},)"
        R"({"name":"deleted_files_count","type":"int"},)"
        R"({"name":"added_rows_count","type":"long"},)"
        R"({"name":"existing_rows_count","type":"long"},)"
        R"({"name":"deleted_rows_count","type":"long"})"
        R"(]})";

    std::vector<avro_mini::AvroVal> ml_records;
    for (const auto& pr : prev_manifest_records) {
        const auto* mp = pr.field("manifest_path");
        if (!mp || mp->is_null()) continue;
        auto get_i = [&](const char* k, int64_t def) {
            const auto* f = pr.field(k);
            return (f && !f->is_null()) ? f->as_i64(def) : def;
        };
        ml_records.push_back(avro_mini::AvroVal::make_record({
            {"manifest_path", avro_mini::AvroVal::make_str(mp->as_str())},
            {"manifest_length", avro_mini::AvroVal::make_i64(get_i("manifest_length", 0))},
            {"partition_spec_id", avro_mini::AvroVal::make_i64(get_i("partition_spec_id", 0))},
            {"content", avro_mini::AvroVal::make_i64(get_i("content", 0))},
            {"sequence_number", avro_mini::AvroVal::make_i64(get_i("sequence_number", 1))},
            {"min_sequence_number", avro_mini::AvroVal::make_i64(get_i("min_sequence_number", 1))},
            {"added_snapshot_id", avro_mini::AvroVal::make_i64(get_i("added_snapshot_id", prev_snap_id))},
            {"added_files_count", avro_mini::AvroVal::make_i64(get_i("added_files_count", 0))},
            {"existing_files_count", avro_mini::AvroVal::make_i64(get_i("existing_files_count", 0))},
            {"deleted_files_count", avro_mini::AvroVal::make_i64(get_i("deleted_files_count", 0))},
            {"added_rows_count", avro_mini::AvroVal::make_i64(get_i("added_rows_count", 0))},
            {"existing_rows_count", avro_mini::AvroVal::make_i64(get_i("existing_rows_count", 0))},
            {"deleted_rows_count", avro_mini::AvroVal::make_i64(get_i("deleted_rows_count", 0))},
        }));
    }
    ml_records.push_back(avro_mini::AvroVal::make_record({
        {"manifest_path", avro_mini::AvroVal::make_str(mf_uri)},
        {"manifest_length", avro_mini::AvroVal::make_i64(static_cast<int64_t>(mf_bytes.size()))},
        {"partition_spec_id", avro_mini::AvroVal::make_i64(0)},
        {"content", avro_mini::AvroVal::make_i64(0)},
        {"sequence_number", avro_mini::AvroVal::make_i64(seq_num)},
        {"min_sequence_number", avro_mini::AvroVal::make_i64(seq_num)},
        {"added_snapshot_id", avro_mini::AvroVal::make_i64(snap_id)},
        {"added_files_count", avro_mini::AvroVal::make_i64(1)},
        {"existing_files_count", avro_mini::AvroVal::make_i64(0)},
        {"deleted_files_count", avro_mini::AvroVal::make_i64(0)},
        {"added_rows_count", avro_mini::AvroVal::make_i64(rt.num_rows)},
        {"existing_rows_count", avro_mini::AvroVal::make_i64(0)},
        {"deleted_rows_count", avro_mini::AvroVal::make_i64(0)},
    }));

    std::vector<uint8_t> ml_bytes = avro_mini::write_avro_ocf(
        kManifestListSchemaJson, ml_records,
        {{"format-version", "2"}, {"snapshot-id", std::to_string(snap_id)}, {"sequence-number", std::to_string(seq_num)}});
    std::string ml_uri = join_uri(root, "metadata/snap-" + std::to_string(snap_id) + "-1-" + mf_uuid + ".avro");
    put_iceberg_bytes(ml_uri, ml_bytes.data(), ml_bytes.size(), "application/octet-stream", false, http_ctx);

    // Build snapshot JSON object
    std::ostringstream snap_oss;
    snap_oss << "{\"snapshot-id\":" << snap_id;
    if (prev_snap_id >= 0) snap_oss << ",\"parent-snapshot-id\":" << prev_snap_id;
    snap_oss << ",\"sequence-number\":" << seq_num
             << ",\"timestamp-ms\":" << now_ms
             << ",\"manifest-list\":" << iceberg_json_str(ml_uri)
             << ",\"summary\":{\"operation\":\"append\",\"added-data-files\":\"1\",\"added-records\":\"" << rt.num_rows << "\"}"
             << ",\"schema-id\":0}";
    std::string snap_json = snap_oss.str();

    // 6. Commit atomically via Iceberg REST Catalog OR versioned vN.metadata.json
    if (is_rest) {
        std::ostringstream commit_oss;
        commit_oss << "{\"requirements\":[{\"type\":\"assert-ref-snapshot-id\",\"ref\":\"main\",\"snapshot-id\":";
        if (prev_snap_id >= 0) commit_oss << prev_snap_id;
        else commit_oss << "null";
        commit_oss << "}],\"updates\":[{\"action\":\"add-snapshot\",\"snapshot\":" << snap_json << "},"
                   << "{\"action\":\"set-snapshot-ref\",\"ref-name\":\"main\",\"type\":\"branch\",\"snapshot-id\":" << snap_id << "}]}";
        (void)iceberg_rest_commit_table(rest_cat, rest_ns, rest_tbl, commit_oss.str(), ctx);
        return snap_id;
    }

    // Build updated v<N+1>.metadata.json
    int64_t next_ver = prev_ver + 1;
    std::ostringstream meta_oss;
    meta_oss << "{\"format-version\":2"
             << ",\"table-uuid\":" << iceberg_json_str(table_uuid)
             << ",\"location\":" << iceberg_json_str(root)
             << ",\"last-sequence-number\":" << seq_num
             << ",\"last-updated-ms\":" << now_ms
             << ",\"last-column-id\":" << rt.columns.size()
             << ",\"current-schema-id\":0"
             << ",\"schemas\":[";
    if (have_existing && existing_meta.has("schemas") && existing_meta.at("schemas").is_array() && !existing_meta.at("schemas").arr.empty()) {
        for (size_t i = 0; i < existing_meta.at("schemas").arr.size(); ++i) {
            if (i > 0) meta_oss << ",";
            meta_oss << iceberg_json_serialize(existing_meta.at("schemas").arr[i]);
        }
    } else {
        meta_oss << schema_json;
    }
    meta_oss << "],\"default-spec-id\":0,\"partition-specs\":[{\"spec-id\":0,\"fields\":[]}]"
             << ",\"last-partition-id\":999,\"default-sort-order-id\":0,\"sort-orders\":[{\"order-id\":0,\"fields\":[]}]"
             << ",\"current-snapshot-id\":" << snap_id
             << ",\"refs\":{\"main\":{\"snapshot-id\":" << snap_id << ",\"type\":\"branch\"}}"
             << ",\"snapshots\":[";
    bool first_s = true;
    if (have_existing && existing_meta.has("snapshots") && existing_meta.at("snapshots").is_array()) {
        for (const auto& s : existing_meta.at("snapshots").arr) {
            if (!first_s) meta_oss << ",";
            first_s = false;
            meta_oss << iceberg_json_serialize(s);
        }
    }
    if (!first_s) meta_oss << ",";
    meta_oss << snap_json << "],\"snapshot-log\":[";
    bool first_l = true;
    if (have_existing && existing_meta.has("snapshot-log") && existing_meta.at("snapshot-log").is_array()) {
        for (const auto& sl : existing_meta.at("snapshot-log").arr) {
            if (!first_l) meta_oss << ",";
            first_l = false;
            meta_oss << iceberg_json_serialize(sl);
        }
    }
    if (!first_l) meta_oss << ",";
    meta_oss << "{\"timestamp-ms\":" << now_ms << ",\"snapshot-id\":" << snap_id << "}]}";
    std::string meta_str = meta_oss.str();

    std::string new_meta_uri = join_uri(root, "metadata/v" + std::to_string(next_ver) + ".metadata.json");
    put_iceberg_bytes(new_meta_uri, meta_str.data(), meta_str.size(), "application/json", true, http_ctx);

    std::string hint_str = std::to_string(next_ver) + "\n";
    std::string hint_uri = join_uri(root, "metadata/version-hint.text");
    put_iceberg_bytes(hint_uri, hint_str.data(), hint_str.size(), "text/plain", false, http_ctx);
    return snap_id;
}

}  // namespace warpdb
