#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

namespace warpdb {

inline void jsonb_skip_ws(const char* p, size_t n, size_t& i) {
    while (i < n && (p[i] == ' ' || p[i] == '\t' || p[i] == '\r' || p[i] == '\n')) ++i;
}

inline bool jsonb_skip_val(const char* p, size_t n, size_t& i, size_t& vs, size_t& ve) {
    jsonb_skip_ws(p, n, i);
    if (i >= n) return false;
    vs = i;
    char c = p[i];
    if (c == '"') {
        ++i;
        while (i < n) {
            if (p[i] == '\\') { i += 2; continue; }
            if (p[i] == '"') { ++i; ve = i; return true; }
            ++i;
        }
        return false;
    }
    if (c == '{' || c == '[') {
        int d = 0;
        bool ins = false;
        while (i < n) {
            char ch = p[i++];
            if (ins) {
                if (ch == '\\' && i < n) { ++i; continue; }
                if (ch == '"') ins = false;
            } else {
                if (ch == '"') ins = true;
                else if (ch == '{' || ch == '[') ++d;
                else if (ch == '}' || ch == ']') {
                    if (--d == 0) { ve = i; return true; }
                }
            }
        }
        return false;
    }
    while (i < n && p[i] != ',' && p[i] != '}' && p[i] != ']' &&
           p[i] != ' ' && p[i] != '\t' && p[i] != '\r' && p[i] != '\n') {
        ++i;
    }
    ve = i;
    return ve > vs;
}

inline std::string jsonb_unescape_str(const char* p, size_t n) {
    if (n >= 2 && p[0] == '"' && p[n - 1] == '"') {
        p += 1;
        n -= 2;
    }
    bool has_esc = false;
    for (size_t k = 0; k < n; ++k) if (p[k] == '\\') { has_esc = true; break; }
    if (!has_esc) return std::string(p, n);
    auto parse_hex4 = [&](size_t at, uint32_t& val) -> bool {
        if (at + 4 > n) return false;
        uint32_t v = 0;
        for (int j = 0; j < 4; ++j) {
            char h = p[at + static_cast<size_t>(j)];
            v <<= 4;
            if (h >= '0' && h <= '9') v |= static_cast<uint32_t>(h - '0');
            else if (h >= 'a' && h <= 'f') v |= static_cast<uint32_t>(10 + h - 'a');
            else if (h >= 'A' && h <= 'F') v |= static_cast<uint32_t>(10 + h - 'A');
            else return false;
        }
        val = v;
        return true;
    };
    std::string out;
    out.reserve(n);
    for (size_t k = 0; k < n; ++k) {
        if (p[k] == '\\' && k + 1 < n) {
            char e = p[++k];
            if (e == 'n') out.push_back('\n');
            else if (e == 'r') out.push_back('\r');
            else if (e == 't') out.push_back('\t');
            else if (e == 'b') out.push_back('\b');
            else if (e == 'f') out.push_back('\f');
            else if (e == 'u') {
                uint32_t cp = 0;
                if (parse_hex4(k + 1, cp)) {
                    k += 4;
                    if (cp >= 0xD800U && cp <= 0xDBFFU) {
                        uint32_t lo = 0;
                        if (k + 6 < n && p[k + 1] == '\\' && p[k + 2] == 'u' &&
                            parse_hex4(k + 3, lo) && lo >= 0xDC00U && lo <= 0xDFFFU) {
                            k += 6;
                            cp = 0x10000U + ((cp - 0xD800U) << 10) + (lo - 0xDC00U);
                        } else {
                            cp = 0xFFFDU;
                        }
                    } else if (cp >= 0xDC00U && cp <= 0xDFFFU) {
                        cp = 0xFFFDU;
                    }
                    if (cp < 0x80U) out.push_back(static_cast<char>(cp));
                    else if (cp < 0x800U) {
                        out.push_back(static_cast<char>(0xC0U | (cp >> 6)));
                        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
                    } else if (cp < 0x10000U) {
                        out.push_back(static_cast<char>(0xE0U | (cp >> 12)));
                        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
                        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
                    } else {
                        out.push_back(static_cast<char>(0xF0U | (cp >> 18)));
                        out.push_back(static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)));
                        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
                        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
                    }
                } else {
                    out.push_back(e);
                }
            } else {
                out.push_back(e);
            }
        } else {
            out.push_back(p[k]);
        }
    }
    return out;
}

