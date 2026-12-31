#pragma once

#include <cstdint>
#include <cstring>
#include <limits>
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

struct JsonUnescStream {
    const char* p = nullptr;
    size_t n = 0;
    size_t k = 0;
    uint8_t buf[4]{};
    int blen = 0;
    int bpos = 0;

    void init_quoted(const char* jp, size_t jlen) {
        if (jlen >= 2 && jp[0] == '"' && jp[jlen - 1] == '"') {
            p = jp + 1;
            n = jlen - 2;
        } else {
            p = jp;
            n = jlen;
        }
        k = 0;
        blen = 0;
        bpos = 0;
    }

    bool parse_hex4(size_t at, uint32_t& val) const {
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
    }

    int next_byte() {
        if (bpos < blen) return static_cast<int>(buf[bpos++]);
        if (k >= n) return -1;
        char c = p[k++];
        if (c != '\\' || k >= n) return static_cast<unsigned char>(c);
        char e = p[k++];
        if (e == 'n') return '\n';
        if (e == 'r') return '\r';
        if (e == 't') return '\t';
        if (e == 'b') return '\b';
        if (e == 'f') return '\f';
        if (e == 'u') {
            uint32_t cp = 0;
            if (parse_hex4(k, cp)) {
                k += 4;
                if (cp >= 0xD800U && cp <= 0xDBFFU) {
                    uint32_t lo = 0;
                    if (k + 6 <= n && p[k] == '\\' && p[k + 1] == 'u' &&
                        parse_hex4(k + 2, lo) && lo >= 0xDC00U && lo <= 0xDFFFU) {
                        k += 6;
                        cp = 0x10000U + ((cp - 0xD800U) << 10) + (lo - 0xDC00U);
                    } else {
                        cp = 0xFFFDU;
                    }
                } else if (cp >= 0xDC00U && cp <= 0xDFFFU) {
                    cp = 0xFFFDU;
                }
                bpos = 0;
                if (cp < 0x80U) {
                    return static_cast<int>(cp);
                } else if (cp < 0x800U) {
                    buf[0] = static_cast<uint8_t>(0xC0U | (cp >> 6));
                    buf[1] = static_cast<uint8_t>(0x80U | (cp & 0x3FU));
                    blen = 2;
                } else if (cp < 0x10000U) {
                    buf[0] = static_cast<uint8_t>(0xE0U | (cp >> 12));
                    buf[1] = static_cast<uint8_t>(0x80U | ((cp >> 6) & 0x3FU));
                    buf[2] = static_cast<uint8_t>(0x80U | (cp & 0x3FU));
                    blen = 3;
                } else {
                    buf[0] = static_cast<uint8_t>(0xF0U | (cp >> 18));
                    buf[1] = static_cast<uint8_t>(0x80U | ((cp >> 12) & 0x3FU));
                    buf[2] = static_cast<uint8_t>(0x80U | ((cp >> 6) & 0x3FU));
                    buf[3] = static_cast<uint8_t>(0x80U | (cp & 0x3FU));
                    blen = 4;
                }
                return static_cast<int>(buf[bpos++]);
            }
        }
        return static_cast<unsigned char>(e);
    }
};

inline bool jsonb_str_eq_raw(const char* jp, size_t jlen, std::string_view raw) {
    if (jlen >= 2 && jp[0] == '"' && jp[jlen - 1] == '"') {
        const char* ip = jp + 1;
        size_t il = jlen - 2;
        if (std::memchr(ip, '\\', il) == nullptr) {
            return il == raw.size() && (il == 0 || std::memcmp(ip, raw.data(), il) == 0);
        }
    }
    JsonUnescStream st;
    st.init_quoted(jp, jlen);
    for (size_t i = 0; i < raw.size(); ++i) {
        int b = st.next_byte();
        if (b != static_cast<unsigned char>(raw[i])) return false;
    }
    return st.next_byte() == -1;
}

