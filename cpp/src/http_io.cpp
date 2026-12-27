#include "warpdb/http_io.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "warpdb/types.hpp"
#include "warpdb/version.hpp"

extern char** environ;

namespace warpdb {

namespace {

// =========================================================================
// Pure-C++23 SHA-256 (FIPS 180-4) & HMAC-SHA256 (RFC 2104)
// =========================================================================
constexpr std::array<uint32_t, 64> kSha256K = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

inline uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32U - n));
}

std::array<uint8_t, 32> sha256_bytes(std::string_view data) {
    uint32_t h[8] = {
        0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
        0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U
    };
    uint64_t bit_len = static_cast<uint64_t>(data.size()) * 8ULL;
    size_t padded_len = ((data.size() + 9ULL + 63ULL) / 64ULL) * 64ULL;
    std::vector<uint8_t> buf(padded_len, 0);
    if (!data.empty()) std::memcpy(buf.data(), data.data(), data.size());
    buf[data.size()] = 0x80U;
    for (int i = 0; i < 8; ++i) {
        buf[padded_len - 1 - static_cast<size_t>(i)] = static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFU);
    }

    uint32_t w[64];
    for (size_t off = 0; off < padded_len; off += 64) {
        for (int i = 0; i < 16; ++i) {
            size_t j = off + static_cast<size_t>(i) * 4;
            w[i] = (static_cast<uint32_t>(buf[j]) << 24) |
                   (static_cast<uint32_t>(buf[j + 1]) << 16) |
                   (static_cast<uint32_t>(buf[j + 2]) << 8) |
                   static_cast<uint32_t>(buf[j + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t tmp1 = hh + S1 + ch + kSha256K[static_cast<size_t>(i)] + w[i];
            uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t tmp2 = S0 + maj;
            hh = g; g = f; f = e; e = d + tmp1;
            d = c; c = b; b = a; a = tmp1 + tmp2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    std::array<uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i) {
        out[static_cast<size_t>(i) * 4 + 0] = static_cast<uint8_t>((h[i] >> 24) & 0xFFU);
        out[static_cast<size_t>(i) * 4 + 1] = static_cast<uint8_t>((h[i] >> 16) & 0xFFU);
        out[static_cast<size_t>(i) * 4 + 2] = static_cast<uint8_t>((h[i] >> 8) & 0xFFU);
        out[static_cast<size_t>(i) * 4 + 3] = static_cast<uint8_t>(h[i] & 0xFFU);
    }
    return out;
}

std::string to_hex_lower(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[(data[i] >> 4) & 0xFU];
        out[i * 2 + 1] = kHex[data[i] & 0xFU];
    }
    return out;
}

std::string uri_decode_percent_once(std::string_view s) {
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int h1 = hex(s[i + 1]);
            int h2 = hex(s[i + 2]);
            if (h1 >= 0 && h2 >= 0) {
                out.push_back(static_cast<char>((h1 << 4) | h2));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string uri_encode_aws(std::string_view s, bool encode_slash) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '_' || c == '-' || c == '~' || c == '.' || (!encode_slash && c == '/')) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xFU]);
            out.push_back(kHex[c & 0xFU]);
        }
    }
    return out;
}

std::string canonicalize_sigv4_query(std::string_view raw_query) {
    if (raw_query.empty()) return "";
    std::vector<std::pair<std::string, std::string>> pairs;
    size_t pos = 0;
    while (pos <= raw_query.size()) {
        size_t amp = raw_query.find('&', pos);
        std::string_view part = (amp == std::string_view::npos) ? raw_query.substr(pos) : raw_query.substr(pos, amp - pos);
        if (!part.empty()) {
            size_t eq = part.find('=');
            std::string_view k = (eq == std::string_view::npos) ? part : part.substr(0, eq);
            std::string_view v = (eq == std::string_view::npos) ? std::string_view() : part.substr(eq + 1);
            pairs.emplace_back(uri_encode_aws(uri_decode_percent_once(k), true),
                               uri_encode_aws(uri_decode_percent_once(v), true));
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    std::sort(pairs.begin(), pairs.end());
    std::string out;
    for (size_t i = 0; i < pairs.size(); ++i) {
        if (i > 0) out.push_back('&');
        out += pairs[i].first;
        out.push_back('=');
        out += pairs[i].second;
    }
    return out;
}

std::string trim_http_ws(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return std::string(s.substr(a, b - a));
}

bool has_http_ctl_chars(std::string_view s) {
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\0' || c < 0x20U || c == 0x7FU) return true;
    }
    return false;
}

void reject_http_ctl(std::string_view s, const char* label) {
    if (has_http_ctl_chars(s)) {
        throw std::runtime_error(std::string("Invalid ") + label + ": control or newline characters are not permitted");
    }
}

std::string redact_url_for_error(std::string_view url) {
    // Strip query parameters and userinfo so credentials/tokens never leak in error strings
    size_t qm = url.find('?');
    std::string_view base = (qm == std::string_view::npos) ? url : url.substr(0, qm);
    size_t sc = base.find("://");
    if (sc != std::string_view::npos) {
        size_t auth_start = sc + 3;
        size_t slash = base.find('/', auth_start);
        size_t at = base.find('@', auth_start);
        if (at != std::string_view::npos && (slash == std::string_view::npos || at < slash)) {
            return std::string(base.substr(0, auth_start)) + "***@" + std::string(base.substr(at + 1));
        }
    }
    return std::string(base);
}

bool parse_http_url_parts(
    const std::string& url,
    std::string& scheme,
    std::string& host,
    uint16_t& port,
    std::string& host_header,
    std::string& path,
    std::string& query) {
    size_t sc_end = url.find("://");
    if (sc_end == std::string::npos) return false;
    scheme = to_lower(url.substr(0, sc_end));
    size_t pos = sc_end + 3;
    size_t slash = url.find('/', pos);
    size_t qmark = url.find('?', pos);
    size_t auth_end = std::min(slash, qmark);
    std::string auth = (auth_end == std::string::npos) ? url.substr(pos) : url.substr(pos, auth_end - pos);
    if (auth.empty()) return false;

    uint16_t def_port = (scheme == "https") ? 443 : 80;
    size_t colon = auth.rfind(':');
    if (colon != std::string::npos && (!auth.contains(']') || colon > auth.find(']'))) {
        host = auth.substr(0, colon);
        port = static_cast<uint16_t>(std::strtoul(auth.substr(colon + 1).c_str(), nullptr, 10));
        if (port == 0) port = def_port;
    } else {
        host = auth;
        port = def_port;
    }
    if (!host.empty() && host.front() == '[' && host.back() == ']') {
        host = host.substr(1, host.size() - 2);
    }
    host_header = (port == def_port) ? host : (host + ":" + std::to_string(port));

    if (slash == std::string::npos) {
        path = "/";
        query = (qmark == std::string::npos) ? "" : url.substr(qmark + 1);
    } else if (qmark == std::string::npos || qmark < slash) {
        path = url.substr(slash);
        query = "";
    } else {
        path = url.substr(slash, qmark - slash);
        query = url.substr(qmark + 1);
    }
    return true;
}

std::string env_or_empty(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

// =========================================================================
// Thread-Safe Bounded LRU Block Cache (64 MB cap)
// =========================================================================
struct CachedRangeEntry {
    std::string url;
    uint64_t offset = 0;
    std::vector<uint8_t> data;
};

struct GlobalHttpCache {
    static constexpr size_t kMaxBytes = 64ULL * 1024ULL * 1024ULL;
    std::mutex mu;
    std::list<CachedRangeEntry> lru;
    std::unordered_map<std::string, uint64_t> file_sizes;
    size_t total_bytes = 0;

    bool lookup_size(const std::string& url, uint64_t& out_sz) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = file_sizes.find(url);
        if (it == file_sizes.end()) return false;
        out_sz = it->second;
        return true;
    }

    void store_size(const std::string& url, uint64_t sz) {
        std::lock_guard<std::mutex> lk(mu);
        file_sizes[url] = sz;
    }

    bool lookup_range(const std::string& url, uint64_t offset, size_t len, std::vector<uint8_t>& out) {
        std::lock_guard<std::mutex> lk(mu);
        for (auto it = lru.begin(); it != lru.end(); ++it) {
            if (it->url != url) continue;
            if (offset >= it->offset && offset + len <= it->offset + it->data.size()) {
                size_t rel = static_cast<size_t>(offset - it->offset);
                out.assign(it->data.begin() + static_cast<ptrdiff_t>(rel),
                           it->data.begin() + static_cast<ptrdiff_t>(rel + len));
                lru.splice(lru.begin(), lru, it);
                return true;
            }
        }
        return false;
    }

    void store_range(const std::string& url, uint64_t offset, const std::vector<uint8_t>& data) {
        if (data.empty() || data.size() > kMaxBytes / 2) return;
        std::lock_guard<std::mutex> lk(mu);
        while (total_bytes + data.size() > kMaxBytes && !lru.empty()) {
            total_bytes -= lru.back().data.size();
            lru.pop_back();
        }
        total_bytes += data.size();
        lru.push_front(CachedRangeEntry{url, offset, data});
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu);
        lru.clear();
        file_sizes.clear();
        total_bytes = 0;
    }
};