inline bool jsonb_obj_find_last(const char* doc, size_t cs, size_t ce, std::string_view key, size_t& out_s, size_t& out_e) {
    if (cs >= ce || doc[cs] != '{') return false;
    size_t i = cs + 1;
    bool found = false;
    for (;;) {
        jsonb_skip_ws(doc, ce, i);
        if (i >= ce || doc[i] == '}') break;
        if (doc[i] == ',') { ++i; continue; }
        size_t ks = 0, ke = 0;
        if (doc[i] != '"' || !jsonb_skip_val(doc, ce, i, ks, ke)) return false;
        jsonb_skip_ws(doc, ce, i);
        if (i >= ce || doc[i] != ':') return false;
        ++i;
        size_t vs = 0, ve = 0;
        if (!jsonb_skip_val(doc, ce, i, vs, ve)) return false;
        std::string uk = jsonb_unescape_str(doc + ks, ke - ks);
        if (uk == key) {
            out_s = vs;
            out_e = ve;
            found = true;
        }
    }
    return found;
}

inline bool jsonb_extract_path(std::string_view doc, std::string_view path, bool unquote, std::string& out) {
    size_t cs = 0, ce = 0;
    size_t p0 = 0;
    if (!jsonb_skip_val(doc.data(), doc.size(), p0, cs, ce)) return false;
    // Literal top-level object key match when path does not start with '$'
    bool matched_direct = false;
    if (!path.empty() && path[0] != '$' && doc[cs] == '{') {
        size_t ds = 0, de = 0;
        if (jsonb_obj_find_last(doc.data(), cs, ce, path, ds, de)) {
            cs = ds;
            ce = de;
            matched_direct = true;
        }
    }
    if (!matched_direct) {
        size_t pp = 0;
        if (pp < path.size() && path[pp] == '$') ++pp;
        while (pp < path.size()) {
            if (path[pp] == '.') { ++pp; continue; }
            if (path[pp] == '[') {
                ++pp;
                int64_t idx = 0;
                while (pp < path.size() && path[pp] >= '0' && path[pp] <= '9') { idx = idx * 10 + (path[pp] - '0'); ++pp; }
                if (pp < path.size() && path[pp] == ']') ++pp;
                if (cs >= ce || doc[cs] != '[') return false;
                size_t i = cs + 1;
                int64_t cur = 0;
                bool found = false;
                for (;;) {
                    jsonb_skip_ws(doc.data(), ce, i);
                    if (i >= ce || doc[i] == ']') break;
                    if (doc[i] == ',') { ++i; continue; }
                    size_t vs = 0, ve = 0;
                    if (!jsonb_skip_val(doc.data(), ce, i, vs, ve)) return false;
                    if (cur == idx) { cs = vs; ce = ve; found = true; break; }
                    ++cur;
                }
                if (!found) return false;
            } else {
                size_t ks = pp;
                while (pp < path.size() && path[pp] != '.' && path[pp] != '[') ++pp;
                if (pp == ks) continue;
                size_t ds = 0, de = 0;
                if (!jsonb_obj_find_last(doc.data(), cs, ce, path.substr(ks, pp - ks), ds, de)) return false;
                cs = ds;
                ce = de;
            }
        }
    }
    size_t vlen = ce - cs;
    if (vlen == 4 && std::memcmp(doc.data() + cs, "null", 4) == 0) return false;
    if (unquote && vlen >= 2 && doc[cs] == '"' && doc[ce - 1] == '"') {
        out = jsonb_unescape_str(doc.data() + cs, vlen);
    } else {
        out.assign(doc.data() + cs, vlen);
    }
    return true;
}