inline bool jsonb_str_eq_json(const char* ap, size_t alen, const char* bp, size_t blen) {
    if (alen >= 2 && ap[0] == '"' && ap[alen - 1] == '"' &&
        blen >= 2 && bp[0] == '"' && bp[blen - 1] == '"') {
        const char* ia = ap + 1; size_t la = alen - 2;
        const char* ib = bp + 1; size_t lb = blen - 2;
        if (std::memchr(ia, '\\', la) == nullptr && std::memchr(ib, '\\', lb) == nullptr) {
            return la == lb && (la == 0 || std::memcmp(ia, ib, la) == 0);
        }
    }
    JsonUnescStream sa, sb;
    sa.init_quoted(ap, alen);
    sb.init_quoted(bp, blen);
    for (;;) {
        int ba = sa.next_byte();
        int bb = sb.next_byte();
        if (ba != bb) return false;
        if (ba == -1) return true;
    }
}

struct JsonCanonNum {
    const char* p = nullptr;
    size_t sig_start = 0;
    size_t sig_end = 0;
    int64_t exp10 = 0;
    bool neg = false;
    bool is_zero = true;
};

inline bool jsonb_parse_canon_num(const char* p, size_t n, JsonCanonNum& out) {
    if (n == 0) return false;
    size_t i = 0;
    bool neg = false;
    if (p[i] == '-') { neg = true; ++i; }
    if (i >= n) return false;
    size_t int_start = i;
    if (p[i] == '0') {
        ++i;
        if (i < n && p[i] >= '0' && p[i] <= '9') return false; // RFC 8259 forbids leading zeros
    } else if (p[i] >= '1' && p[i] <= '9') {
        while (i < n && p[i] >= '0' && p[i] <= '9') ++i;
    } else {
        return false;
    }
    size_t int_end = i;
    size_t frac_start = i, frac_end = i;
    if (i < n && p[i] == '.') {
        ++i;
        frac_start = i;
        while (i < n && p[i] >= '0' && p[i] <= '9') ++i;
        frac_end = i;
        if (frac_end == frac_start) return false;
    }
    int64_t exp_val = 0;
    if (i < n && (p[i] == 'e' || p[i] == 'E')) {
        ++i;
        int esign = 1;
        if (i < n && (p[i] == '+' || p[i] == '-')) { esign = (p[i] == '-') ? -1 : 1; ++i; }
        size_t estart = i;
        uint64_t emag = 0;
        bool eovf = false;
        while (i < n && p[i] >= '0' && p[i] <= '9') {
            uint64_t d = static_cast<uint64_t>(p[i] - '0');
            if (__builtin_mul_overflow(emag, 10ULL, &emag) || __builtin_add_overflow(emag, d, &emag)) eovf = true;
            ++i;
        }
        if (i == estart) return false;
        if (eovf || emag > (1ULL << 60)) {
            // Defer overflow rejection unless value is zero
            exp_val = (esign > 0) ? (1LL << 61) : -(1LL << 61);
        } else {
            exp_val = static_cast<int64_t>(emag) * esign;
        }
    }
    if (i != n) return false;

    // Locate first and last non-zero digit across [int_start, int_end) and [frac_start, frac_end)
    size_t first_nz = n, last_nz = n;
    int64_t first_pos_rel = 0;
    for (size_t k = int_start; k < int_end; ++k) {
        if (p[k] != '0') {
            if (first_nz == n) { first_nz = k; first_pos_rel = static_cast<int64_t>(int_end - 1 - k); }
            last_nz = k;
        }
    }
    for (size_t k = frac_start; k < frac_end; ++k) {
        if (p[k] != '0') {
            if (first_nz == n) { first_nz = k; first_pos_rel = -static_cast<int64_t>(k - frac_start + 1); }
            last_nz = k;
        }
    }
    out.p = p;
    if (first_nz == n) {
        out.is_zero = true;
        out.neg = false;
        out.sig_start = 0;
        out.sig_end = 0;
        out.exp10 = 0;
        return true;
    }
    if (exp_val >= (1LL << 61) || exp_val <= -(1LL << 61)) return false;
    int64_t eff_exp = 0;
    if (__builtin_add_overflow(exp_val, first_pos_rel, &eff_exp)) return false;
    out.is_zero = false;
    out.neg = neg;
    out.sig_start = first_nz;
    out.sig_end = last_nz + 1;
    out.exp10 = eff_exp;
    return true;
}

