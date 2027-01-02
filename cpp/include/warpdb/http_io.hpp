#pragma once

#include <cstdint>
#include <list>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace warpdb {

struct HttpSecret {
    std::string name;
    std::string type;          // "S3", "R2", "HF", "HTTP"
    std::string key_id;
    std::string secret;
    std::string session_token;
    std::string region;        // default "us-east-1"
    std::string endpoint;      // e.g. "127.0.0.1:9000" or "https://..."
    std::string url_style;     // "path" or "vhost"
    std::string scope;         // optional URL prefix filter
    bool use_ssl = true;
};

struct HttpStats {
    int64_t requests = 0;
    int64_t bytes_read = 0;
    int64_t cache_hits = 0;
};

struct HttpSessionContext {
    std::vector<HttpSecret> secrets;
    std::string ca_bundle;
    std::string cache_scope;
    std::string temp_dir;
    HttpStats* stats = nullptr;
    bool verify_ssl = true;
    bool enable_cache = true;
    bool block_private_ips = false;
    bool allow_local_io = true;
};

bool is_remote_url(std::string_view path);
std::string redact_url_for_error(std::string_view url);

// Pure-C++23 FIPS 180-4 SHA-256 & RFC 2104 HMAC-SHA256 (zero external crypto dependencies)
std::string sha256_hex(std::string_view data);
std::string hmac_sha256_raw(std::string_view key, std::string_view msg);
std::string hmac_sha256_hex(std::string_view key, std::string_view msg);

// AWS SigV4 canonical header signer (zero OpenSSL dependency)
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
    std::string_view amz_date_override = "",
    std::string_view payload_sha256_override = "",
    const std::vector<std::pair<std::string, std::string>>& extra_signed_headers = {});

void http_clear_global_cache();
void http_clear_cache_scope(std::string_view cache_scope);
std::string http_context_fingerprint(const HttpSessionContext& ctx);

struct ResolvedRemoteTarget {
    std::string url;           // concrete http:// or https:// URL
    std::string scheme;        // "http" or "https"
    std::string host;
    std::string host_header;   // host or host:port
    std::string path;          // leading '/'
    std::string query;         // without '?'
    uint16_t port = 80;
    bool use_sigv4 = false;
    std::string s3_region;
    std::string s3_service = "s3";
    std::string access_key;
    std::string secret_key;
    std::string session_token;
    std::string bearer_token;
};

ResolvedRemoteTarget resolve_remote_target(
    const std::string& raw_url,
    const HttpSessionContext& ctx);

class RemoteRangeReader {
public:
    RemoteRangeReader() = default;
    ~RemoteRangeReader();

    RemoteRangeReader(const RemoteRangeReader&) = delete;
    RemoteRangeReader& operator=(const RemoteRangeReader&) = delete;

    void open(const std::string& url, const HttpSessionContext& ctx);
    void read_range(uint64_t offset, size_t length, std::vector<uint8_t>& out);
    void close();

    uint64_t file_size() const { return file_size_; }
    const std::string& resolved_url() const { return target_.url; }

private:
    ResolvedRemoteTarget target_;
    HttpSessionContext ctx_;
    std::string cache_key_;
    uint64_t file_size_ = 0;
    std::string sock_host_;
    std::string sock_read_carry_;
    int sock_fd_ = -1;
    uint16_t sock_port_ = 0;

    bool ensure_http_socket(const std::string& host, uint16_t port);
    void close_http_socket();

    struct HttpReply {
        int64_t content_length = -1;
        int64_t total_size = -1;
        std::string location;
        std::vector<uint8_t> body;
        int status = 0;
        bool connection_close = false;
    };

    HttpReply execute_http_raw(
        const ResolvedRemoteTarget& tgt,
        const std::string& method,
        const std::string& range_hdr);
    HttpReply execute_https_raw(
        const ResolvedRemoteTarget& tgt,
        const std::string& method,
        const std::string& range_hdr);
    HttpReply execute_request(
        const std::string& method,
        const std::string& range_hdr);
};

// Unified HTTP/HTTPS request client (GET, HEAD, PUT, POST, DELETE) with SigV4, GCS, SSRF pinning,
// and zero hard link dependencies.
struct HttpResponse {
    int status = 0;
    std::map<std::string, std::string> headers; // lowercase header names
    std::vector<uint8_t> body;
};

HttpResponse http_request(
    const std::string& method,
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& extra_headers,
    std::string_view body,
    const HttpSessionContext& ctx,
    bool follow_redirects = true);

// Upload a local file to s3://, r2://, gs://, http://, or https:// (automatic S3 multipart > 64 MiB)
void http_put_file(
    const std::string& url,
    const std::string& local_path,
    const std::string& content_type,
    const std::vector<std::pair<std::string, std::string>>& extra_headers,
    const HttpSessionContext& ctx);

// Download entire remote file (for CSV / JSON remote sources)
std::vector<uint8_t> http_fetch_all(const std::string& url, const HttpSessionContext& ctx);

}  // namespace warpdb