GlobalHttpCache& global_http_cache() {
    static GlobalHttpCache c;
    return c;
}

// =========================================================================
// Optional dlopen("libcurl") HTTPS Transport (non-FTLC builds / libwarpdb)
// =========================================================================
#ifndef __FTLC__
struct CurlApi {
    void* handle = nullptr;
    bool attempted = false;
    bool ok = false;

    using global_init_fn = int (*)(long);
    using easy_init_fn = void* (*)();
    using easy_cleanup_fn = void (*)(void*);
    using easy_setopt_fn = int (*)(void*, int, ...);
    using easy_perform_fn = int (*)(void*);
    using easy_getinfo_fn = int (*)(void*, int, ...);
    using slist_append_fn = void* (*)(void*, const char*);
    using slist_free_all_fn = void (*)(void*);

    global_init_fn global_init = nullptr;
    easy_init_fn easy_init = nullptr;
    easy_cleanup_fn easy_cleanup = nullptr;
    easy_setopt_fn easy_setopt = nullptr;
    easy_perform_fn easy_perform = nullptr;
    easy_getinfo_fn easy_getinfo = nullptr;
    slist_append_fn slist_append = nullptr;
    slist_free_all_fn slist_free_all = nullptr;

    void init_once() {
        if (attempted) return;
        attempted = true;
#if defined(__APPLE__)
        const char* names[] = {"libcurl.4.dylib", "libcurl.dylib", "/usr/lib/libcurl.4.dylib"};
#else
        const char* names[] = {"libcurl.so.4", "libcurl.so"};
#endif
        for (const char* nm : names) {
            handle = ::dlopen(nm, RTLD_LAZY);
            if (handle) break;
        }
        if (!handle) return;
        global_init = reinterpret_cast<global_init_fn>(::dlsym(handle, "curl_global_init"));
        easy_init = reinterpret_cast<easy_init_fn>(::dlsym(handle, "curl_easy_init"));
        easy_cleanup = reinterpret_cast<easy_cleanup_fn>(::dlsym(handle, "curl_easy_cleanup"));
        easy_setopt = reinterpret_cast<easy_setopt_fn>(::dlsym(handle, "curl_easy_setopt"));
        easy_perform = reinterpret_cast<easy_perform_fn>(::dlsym(handle, "curl_easy_perform"));
        easy_getinfo = reinterpret_cast<easy_getinfo_fn>(::dlsym(handle, "curl_easy_getinfo"));
        slist_append = reinterpret_cast<slist_append_fn>(::dlsym(handle, "curl_slist_append"));
        slist_free_all = reinterpret_cast<slist_free_all_fn>(::dlsym(handle, "curl_slist_free_all"));
        if (global_init) {
            constexpr long kCurlGlobalDefault = 3L; // CURL_GLOBAL_ALL
            global_init(kCurlGlobalDefault);
        }
        ok = (easy_init && easy_cleanup && easy_setopt && easy_perform && easy_getinfo && slist_append && slist_free_all);
    }
};

CurlApi& get_curl_api() {
    static std::once_flag once;
    static CurlApi api;
    std::call_once(once, []() { api.init_once(); });
    return api;
}

constexpr size_t kMaxHttpResponseBytes = 512ULL * 1024ULL * 1024ULL;

size_t curl_write_vec_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    size_t n = size * nmemb;
    auto* v = static_cast<std::vector<uint8_t>*>(userdata);
    if (n > kMaxHttpResponseBytes || v->size() > kMaxHttpResponseBytes - n) {
        return 0; // abort transfer cleanly via CURLE_WRITE_ERROR
    }
    v->insert(v->end(), reinterpret_cast<const uint8_t*>(ptr), reinterpret_cast<const uint8_t*>(ptr) + n);
    return n;
}

size_t curl_header_str_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    size_t n = size * nmemb;
    auto* s = static_cast<std::string*>(userdata);
    s->append(ptr, n);
    return n;
}
#endif