inline bool jsonb_array_elem(std::string_view doc, int64_t idx, bool unquote, std::string& out) {
    size_t p0 = 0, cs = 0, ce = 0;
    if (!jsonb_skip_val(doc.data(), doc.size(), p0, cs, ce)) return false;
    if (cs >= ce || doc[cs] != '[') return false;
    // Count elements if idx < 0
    int64_t target = idx;
    if (target < 0) {
        int64_t cnt = 0;
        size_t i = cs + 1;
        for (;;) {
            jsonb_skip_ws(doc.data(), ce, i);
            if (i >= ce || doc[i] == ']') break;
            if (doc[i] == ',') { ++i; continue; }
            size_t vs = 0, ve = 0;
            if (!jsonb_skip_val(doc.data(), ce, i, vs, ve)) return false;
            ++cnt;
        }
        target = cnt + idx;
        if (target < 0) return false;
    }
    size_t i = cs + 1;
    int64_t cur = 0;
    for (;;) {
        jsonb_skip_ws(doc.data(), ce, i);
        if (i >= ce || doc[i] == ']') return false;
        if (doc[i] == ',') { ++i; continue; }
        size_t vs = 0, ve = 0;
        if (!jsonb_skip_val(doc.data(), ce, i, vs, ve)) return false;
        if (cur == target) {
            size_t vlen = ve - vs;
            if (unquote && vlen == 4 && std::memcmp(doc.data() + vs, "null", 4) == 0) return false;
            if (unquote && vlen >= 2 && doc[vs] == '"' && doc[ve - 1] == '"') {
                out = jsonb_unescape_str(doc.data() + vs, vlen);
            } else {
                out.assign(doc.data() + vs, vlen);
            }
            return true;
        }
        ++cur;
    }
}

inline bool jsonb_has_key(std::string_view doc, std::string_view key) {
    size_t p0 = 0, cs = 0, ce = 0;
    if (!jsonb_skip_val(doc.data(), doc.size(), p0, cs, ce)) return false;
    if (doc[cs] == '{') {
        size_t ds = 0, de = 0;
        return jsonb_obj_find_last(doc.data(), cs, ce, key, ds, de);
    }
    if (doc[cs] == '[') {
        size_t i = cs + 1;
        for (;;) {
            jsonb_skip_ws(doc.data(), ce, i);
            if (i >= ce || doc[i] == ']') break;
            if (doc[i] == ',') { ++i; continue; }
            size_t vs = 0, ve = 0;
            if (!jsonb_skip_val(doc.data(), ce, i, vs, ve)) return false;
            if (ve - vs >= 2 && doc[vs] == '"' && doc[ve - 1] == '"') {
                if (jsonb_unescape_str(doc.data() + vs, ve - vs) == key) return true;
            }
        }
    }
    return false;
}

inline bool jsonb_array_length(std::string_view doc, int32_t& out_len) {
    size_t p0 = 0, cs = 0, ce = 0;
    if (!jsonb_skip_val(doc.data(), doc.size(), p0, cs, ce)) return false;
    if (cs >= ce || doc[cs] != '[') return false;
    int32_t cnt = 0;
    size_t i = cs + 1;
    for (;;) {
        jsonb_skip_ws(doc.data(), ce, i);
        if (i >= ce || doc[i] == ']') break;
        if (doc[i] == ',') { ++i; continue; }
        size_t vs = 0, ve = 0;
        if (!jsonb_skip_val(doc.data(), ce, i, vs, ve)) return false;
        ++cnt;
    }
    out_len = cnt;
    return true;
}

inline bool jsonb_typeof(std::string_view doc, std::string& out_type) {
    size_t p0 = 0, cs = 0, ce = 0;
    if (!jsonb_skip_val(doc.data(), doc.size(), p0, cs, ce)) return false;
    char c = doc[cs];
    if (c == '{') { out_type = "object"; return true; }
    if (c == '[') { out_type = "array"; return true; }
    if (c == '"') { out_type = "string"; return true; }
    if (c == 't' || c == 'f') { out_type = "boolean"; return true; }
    if (c == 'n') { out_type = "null"; return true; }
    if (c == '-' || (c >= '0' && c <= '9')) { out_type = "number"; return true; }
    return false;
}

