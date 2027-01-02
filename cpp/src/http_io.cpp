#include "warpdb/http_io.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits>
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

bool has_http_uri_forbidden_chars(std::string_view s) {
    for (unsigned char c : s) {
        if (c <= 0x20U || c == 0x7FU) return true;
    }
    return false;
}

void reject_http_ctl(std::string_view s, const char* label) {
    if (has_http_ctl_chars(s)) {
        throw std::runtime_error(std::string("Invalid ") + label + ": control or newline characters are not permitted");
    }
}

void reject_http_target_chars(std::string_view s, const char* label) {
    if (has_http_uri_forbidden_chars(s)) {
        throw std::runtime_error(std::string("Invalid ") + label + ": whitespace, control or newline characters are not permitted");
    }
}

void reject_http_header_name(std::string_view s, const char* label) {
    if (s.empty()) {
        throw std::runtime_error(std::string("Invalid ") + label + ": empty header name");
    }
    for (unsigned char c : s) {
        if (c <= 0x20U || c >= 0x7FU || c == ':') {
            throw std::runtime_error(std::string("Invalid ") + label + ": illegal character in header name");
        }
    }
}

bool parse_strict_uint64_dec(std::string_view s, uint64_t& out) {
    if (s.empty()) return false;
    uint64_t val = 0;
    for (unsigned char c : s) {
        if (c < '0' || c > '9') return false;
        uint64_t d = static_cast<uint64_t>(c - '0');
        if (val > (std::numeric_limits<uint64_t>::max() - d) / 10ULL) return false;
        val = val * 10ULL + d;
    }
    out = val;
    return true;
}

bool parse_strict_hex_size(std::string_view s, size_t& out) {
    std::string trimmed = trim_http_ws(s);
    if (trimmed.empty()) return false;
    uint64_t val = 0;
    for (unsigned char c : trimmed) {
        uint64_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = 10ULL + static_cast<uint64_t>(c - 'a');
        else if (c >= 'A' && c <= 'F') d = 10ULL + static_cast<uint64_t>(c - 'A');
        else return false;
        if (val > (std::numeric_limits<size_t>::max() - d) / 16ULL) return false;
        val = val * 16ULL + d;
    }
    out = static_cast<size_t>(val);
    return true;
}

std::string redact_url_for_error_impl(std::string_view url) {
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
    if (has_http_uri_forbidden_chars(url)) return false;
    size_t sc_end = url.find("://");
    if (sc_end == std::string::npos || sc_end == 0) return false;
    scheme = to_lower(url.substr(0, sc_end));
    if (scheme != "http" && scheme != "https") return false;

    size_t pos = sc_end + 3;
    // Strip fragment (#...) first, then split query (?...) BEFORE searching for path ('/')
    size_t hash_pos = url.find('#', pos);
    std::string_view core = (hash_pos == std::string::npos)
                                ? std::string_view(url)
                                : std::string_view(url).substr(0, hash_pos);
    size_t qmark = core.find('?', pos);
    std::string_view before_q = (qmark == std::string_view::npos) ? core : core.substr(0, qmark);
    query = (qmark == std::string_view::npos) ? std::string() : std::string(core.substr(qmark + 1));

    size_t slash = before_q.find('/', pos);
    std::string_view auth_sv = (slash == std::string_view::npos)
                                   ? before_q.substr(pos)
                                   : before_q.substr(pos, slash - pos);
    path = (slash == std::string_view::npos) ? std::string("/") : std::string(before_q.substr(slash));
    if (auth_sv.empty() || auth_sv.contains('@')) return false;

    uint16_t def_port = (scheme == "https") ? 443 : 80;
    bool is_bracketed_v6 = false;
    std::string_view port_sv;
    if (auth_sv.front() == '[') {
        size_t rb = auth_sv.find(']');
        if (rb == std::string_view::npos || rb <= 1) return false;
        host = std::string(auth_sv.substr(1, rb - 1));
        is_bracketed_v6 = true;
        std::string_view rest = auth_sv.substr(rb + 1);
        if (!rest.empty()) {
            if (rest.front() != ':' || rest.size() == 1) return false;
            port_sv = rest.substr(1);
        }
    } else {
        if (auth_sv.contains('[') || auth_sv.contains(']')) return false;
        size_t first_col = auth_sv.find(':');
        if (first_col != std::string_view::npos) {
            if (auth_sv.find(':', first_col + 1) != std::string_view::npos) return false; // unbracketed IPv6
            host = std::string(auth_sv.substr(0, first_col));
            port_sv = auth_sv.substr(first_col + 1);
            if (port_sv.empty()) return false;
        } else {
            host = std::string(auth_sv);
        }
    }
    if (host.empty()) return false;

    if (!port_sv.empty()) {
        uint64_t pval = 0;
        if (!parse_strict_uint64_dec(port_sv, pval) || pval < 1ULL || pval > 65535ULL) return false;
        port = static_cast<uint16_t>(pval);
    } else {
        port = def_port;
    }

    std::string hdr_host = is_bracketed_v6 ? ("[" + host + "]") : host;
    host_header = (port == def_port) ? hdr_host : (hdr_host + ":" + std::to_string(port));
    return true;
}

// =========================================================================
// SSRF Egress IP Policy & DNS Pinning
// =========================================================================
bool is_blocked_ipv4_u32(uint32_t ip) {
    if ((ip & 0xFF000000U) == 0x00000000U) return true; // 0.0.0.0/8 (unspecified / this-host)
    if ((ip & 0xFF000000U) == 0x0A000000U) return true; // 10.0.0.0/8 (RFC1918)
    if ((ip & 0xFFC00000U) == 0x64400000U) return true; // 100.64.0.0/10 (CGNAT / cloud internal)
    if ((ip & 0xFF000000U) == 0x7F000000U) return true; // 127.0.0.0/8 (loopback)
    if ((ip & 0xFFFF0000U) == 0xA9FE0000U) return true; // 169.254.0.0/16 (link-local / IMDS)
    if ((ip & 0xFFF00000U) == 0xAC100000U) return true; // 172.16.0.0/12 (RFC1918)
    if ((ip & 0xFFFFFF00U) == 0xC0000000U) return true; // 192.0.0.0/24 (IETF protocol)
    if ((ip & 0xFFFFFF00U) == 0xC0000200U) return true; // 192.0.2.0/24 (TEST-NET-1)
    if ((ip & 0xFFFF0000U) == 0xC0A80000U) return true; // 192.168.0.0/16 (RFC1918)
    if ((ip & 0xFFFE0000U) == 0xC6120000U) return true; // 198.18.0.0/15 (benchmarking)
    if ((ip & 0xFFFFFF00U) == 0xC6336400U) return true; // 198.51.100.0/24 (TEST-NET-2)
    if ((ip & 0xFFFFFF00U) == 0xCB007100U) return true; // 203.0.113.0/24 (TEST-NET-3)
    if ((ip & 0xF0000000U) == 0xE0000000U) return true; // 224.0.0.0/4 (multicast)
    if ((ip & 0xF0000000U) == 0xF0000000U) return true; // 240.0.0.0/4 (reserved + broadcast)
    return false;
}

bool is_blocked_ipv6_bytes(const uint8_t b[16]) {
    auto all_zero = [&](size_t from, size_t to) {
        for (size_t i = from; i < to; ++i) if (b[i] != 0) return false;
        return true;
    };
    auto read_v4 = [&](size_t off) -> uint32_t {
        return (static_cast<uint32_t>(b[off]) << 24) |
               (static_cast<uint32_t>(b[off + 1]) << 16) |
               (static_cast<uint32_t>(b[off + 2]) << 8) |
               static_cast<uint32_t>(b[off + 3]);
    };
    // :: (unspecified) and ::1 (loopback)
    if (all_zero(0, 15) && (b[15] == 0 || b[15] == 1)) return true;
    // ::ffff:0:0/96 (IPv4-mapped IPv6)
    if (all_zero(0, 10) && b[10] == 0xFFU && b[11] == 0xFFU) {
        return is_blocked_ipv4_u32(read_v4(12));
    }
    // ::/96 (deprecated IPv4-compatible IPv6)
    if (all_zero(0, 12)) return true;
    // 64:ff9b::/96 (NAT64 well-known prefix -> check embedded IPv4)
    if (b[0] == 0x00U && b[1] == 0x64U && b[2] == 0xFFU && b[3] == 0x9BU && all_zero(4, 12)) {
        return is_blocked_ipv4_u32(read_v4(12));
    }
    // 64:ff9b:1::/48 (NAT64 local-use)
    if (b[0] == 0x00U && b[1] == 0x64U && b[2] == 0xFFU && b[3] == 0x9BU && b[4] == 0x00U && b[5] == 0x01U) {
        return true;
    }
    // 2002::/16 (6to4 -> check embedded IPv4 in bytes 2..5)
    if (b[0] == 0x20U && b[1] == 0x02U && is_blocked_ipv4_u32(read_v4(2))) return true;
    // 2001:0000::/32 (Teredo) and 2001:0db8::/32 (documentation)
    if (b[0] == 0x20U && b[1] == 0x01U &&
        ((b[2] == 0x00U && b[3] == 0x00U) || (b[2] == 0x0DU && b[3] == 0xB8U))) {
        return true;
    }
    // 100::/64 (discard-only)
    if (b[0] == 0x01U && b[1] == 0x00U && all_zero(2, 8)) return true;
    // fc00::/7 (ULA)
    if ((b[0] & 0xFEU) == 0xFCU) return true;
    // fe80::/10 (link-local) and fec0::/10 (site-local)
    if (b[0] == 0xFEU && ((b[1] & 0xC0U) == 0x80U || (b[1] & 0xC0U) == 0xC0U)) return true;
    // ff00::/8 (multicast)
    if (b[0] == 0xFFU) return true;
    return false;
}

bool is_blocked_sockaddr(const struct sockaddr* sa) {
    if (!sa) return true;
    if (sa->sa_family == AF_INET) {
        const auto* sin = reinterpret_cast<const struct sockaddr_in*>(sa);
        return is_blocked_ipv4_u32(ntohl(sin->sin_addr.s_addr));
    }
    if (sa->sa_family == AF_INET6) {
        const auto* sin6 = reinterpret_cast<const struct sockaddr_in6*>(sa);
        return is_blocked_ipv6_bytes(sin6->sin6_addr.s6_addr);
    }
    return true;
}