inline bool jsonb_num_eq(const char* ap, size_t alen, const char* bp, size_t blen) {
    JsonCanonNum a, b;
    if (!jsonb_parse_canon_num(ap, alen, a) || !jsonb_parse_canon_num(bp, blen, b)) return false;
    if (a.is_zero || b.is_zero) return a.is_zero && b.is_zero;
    if (a.neg != b.neg || a.exp10 != b.exp10) return false;
    size_t ia = a.sig_start, ib = b.sig_start;
    for (;;) {
        while (ia < a.sig_end && a.p[ia] == '.') ++ia;
        while (ib < b.sig_end && b.p[ib] == '.') ++ib;
        bool da = (ia >= a.sig_end), db = (ib >= b.sig_end);
        if (da || db) return da && db;
        if (a.p[ia++] != b.p[ib++]) return false;
    }
}

inline std::string jsonb_unescape_str(const char* p, size_t n) {
    if (n >= 2 && p[0] == '"' && p[n - 1] == '"') {
        const char* ip = p + 1;
        size_t il = n - 2;
        if (std::memchr(ip, '\\', il) == nullptr) return std::string(ip, il);
    }
    JsonUnescStream st;
    st.init_quoted(p, n);
    std::string out;
    out.reserve(n);
    for (;;) {
        int b = st.next_byte();
        if (b == -1) break;
        out.push_back(static_cast<char>(b));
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
        if (jsonb_str_eq_raw(doc + ks, ke - ks, key)) {
            out_s = vs;
            out_e = ve;
            found = true;
        }
    }
    return found;
}

inline bool jsonb_obj_find_last_jkey(const char* doc, size_t cs, size_t ce, const char* jkey, size_t jkl, size_t& out_s, size_t& out_e) {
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
        if (jsonb_str_eq_json(doc + ks, ke - ks, jkey, jkl)) {
            out_s = vs;
            out_e = ve;
            found = true;
        }
    }
    return found;
}

inline bool jsonb_obj_has_jkey_after(const char* doc, size_t start_i, size_t ce, const char* jkey, size_t jkl) {
    size_t i = start_i;
    for (;;) {
        jsonb_skip_ws(doc, ce, i);
        if (i >= ce || doc[i] == '}') return false;
        if (doc[i] == ',') { ++i; continue; }
        size_t ks = 0, ke = 0;
        if (doc[i] != '"' || !jsonb_skip_val(doc, ce, i, ks, ke)) return false;
        jsonb_skip_ws(doc, ce, i);
        if (i >= ce || doc[i] != ':') return false;
        ++i;
        size_t vs = 0, ve = 0;
        if (!jsonb_skip_val(doc, ce, i, vs, ve)) return false;
        if (jsonb_str_eq_json(doc + ks, ke - ks, jkey, jkl)) return true;
    }
}