inline bool jsonb_contains_span(const char* a, size_t as, size_t ae, const char* b, size_t bs, size_t be, int depth = 0) {
    if (depth > 64 || as >= ae || bs >= be) return false;
    char ca = a[as], cb = b[bs];
    if (ca == '{') {
        if (cb != '{') return false;
        size_t bi = bs + 1;
        for (;;) {
            jsonb_skip_ws(b, be, bi);
            if (bi >= be || b[bi] == '}') break;
            if (b[bi] == ',') { ++bi; continue; }
            size_t bks = 0, bke = 0;
            if (b[bi] != '"' || !jsonb_skip_val(b, be, bi, bks, bke)) return false;
            jsonb_skip_ws(b, be, bi);
            if (bi >= be || b[bi] != ':') return false;
            ++bi;
            size_t bvs = 0, bve = 0;
            if (!jsonb_skip_val(b, be, bi, bvs, bve)) return false;
            std::string bk = jsonb_unescape_str(b + bks, bke - bks);
            size_t avs = 0, ave = 0;
            if (!jsonb_obj_find_last(a, as, ae, bk, avs, ave)) return false;
            if (!jsonb_contains_span(a, avs, ave, b, bvs, bve, depth + 1)) return false;
        }
        return true;
    }
    if (ca == '[') {
        if (cb == '{') return false;
        if (cb == '[') {
            size_t bi = bs + 1;
            for (;;) {
                jsonb_skip_ws(b, be, bi);
                if (bi >= be || b[bi] == ']') break;
                if (b[bi] == ',') { ++bi; continue; }
                size_t bvs = 0, bve = 0;
                if (!jsonb_skip_val(b, be, bi, bvs, bve)) return false;
                bool matched = false;
                size_t ai = as + 1;
                for (;;) {
                    jsonb_skip_ws(a, ae, ai);
                    if (ai >= ae || a[ai] == ']') break;
                    if (a[ai] == ',') { ++ai; continue; }
                    size_t avs = 0, ave = 0;
                    if (!jsonb_skip_val(a, ae, ai, avs, ave)) return false;
                    if (jsonb_contains_span(a, avs, ave, b, bvs, bve, depth + 1)) { matched = true; break; }
                }
                if (!matched) return false;
            }
            return true;
        }
        // PG rule: array @> raw scalar (string, number, bool, null)
        size_t ai = as + 1;
        for (;;) {
            jsonb_skip_ws(a, ae, ai);
            if (ai >= ae || a[ai] == ']') break;
            if (a[ai] == ',') { ++ai; continue; }
            size_t avs = 0, ave = 0;
            if (!jsonb_skip_val(a, ae, ai, avs, ave)) return false;
            if (jsonb_contains_span(a, avs, ave, b, bs, be, depth + 1)) return true;
        }
        return false;
    }
    if (ca == '"') {
        if (cb != '"') return false;
        return jsonb_unescape_str(a + as, ae - as) == jsonb_unescape_str(b + bs, be - bs);
    }
    if (ca == 't' || ca == 'f' || ca == 'n') {
        return (ae - as) == (be - bs) && std::memcmp(a + as, b + bs, ae - as) == 0;
    }
    if ((ca == '-' || (ca >= '0' && ca <= '9')) && (cb == '-' || (cb >= '0' && cb <= '9'))) {
        std::string sa(a + as, ae - as), sb(b + bs, be - bs);
        char* ea = nullptr;
        char* eb = nullptr;
        double da = std::strtod(sa.c_str(), &ea);
        double db = std::strtod(sb.c_str(), &eb);
        if (ea != sa.c_str() + sa.size() || eb != sb.c_str() + sb.size()) return false;
        return da == db;
    }
    return false;
}

inline bool jsonb_contains(std::string_view a, std::string_view b) {
    size_t pa = 0, as = 0, ae = 0, pb = 0, bs = 0, be = 0;
    if (!jsonb_skip_val(a.data(), a.size(), pa, as, ae)) return false;
    if (!jsonb_skip_val(b.data(), b.size(), pb, bs, be)) return false;
    return jsonb_contains_span(a.data(), as, ae, b.data(), bs, be, 0);
}

}  // namespace warpdb