bool is_ip_literal(const std::string& host) {
    struct in_addr v4{};
    struct in6_addr v6{};
    return (::inet_pton(AF_INET, host.c_str(), &v4) == 1) ||
           (::inet_pton(AF_INET6, host.c_str(), &v6) == 1);
}

struct ResolvedIpTarget {
    struct sockaddr_storage addr{};
    socklen_t addrlen = 0;
    int family = AF_UNSPEC;
    int socktype = SOCK_STREAM;
    int protocol = 0;
    std::string ip_literal;
};

std::vector<ResolvedIpTarget> resolve_and_validate_host(
    const std::string& host,
    uint16_t port,
    bool block_private_ips) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    std::string port_s = std::to_string(port);
    int rc = ::getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res);
    if (rc != 0 || !res) {
        throw std::runtime_error("DNS resolution failed for host '" + host + "'");
    }

    std::vector<ResolvedIpTarget> out;
    for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        if (rp->ai_family != AF_INET && rp->ai_family != AF_INET6) continue;
        if (block_private_ips && is_blocked_sockaddr(rp->ai_addr)) {
            ::freeaddrinfo(res);
            throw std::runtime_error(
                "insufficient_privilege: blocked SSRF egress to private, loopback, or link-local IP address for host '" +
                host + "'");
        }
        char ipbuf[INET6_ADDRSTRLEN] = {};
        const char* p = nullptr;
        if (rp->ai_family == AF_INET) {
            p = ::inet_ntop(AF_INET, &reinterpret_cast<const struct sockaddr_in*>(rp->ai_addr)->sin_addr,
                            ipbuf, sizeof(ipbuf));
        } else {
            p = ::inet_ntop(AF_INET6, &reinterpret_cast<const struct sockaddr_in6*>(rp->ai_addr)->sin6_addr,
                            ipbuf, sizeof(ipbuf));
        }
        if (!p || rp->ai_addrlen > sizeof(struct sockaddr_storage)) continue;
        ResolvedIpTarget t;
        std::memcpy(&t.addr, rp->ai_addr, rp->ai_addrlen);
        t.addrlen = rp->ai_addrlen;
        t.family = rp->ai_family;
        t.socktype = rp->ai_socktype;
        t.protocol = rp->ai_protocol;
        t.ip_literal = p;
        out.push_back(std::move(t));
    }
    ::freeaddrinfo(res);
    if (out.empty()) {
        throw std::runtime_error("No usable IP address resolved for host '" + host + "'");
    }
    return out;
}

std::string build_curl_resolve_entry(
    const std::string& host,
    uint16_t port,
    const std::vector<ResolvedIpTarget>& ips) {
    if (is_ip_literal(host) || ips.empty()) return "";
    std::string out = host + ":" + std::to_string(port) + ":";
    size_t added = 0;
    for (const auto& ip : ips) {
        if (added >= 8) break;
        if (added > 0) out.push_back(',');
        if (ip.family == AF_INET6) {
            out.push_back('[');
            out += ip.ip_literal;
            out.push_back(']');
        } else {
            out += ip.ip_literal;
        }
        ++added;
    }
    return out;
}

void append_len_prefixed(std::string& dst, std::string_view v) {
    dst += std::to_string(v.size());
    dst.push_back(':');
    dst.append(v.data(), v.size());
    dst.push_back('|');
}

std::string compute_target_cache_key(
    const ResolvedRemoteTarget& tgt,
    const HttpSessionContext& ctx) {
    std::string fp_in;
    fp_in.reserve(256);
    append_len_prefixed(fp_in, ctx.cache_scope);
    append_len_prefixed(fp_in, ctx.verify_ssl ? "1" : "0");
    append_len_prefixed(fp_in, ctx.block_private_ips ? "1" : "0");
    append_len_prefixed(fp_in, ctx.ca_bundle);
    append_len_prefixed(fp_in, tgt.use_sigv4 ? "1" : "0");
    append_len_prefixed(fp_in, tgt.s3_region);
    append_len_prefixed(fp_in, tgt.s3_service);
    append_len_prefixed(fp_in, tgt.access_key);
    append_len_prefixed(fp_in, tgt.secret_key);
    append_len_prefixed(fp_in, tgt.session_token);
    append_len_prefixed(fp_in, tgt.bearer_token);
    return ctx.cache_scope + "|" + sha256_hex(fp_in) + "|" + tgt.url;
}

std::string env_or_empty(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

// =========================================================================
// Thread-Safe Bounded, Session+Credential-Scoped LRU Block Cache (64 MB cap)
// =========================================================================
struct CachedRangeEntry {
    std::string cache_key;
    std::string cache_scope;
    uint64_t offset = 0;
    std::vector<uint8_t> data;
};

struct GlobalHttpCache {
    static constexpr size_t kMaxBytes = 64ULL * 1024ULL * 1024ULL;
    static constexpr size_t kMaxRangeEntries = 4096;
    static constexpr size_t kMaxFileSizes = 4096;
    std::mutex mu;
    std::list<CachedRangeEntry> lru;
    std::list<std::string> size_lru;
    std::unordered_map<std::string, std::pair<uint64_t, std::list<std::string>::iterator>> file_sizes;
    size_t total_bytes = 0;

    bool lookup_size(const std::string& cache_key, uint64_t& out_sz) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = file_sizes.find(cache_key);
        if (it == file_sizes.end()) return false;
        out_sz = it->second.first;
        size_lru.splice(size_lru.begin(), size_lru, it->second.second);
        return true;
    }

    void store_size(const std::string& cache_key, uint64_t sz) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = file_sizes.find(cache_key);
        if (it != file_sizes.end()) {
            it->second.first = sz;
            size_lru.splice(size_lru.begin(), size_lru, it->second.second);
            return;
        }
        while (file_sizes.size() >= kMaxFileSizes && !size_lru.empty()) {
            file_sizes.erase(size_lru.back());
            size_lru.pop_back();
        }
        size_lru.push_front(cache_key);
        file_sizes.emplace(cache_key, std::make_pair(sz, size_lru.begin()));
    }

    bool lookup_range(const std::string& cache_key, uint64_t offset, size_t len, std::vector<uint8_t>& out) {
        std::lock_guard<std::mutex> lk(mu);
        for (auto it = lru.begin(); it != lru.end(); ++it) {
            if (it->cache_key != cache_key) continue;
            if (offset >= it->offset && offset <= it->offset + it->data.size() &&
                len <= (it->offset + it->data.size()) - offset) {
                size_t rel = static_cast<size_t>(offset - it->offset);
                out.assign(it->data.begin() + static_cast<ptrdiff_t>(rel),
                           it->data.begin() + static_cast<ptrdiff_t>(rel + len));
                lru.splice(lru.begin(), lru, it);
                return true;
            }
        }
        return false;
    }

    void store_range(const std::string& cache_key, const std::string& cache_scope, uint64_t offset, const std::vector<uint8_t>& data) {
        if (data.empty() || data.size() > kMaxBytes / 2) return;
        std::lock_guard<std::mutex> lk(mu);
        while ((total_bytes + data.size() > kMaxBytes || lru.size() >= kMaxRangeEntries) && !lru.empty()) {
            total_bytes -= lru.back().data.size();
            lru.pop_back();
        }
        total_bytes += data.size();
        lru.push_front(CachedRangeEntry{cache_key, cache_scope, offset, data});
    }

    void clear_scope(std::string_view scope) {
        if (scope.empty()) return;
        std::lock_guard<std::mutex> lk(mu);
        for (auto it = lru.begin(); it != lru.end(); ) {
            if (it->cache_scope == scope) {
                total_bytes -= it->data.size();
                it = lru.erase(it);
            } else {
                ++it;
            }
        }
        std::string pfx = std::string(scope) + "|";
        for (auto it = file_sizes.begin(); it != file_sizes.end(); ) {
            if (it->first.rfind(pfx, 0) == 0) {
                size_lru.erase(it->second.second);
                it = file_sizes.erase(it);
            } else {
                ++it;
            }
        }
    }

    [[maybe_unused]] void clear() {
        std::lock_guard<std::mutex> lk(mu);
        lru.clear();
        size_lru.clear();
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

constexpr size_t kMaxHttpHeaderBytes = 256ULL * 1024ULL;

size_t curl_header_str_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    if (size != 0 && nmemb > kMaxHttpHeaderBytes / size) return 0;
    size_t n = size * nmemb;
    auto* s = static_cast<std::string*>(userdata);
    if (n > kMaxHttpHeaderBytes || s->size() > kMaxHttpHeaderBytes - n) {
        return 0; // abort transfer cleanly via CURLE_WRITE_ERROR
    }
    s->append(ptr, n);
    return n;
}
#endif