// Parse HTTP response headers (from socket or curl -D)
void parse_headers_block(
    std::string_view hdr_block,
    int& status,
    int64_t& content_length,
    int64_t& total_size,
    std::string& location,
    bool& chunked,
    bool& conn_close) {
    status = 0;
    content_length = -1;
    total_size = -1;
    location.clear();
    chunked = false;
    conn_close = false;

    size_t pos = 0;
    bool first = true;
    while (pos < hdr_block.size()) {
        size_t eol = hdr_block.find('\n', pos);
        std::string_view line = (eol == std::string_view::npos) ? hdr_block.substr(pos) : hdr_block.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        pos = (eol == std::string_view::npos) ? hdr_block.size() : (eol + 1);
        if (line.empty()) continue;

        if (first) {
            first = false;
            size_t sp = line.find(' ');
            if (sp != std::string_view::npos) {
                status = static_cast<int>(std::strtol(std::string(line.substr(sp + 1)).c_str(), nullptr, 10));
            }
            continue;
        }
        size_t col = line.find(':');
        if (col == std::string_view::npos) continue;
        std::string key = to_lower(trim_http_ws(line.substr(0, col)));
        std::string val = trim_http_ws(line.substr(col + 1));
        if (key == "content-length") {
            content_length = std::strtoll(val.c_str(), nullptr, 10);
        } else if (key == "content-range") {
            // e.g. "bytes 0-1023/1048576"
            size_t sl = val.find('/');
            if (sl != std::string::npos && sl + 1 < val.size() && val[sl + 1] != '*') {
                total_size = std::strtoll(val.substr(sl + 1).c_str(), nullptr, 10);
            }
        } else if (key == "location") {
            location = val;
        } else if (key == "transfer-encoding") {
            if (to_lower(val).contains("chunked")) chunked = true;
        } else if (key == "connection") {
            if (to_lower(val).contains("close")) conn_close = true;
        }
    }
}