// path_mode: 0 = strict literal object key only (PG JSONB_FIELD),
//            1 = literal key first, JSONPath fallback ONLY for explicit "$...." / "$[..." (-> / ->>),
//            2 = JSONPath (JSON_EXTRACT*)
inline bool jsonb_extract_path(
    std::string_view doc,
    std::string_view path,
    bool unquote,
    std::string& out,
    int path_mode = 2) {
    size_t cs = 0, ce = 0;
    size_t p0 = 0;
    if (!jsonb_skip_val(doc.data(), doc.size(), p0, cs, ce)) return false;

    bool matched_direct = false;
    if (path_mode == 0) {
        if (doc[cs] != '{') return false;
        size_t ds = 0, de = 0;
        if (!jsonb_obj_find_last(doc.data(), cs, ce, path, ds, de)) return false;
        cs = ds;
        ce = de;
        matched_direct = true;
    } else if (path_mode == 1) {
        if (doc[cs] == '{') {
            size_t ds = 0, de = 0;
            if (jsonb_obj_find_last(doc.data(), cs, ce, path, ds, de)) {
                cs = ds;
                ce = de;
                matched_direct = true;
            }
        }
        if (!matched_direct && !(path.size() >= 2 && path[0] == '$' && (path[1] == '.' || path[1] == '['))) {
            return false;
        }
    } else if (!path.empty() && path[0] != '$' && doc[cs] == '{') {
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
                size_t dstart = pp;
                uint64_t uidx = 0;
                while (pp < path.size() && path[pp] >= '0' && path[pp] <= '9') {
                    uint64_t d = static_cast<uint64_t>(path[pp] - '0');
                    if (__builtin_mul_overflow(uidx, 10ULL, &uidx) || __builtin_add_overflow(uidx, d, &uidx)) return false;
                    ++pp;
                }
                if (pp == dstart || pp >= path.size() || path[pp] != ']' || uidx > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                    return false;
                }
                ++pp;
                int64_t idx = static_cast<int64_t>(uidx);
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
    if ((unquote || path_mode == 2) && vlen == 4 && std::memcmp(doc.data() + cs, "null", 4) == 0) return false;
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
        if (__builtin_add_overflow(cnt, idx, &target) || target < 0) return false;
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
                if (jsonb_str_eq_raw(doc.data() + vs, ve - vs, key)) return true;
            }
        }
    }
    if (doc[cs] == '"' && ce - cs >= 2 && doc[ce - 1] == '"') {
        return jsonb_str_eq_raw(doc.data() + cs, ce - cs, key);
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

inline bool jsonb_contains_span(
    const char* a, size_t as, size_t ae,
    const char* b, size_t bs, size_t be,
    int depth, uint32_t& budget) {
    if (depth > 64 || as >= ae || bs >= be || budget == 0U) return false;
    --budget;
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
            // PG JSONB duplicate-key last-wins semantics on RHS
            if (jsonb_obj_has_jkey_after(b, bi, be, b + bks, bke - bks)) continue;
            size_t avs = 0, ave = 0;
            if (!jsonb_obj_find_last_jkey(a, as, ae, b + bks, bke - bks, avs, ave)) return false;
            if (!jsonb_contains_span(a, avs, ave, b, bvs, bve, depth + 1, budget)) return false;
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
                    if (budget == 0U) return false;
                    jsonb_skip_ws(a, ae, ai);
                    if (ai >= ae || a[ai] == ']') break;
                    if (a[ai] == ',') { ++ai; continue; }
                    size_t avs = 0, ave = 0;
                    if (!jsonb_skip_val(a, ae, ai, avs, ave)) return false;
                    if (jsonb_contains_span(a, avs, ave, b, bvs, bve, depth + 1, budget)) { matched = true; break; }
                }
                if (!matched) return false;
            }
            return true;
        }
        // PG rule: array @> raw scalar (string, number, bool, null)
        size_t ai = as + 1;
        for (;;) {
            if (budget == 0U) return false;
            jsonb_skip_ws(a, ae, ai);
            if (ai >= ae || a[ai] == ']') break;
            if (a[ai] == ',') { ++ai; continue; }
            size_t avs = 0, ave = 0;
            if (!jsonb_skip_val(a, ae, ai, avs, ave)) return false;
            if (jsonb_contains_span(a, avs, ave, b, bs, be, depth + 1, budget)) return true;
        }
        return false;
    }
    if (ca == '"') {
        if (cb != '"') return false;
        return jsonb_str_eq_json(a + as, ae - as, b + bs, be - bs);
    }
    if (ca == 't' || ca == 'f' || ca == 'n') {
        return (ae - as) == (be - bs) && std::memcmp(a + as, b + bs, ae - as) == 0;
    }
    if ((ca == '-' || (ca >= '0' && ca <= '9')) && (cb == '-' || (cb >= '0' && cb <= '9'))) {
        return jsonb_num_eq(a + as, ae - as, b + bs, be - bs);
    }
    return false;
}

inline bool jsonb_contains(std::string_view a, std::string_view b) {
    size_t pa = 0, as = 0, ae = 0, pb = 0, bs = 0, be = 0;
    if (!jsonb_skip_val(a.data(), a.size(), pa, as, ae)) return false;
    if (!jsonb_skip_val(b.data(), b.size(), pb, bs, be)) return false;
    uint32_t budget = 65536U;
    return jsonb_contains_span(a.data(), as, ae, b.data(), bs, be, 0, budget);
}

}  // namespace warpdb