// Strict RFC 9110/9112 HTTP response headers parser (from socket or curl -i)
void parse_headers_block(
    std::string_view hdr_block,
    int& status,
    int64_t& content_length,
    int64_t& total_size,
    std::string& location,
    bool& chunked,
    bool& conn_close,
    std::map<std::string, std::string>* all_headers = nullptr) {
    constexpr size_t kMaxHeaders = 256;
    constexpr size_t kMaxBlockBytes = 256ULL * 1024ULL;
    if (hdr_block.size() > kMaxBlockBytes) {
        throw std::runtime_error("HTTP response headers exceed 256 KiB limit");
    }

    status = 0;
    content_length = -1;
    total_size = -1;
    location.clear();
    chunked = false;
    conn_close = false;
    if (all_headers) all_headers->clear();

    size_t pos = 0;
    bool first = true;
    size_t header_count = 0;
    bool saw_content_length = false;

    while (pos < hdr_block.size()) {
        size_t eol = hdr_block.find('\n', pos);
        std::string_view line = (eol == std::string_view::npos) ? hdr_block.substr(pos) : hdr_block.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        pos = (eol == std::string_view::npos) ? hdr_block.size() : (eol + 1);
        if (line.empty()) continue;

        if (first) {
            first = false;
            if (line.size() < 12 || line.substr(0, 7) != "HTTP/1." ||
                (line[7] != '0' && line[7] != '1') || line[8] != ' ') {
                throw std::runtime_error("Malformed HTTP response status line");
            }
            if (line[9] < '1' || line[9] > '5' ||
                line[10] < '0' || line[10] > '9' ||
                line[11] < '0' || line[11] > '9' ||
                (line.size() > 12 && line[12] != ' ')) {
                throw std::runtime_error("Malformed HTTP response status code");
            }
            status = (line[9] - '0') * 100 + (line[10] - '0') * 10 + (line[11] - '0');
            if (line[7] == '0') conn_close = true; // HTTP/1.0 defaults to close
            continue;
        }
        if (++header_count > kMaxHeaders) {
            throw std::runtime_error("HTTP response exceeds maximum header count (256)");
        }
        size_t col = line.find(':');
        if (col == std::string_view::npos || col == 0) {
            throw std::runtime_error("Malformed HTTP response header line");
        }
        std::string_view raw_key = line.substr(0, col);
        for (unsigned char c : raw_key) {
            if (c <= 0x20U || c >= 0x7FU) {
                throw std::runtime_error("Invalid whitespace or control character in HTTP response header name");
            }
        }
        std::string key = to_lower(raw_key);
        std::string val = trim_http_ws(line.substr(col + 1));
        if (all_headers) (*all_headers)[key] = val;
        if (key == "content-length") {
            // Strict RFC 9110 Content-Length validation: reject non-digits, negative, overflow, or conflicts
            size_t p = 0;
            while (p <= val.size()) {
                size_t comma = val.find(',', p);
                std::string part = trim_http_ws(
                    comma == std::string::npos ? std::string_view(val).substr(p) : std::string_view(val).substr(p, comma - p));
                uint64_t parsed = 0;
                if (!parse_strict_uint64_dec(part, parsed) ||
                    parsed > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                    throw std::runtime_error("Invalid HTTP Content-Length header");
                }
                int64_t cl = static_cast<int64_t>(parsed);
                if (saw_content_length && content_length != cl) {
                    throw std::runtime_error("Conflicting duplicate HTTP Content-Length headers");
                }
                saw_content_length = true;
                content_length = cl;
                if (comma == std::string::npos) break;
                p = comma + 1;
            }
        } else if (key == "content-range") {
            // e.g. "bytes 0-1023/1048576"
            size_t sl = val.find('/');
            if (sl != std::string::npos && sl + 1 < val.size() && val[sl + 1] != '*') {
                uint64_t parsed_tot = 0;
                std::string tot_s = trim_http_ws(std::string_view(val).substr(sl + 1));
                if (!parse_strict_uint64_dec(tot_s, parsed_tot) ||
                    parsed_tot > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                    throw std::runtime_error("Invalid HTTP Content-Range total length");
                }
                total_size = static_cast<int64_t>(parsed_tot);
            }
        } else if (key == "location") {
            location = val;
        } else if (key == "transfer-encoding") {
            if (to_lower(val).contains("chunked")) chunked = true;
        } else if (key == "connection") {
            std::string lo_v = to_lower(val);
            if (lo_v.contains("close")) conn_close = true;
            else if (lo_v.contains("keep-alive")) conn_close = false;
        }
    }
    if (first) {
        throw std::runtime_error("Empty HTTP response header block");
    }
    if (chunked && saw_content_length) {
        // RFC 9112 §6.3: Transfer-Encoding overrides Content-Length; close connection to prevent smuggling
        content_length = -1;
        conn_close = true;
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

bool recv_line_crlf(int fd, std::string& carry, std::string& out_line, size_t max_line_bytes = 65536) {
    size_t search_from = 0;
    for (;;) {
        size_t p = carry.find("\r\n", search_from);
        if (p != std::string::npos) {
            if (p > max_line_bytes) return false;
            out_line = carry.substr(0, p);
            carry.erase(0, p + 2);
            return true;
        }
        if (carry.size() > max_line_bytes) return false;
        search_from = (!carry.empty()) ? (carry.size() - 1) : 0;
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
    std::string low = to_lower(path.substr(0, std::min<size_t>(path.size(), 14)));
    return low.rfind("http://", 0) == 0 ||
           low.rfind("https://", 0) == 0 ||
           low.rfind("s3://", 0) == 0 ||
           low.rfind("r2://", 0) == 0 ||
           low.rfind("gs://", 0) == 0 ||
           low.rfind("hf://", 0) == 0 ||
           low.rfind("rest+http://", 0) == 0 ||
           low.rfind("rest+https://", 0) == 0;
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

std::string redact_url_for_error(std::string_view url) {
    return redact_url_for_error_impl(url);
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
    std::string_view amz_date_override,
    std::string_view payload_sha256_override,
    const std::vector<std::pair<std::string, std::string>>& extra_signed_headers) {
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
    std::string payload_hash = payload_sha256_override.empty()
                                   ? std::string(kEmptyPayloadHash)
                                   : std::string(payload_sha256_override);

    std::vector<std::pair<std::string, std::string>> signed_kv;
    signed_kv.emplace_back("host", std::string(host_header));
    if (!range_header.empty()) signed_kv.emplace_back("range", std::string(range_header));
    signed_kv.emplace_back("x-amz-content-sha256", payload_hash);
    signed_kv.emplace_back("x-amz-date", amz_date);
    if (!session_token.empty()) signed_kv.emplace_back("x-amz-security-token", std::string(session_token));
    for (const auto& kv : extra_signed_headers) {
        std::string lk = to_lower(kv.first);
        if (lk == "host" || lk == "range" || lk == "x-amz-content-sha256" ||
            lk == "x-amz-date" || lk == "x-amz-security-token" || lk == "authorization") {
            continue;
        }
        signed_kv.emplace_back(std::move(lk), kv.second);
    }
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
    canon_req += payload_hash;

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
    out.emplace_back("x-amz-content-sha256", payload_hash);
    if (!session_token.empty()) out.emplace_back("x-amz-security-token", std::string(session_token));
    out.emplace_back("Authorization", auth);
    return out;
}

void http_clear_global_cache() {
    global_http_cache().clear();
}

void http_clear_cache_scope(std::string_view cache_scope) {
    global_http_cache().clear_scope(cache_scope);
}

std::string http_context_fingerprint(const HttpSessionContext& ctx) {
    std::string raw;
    raw.reserve(256);
    append_len_prefixed(raw, ctx.cache_scope);
    append_len_prefixed(raw, ctx.verify_ssl ? "1" : "0");
    append_len_prefixed(raw, ctx.block_private_ips ? "1" : "0");
    append_len_prefixed(raw, ctx.allow_local_io ? "1" : "0");
    append_len_prefixed(raw, ctx.ca_bundle);
    std::vector<const HttpSecret*> sorted;
    sorted.reserve(ctx.secrets.size());
    for (const auto& s : ctx.secrets) sorted.push_back(&s);
    std::sort(sorted.begin(), sorted.end(), [](const HttpSecret* a, const HttpSecret* b) {
        if (a->name != b->name) return a->name < b->name;
        if (a->type != b->type) return a->type < b->type;
        return a->scope < b->scope;
    });
    for (const HttpSecret* s : sorted) {
        append_len_prefixed(raw, s->name);
        append_len_prefixed(raw, s->type);
        append_len_prefixed(raw, s->key_id);
        append_len_prefixed(raw, s->secret);
        append_len_prefixed(raw, s->session_token);
        append_len_prefixed(raw, s->region);
        append_len_prefixed(raw, s->endpoint);
        append_len_prefixed(raw, s->url_style);
        append_len_prefixed(raw, s->scope);
        append_len_prefixed(raw, s->use_ssl ? "1" : "0");
    }
    return sha256_hex(raw);
}

ResolvedRemoteTarget resolve_remote_target(
    const std::string& raw_url,
    const HttpSessionContext& ctx) {
    reject_http_target_chars(raw_url, "remote URL");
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

    // Pick best matching secret (longest delimiter-bounded scope match, or matching type)
    auto scope_matches_url = [&](std::string_view url_low, const std::string& raw_scope) -> bool {
        std::string sc = to_lower(raw_scope);
        if (sc.empty() || url_low.size() < sc.size()) return false;
        if (url_low.substr(0, sc.size()) != sc) return false;
        if (url_low.size() == sc.size()) return true;
        if (sc.back() == '/') return true;
        char next_ch = url_low[sc.size()];
        return next_ch == '/' || next_ch == '?' || next_ch == '#';
    };
    auto find_secret = [&](const std::string& want_type, bool require_scope = false) -> const HttpSecret* {
        const HttpSecret* best = nullptr;
        size_t best_scope = 0;
        for (const auto& s : ctx.secrets) {
            std::string st = to_lower(s.type);
            if (!want_type.empty() && st != want_type && !(want_type == "r2" && st == "s3")) continue;
            if (!s.scope.empty()) {
                if (!scope_matches_url(low, s.scope)) continue;
                if (s.scope.size() >= best_scope) {
                    best = &s;
                    best_scope = s.scope.size();
                }
            } else if (!require_scope && !best) {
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
        } else if (const HttpSecret* rsec = find_secret("iceberg_rest", /*require_scope=*/true)) {
            if (!rsec->secret.empty()) tgt.bearer_token = rsec->secret;
        }
        return tgt;
    }

    if (low.rfind("gs://", 0) == 0) {
        std::string rest = raw_url.substr(5);
        size_t sl = rest.find('/');
        if (sl == std::string::npos || sl == 0 || sl + 1 >= rest.size()) {
            throw std::runtime_error("Invalid GCS URL (expected gs://bucket/key): " + redact_url_for_error(raw_url));
        }
        std::string bucket = rest.substr(0, sl);
        std::string key = rest.substr(sl + 1);

        const HttpSecret* sec = find_secret("gcs");
        if (!sec) sec = find_secret("gs");
        if (!sec) sec = find_secret("s3");
        std::string key_id = (sec && !sec->key_id.empty()) ? sec->key_id : env_or_empty("GCS_ACCESS_KEY_ID");
        std::string secret = (sec && !sec->secret.empty()) ? sec->secret : env_or_empty("GCS_SECRET_ACCESS_KEY");
        std::string bearer = env_or_empty("GOOGLE_ACCESS_TOKEN");
        if (sec && sec->key_id.empty() && !sec->secret.empty()) {
            bearer = sec->secret;
            secret.clear();
        }
        std::string region = (sec && !sec->region.empty()) ? sec->region : "auto";
        std::string endpoint = (sec && !sec->endpoint.empty()) ? sec->endpoint : env_or_empty("GCS_ENDPOINT");
        std::string url_style = (sec && !sec->url_style.empty()) ? to_lower(sec->url_style) : "path";
        bool use_ssl = sec ? sec->use_ssl : (to_lower(env_or_empty("GCS_USE_SSL")) != "false");

        std::string ep_scheme = use_ssl ? "https" : "http";
        std::string ep_host = endpoint;
        if (ep_host.rfind("https://", 0) == 0) { ep_scheme = "https"; ep_host = ep_host.substr(8); }
        else if (ep_host.rfind("http://", 0) == 0) { ep_scheme = "http"; ep_host = ep_host.substr(7); }
        while (!ep_host.empty() && ep_host.back() == '/') ep_host.pop_back();
        if (ep_host.empty()) ep_host = "storage.googleapis.com";

        if (url_style == "vhost") {
            tgt.url = ep_scheme + "://" + bucket + "." + ep_host + "/" + key;
        } else {
            tgt.url = ep_scheme + "://" + ep_host + "/" + bucket + "/" + key;
        }
        if (!parse_http_url_parts(tgt.url, tgt.scheme, tgt.host, tgt.port, tgt.host_header, tgt.path, tgt.query)) {
            throw std::runtime_error("Invalid resolved GCS URL: " + redact_url_for_error(tgt.url));
        }
        if (!key_id.empty() && !secret.empty()) {
            tgt.use_sigv4 = true;
            tgt.s3_region = region;
            tgt.s3_service = "s3";
            tgt.access_key = key_id;
            tgt.secret_key = secret;
        } else if (!bearer.empty()) {
            tgt.bearer_token = bearer;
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
    sock_read_carry_.clear();
    sock_port_ = 0;
}

void RemoteRangeReader::close() {
    close_http_socket();
    cache_key_.clear();
    file_size_ = 0;
}

bool RemoteRangeReader::ensure_http_socket(const std::string& host, uint16_t port) {
    if (sock_fd_ >= 0 && sock_host_ == host && sock_port_ == port) return true;
    close_http_socket();

    // Resolve and validate ALL IPs before connecting, then connect directly to the validated sockaddr
    // (blocks private/loopback/IMDS SSRF and prevents DNS rebinding between check and connect).
    auto ips = resolve_and_validate_host(host, port, ctx_.block_private_ips);

    int fd = -1;
    for (const auto& ip : ips) {
        int sock_type = ip.socktype;
#ifdef SOCK_CLOEXEC
        sock_type |= SOCK_CLOEXEC;
#endif
        fd = ::socket(ip.family, sock_type, ip.protocol);
        if (fd < 0) continue;
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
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
        if (::connect(fd, reinterpret_cast<const struct sockaddr*>(&ip.addr), ip.addrlen) == 0) break;
        ::close(fd);
        fd = -1;
    }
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
    reject_http_target_chars(method, "HTTP method");
    reject_http_target_chars(tgt.host_header, "HTTP Host header");
    reject_http_target_chars(tgt.path, "HTTP request path");
    reject_http_target_chars(tgt.query, "HTTP request query");
    reject_http_ctl(range_hdr, "HTTP Range header");
    reject_http_ctl(tgt.bearer_token, "HTTP bearer token");

    constexpr size_t kMaxHttpHeaders = 256ULL * 1024ULL;
    constexpr int kMaxInterimResponses = 4;
    constexpr size_t kMaxTrailerLines = 64;
    constexpr size_t kMaxHttpBody = 512ULL * 1024ULL * 1024ULL;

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
            for (const auto& kv : sh) {
                reject_http_header_name(kv.first, "HTTP header");
                reject_http_ctl(kv.second, "HTTP header value");
                req << kv.first << ": " << kv.second << "\r\n";
            }
        }
        req << "\r\n";
        std::string req_str = req.str();
        if (!send_all(sock_fd_, req_str.data(), req_str.size())) {
            close_http_socket();
            if (attempt == 0) continue;
            throw std::runtime_error("HTTP send failed: " + redact_url_for_error(tgt.url));
        }

        // Read header block(s) up to \r\n\r\n (skipping up to 4 interim 1xx responses)
        std::string raw = std::move(sock_read_carry_);
        sock_read_carry_.clear();
        HttpReply rep;
        bool chunked = false;
        char buf[8192];
        int interim_count = 0;
        for (;;) {
            size_t search_from = 0;
            size_t hdr_end = raw.find("\r\n\r\n");
            while (hdr_end == std::string::npos) {
                if (raw.size() > kMaxHttpHeaders) {
                    close_http_socket();
                    throw std::runtime_error("HTTP response headers exceed 256 KiB limit: " + redact_url_for_error(tgt.url));
                }
                search_from = (raw.size() >= 3) ? (raw.size() - 3) : 0;
                ssize_t n = ::recv(sock_fd_, buf, sizeof(buf), 0);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (n == 0) break;
                raw.append(buf, static_cast<size_t>(n));
                hdr_end = raw.find("\r\n\r\n", search_from);
            }
            if (hdr_end == std::string::npos) {
                close_http_socket();
                if (attempt == 0 && raw.empty()) {
                    rep.status = -1;
                    break;
                }
                throw std::runtime_error("HTTP truncated response headers: " + redact_url_for_error(tgt.url));
            }
            try {
                parse_headers_block(std::string_view(raw.data(), hdr_end),
                                    rep.status, rep.content_length, rep.total_size,
                                    rep.location, chunked, rep.connection_close);
            } catch (...) {
                close_http_socket();
                throw;
            }
            raw.erase(0, hdr_end + 4);
            if (rep.status >= 100 && rep.status < 200 && rep.status != 101) {
                if (++interim_count > kMaxInterimResponses) {
                    close_http_socket();
                    throw std::runtime_error("Too many HTTP 1xx interim responses: " + redact_url_for_error(tgt.url));
                }
                continue;
            }
            break;
        }
        if (rep.status < 0) continue;

        std::string carry = std::move(raw);
        bool no_body_response = (method == "HEAD" || rep.status == 204 || rep.status == 304 ||
                                 (rep.status >= 100 && rep.status < 200));
        if (!no_body_response) {
            if (chunked) {
                for (;;) {
                    std::string sz_line;
                    if (!recv_line_crlf(sock_fd_, carry, sz_line)) {
                        close_http_socket();
                        throw std::runtime_error("HTTP chunked size line EOF or too long: " + redact_url_for_error(tgt.url));
                    }
                    size_t semi = sz_line.find(';');
                    if (semi != std::string::npos) sz_line.resize(semi);
                    size_t csz = 0;
                    if (!parse_strict_hex_size(sz_line, csz)) {
                        close_http_socket();
                        throw std::runtime_error("Malformed HTTP chunk size: " + redact_url_for_error(tgt.url));
                    }
                    if (csz == 0) {
                        // Consume optional trailing headers up to terminating CRLF (capped)
                        size_t trailer_lines = 0;
                        for (;;) {
                            std::string trailer;
                            if (!recv_line_crlf(sock_fd_, carry, trailer)) {
                                close_http_socket();
                                throw std::runtime_error("HTTP chunked trailer EOF or too long: " + redact_url_for_error(tgt.url));
                            }
                            if (trailer.empty()) break;
                            if (++trailer_lines > kMaxTrailerLines) {
                                close_http_socket();
                                throw std::runtime_error("HTTP chunked response exceeds max trailer headers (64): " + redact_url_for_error(tgt.url));
                            }
                        }
                        break;
                    }
                    if (csz > kMaxHttpBody || rep.body.size() > kMaxHttpBody - csz) {
                        close_http_socket();
                        throw std::runtime_error("HTTP response exceeds 512 MiB limit: " + redact_url_for_error(tgt.url));
                    }
                    while (carry.size() < csz + 2) {
                        ssize_t n = ::recv(sock_fd_, buf, sizeof(buf), 0);
                        if (n < 0) {
                            if (errno == EINTR) continue;
                            close_http_socket();
                            throw std::runtime_error("HTTP chunk body read failed");
                        }
                        if (n == 0) {
                            close_http_socket();
                            throw std::runtime_error("HTTP chunk body EOF");
                        }
                        carry.append(buf, static_cast<size_t>(n));
                    }
                    if (carry[csz] != '\r' || carry[csz + 1] != '\n') {
                        close_http_socket();
                        throw std::runtime_error("Malformed HTTP chunk terminator (expected CRLF): " + redact_url_for_error(tgt.url));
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
                    carry.erase(0, take);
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
                carry.clear();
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
        if (rep.connection_close) {
            close_http_socket();
        } else if (!carry.empty()) {
            sock_read_carry_ = std::move(carry);
        }
        return rep;
    }
    throw std::runtime_error("HTTP request failed after retry: " + redact_url_for_error(tgt.url));
}

RemoteRangeReader::HttpReply RemoteRangeReader::execute_https_raw(
    const ResolvedRemoteTarget& tgt,
    const std::string& method,
    const std::string& range_hdr) {
    reject_http_target_chars(tgt.url, "HTTPS URL");
    // Resolve and validate ALL destination IPs BEFORE invoking libcurl or curl subprocess,
    // and pin the resolved IP(s) via CURLOPT_RESOLVE / --resolve to prevent DNS rebinding.
    auto validated_ips = resolve_and_validate_host(tgt.host, tgt.port, ctx_.block_private_ips);
    std::string resolve_entry = build_curl_resolve_entry(tgt.host, tgt.port, validated_ips);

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
    for (const auto& kv : headers) {
        reject_http_header_name(kv.first, "HTTP header");
        reject_http_ctl(kv.second, "HTTP header value");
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
            constexpr int kOptMaxRedirs = 68;
            constexpr int kOptSslVerifyPeer = 64;
            constexpr int kOptSslVerifyHost = 81;
            constexpr int kOptCaInfo = 10065;
            constexpr int kOptHttpVersion = 84;
            constexpr int kOptNoSignal = 99;
            constexpr int kOptTimeout = 13;
            constexpr int kOptConnectTimeout = 78;
            constexpr int kOptProtocols = 181;
            constexpr int kOptRedirProtocols = 182;
            constexpr int kOptResolve = 10203;
            constexpr long kProtoHttpsOnly = 2L; // CURLPROTO_HTTPS
            constexpr int kInfoResponseCode = 0x200002;

            HttpReply rep;
            std::string hdr_acc;
            void* slist = nullptr;
            void* resolve_slist = nullptr;
            for (const auto& kv : headers) {
                std::string line = kv.first + ": " + kv.second;
                slist = curl.slist_append(slist, line.c_str());
            }
            if (!resolve_entry.empty()) {
                resolve_slist = curl.slist_append(resolve_slist, resolve_entry.c_str());
            }

            curl.easy_setopt(ch, kOptUrl, tgt.url.c_str());
            if (slist) curl.easy_setopt(ch, kOptHttpHeader, slist);
            if (resolve_slist) curl.easy_setopt(ch, kOptResolve, resolve_slist);
            curl.easy_setopt(ch, kOptWriteFunction, curl_write_vec_cb);
            curl.easy_setopt(ch, kOptWriteData, &rep.body);
            curl.easy_setopt(ch, kOptHeaderFunction, curl_header_str_cb);
            curl.easy_setopt(ch, kOptHeaderData, &hdr_acc);
            // Redirects handled explicitly by execute_request() so every hop is SSRF/downgrade validated
            curl.easy_setopt(ch, kOptFollowLocation, 0L);
            curl.easy_setopt(ch, kOptMaxRedirs, 0L);
            curl.easy_setopt(ch, kOptProtocols, kProtoHttpsOnly);
            curl.easy_setopt(ch, kOptRedirProtocols, kProtoHttpsOnly);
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
            if (resolve_slist) curl.slist_free_all(resolve_slist);
            if (slist) curl.slist_free_all(slist);
            curl.easy_cleanup(ch);
            if (rc != 0) {
                throw std::runtime_error("libcurl HTTPS request failed (code " + std::to_string(rc) + "): " + redact_url_for_error(tgt.url));
            }
            // Parse last header block (skipping any 1xx interim blocks)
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

    // Zero-link-dependency posix_spawn /usr/bin/curl transport (used in standalone FTLC CLI).
    // -q MUST be first to disable ~/.curlrc; -g disables URL globbing; --max-redirs 0 disables redirects
    // so execute_request() validates every redirect hop against SSRF and HTTPS->HTTP downgrades.
    const char* curl_bin = (::access("/usr/bin/curl", X_OK) == 0) ? "/usr/bin/curl" : "curl";
    std::vector<std::string> cmd = {
        curl_bin, "-q", "-g", "--http1.1", "-sS", "-i",
        "--max-redirs", "0",
        "--proto", "=https", "--proto-redir", "=https",
        "--connect-timeout", "15", "--max-time", "60",
        "-K", "-"
    };
    if (!resolve_entry.empty()) {
        cmd.push_back("--resolve");
        cmd.push_back(resolve_entry);
    }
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
        curl_cfg += "header = \"";
        append_cfg_escaped(kv.first);
        curl_cfg += ": ";
        append_cfg_escaped(kv.second);
        curl_cfg += "\"\n";
    }

    // Use AF_UNIX socketpair for stdin so send_all(..., MSG_NOSIGNAL / SO_NOSIGPIPE) never triggers SIGPIPE
    int p_in[2];
    int p_out[2];
    int sp_type = SOCK_STREAM;
#ifdef SOCK_CLOEXEC
    sp_type |= SOCK_CLOEXEC;
#endif
    if (::socketpair(AF_UNIX, sp_type, 0, p_in) != 0) throw std::runtime_error("socketpair(in) failed for curl");
    ::fcntl(p_in[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(p_in[1], F_SETFD, FD_CLOEXEC);
#if defined(__linux__)
    if (::pipe2(p_out, O_CLOEXEC) != 0) { ::close(p_in[0]); ::close(p_in[1]); throw std::runtime_error("pipe2(out) failed for curl"); }
#else
    if (::pipe(p_out) != 0) { ::close(p_in[0]); ::close(p_in[1]); throw std::runtime_error("pipe(out) failed for curl"); }
    ::fcntl(p_out[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(p_out[1], F_SETFD, FD_CLOEXEC);
#endif
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        ::setsockopt(p_in[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, p_in[0], 0);
    posix_spawn_file_actions_adddup2(&actions, p_out[1], 1);
    if (p_in[0] != 0) posix_spawn_file_actions_addclose(&actions, p_in[0]);
    if (p_in[1] != 0 && p_in[1] != 1) posix_spawn_file_actions_addclose(&actions, p_in[1]);
    if (p_out[0] != 0 && p_out[0] != 1) posix_spawn_file_actions_addclose(&actions, p_out[0]);
    if (p_out[1] != 1) posix_spawn_file_actions_addclose(&actions, p_out[1]);

    posix_spawnattr_t attr;
    bool have_attr = (::posix_spawnattr_init(&attr) == 0);
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    if (have_attr) {
        ::posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
        if (::fcntl(STDERR_FILENO, F_GETFD) != -1) {
            posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO);
        } else {
            posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        }
    }
#endif

    std::vector<char*> argv;
    argv.reserve(cmd.size() + 1);
    for (auto& a : cmd) argv.push_back(a.data());
    argv.push_back(nullptr);

    pid_t pid = -1;
    int rc = ::posix_spawnp(&pid, cmd[0].c_str(), &actions, have_attr ? &attr : nullptr, argv.data(), environ);
    if (have_attr) ::posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    ::close(p_in[0]);
    ::close(p_out[1]);
    if (rc != 0) {
        ::close(p_in[1]);
        ::close(p_out[0]);
        throw std::runtime_error("posix_spawnp(curl) failed: " + std::string(std::strerror(rc)));
    }
    if (!curl_cfg.empty()) {
        (void)send_all(p_in[1], curl_cfg.data(), curl_cfg.size());
    }
    ::shutdown(p_in[1], SHUT_WR);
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
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (truncated) {
        throw std::runtime_error("HTTPS response exceeds 512 MiB limit for: " + redact_url_for_error(tgt.url));
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        throw std::runtime_error("curl HTTPS fetch failed for: " + redact_url_for_error(tgt.url));
    }

    // Parse header block(s) (skipping up to 4 interim 1xx blocks)
    size_t pos = 0;
    HttpReply rep;
    int interim_blocks = 0;
    for (;;) {
        std::string_view rem(reinterpret_cast<const char*>(raw.data() + pos), raw.size() - pos);
        size_t sep = rem.find("\r\n\r\n");
        size_t sep_len = 4;
        if (sep == std::string_view::npos) {
            sep = rem.find("\n\n");
            sep_len = 2;
        }
        if (sep == std::string_view::npos) {
            throw std::runtime_error("Malformed HTTPS response headers from curl: " + redact_url_for_error(tgt.url));
        }
        bool chunked = false;
        parse_headers_block(rem.substr(0, sep), rep.status, rep.content_length, rep.total_size,
                            rep.location, chunked, rep.connection_close);
        pos += sep + sep_len;
        if (rep.status >= 100 && rep.status < 200 && rep.status != 101 && pos < raw.size()) {
            if (++interim_blocks > 4) {
                throw std::runtime_error("Too many HTTP 1xx interim responses: " + redact_url_for_error(tgt.url));
            }
            continue;
        }
        break;
    }
    if (method != "HEAD" && rep.status != 204 && rep.status != 304 && pos < raw.size()) {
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
        if ((rep.status == 301 || rep.status == 302 || rep.status == 303 || rep.status == 307 || rep.status == 308) &&
            !rep.location.empty()) {
            reject_http_target_chars(rep.location, "HTTP redirect Location");
            ResolvedRemoteTarget next_t = cur;
            next_t.use_sigv4 = false; // never leak SigV4 across redirects

            // Detect explicit RFC 3986 scheme prefix ([A-Za-z][A-Za-z0-9+.-]*:)
            bool has_scheme = false;
            std::string loc_scheme;
            if (!rep.location.empty() && std::isalpha(static_cast<unsigned char>(rep.location[0]))) {
                size_t si = 1;
                while (si < rep.location.size()) {
                    unsigned char ch = static_cast<unsigned char>(rep.location[si]);
                    if (std::isalnum(ch) || ch == '+' || ch == '-' || ch == '.') { ++si; continue; }
                    if (ch == ':') {
                        has_scheme = true;
                        loc_scheme = to_lower(std::string_view(rep.location).substr(0, si));
                    }
                    break;
                }
            }
            if (has_scheme) {
                if (loc_scheme != "http" && loc_scheme != "https") {
                    throw std::runtime_error("Blocked non-HTTP(S) redirect scheme: " + loc_scheme);
                }
                if (rep.location.size() < loc_scheme.size() + 3 ||
                    rep.location.compare(loc_scheme.size(), 3, "://") != 0) {
                    throw std::runtime_error("Invalid HTTP redirect Location: " + redact_url_for_error(rep.location));
                }
                next_t.url = rep.location;
            } else if (rep.location.rfind("//", 0) == 0) {
                next_t.url = cur.scheme + ":" + rep.location;
            } else if (rep.location[0] == '/') {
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
            // ALWAYS block insecure HTTPS -> HTTP redirect downgrade
            if (cur.scheme == "https" && next_t.scheme != "https") {
                throw std::runtime_error("Blocked insecure HTTPS-to-" + next_t.scheme + " redirect downgrade");
            }
            if (next_t.host != cur.host || next_t.port != cur.port || next_t.scheme != cur.scheme) {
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
    cache_key_ = compute_target_cache_key(target_, ctx_);

    if (ctx_.enable_cache) {
        uint64_t cached_sz = 0;
        if (global_http_cache().lookup_size(cache_key_, cached_sz)) {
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
    if (ctx_.enable_cache) global_http_cache().store_size(cache_key_, file_size_);
}

void RemoteRangeReader::read_range(uint64_t offset, size_t length, std::vector<uint8_t>& out) {
    out.clear();
    if (length == 0) return;
    if (offset >= file_size_) {
        throw std::runtime_error("Remote read_range out of bounds: " + redact_url_for_error(target_.url));
    }
    size_t clamped = static_cast<size_t>(std::min<uint64_t>(length, file_size_ - offset));

    if (ctx_.enable_cache && global_http_cache().lookup_range(cache_key_, offset, clamped, out)) {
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

    if (ctx_.enable_cache) global_http_cache().store_range(cache_key_, ctx_.cache_scope, offset, out);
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

namespace {

HttpResponse execute_http_generic_once(
    const ResolvedRemoteTarget& tgt,
    const std::string& method,
    const std::vector<std::pair<std::string, std::string>>& extra_headers,
    std::string_view body,
    const HttpSessionContext& ctx) {
    reject_http_target_chars(method, "HTTP method");
    reject_http_target_chars(tgt.host_header, "HTTP Host header");
    reject_http_target_chars(tgt.path, "HTTP request path");
    reject_http_target_chars(tgt.query, "HTTP request query");
    reject_http_ctl(tgt.bearer_token, "HTTP bearer token");

    std::vector<std::pair<std::string, std::string>> headers = extra_headers;
    std::string range_hdr;
    bool has_auth = false;
    bool has_ct = false;
    for (const auto& kv : headers) {
        reject_http_header_name(kv.first, "HTTP header");
        reject_http_ctl(kv.second, "HTTP header value");
        std::string lk = to_lower(kv.first);
        if (lk == "range") range_hdr = kv.second;
        if (lk == "authorization") has_auth = true;
        if (lk == "content-type") has_ct = true;
    }
    if (!has_auth && !tgt.bearer_token.empty()) {
        headers.emplace_back("Authorization", "Bearer " + tgt.bearer_token);
    }
    if (tgt.use_sigv4) {
        std::string p_sha = sha256_hex(body);
        std::vector<std::pair<std::string, std::string>> extra_amz;
        for (const auto& kv : headers) {
            std::string lk = to_lower(kv.first);
            if (lk.rfind("x-amz-", 0) == 0) extra_amz.push_back(kv);
        }
        auto sh = aws_sigv4_sign_headers(method, tgt.host_header, tgt.path, tgt.query,
                                         tgt.s3_region, tgt.s3_service,
                                         tgt.access_key, tgt.secret_key, tgt.session_token,
                                         range_hdr, "", p_sha, extra_amz);
        for (const auto& kv : sh) {
            reject_http_header_name(kv.first, "HTTP header");
            reject_http_ctl(kv.second, "HTTP header value");
            headers.push_back(kv);
        }
    }
    (void)has_ct;

    auto validated_ips = resolve_and_validate_host(tgt.host, tgt.port, ctx.block_private_ips);

    if (tgt.scheme == "http") {
        int fd = -1;
        for (const auto& ip : validated_ips) {
            int sock_type = ip.socktype;
#ifdef SOCK_CLOEXEC
            sock_type |= SOCK_CLOEXEC;
#endif
            fd = ::socket(ip.family, sock_type, ip.protocol);
            if (fd < 0) continue;
            ::fcntl(fd, F_SETFD, FD_CLOEXEC);
            struct timeval tv{};
            tv.tv_sec = 60;
            tv.tv_usec = 0;
            ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            int one = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
            ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            if (::connect(fd, reinterpret_cast<const struct sockaddr*>(&ip.addr), ip.addrlen) == 0) break;
            ::close(fd);
            fd = -1;
        }
        if (fd < 0) {
            throw std::runtime_error("HTTP connect failed to " + tgt.host + ":" + std::to_string(tgt.port));
        }
        struct FdCloser { int fd; ~FdCloser() { if (fd >= 0) ::close(fd); } } fdc{fd};

        std::ostringstream req;
        std::string req_target = tgt.path;
        if (!tgt.query.empty()) req_target += "?" + tgt.query;
        req << method << " " << req_target << " HTTP/1.1\r\n"
            << "Host: " << tgt.host_header << "\r\n"
            << "User-Agent: WarpDB/" << WARPDB_VERSION << "\r\n"
            << "Connection: close\r\n";
        if (!body.empty() || method == "PUT" || method == "POST") {
            req << "Content-Length: " << body.size() << "\r\n";
        }
        for (const auto& kv : headers) {
            req << kv.first << ": " << kv.second << "\r\n";
        }
        req << "\r\n";
        std::string req_hdr = req.str();
        if (!send_all(fd, req_hdr.data(), req_hdr.size()) ||
            (!body.empty() && !send_all(fd, body.data(), body.size()))) {
            throw std::runtime_error("HTTP " + method + " send failed: " + redact_url_for_error(tgt.url));
        }

        constexpr size_t kMaxHttpHeaders = 256ULL * 1024ULL;
        constexpr size_t kMaxHttpBody = 512ULL * 1024ULL * 1024ULL;
        std::string raw;
        char buf[8192];
        HttpResponse rep;
        int64_t content_length = -1;
        int64_t total_size = -1;
        std::string location;
        bool chunked = false;
        bool conn_close = false;
        int interim_count = 0;
        for (;;) {
            size_t search_from = 0;
            size_t hdr_end = raw.find("\r\n\r\n");
            while (hdr_end == std::string::npos) {
                if (raw.size() > kMaxHttpHeaders) {
                    throw std::runtime_error("HTTP response headers exceed 256 KiB limit: " + redact_url_for_error(tgt.url));
                }
                search_from = (raw.size() >= 3) ? (raw.size() - 3) : 0;
                ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                if (n < 0) { if (errno == EINTR) continue; break; }
                if (n == 0) break;
                raw.append(buf, static_cast<size_t>(n));
                hdr_end = raw.find("\r\n\r\n", search_from);
            }
            if (hdr_end == std::string::npos) {
                throw std::runtime_error("HTTP truncated response headers: " + redact_url_for_error(tgt.url));
            }
            parse_headers_block(std::string_view(raw.data(), hdr_end),
                                rep.status, content_length, total_size,
                                location, chunked, conn_close, &rep.headers);
            raw.erase(0, hdr_end + 4);
            if (rep.status >= 100 && rep.status < 200 && rep.status != 101) {
                if (++interim_count > 4) {
                    throw std::runtime_error("Too many HTTP 1xx interim responses: " + redact_url_for_error(tgt.url));
                }
                continue;
            }
            break;
        }

        std::string carry = std::move(raw);
        bool no_body = (method == "HEAD" || rep.status == 204 || rep.status == 304 || (rep.status >= 100 && rep.status < 200));
        if (!no_body) {
            if (chunked) {
                for (;;) {
                    std::string sz_line;
                    if (!recv_line_crlf(fd, carry, sz_line)) throw std::runtime_error("HTTP chunked size EOF");
                    size_t semi = sz_line.find(';');
                    if (semi != std::string::npos) sz_line.resize(semi);
                    size_t csz = 0;
                    if (!parse_strict_hex_size(sz_line, csz)) throw std::runtime_error("Malformed HTTP chunk size");
                    if (csz == 0) {
                        for (size_t tl = 0; tl < 64; ++tl) {
                            std::string tr;
                            if (!recv_line_crlf(fd, carry, tr) || tr.empty()) break;
                        }
                        break;
                    }
                    if (csz > kMaxHttpBody || rep.body.size() > kMaxHttpBody - csz) {
                        throw std::runtime_error("HTTP response exceeds 512 MiB limit");
                    }
                    while (carry.size() < csz + 2) {
                        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                        if (n < 0) { if (errno == EINTR) continue; throw std::runtime_error("HTTP chunk read failed"); }
                        if (n == 0) throw std::runtime_error("HTTP chunk body EOF");
                        carry.append(buf, static_cast<size_t>(n));
                    }
                    if (carry[csz] != '\r' || carry[csz + 1] != '\n') throw std::runtime_error("Malformed HTTP chunk CRLF");
                    rep.body.insert(rep.body.end(),
                                    reinterpret_cast<const uint8_t*>(carry.data()),
                                    reinterpret_cast<const uint8_t*>(carry.data()) + csz);
                    carry.erase(0, csz + 2);
                }
            } else if (content_length >= 0) {
                size_t want = static_cast<size_t>(content_length);
                if (want > kMaxHttpBody) throw std::runtime_error("HTTP Content-Length exceeds 512 MiB limit");
                rep.body.reserve(want);
                size_t take = std::min(want, carry.size());
                if (take > 0) {
                    rep.body.insert(rep.body.end(),
                                    reinterpret_cast<const uint8_t*>(carry.data()),
                                    reinterpret_cast<const uint8_t*>(carry.data()) + take);
                    carry.erase(0, take);
                }
                if (want > take && !recv_exact_append(fd, rep.body, want - take)) {
                    throw std::runtime_error("HTTP body truncated: " + redact_url_for_error(tgt.url));
                }
            } else {
                rep.body.insert(rep.body.end(),
                                reinterpret_cast<const uint8_t*>(carry.data()),
                                reinterpret_cast<const uint8_t*>(carry.data()) + carry.size());
                for (;;) {
                    ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                    if (n < 0) { if (errno == EINTR) continue; break; }
                    if (n == 0) break;
                    if (static_cast<size_t>(n) > kMaxHttpBody - rep.body.size()) {
                        throw std::runtime_error("HTTP response exceeds 512 MiB limit");
                    }
                    rep.body.insert(rep.body.end(),
                                    reinterpret_cast<const uint8_t*>(buf),
                                    reinterpret_cast<const uint8_t*>(buf) + n);
                }
            }
        }
        return rep;
    }

    // HTTPS via dlopen("libcurl") or zero-link-dep posix_spawn curl
    std::string resolve_entry = build_curl_resolve_entry(tgt.host, tgt.port, validated_ips);
#ifndef __FTLC__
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
            constexpr int kOptCustomRequest = 10036;
            constexpr int kOptPostFields = 10015;
            constexpr int kOptPostFieldSizeLarge = 30120;
            constexpr int kOptFollowLocation = 52;
            constexpr int kOptMaxRedirs = 68;
            constexpr int kOptSslVerifyPeer = 64;
            constexpr int kOptSslVerifyHost = 81;
            constexpr int kOptCaInfo = 10065;
            constexpr int kOptHttpVersion = 84;
            constexpr int kOptNoSignal = 99;
            constexpr int kOptTimeout = 13;
            constexpr int kOptConnectTimeout = 78;
            constexpr int kOptProtocols = 181;
            constexpr int kOptRedirProtocols = 182;
            constexpr int kOptResolve = 10203;
            constexpr long kProtoHttpsOnly = 2L;
            constexpr int kInfoResponseCode = 0x200002;

            HttpResponse rep;
            std::string hdr_acc;
            void* slist = nullptr;
            void* resolve_slist = nullptr;
            slist = curl.slist_append(slist, "Expect:"); // disable Expect: 100-continue stall
            for (const auto& kv : headers) {
                std::string line = kv.first + ": " + kv.second;
                slist = curl.slist_append(slist, line.c_str());
            }
            if (!resolve_entry.empty()) {
                resolve_slist = curl.slist_append(resolve_slist, resolve_entry.c_str());
            }
            curl.easy_setopt(ch, kOptUrl, tgt.url.c_str());
            if (slist) curl.easy_setopt(ch, kOptHttpHeader, slist);
            if (resolve_slist) curl.easy_setopt(ch, kOptResolve, resolve_slist);
            curl.easy_setopt(ch, kOptWriteFunction, curl_write_vec_cb);
            curl.easy_setopt(ch, kOptWriteData, &rep.body);
            curl.easy_setopt(ch, kOptHeaderFunction, curl_header_str_cb);
            curl.easy_setopt(ch, kOptHeaderData, &hdr_acc);
            curl.easy_setopt(ch, kOptFollowLocation, 0L);
            curl.easy_setopt(ch, kOptMaxRedirs, 0L);
            curl.easy_setopt(ch, kOptProtocols, kProtoHttpsOnly);
            curl.easy_setopt(ch, kOptRedirProtocols, kProtoHttpsOnly);
            curl.easy_setopt(ch, kOptHttpVersion, 2L);
            curl.easy_setopt(ch, kOptNoSignal, 1L);
            curl.easy_setopt(ch, kOptConnectTimeout, 15L);
            curl.easy_setopt(ch, kOptTimeout, 120L);
            if (method == "HEAD") {
                curl.easy_setopt(ch, kOptNobody, 1L);
            } else {
                curl.easy_setopt(ch, kOptCustomRequest, method.c_str());
                if (!body.empty() || method == "PUT" || method == "POST") {
                    curl.easy_setopt(ch, kOptPostFields, body.empty() ? "" : body.data());
                    curl.easy_setopt(ch, kOptPostFieldSizeLarge, static_cast<int64_t>(body.size()));
                }
            }
            if (!ctx.verify_ssl) {
                curl.easy_setopt(ch, kOptSslVerifyPeer, 0L);
                curl.easy_setopt(ch, kOptSslVerifyHost, 0L);
            } else if (!ctx.ca_bundle.empty()) {
                curl.easy_setopt(ch, kOptCaInfo, ctx.ca_bundle.c_str());
            }
            int rc = curl.easy_perform(ch);
            long code = 0;
            curl.easy_getinfo(ch, kInfoResponseCode, &code);
            if (resolve_slist) curl.slist_free_all(resolve_slist);
            if (slist) curl.slist_free_all(slist);
            curl.easy_cleanup(ch);
            if (rc != 0) {
                throw std::runtime_error("libcurl HTTPS " + method + " failed (code " + std::to_string(rc) + "): " + redact_url_for_error(tgt.url));
            }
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
            int64_t cl = -1, ts = -1;
            std::string loc;
            bool chkd = false, ccls = false;
            parse_headers_block(final_hdrs, rep.status, cl, ts, loc, chkd, ccls, &rep.headers);
            if (code > 0) rep.status = static_cast<int>(code);
            return rep;
        }
    }
#endif

    // posix_spawn curl fallback (for standalone FTLC CLI builds)
    std::string body_tmp;
    struct TmpUnlink { std::string p; ~TmpUnlink() { if (!p.empty()) ::unlink(p.c_str()); } } body_guard;
    if (!body.empty() || method == "PUT" || method == "POST") {
        std::string tdir = ctx.temp_dir.empty() ? std::string("/tmp") : ctx.temp_dir;
        while (tdir.size() > 1 && tdir.back() == '/') tdir.pop_back();
        std::string tmpl_str = tdir + "/warp_http_body_XXXXXX";
        std::vector<char> tmpl(tmpl_str.begin(), tmpl_str.end());
        tmpl.push_back('\0');
        int bfd = ::mkstemp(tmpl.data());
        if (bfd < 0) throw std::runtime_error("Failed to create temp file for HTTPS body upload");
        body_tmp = tmpl.data();
        body_guard.p = body_tmp;
        size_t off = 0;
        while (off < body.size()) {
            ssize_t n = ::write(bfd, body.data() + off, body.size() - off);
            if (n < 0) { if (errno == EINTR) continue; ::close(bfd); throw std::runtime_error("Failed writing HTTPS body temp file"); }
            off += static_cast<size_t>(n);
        }
        ::close(bfd);
    }

    const char* curl_bin = (::access("/usr/bin/curl", X_OK) == 0) ? "/usr/bin/curl" : "curl";
    std::vector<std::string> cmd = {
        curl_bin, "-q", "-g", "--http1.1", "-sS", "-i",
        "--max-redirs", "0",
        "--proto", "=https", "--proto-redir", "=https",
        "--connect-timeout", "15", "--max-time", "120",
        "-X", method,
        "-K", "-"
    };
    if (!resolve_entry.empty()) { cmd.push_back("--resolve"); cmd.push_back(resolve_entry); }
    if (method == "HEAD") cmd.push_back("-I");
    if (!body_tmp.empty()) { cmd.push_back("--data-binary"); cmd.push_back("@" + body_tmp); }
    if (!ctx.verify_ssl) cmd.push_back("-k");
    else if (!ctx.ca_bundle.empty()) { cmd.push_back("--cacert"); cmd.push_back(ctx.ca_bundle); }
    cmd.push_back("--");
    cmd.push_back(tgt.url);

    std::string curl_cfg = "header = \"Expect:\"\n";
    auto append_cfg_escaped = [&](std::string_view v) {
        for (char c : v) {
            if (c == '\\' || c == '"') curl_cfg.push_back('\\');
            curl_cfg.push_back(c);
        }
    };
    for (const auto& kv : headers) {
        curl_cfg += "header = \"";
        append_cfg_escaped(kv.first);
        curl_cfg += ": ";
        append_cfg_escaped(kv.second);
        curl_cfg += "\"\n";
    }

    int p_in[2], p_out[2];
    int sp_type = SOCK_STREAM;
#ifdef SOCK_CLOEXEC
    sp_type |= SOCK_CLOEXEC;
#endif
    if (::socketpair(AF_UNIX, sp_type, 0, p_in) != 0) throw std::runtime_error("socketpair(in) failed for curl");
    ::fcntl(p_in[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(p_in[1], F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        ::setsockopt(p_in[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif
#if defined(__linux__)
    if (::pipe2(p_out, O_CLOEXEC) != 0) { ::close(p_in[0]); ::close(p_in[1]); throw std::runtime_error("pipe2(out) failed for curl"); }
#else
    if (::pipe(p_out) != 0) { ::close(p_in[0]); ::close(p_in[1]); throw std::runtime_error("pipe(out) failed for curl"); }
    ::fcntl(p_out[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(p_out[1], F_SETFD, FD_CLOEXEC);
#endif
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, p_in[0], 0);
    posix_spawn_file_actions_adddup2(&actions, p_out[1], 1);
    if (p_in[0] != 0) posix_spawn_file_actions_addclose(&actions, p_in[0]);
    if (p_in[1] != 0 && p_in[1] != 1) posix_spawn_file_actions_addclose(&actions, p_in[1]);
    if (p_out[0] != 0 && p_out[0] != 1) posix_spawn_file_actions_addclose(&actions, p_out[0]);
    if (p_out[1] != 1) posix_spawn_file_actions_addclose(&actions, p_out[1]);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
#endif

    std::vector<char*> argv;
    argv.reserve(cmd.size() + 1);
    for (auto& a : cmd) argv.push_back(a.data());
    argv.push_back(nullptr);

    pid_t pid = -1;
    int rc = ::posix_spawnp(&pid, cmd[0].c_str(), &actions, &attr, argv.data(), environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    ::close(p_in[0]);
    ::close(p_out[1]);
    if (rc != 0) {
        ::close(p_in[1]); ::close(p_out[0]);
        throw std::runtime_error("posix_spawnp(curl) failed: " + std::string(std::strerror(rc)));
    }
    if (!curl_cfg.empty()) (void)send_all(p_in[1], curl_cfg.data(), curl_cfg.size());
    ::shutdown(p_in[1], SHUT_WR);
    ::close(p_in[1]);

    constexpr size_t kMaxCurlRawBytes = 512ULL * 1024ULL * 1024ULL + 262144ULL;
    std::vector<uint8_t> raw;
    uint8_t buf[16384];
    bool truncated = false;
    for (;;) {
        ssize_t n = ::read(p_out[0], buf, sizeof(buf));
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) break;
        if (static_cast<size_t>(n) > kMaxCurlRawBytes - raw.size()) { truncated = true; break; }
        raw.insert(raw.end(), buf, buf + n);
    }
    ::close(p_out[0]);
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (truncated) throw std::runtime_error("HTTPS response exceeds 512 MiB limit");
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        throw std::runtime_error("curl HTTPS " + method + " failed for: " + redact_url_for_error(tgt.url));
    }

    size_t pos = 0;
    HttpResponse rep;
    int interim_blocks = 0;
    for (;;) {
        std::string_view rem(reinterpret_cast<const char*>(raw.data() + pos), raw.size() - pos);
        size_t sep = rem.find("\r\n\r\n");
        size_t sep_len = 4;
        if (sep == std::string_view::npos) { sep = rem.find("\n\n"); sep_len = 2; }
        if (sep == std::string_view::npos) throw std::runtime_error("Malformed HTTPS response headers");
        int64_t cl = -1, ts = -1;
        std::string loc;
        bool chkd = false, ccls = false;
        parse_headers_block(rem.substr(0, sep), rep.status, cl, ts, loc, chkd, ccls, &rep.headers);
        pos += sep + sep_len;
        if (rep.status >= 100 && rep.status < 200 && rep.status != 101 && pos < raw.size()) {
            if (++interim_blocks > 4) throw std::runtime_error("Too many HTTP 1xx interim responses");
            continue;
        }
        break;
    }
    if (method != "HEAD" && rep.status != 204 && rep.status != 304 && pos < raw.size()) {
        rep.body.assign(raw.begin() + static_cast<ptrdiff_t>(pos), raw.end());
    }
    return rep;
}

}  // namespace

HttpResponse http_request(
    const std::string& method,
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& extra_headers,
    std::string_view body,
    const HttpSessionContext& ctx,
    bool follow_redirects) {
    ResolvedRemoteTarget cur = resolve_remote_target(url, ctx);
    std::string cur_method = method;
    std::string_view cur_body = body;
    std::vector<std::pair<std::string, std::string>> cur_headers = extra_headers;
    int max_hops = follow_redirects ? 5 : 1;

    for (int hop = 0; hop < max_hops; ++hop) {
        HttpResponse rep = execute_http_generic_once(cur, cur_method, cur_headers, cur_body, ctx);
        if (ctx.stats) {
            ctx.stats->requests += 1;
            ctx.stats->bytes_read += static_cast<int64_t>(rep.body.size());
        }
        if (cur_method == "PUT" || cur_method == "POST" || cur_method == "DELETE") {
            if (!ctx.cache_scope.empty()) http_clear_cache_scope(ctx.cache_scope);
            else http_clear_global_cache();
        }
        auto lit = rep.headers.find("location");
        if (follow_redirects &&
            (rep.status == 301 || rep.status == 302 || rep.status == 303 || rep.status == 307 || rep.status == 308) &&
            lit != rep.headers.end() && !lit->second.empty()) {
            const std::string& loc = lit->second;
            reject_http_target_chars(loc, "HTTP redirect Location");
            ResolvedRemoteTarget next_t = cur;
            next_t.use_sigv4 = false;
            bool has_scheme = false;
            std::string loc_scheme;
            if (!loc.empty() && std::isalpha(static_cast<unsigned char>(loc[0]))) {
                size_t si = 1;
                while (si < loc.size()) {
                    unsigned char ch = static_cast<unsigned char>(loc[si]);
                    if (std::isalnum(ch) || ch == '+' || ch == '-' || ch == '.') { ++si; continue; }
                    if (ch == ':') { has_scheme = true; loc_scheme = to_lower(std::string_view(loc).substr(0, si)); }
                    break;
                }
            }
            if (has_scheme) {
                if (loc_scheme != "http" && loc_scheme != "https") {
                    throw std::runtime_error("Blocked non-HTTP(S) redirect scheme: " + loc_scheme);
                }
                next_t.url = loc;
            } else if (loc.rfind("//", 0) == 0) {
                next_t.url = cur.scheme + ":" + loc;
            } else if (loc[0] == '/') {
                next_t.url = cur.scheme + "://" + cur.host_header + loc;
            } else {
                next_t.url = cur.scheme + "://" + cur.host_header + "/" + loc;
            }
            if (!parse_http_url_parts(next_t.url, next_t.scheme, next_t.host, next_t.port, next_t.host_header, next_t.path, next_t.query)) {
                throw std::runtime_error("Invalid HTTP redirect Location: " + redact_url_for_error(loc));
            }
            if (cur.scheme == "https" && next_t.scheme != "https") {
                throw std::runtime_error("Blocked insecure HTTPS-to-" + next_t.scheme + " redirect downgrade");
            }
            if (next_t.host != cur.host || next_t.port != cur.port || next_t.scheme != cur.scheme) {
                next_t.bearer_token.clear();
                cur_headers.erase(
                    std::remove_if(cur_headers.begin(), cur_headers.end(), [](const auto& kv) {
                        std::string lk = to_lower(kv.first);
                        return lk == "authorization" || lk == "proxy-authorization" || lk == "cookie";
                    }),
                    cur_headers.end());
            }
            if (rep.status == 303 && cur_method != "GET" && cur_method != "HEAD") {
                cur_method = "GET";
                cur_body = "";
            }
            cur = std::move(next_t);
            continue;
        }
        return rep;
    }
    throw std::runtime_error("Too many HTTP redirects for: " + redact_url_for_error(url));
}

void http_put_file(
    const std::string& url,
    const std::string& local_path,
    const std::string& content_type,
    const std::vector<std::pair<std::string, std::string>>& extra_headers,
    const HttpSessionContext& ctx) {
    int fd = ::open(local_path.c_str(), O_RDONLY);
    if (fd < 0) throw std::runtime_error("http_put_file: failed to open local file: " + local_path);
    struct FdClose { int fd; ~FdClose() { if (fd >= 0) ::close(fd); } } fc{fd};
    off_t fsz = ::lseek(fd, 0, SEEK_END);
    if (fsz < 0 || ::lseek(fd, 0, SEEK_SET) < 0) {
        throw std::runtime_error("http_put_file: failed to stat local file: " + local_path);
    }
    size_t total = static_cast<size_t>(fsz);
    std::string low_url = to_lower(url);
    constexpr size_t kMultipartThreshold = 64ULL * 1024ULL * 1024ULL;
    constexpr size_t kPartSize = 16ULL * 1024ULL * 1024ULL;

    if (total > kMultipartThreshold && (low_url.rfind("s3://", 0) == 0 || low_url.rfind("r2://", 0) == 0)) {
        // S3 Multipart Upload: POST ?uploads -> PUT parts -> POST ?uploadId=...
        std::string init_url = url + (url.contains('?') ? "&uploads=" : "?uploads=");
        std::vector<std::pair<std::string, std::string>> ih = extra_headers;
        if (!content_type.empty()) ih.emplace_back("Content-Type", content_type);
        HttpResponse ir = http_request("POST", init_url, ih, "", ctx, false);
        if (ir.status < 200 || ir.status >= 300) {
            throw std::runtime_error("S3 multipart init failed (HTTP " + std::to_string(ir.status) + "): " + redact_url_for_error(url));
        }
        std::string ibody(reinterpret_cast<const char*>(ir.body.data()), ir.body.size());
        size_t u0 = ibody.find("<UploadId>");
        size_t u1 = (u0 == std::string::npos) ? std::string::npos : ibody.find("</UploadId>", u0 + 10);
        if (u0 == std::string::npos || u1 == std::string::npos) {
            throw std::runtime_error("S3 multipart init missing <UploadId>");
        }
        std::string upload_id = uri_encode_aws(ibody.substr(u0 + 10, u1 - (u0 + 10)), true);
        std::vector<std::pair<int, std::string>> etags;
        std::vector<char> pbuf(kPartSize);
        int part_num = 1;
        try {
            size_t rem = total;
            while (rem > 0) {
                size_t want = std::min(rem, kPartSize);
                size_t got = 0;
                while (got < want) {
                    ssize_t n = ::read(fd, pbuf.data() + got, want - got);
                    if (n < 0) { if (errno == EINTR) continue; throw std::runtime_error("http_put_file: local read error"); }
                    if (n == 0) throw std::runtime_error("http_put_file: unexpected EOF");
                    got += static_cast<size_t>(n);
                }
                std::string purl = url + (url.contains('?') ? "&" : "?") +
                                   "partNumber=" + std::to_string(part_num) + "&uploadId=" + upload_id;
                HttpResponse pr = http_request("PUT", purl, {}, std::string_view(pbuf.data(), want), ctx, false);
                if (pr.status < 200 || pr.status >= 300) {
                    throw std::runtime_error("S3 multipart part " + std::to_string(part_num) + " failed (HTTP " + std::to_string(pr.status) + ")");
                }
                auto eit = pr.headers.find("etag");
                if (eit == pr.headers.end() || eit->second.empty()) {
                    throw std::runtime_error("S3 multipart part missing ETag");
                }
                etags.emplace_back(part_num, eit->second);
                ++part_num;
                rem -= want;
            }
            std::ostringstream xml;
            xml << "<CompleteMultipartUpload>";
            for (const auto& kv : etags) {
                xml << "<Part><PartNumber>" << kv.first << "</PartNumber><ETag>" << kv.second << "</ETag></Part>";
            }
            xml << "</CompleteMultipartUpload>";
            std::string curl = url + (url.contains('?') ? "&" : "?") + "uploadId=" + upload_id;
            HttpResponse cr = http_request("POST", curl, {{"Content-Type", "application/xml"}}, xml.str(), ctx, false);
            if (cr.status < 200 || cr.status >= 300) {
                throw std::runtime_error("S3 multipart complete failed (HTTP " + std::to_string(cr.status) + ")");
            }
            return;
        } catch (...) {
            try {
                std::string aurl = url + (url.contains('?') ? "&" : "?") + "uploadId=" + upload_id;
                (void)http_request("DELETE", aurl, {}, "", ctx, false);
            } catch (...) {}
            throw;
        }
    }

    std::string payload(total, '\0');
    size_t got = 0;
    while (got < total) {
        ssize_t n = ::read(fd, payload.data() + got, total - got);
        if (n < 0) { if (errno == EINTR) continue; throw std::runtime_error("http_put_file: local read failed"); }
        if (n == 0) break;
        got += static_cast<size_t>(n);
    }
    payload.resize(got);
    std::vector<std::pair<std::string, std::string>> hdrs = extra_headers;
    if (!content_type.empty()) hdrs.emplace_back("Content-Type", content_type);
    HttpResponse rep = http_request("PUT", url, hdrs, payload, ctx, false);
    if (rep.status < 200 || rep.status >= 300) {
        throw std::runtime_error("Remote PUT failed (HTTP " + std::to_string(rep.status) + "): " + redact_url_for_error(url));
    }
}

}  // namespace warpdb