bool send_all(int fd, const void* buf, size_t len) {
    const auto* p = static_cast<const uint8_t*>(buf);
    size_t sent = 0;
#ifdef MSG_NOSIGNAL
    constexpr int kSendFlags = MSG_NOSIGNAL;
#else
    constexpr int kSendFlags = 0;
#endif
    while (sent < len) {
        ssize_t n = ::send(fd, p + sent, len - sent, kSendFlags);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recv_exact_append(int fd, std::vector<uint8_t>& buf, size_t need) {
    size_t got = 0;
    size_t start = buf.size();
    buf.resize(start + need);
    while (got < need) {
        ssize_t n = ::recv(fd, buf.data() + start + got, need - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            buf.resize(start + got);
            return false;
        }
        if (n == 0) {
            buf.resize(start + got);
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

bool recv_line_crlf(int fd, std::string& carry, std::string& out_line) {
    for (;;) {
        size_t p = carry.find("\r\n");
        if (p != std::string::npos) {
            out_line = carry.substr(0, p);
            carry.erase(0, p + 2);
            return true;
        }
        char tmp[4096];
        ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        carry.append(tmp, static_cast<size_t>(n));
    }
}

}  // namespace

bool is_remote_url(std::string_view path) {
    if (path.size() < 6) return false;
    std::string low = to_lower(path.substr(0, std::min<size_t>(path.size(), 9)));
    return low.rfind("http://", 0) == 0 ||
           low.rfind("https://", 0) == 0 ||
           low.rfind("s3://", 0) == 0 ||
           low.rfind("r2://", 0) == 0 ||
           low.rfind("hf://", 0) == 0;
}

std::string sha256_hex(std::string_view data) {
    auto d = sha256_bytes(data);
    return to_hex_lower(d.data(), d.size());
}

std::string hmac_sha256_raw(std::string_view key, std::string_view msg) {
    std::array<uint8_t, 64> kblk{};
    if (key.size() > 64) {
        auto kh = sha256_bytes(key);
        std::memcpy(kblk.data(), kh.data(), 32);
    } else if (!key.empty()) {
        std::memcpy(kblk.data(), key.data(), key.size());
    }
    std::string inner(64 + msg.size(), '\0');
    for (size_t i = 0; i < 64; ++i) inner[i] = static_cast<char>(kblk[i] ^ 0x36U);
    if (!msg.empty()) std::memcpy(inner.data() + 64, msg.data(), msg.size());
    auto ih = sha256_bytes(inner);

    std::string outer(64 + 32, '\0');
    for (size_t i = 0; i < 64; ++i) outer[i] = static_cast<char>(kblk[i] ^ 0x5cU);
    std::memcpy(outer.data() + 64, ih.data(), 32);
    auto oh = sha256_bytes(outer);
    return std::string(reinterpret_cast<const char*>(oh.data()), oh.size());
}

std::string hmac_sha256_hex(std::string_view key, std::string_view msg) {
    std::string raw = hmac_sha256_raw(key, msg);
    return to_hex_lower(reinterpret_cast<const uint8_t*>(raw.data()), raw.size());
}

std::vector<std::pair<std::string, std::string>> aws_sigv4_sign_headers(
    std::string_view method,
    std::string_view host_header,
    std::string_view canonical_uri,
    std::string_view canonical_query,
    std::string_view region,
    std::string_view service,
    std::string_view access_key,
    std::string_view secret_key,
    std::string_view session_token,
    std::string_view range_header,
    std::string_view amz_date_override) {
    std::string amz_date;
    if (!amz_date_override.empty()) {
        amz_date = std::string(amz_date_override);
    } else {
        std::time_t now = std::time(nullptr);
        struct tm gmt{};
        ::gmtime_r(&now, &gmt);
        char buf[128];
        std::snprintf(buf, sizeof(buf), "%04d%02d%02dT%02d%02d%02dZ",
                      gmt.tm_year + 1900, gmt.tm_mon + 1, gmt.tm_mday,
                      gmt.tm_hour, gmt.tm_min, gmt.tm_sec);
        amz_date = buf;
    }
    std::string date_stamp = amz_date.substr(0, 8);
    static constexpr const char* kEmptyPayloadHash =
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

    std::vector<std::pair<std::string, std::string>> signed_kv;
    signed_kv.emplace_back("host", std::string(host_header));
    if (!range_header.empty()) signed_kv.emplace_back("range", std::string(range_header));
    signed_kv.emplace_back("x-amz-content-sha256", kEmptyPayloadHash);
    signed_kv.emplace_back("x-amz-date", amz_date);
    if (!session_token.empty()) signed_kv.emplace_back("x-amz-security-token", std::string(session_token));
    std::sort(signed_kv.begin(), signed_kv.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    std::string canon_headers;
    std::string signed_headers;
    for (size_t i = 0; i < signed_kv.size(); ++i) {
        canon_headers += signed_kv[i].first + ":" + trim_http_ws(signed_kv[i].second) + "\n";
        if (i > 0) signed_headers.push_back(';');
        signed_headers += signed_kv[i].first;
    }

    std::string raw_uri = canonical_uri.empty() ? "/" : uri_decode_percent_once(canonical_uri);
    std::string enc_uri = uri_encode_aws(raw_uri, false);
    std::string norm_query = canonicalize_sigv4_query(canonical_query);
    std::string canon_req;
    canon_req += std::string(method) + "\n";
    canon_req += enc_uri + "\n";
    canon_req += norm_query + "\n";
    canon_req += canon_headers + "\n";
    canon_req += signed_headers + "\n";
    canon_req += kEmptyPayloadHash;

    std::string scope = date_stamp + "/" + std::string(region) + "/" + std::string(service) + "/aws4_request";
    std::string str_to_sign = "AWS4-HMAC-SHA256\n" + amz_date + "\n" + scope + "\n" + sha256_hex(canon_req);

    std::string k_date = hmac_sha256_raw("AWS4" + std::string(secret_key), date_stamp);
    std::string k_region = hmac_sha256_raw(k_date, region);
    std::string k_service = hmac_sha256_raw(k_region, service);
    std::string k_signing = hmac_sha256_raw(k_service, "aws4_request");
    std::string sig = hmac_sha256_hex(k_signing, str_to_sign);

    std::string auth = "AWS4-HMAC-SHA256 Credential=" + std::string(access_key) + "/" + scope +
                       ", SignedHeaders=" + signed_headers + ", Signature=" + sig;

    std::vector<std::pair<std::string, std::string>> out;
    out.emplace_back("x-amz-date", amz_date);
    out.emplace_back("x-amz-content-sha256", kEmptyPayloadHash);
    if (!session_token.empty()) out.emplace_back("x-amz-security-token", std::string(session_token));
    out.emplace_back("Authorization", auth);
    return out;
}

void http_clear_global_cache() {
    global_http_cache().clear();
}

ResolvedRemoteTarget resolve_remote_target(
    const std::string& raw_url,
    const HttpSessionContext& ctx) {
    reject_http_ctl(raw_url, "remote URL");
    for (const auto& s : ctx.secrets) {
        reject_http_ctl(s.key_id, "secret key_id");
        reject_http_ctl(s.secret, "secret value");
        reject_http_ctl(s.session_token, "secret session_token");
        reject_http_ctl(s.region, "secret region");
        reject_http_ctl(s.endpoint, "secret endpoint");
    }
    if (!ctx.ca_bundle.empty()) reject_http_ctl(ctx.ca_bundle, "http_ca_bundle");
    ResolvedRemoteTarget tgt;
    std::string low = to_lower(raw_url);

    // Pick best matching secret (longest matching scope, or matching type)
    auto find_secret = [&](const std::string& want_type) -> const HttpSecret* {
        const HttpSecret* best = nullptr;
        size_t best_scope = 0;
        for (const auto& s : ctx.secrets) {
            std::string st = to_lower(s.type);
            if (!want_type.empty() && st != want_type && !(want_type == "r2" && st == "s3")) continue;
            if (!s.scope.empty()) {
                if (low.rfind(to_lower(s.scope), 0) != 0) continue;
                if (s.scope.size() >= best_scope) {
                    best = &s;
                    best_scope = s.scope.size();
                }
            } else if (!best) {
                best = &s;
            }
        }
        return best;
    };

    if (low.rfind("http://", 0) == 0 || low.rfind("https://", 0) == 0) {
        tgt.url = raw_url;
        if (!parse_http_url_parts(tgt.url, tgt.scheme, tgt.host, tgt.port, tgt.host_header, tgt.path, tgt.query)) {
            throw std::runtime_error("Invalid HTTP URL: " + redact_url_for_error(raw_url));
        }
        if (const HttpSecret* sec = find_secret("http")) {
            if (!sec->secret.empty()) tgt.bearer_token = sec->secret;
        }
        return tgt;
    }

    if (low.rfind("hf://", 0) == 0) {
        std::string rest = raw_url.substr(5);
        // hf://datasets/<org>/<repo>/<path> -> https://huggingface.co/datasets/<org>/<repo>/resolve/main/<path>
        if (rest.rfind("datasets/", 0) == 0) {
            std::string sub = rest.substr(9);
            size_t s1 = sub.find('/');
            size_t s2 = (s1 == std::string::npos) ? std::string::npos : sub.find('/', s1 + 1);
            if (s2 != std::string::npos) {
                std::string repo = sub.substr(0, s2);
                std::string fpath = sub.substr(s2 + 1);
                tgt.url = "https://huggingface.co/datasets/" + repo + "/resolve/main/" + fpath;
            } else {
                tgt.url = "https://huggingface.co/datasets/" + sub;
            }
        } else {
            size_t s1 = rest.find('/');
            size_t s2 = (s1 == std::string::npos) ? std::string::npos : rest.find('/', s1 + 1);
            if (s2 != std::string::npos) {
                std::string repo = rest.substr(0, s2);
                std::string fpath = rest.substr(s2 + 1);
                tgt.url = "https://huggingface.co/" + repo + "/resolve/main/" + fpath;
            } else {
                tgt.url = "https://huggingface.co/" + rest;
            }
        }
        if (!parse_http_url_parts(tgt.url, tgt.scheme, tgt.host, tgt.port, tgt.host_header, tgt.path, tgt.query)) {
            throw std::runtime_error("Invalid HF URL: " + redact_url_for_error(raw_url));
        }
        const HttpSecret* sec = find_secret("hf");
        if (sec && !sec->secret.empty()) tgt.bearer_token = sec->secret;
        else {
            std::string env_tok = env_or_empty("HF_TOKEN");
            if (!env_tok.empty()) tgt.bearer_token = env_tok;
        }
        return tgt;
    }

    if (low.rfind("s3://", 0) == 0 || low.rfind("r2://", 0) == 0) {
        bool is_r2 = (low.rfind("r2://", 0) == 0);
        std::string rest = raw_url.substr(5);
        size_t sl = rest.find('/');
        if (sl == std::string::npos || sl == 0 || sl + 1 >= rest.size()) {
            throw std::runtime_error("Invalid S3/R2 URL (expected s3://bucket/key): " + redact_url_for_error(raw_url));
        }
        std::string bucket = rest.substr(0, sl);
        std::string key = rest.substr(sl + 1);

        const HttpSecret* sec = find_secret(is_r2 ? "r2" : "s3");
        std::string key_id = (sec && !sec->key_id.empty()) ? sec->key_id : env_or_empty("AWS_ACCESS_KEY_ID");
        std::string secret = (sec && !sec->secret.empty()) ? sec->secret : env_or_empty("AWS_SECRET_ACCESS_KEY");
        std::string stoken = (sec && !sec->session_token.empty()) ? sec->session_token : env_or_empty("AWS_SESSION_TOKEN");
        std::string region = (sec && !sec->region.empty()) ? sec->region : env_or_empty("AWS_REGION");
        if (region.empty()) region = env_or_empty("AWS_DEFAULT_REGION");
        if (region.empty()) region = is_r2 ? "auto" : "us-east-1";

        std::string endpoint = (sec && !sec->endpoint.empty()) ? sec->endpoint
                                                               : env_or_empty(is_r2 ? "R2_ENDPOINT" : "S3_ENDPOINT");
        std::string url_style = (sec && !sec->url_style.empty()) ? to_lower(sec->url_style)
                                                                 : to_lower(env_or_empty("S3_URL_STYLE"));
        bool use_ssl = sec ? sec->use_ssl : (to_lower(env_or_empty("S3_USE_SSL")) != "false");

        std::string ep_scheme = use_ssl ? "https" : "http";
        std::string ep_host = endpoint;
        if (ep_host.rfind("https://", 0) == 0) { ep_scheme = "https"; ep_host = ep_host.substr(8); }
        else if (ep_host.rfind("http://", 0) == 0) { ep_scheme = "http"; ep_host = ep_host.substr(7); }
        while (!ep_host.empty() && ep_host.back() == '/') ep_host.pop_back();

        if (ep_host.empty()) {
            ep_host = "s3." + region + ".amazonaws.com";
            if (url_style.empty()) url_style = "vhost";
        } else {
            if (url_style.empty()) url_style = "path";
        }

        if (url_style == "vhost") {
            tgt.url = ep_scheme + "://" + bucket + "." + ep_host + "/" + key;
        } else {
            tgt.url = ep_scheme + "://" + ep_host + "/" + bucket + "/" + key;
        }
        if (!parse_http_url_parts(tgt.url, tgt.scheme, tgt.host, tgt.port, tgt.host_header, tgt.path, tgt.query)) {
            throw std::runtime_error("Invalid resolved S3 URL: " + redact_url_for_error(tgt.url));
        }
        if (!key_id.empty() && !secret.empty()) {
            tgt.use_sigv4 = true;
            tgt.s3_region = region;
            tgt.s3_service = "s3";
            tgt.access_key = key_id;
            tgt.secret_key = secret;
            tgt.session_token = stoken;
        }
        return tgt;
    }

    throw std::runtime_error("Unsupported remote URL scheme: " + redact_url_for_error(raw_url));
}

RemoteRangeReader::~RemoteRangeReader() {
    close();
}

void RemoteRangeReader::close_http_socket() {
    if (sock_fd_ >= 0) {
        ::close(sock_fd_);
        sock_fd_ = -1;
    }
    sock_host_.clear();
    sock_port_ = 0;
}

void RemoteRangeReader::close() {
    close_http_socket();
    file_size_ = 0;
}

bool RemoteRangeReader::ensure_http_socket(const std::string& host, uint16_t port) {
    if (sock_fd_ >= 0 && sock_host_ == host && sock_port_ == port) return true;
    close_http_socket();

    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    std::string port_s = std::to_string(port);
    int rc = ::getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res);
    if (rc != 0 || !res) return false;

    int fd = -1;
    for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv{};
        tv.tv_sec = 30;
        tv.tv_usec = 0;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        if (::connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    if (fd < 0) return false;
    sock_fd_ = fd;
    sock_host_ = host;
    sock_port_ = port;
    return true;
}

RemoteRangeReader::HttpReply RemoteRangeReader::execute_http_raw(
    const ResolvedRemoteTarget& tgt,
    const std::string& method,
    const std::string& range_hdr) {
    reject_http_ctl(tgt.host_header, "HTTP Host header");
    reject_http_ctl(tgt.path, "HTTP request path");
    reject_http_ctl(tgt.query, "HTTP request query");
    reject_http_ctl(range_hdr, "HTTP Range header");
    reject_http_ctl(tgt.bearer_token, "HTTP bearer token");
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!ensure_http_socket(tgt.host, tgt.port)) {
            throw std::runtime_error("HTTP connect failed to " + tgt.host + ":" + std::to_string(tgt.port));
        }
        std::ostringstream req;
        std::string req_target = tgt.path;
        if (!tgt.query.empty()) req_target += "?" + tgt.query;
        req << method << " " << req_target << " HTTP/1.1\r\n"
            << "Host: " << tgt.host_header << "\r\n"
            << "User-Agent: WarpDB/" << WARPDB_VERSION << "\r\n"
            << "Connection: keep-alive\r\n";
        if (!range_hdr.empty()) req << "Range: " << range_hdr << "\r\n";
        if (!tgt.bearer_token.empty()) req << "Authorization: Bearer " << tgt.bearer_token << "\r\n";
        if (tgt.use_sigv4) {
            auto sh = aws_sigv4_sign_headers(method, tgt.host_header, tgt.path, tgt.query,
                                             tgt.s3_region, tgt.s3_service,
                                             tgt.access_key, tgt.secret_key, tgt.session_token,
                                             range_hdr);
            for (const auto& kv : sh) req << kv.first << ": " << kv.second << "\r\n";
        }
        req << "\r\n";
        std::string req_str = req.str();
        if (!send_all(sock_fd_, req_str.data(), req_str.size())) {
            close_http_socket();
            if (attempt == 0) continue;
            throw std::runtime_error("HTTP send failed: " + redact_url_for_error(tgt.url));
        }

        // Read header block(s) up to \r\n\r\n (skipping interim 1xx responses such as 100 Continue)
        std::string raw;
        HttpReply rep;
        bool chunked = false;
        char buf[8192];
        for (;;) {
            size_t hdr_end = raw.find("\r\n\r\n");
            while (hdr_end == std::string::npos) {
                ssize_t n = ::recv(sock_fd_, buf, sizeof(buf), 0);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (n == 0) break;
                raw.append(buf, static_cast<size_t>(n));
                hdr_end = raw.find("\r\n\r\n");
                if (raw.size() > 262144) break;
            }
            if (hdr_end == std::string::npos) {
                close_http_socket();
                if (attempt == 0) {
                    rep.status = -1;
                    break;
                }
                throw std::runtime_error("HTTP truncated response headers: " + redact_url_for_error(tgt.url));
            }
            parse_headers_block(std::string_view(raw.data(), hdr_end),
                                rep.status, rep.content_length, rep.total_size,
                                rep.location, chunked, rep.connection_close);
            raw.erase(0, hdr_end + 4);
            if (rep.status >= 100 && rep.status < 200 && rep.status != 101) {
                continue;
            }
            break;
        }
        if (rep.status < 0) continue;

        constexpr size_t kMaxHttpBody = 512ULL * 1024ULL * 1024ULL;
        std::string carry = std::move(raw);
        if (method != "HEAD") {
            if (chunked) {
                for (;;) {
                    std::string sz_line;
                    if (!recv_line_crlf(sock_fd_, carry, sz_line)) {
                        close_http_socket();
                        throw std::runtime_error("HTTP chunked EOF: " + redact_url_for_error(tgt.url));
                    }
                    size_t semi = sz_line.find(';');
                    if (semi != std::string::npos) sz_line.resize(semi);
                    size_t csz = static_cast<size_t>(std::strtoull(sz_line.c_str(), nullptr, 16));
                    if (csz == 0) {
                        // Consume optional trailing headers up to terminating CRLF
                        std::string trailer;
                        while (recv_line_crlf(sock_fd_, carry, trailer) && !trailer.empty()) {}
                        break;
                    }
                    if (csz > kMaxHttpBody || rep.body.size() > kMaxHttpBody - csz) {
                        close_http_socket();
                        throw std::runtime_error("HTTP response exceeds 512 MiB limit: " + redact_url_for_error(tgt.url));
                    }
                    while (carry.size() < csz + 2) {
                        ssize_t n = ::recv(sock_fd_, buf, sizeof(buf), 0);
                        if (n <= 0) { close_http_socket(); throw std::runtime_error("HTTP chunk body EOF"); }
                        carry.append(buf, static_cast<size_t>(n));
                    }
                    rep.body.insert(rep.body.end(),
                                    reinterpret_cast<const uint8_t*>(carry.data()),
                                    reinterpret_cast<const uint8_t*>(carry.data()) + csz);
                    carry.erase(0, csz + 2);
                }
            } else if (rep.content_length >= 0) {
                size_t want = static_cast<size_t>(rep.content_length);
                if (want > kMaxHttpBody) {
                    close_http_socket();
                    throw std::runtime_error("HTTP Content-Length exceeds 512 MiB limit: " + redact_url_for_error(tgt.url));
                }
                rep.body.reserve(want);
                size_t take = std::min(want, carry.size());
                if (take > 0) {
                    rep.body.insert(rep.body.end(),
                                    reinterpret_cast<const uint8_t*>(carry.data()),
                                    reinterpret_cast<const uint8_t*>(carry.data()) + take);
                }
                if (want > take) {
                    if (!recv_exact_append(sock_fd_, rep.body, want - take)) {
                        close_http_socket();
                        throw std::runtime_error("HTTP body truncated: " + redact_url_for_error(tgt.url));
                    }
                }
            } else {
                if (carry.size() > kMaxHttpBody) {
                    close_http_socket();
                    throw std::runtime_error("HTTP response exceeds 512 MiB limit: " + redact_url_for_error(tgt.url));
                }
                rep.body.insert(rep.body.end(),
                                reinterpret_cast<const uint8_t*>(carry.data()),
                                reinterpret_cast<const uint8_t*>(carry.data()) + carry.size());
                for (;;) {
                    ssize_t n = ::recv(sock_fd_, buf, sizeof(buf), 0);
                    if (n < 0) { if (errno == EINTR) continue; break; }
                    if (n == 0) break;
                    if (static_cast<size_t>(n) > kMaxHttpBody - rep.body.size()) {
                        close_http_socket();
                        throw std::runtime_error("HTTP response exceeds 512 MiB limit: " + redact_url_for_error(tgt.url));
                    }
                    rep.body.insert(rep.body.end(),
                                    reinterpret_cast<const uint8_t*>(buf),
                                    reinterpret_cast<const uint8_t*>(buf) + n);
                }
                rep.connection_close = true;
            }
        }
        if (rep.connection_close) close_http_socket();
        return rep;
    }
    throw std::runtime_error("HTTP request failed after retry: " + redact_url_for_error(tgt.url));
}

RemoteRangeReader::HttpReply RemoteRangeReader::execute_https_raw(
    const ResolvedRemoteTarget& tgt,
    const std::string& method,
    const std::string& range_hdr) {
    std::vector<std::pair<std::string, std::string>> headers;
    if (!range_hdr.empty()) headers.emplace_back("Range", range_hdr);
    if (!tgt.bearer_token.empty()) headers.emplace_back("Authorization", "Bearer " + tgt.bearer_token);
    if (tgt.use_sigv4) {
        auto sh = aws_sigv4_sign_headers(method, tgt.host_header, tgt.path, tgt.query,
                                         tgt.s3_region, tgt.s3_service,
                                         tgt.access_key, tgt.secret_key, tgt.session_token,
                                         range_hdr);
        headers.insert(headers.end(), sh.begin(), sh.end());
    }

#ifndef __FTLC__
    // Prefer zero-spawn dlopen("libcurl") in libwarpdb builds
    CurlApi& curl = get_curl_api();
    if (curl.ok) {
        void* ch = curl.easy_init();
        if (ch) {
            constexpr int kOptUrl = 10002;
            constexpr int kOptHttpHeader = 10023;
            constexpr int kOptWriteFunction = 20011;
            constexpr int kOptWriteData = 10001;
            constexpr int kOptHeaderFunction = 20079;
            constexpr int kOptHeaderData = 10029;
            constexpr int kOptNobody = 44;
            constexpr int kOptFollowLocation = 52;
            constexpr int kOptSslVerifyPeer = 64;
            constexpr int kOptSslVerifyHost = 81;
            constexpr int kOptCaInfo = 10065;
            constexpr int kOptHttpVersion = 84;
            constexpr int kOptNoSignal = 99;
            constexpr int kOptTimeout = 13;
            constexpr int kOptConnectTimeout = 78;
            constexpr int kOptProtocols = 181;
            constexpr int kOptRedirProtocols = 182;
            constexpr long kProtoHttpHttps = 1L | 2L; // CURLPROTO_HTTP | CURLPROTO_HTTPS
            constexpr int kInfoResponseCode = 0x200002;

            HttpReply rep;
            std::string hdr_acc;
            void* slist = nullptr;
            for (const auto& kv : headers) {
                std::string line = kv.first + ": " + kv.second;
                slist = curl.slist_append(slist, line.c_str());
            }

            curl.easy_setopt(ch, kOptUrl, tgt.url.c_str());
            if (slist) curl.easy_setopt(ch, kOptHttpHeader, slist);
            curl.easy_setopt(ch, kOptWriteFunction, curl_write_vec_cb);
            curl.easy_setopt(ch, kOptWriteData, &rep.body);
            curl.easy_setopt(ch, kOptHeaderFunction, curl_header_str_cb);
            curl.easy_setopt(ch, kOptHeaderData, &hdr_acc);
            // Redirects handled explicitly by execute_request() so auth/SigV4 headers are stripped across hops
            curl.easy_setopt(ch, kOptFollowLocation, 0L);
            curl.easy_setopt(ch, kOptProtocols, kProtoHttpHttps);
            curl.easy_setopt(ch, kOptRedirProtocols, kProtoHttpHttps);
            curl.easy_setopt(ch, kOptHttpVersion, 2L); // HTTP/1.1
            curl.easy_setopt(ch, kOptNoSignal, 1L);
            curl.easy_setopt(ch, kOptConnectTimeout, 15L);
            curl.easy_setopt(ch, kOptTimeout, 60L);
            if (method == "HEAD") curl.easy_setopt(ch, kOptNobody, 1L);
            if (!ctx_.verify_ssl) {
                curl.easy_setopt(ch, kOptSslVerifyPeer, 0L);
                curl.easy_setopt(ch, kOptSslVerifyHost, 0L);
            } else if (!ctx_.ca_bundle.empty()) {
                curl.easy_setopt(ch, kOptCaInfo, ctx_.ca_bundle.c_str());
            }

            int rc = curl.easy_perform(ch);
            long code = 0;
            curl.easy_getinfo(ch, kInfoResponseCode, &code);
            if (slist) curl.slist_free_all(slist);
            curl.easy_cleanup(ch);
            if (rc != 0) {
                throw std::runtime_error("libcurl HTTPS request failed (code " + std::to_string(rc) + "): " + redact_url_for_error(tgt.url));
            }
            // Parse last header block (after any redirects)
            size_t last_blk = hdr_acc.rfind("\r\n\r\n");
            std::string_view final_hdrs = hdr_acc;
            if (last_blk != std::string::npos) {
                size_t prev = hdr_acc.rfind("\r\n\r\n", last_blk > 0 ? last_blk - 1 : 0);
                if (prev != std::string::npos && prev + 4 < last_blk) {
                    final_hdrs = std::string_view(hdr_acc.data() + prev + 4, last_blk - (prev + 4));
                } else {
                    final_hdrs = std::string_view(hdr_acc.data(), last_blk);
                }
            }
            bool chunked = false;
            parse_headers_block(final_hdrs, rep.status, rep.content_length, rep.total_size,
                                rep.location, chunked, rep.connection_close);
            if (code > 0) rep.status = static_cast<int>(code);
            return rep;
        }
    }
#endif

    // Zero-link-dependency posix_spawn /usr/bin/curl transport (always used in standalone FTLC CLI).
    // Pass sensitive headers via stdin (-K -) so credentials never appear in ps /proc/<pid>/cmdline.
    reject_http_ctl(tgt.url, "HTTPS URL");
    const char* curl_bin = (::access("/usr/bin/curl", X_OK) == 0) ? "/usr/bin/curl" : "curl";
    std::vector<std::string> cmd = {
        curl_bin, "--http1.1", "-sS", "-i",
        "--proto", "=http,https", "--proto-redir", "=http,https",
        "--connect-timeout", "15", "--max-time", "60",
        "-K", "-"
    };
    if (method == "HEAD") cmd.push_back("-I");
    if (!ctx_.verify_ssl) cmd.push_back("-k");
    else if (!ctx_.ca_bundle.empty()) {
        reject_http_ctl(ctx_.ca_bundle, "CA bundle path");
        cmd.push_back("--cacert");
        cmd.push_back(ctx_.ca_bundle);
    }
    cmd.push_back("--");
    cmd.push_back(tgt.url);

    std::string curl_cfg;
    auto append_cfg_escaped = [&](std::string_view v) {
        for (char c : v) {
            if (c == '\\' || c == '"') curl_cfg.push_back('\\');
            curl_cfg.push_back(c);
        }
    };
    for (const auto& kv : headers) {
        reject_http_ctl(kv.first, "HTTP header name");
        reject_http_ctl(kv.second, "HTTP header value");
        curl_cfg += "header = \"";
        append_cfg_escaped(kv.first);
        curl_cfg += ": ";
        append_cfg_escaped(kv.second);
        curl_cfg += "\"\n";
    }

    int p_in[2];
    int p_out[2];
    if (::pipe(p_in) != 0) throw std::runtime_error("pipe(in) failed for curl");
    if (::pipe(p_out) != 0) { ::close(p_in[0]); ::close(p_in[1]); throw std::runtime_error("pipe(out) failed for curl"); }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, p_in[0], 0);
    posix_spawn_file_actions_adddup2(&actions, p_out[1], 1);
    posix_spawn_file_actions_addclose(&actions, p_in[0]);
    posix_spawn_file_actions_addclose(&actions, p_in[1]);
    posix_spawn_file_actions_addclose(&actions, p_out[0]);
    posix_spawn_file_actions_addclose(&actions, p_out[1]);

    std::vector<char*> argv;
    argv.reserve(cmd.size() + 1);
    for (auto& a : cmd) argv.push_back(a.data());
    argv.push_back(nullptr);

    pid_t pid = -1;
    int rc = ::posix_spawnp(&pid, cmd[0].c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(p_in[0]);
    ::close(p_out[1]);
    if (rc != 0) {
        ::close(p_in[1]);
        ::close(p_out[0]);
        throw std::runtime_error("posix_spawnp(curl) failed: " + std::string(std::strerror(rc)));
    }
    if (!curl_cfg.empty()) {
        size_t off = 0;
        while (off < curl_cfg.size()) {
            ssize_t wn = ::write(p_in[1], curl_cfg.data() + off, curl_cfg.size() - off);
            if (wn < 0) { if (errno == EINTR) continue; break; }
            if (wn == 0) break;
            off += static_cast<size_t>(wn);
        }
    }
    ::close(p_in[1]);

    constexpr size_t kMaxCurlRawBytes = 512ULL * 1024ULL * 1024ULL + 262144ULL;
    std::vector<uint8_t> raw;
    uint8_t buf[16384];
    bool truncated = false;
    for (;;) {
        ssize_t n = ::read(p_out[0], buf, sizeof(buf));
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) break;
        if (static_cast<size_t>(n) > kMaxCurlRawBytes - raw.size()) {
            truncated = true;
            break;
        }
        raw.insert(raw.end(), buf, buf + n);
    }
    ::close(p_out[0]);
    int st = 0;
    ::waitpid(pid, &st, 0);
    if (truncated) {
        throw std::runtime_error("HTTPS response exceeds 512 MiB limit for: " + redact_url_for_error(tgt.url));
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        throw std::runtime_error("curl HTTPS fetch failed for: " + redact_url_for_error(tgt.url));
    }

    // Skip any 1xx/3xx header blocks emitted by -L -i and find final header/body separator
    size_t pos = 0;
    HttpReply rep;
    for (;;) {
        std::string_view rem(reinterpret_cast<const char*>(raw.data() + pos), raw.size() - pos);
        size_t sep = rem.find("\r\n\r\n");
        size_t sep_len = 4;
        if (sep == std::string_view::npos) {
            sep = rem.find("\n\n");
            sep_len = 2;
        }
        if (sep == std::string_view::npos) break;
        bool chunked = false;
        parse_headers_block(rem.substr(0, sep), rep.status, rep.content_length, rep.total_size,
                            rep.location, chunked, rep.connection_close);
        pos += sep + sep_len;
        if (rep.status >= 300 && rep.status < 400 && pos < raw.size() &&
            std::string_view(reinterpret_cast<const char*>(raw.data() + pos), std::min<size_t>(5, raw.size() - pos)) == "HTTP/") {
            continue;
        }
        if (rep.status == 100 && pos < raw.size()) continue;
        break;
    }
    if (method != "HEAD" && pos < raw.size()) {
        rep.body.assign(raw.begin() + static_cast<ptrdiff_t>(pos), raw.end());
    }
    return rep;
}

RemoteRangeReader::HttpReply RemoteRangeReader::execute_request(
    const std::string& method,
    const std::string& range_hdr) {
    ResolvedRemoteTarget cur = target_;
    for (int hop = 0; hop < 5; ++hop) {
        HttpReply rep = (cur.scheme == "https")
                            ? execute_https_raw(cur, method, range_hdr)
                            : execute_http_raw(cur, method, range_hdr);
        if (ctx_.stats) {
            ctx_.stats->requests += 1;
            ctx_.stats->bytes_read += static_cast<int64_t>(rep.body.size());
        }
        if ((rep.status == 301 || rep.status == 302 || rep.status == 307 || rep.status == 308) && !rep.location.empty()) {
            reject_http_ctl(rep.location, "HTTP redirect Location");
            ResolvedRemoteTarget next_t = cur;
            next_t.use_sigv4 = false; // never leak SigV4 across redirects
            if (rep.location.rfind("http://", 0) == 0 || rep.location.rfind("https://", 0) == 0) {
                next_t.url = rep.location;
            } else if (!rep.location.empty() && rep.location[0] == '/') {
                next_t.url = cur.scheme + "://" + cur.host_header + rep.location;
            } else {
                next_t.url = cur.scheme + "://" + cur.host_header + "/" + rep.location;
            }
            if (!parse_http_url_parts(next_t.url, next_t.scheme, next_t.host, next_t.port, next_t.host_header, next_t.path, next_t.query)) {
                throw std::runtime_error("Invalid HTTP redirect Location: " + redact_url_for_error(rep.location));
            }
            if (next_t.scheme != "http" && next_t.scheme != "https") {
                throw std::runtime_error("Blocked non-HTTP(S) redirect scheme: " + next_t.scheme);
            }
            if (next_t.host_header != cur.host_header || next_t.scheme != cur.scheme) {
                next_t.bearer_token.clear(); // never forward credentials across origins
            }
            cur = std::move(next_t);
            continue;
        }
        return rep;
    }
    throw std::runtime_error("Too many HTTP redirects for: " + redact_url_for_error(target_.url));
}

void RemoteRangeReader::open(const std::string& url, const HttpSessionContext& ctx) {
    close();
    ctx_ = ctx;
    target_ = resolve_remote_target(url, ctx_);

    if (ctx_.enable_cache) {
        uint64_t cached_sz = 0;
        if (global_http_cache().lookup_size(target_.url, cached_sz)) {
            file_size_ = cached_sz;
            if (ctx_.stats) ctx_.stats->cache_hits += 1;
            return;
        }
    }

    HttpReply rep = execute_request("HEAD", "");
    if (rep.status >= 200 && rep.status < 300 && rep.content_length >= 0) {
        file_size_ = static_cast<uint64_t>(rep.content_length);
    } else {
        // Fallback: 1-byte Range GET to obtain Content-Range total size
        HttpReply r2 = execute_request("GET", "bytes=0-0");
        if (r2.status == 206 && r2.total_size >= 0) {
            file_size_ = static_cast<uint64_t>(r2.total_size);
        } else if (r2.status == 200 && r2.content_length >= 0) {
            file_size_ = static_cast<uint64_t>(r2.content_length);
        } else {
            throw std::runtime_error("Remote file unavailable (HTTP " + std::to_string(r2.status) + "): " + redact_url_for_error(url));
        }
    }
    if (ctx_.enable_cache) global_http_cache().store_size(target_.url, file_size_);
}

void RemoteRangeReader::read_range(uint64_t offset, size_t length, std::vector<uint8_t>& out) {
    out.clear();
    if (length == 0) return;
    if (offset >= file_size_) {
        throw std::runtime_error("Remote read_range out of bounds: " + redact_url_for_error(target_.url));
    }
    size_t clamped = static_cast<size_t>(std::min<uint64_t>(length, file_size_ - offset));

    if (ctx_.enable_cache && global_http_cache().lookup_range(target_.url, offset, clamped, out)) {
        if (ctx_.stats) ctx_.stats->cache_hits += 1;
        return;
    }

    uint64_t end_inc = offset + clamped - 1;
    std::string rh = "bytes=" + std::to_string(offset) + "-" + std::to_string(end_inc);
    HttpReply rep = execute_request("GET", rh);
    if (rep.status == 206) {
        if (rep.body.size() < clamped) {
            throw std::runtime_error("Remote Range response shorter than requested: " + redact_url_for_error(target_.url));
        }
        out.assign(rep.body.begin(), rep.body.begin() + static_cast<ptrdiff_t>(clamped));
    } else if (rep.status == 200) {
        if (rep.body.size() < offset + clamped) {
            throw std::runtime_error("Remote 200 response shorter than requested range: " + redact_url_for_error(target_.url));
        }
        out.assign(rep.body.begin() + static_cast<ptrdiff_t>(offset),
                   rep.body.begin() + static_cast<ptrdiff_t>(offset + clamped));
    } else {
        throw std::runtime_error("Remote Range GET failed (HTTP " + std::to_string(rep.status) + "): " + redact_url_for_error(target_.url));
    }

    if (ctx_.enable_cache) global_http_cache().store_range(target_.url, offset, out);
}

std::vector<uint8_t> http_fetch_all(const std::string& url, const HttpSessionContext& ctx) {
    RemoteRangeReader rdr;
    rdr.open(url, ctx);
    std::vector<uint8_t> out;
    if (rdr.file_size() > 0) {
        rdr.read_range(0, static_cast<size_t>(rdr.file_size()), out);
    }
    return out;
}

}  // namespace warpdb
