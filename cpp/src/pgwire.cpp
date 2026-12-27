#include "warpdb/parser.hpp"
#include "warpdb/pgwire.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <random>
#include <regex.h>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <unistd.h>

#include "warpdb/german_string.hpp"
#include "warpdb/runtime.hpp"
#include "warpdb/storage.hpp"
#include "warpdb/types.hpp"
#include "warpdb/version.hpp"

namespace warpdb {

namespace {

std::atomic<bool> g_pgwire_stop{false};

void pgwire_signal_handler(int) {
    g_pgwire_stop.store(true, std::memory_order_release);
}

// PostgreSQL OIDs
constexpr int32_t kOidBool = 16;
constexpr int32_t kOidInt8 = 20;
constexpr int32_t kOidInt2 = 21;
constexpr int32_t kOidInt4 = 23;
constexpr int32_t kOidText = 25;
constexpr int32_t kOidFloat4 = 700;
constexpr int32_t kOidFloat8 = 701;
constexpr int32_t kOidVarchar = 1043;
constexpr int32_t kOidDate = 1082;
constexpr int32_t kOidTime = 1083;
constexpr int32_t kOidTimestamp = 1114;
constexpr int32_t kOidTimestamptz = 1184;
constexpr int32_t kOidNumeric = 1700;

constexpr int32_t kPgEpochDateOffsetDays = 10957;                  // 2000-01-01 - 1970-01-01
constexpr int64_t kPgEpochTimestampOffsetUs = 946684800000000LL;   // 2000-01-01 00:00:00 UTC in us

int32_t warp_type_to_pg_oid(WarpType dt) {
    switch (dt) {
        case WarpType::BOOL: return kOidBool;
        case WarpType::INT32: return kOidInt4;
        case WarpType::INT64: return kOidInt8;
        case WarpType::FLOAT32: return kOidFloat4;
        case WarpType::FLOAT64: return kOidFloat8;
        case WarpType::DATE32: return kOidDate;
        case WarpType::TIME: return kOidTime;
        case WarpType::TIMESTAMP: return kOidTimestamp;
        case WarpType::TIMESTAMPTZ: return kOidTimestamptz;
        case WarpType::DECIMAL64:
        case WarpType::DECIMAL128: return kOidNumeric;
        case WarpType::DICT_STRING:
        case WarpType::GERMAN_STRING:
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP: return kOidText;
    }
    return kOidText;
}

int16_t warp_type_to_pg_size(WarpType dt) {
    switch (dt) {
        case WarpType::BOOL: return 1;
        case WarpType::INT32:
        case WarpType::FLOAT32:
        case WarpType::DATE32: return 4;
        case WarpType::INT64:
        case WarpType::FLOAT64:
        case WarpType::TIME:
        case WarpType::TIMESTAMP:
        case WarpType::TIMESTAMPTZ: return 8;
        default: return -1;
    }
}

void put_u16_be(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
    b.push_back(static_cast<uint8_t>(v & 0xFFU));
}

void put_i32_be(std::vector<uint8_t>& b, int32_t v) {
    uint32_t u = static_cast<uint32_t>(v);
    b.push_back(static_cast<uint8_t>((u >> 24) & 0xFFU));
    b.push_back(static_cast<uint8_t>((u >> 16) & 0xFFU));
    b.push_back(static_cast<uint8_t>((u >> 8) & 0xFFU));
    b.push_back(static_cast<uint8_t>(u & 0xFFU));
}

void put_i64_be(std::vector<uint8_t>& b, int64_t v) {
    uint64_t u = static_cast<uint64_t>(v);
    for (int i = 7; i >= 0; --i) {
        b.push_back(static_cast<uint8_t>((u >> (i * 8)) & 0xFFU));
    }
}

void put_cstr(std::vector<uint8_t>& b, std::string_view s) {
    b.insert(b.end(), reinterpret_cast<const uint8_t*>(s.data()), reinterpret_cast<const uint8_t*>(s.data() + s.size()));
    b.push_back(0);
}

uint16_t get_u16_be(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

int32_t get_i32_be(const uint8_t* p) {
    uint32_t u = (static_cast<uint32_t>(p[0]) << 24) |
                 (static_cast<uint32_t>(p[1]) << 16) |
                 (static_cast<uint32_t>(p[2]) << 8) |
                 static_cast<uint32_t>(p[3]);
    return static_cast<int32_t>(u);
}

int64_t get_i64_be(const uint8_t* p) {
    uint64_t u = 0;
    for (int i = 0; i < 8; ++i) u = (u << 8) | static_cast<uint64_t>(p[i]);
    return static_cast<int64_t>(u);
}

bool read_cstr_bounded(const uint8_t* buf, size_t len, size_t& pos, std::string& out) {
    if (pos >= len) return false;
    const void* nul = std::memchr(buf + pos, 0, len - pos);
    if (!nul) return false;
    size_t slen = static_cast<size_t>(static_cast<const uint8_t*>(nul) - (buf + pos));
    out.assign(reinterpret_cast<const char*>(buf + pos), slen);
    pos += slen + 1;
    return true;
}

int32_t generate_csprng_key() {
    uint32_t v = 0;
#if defined(__APPLE__)
    v = ::arc4random();
#else
    int fd = ::open("/dev/urandom", O_RDONLY);
    bool got = false;
    if (fd >= 0) {
        got = (::read(fd, &v, sizeof(v)) == static_cast<ssize_t>(sizeof(v)));
        ::close(fd);
    }
    if (!got) {
        std::random_device rd;
        v = rd();
    }
#endif
    return static_cast<int32_t>(v);
}

std::string sqlstate_for_error(const std::string& em) {
    std::string low = to_lower(em);
    if (low.contains("cancelled")) return "57014";
    if (low.contains("insufficient_privilege")) return "42501";
    if (low.contains("not null constraint")) return "23502";
    if (low.contains("vacuum cannot run inside a transaction")) return "25001";
    if (low.contains("transaction already active")) return "25001";
    if (low.contains("syntax error") || low.contains("parse error") || low.contains("expected ")) return "42601";
    return "42000";
}

bool sock_read_exact(int fd, void* dst, size_t len, int32_t timeout_sec = 0) {
    auto* p = static_cast<uint8_t*>(dst);
    size_t got = 0;
    const bool has_deadline = (timeout_sec > 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
    while (got < len) {
        if (g_pgwire_stop.load(std::memory_order_acquire)) return false;
        int poll_ms = 200;
        if (has_deadline) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            if (rem_ms <= 0) return false;
            if (rem_ms < poll_ms) poll_ms = static_cast<int>(rem_ms);
        }
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int prc = ::poll(&pfd, 1, poll_ms);
        if (prc == 0) continue;
        if (prc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        ssize_t n = ::recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool sock_write_all(int fd, const void* src, size_t len) {
    const auto* p = static_cast<const uint8_t*>(src);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool send_msg(int fd, char tag, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> pkt;
    pkt.reserve(5 + body.size());
    pkt.push_back(static_cast<uint8_t>(tag));
    put_i32_be(pkt, static_cast<int32_t>(4 + body.size()));
    pkt.insert(pkt.end(), body.begin(), body.end());
    return sock_write_all(fd, pkt.data(), pkt.size());
}

void send_param_status(int fd, std::string_view k, std::string_view v) {
    std::vector<uint8_t> b;
    put_cstr(b, k);
    put_cstr(b, v);
    send_msg(fd, 'S', b);
}

void send_ready(int fd, char tx_state) {
    std::vector<uint8_t> b = {static_cast<uint8_t>(tx_state)};
    send_msg(fd, 'Z', b);
}

void send_error(int fd, std::string_view sqlstate, std::string_view msg) {
    std::vector<uint8_t> b;
    b.push_back('S'); put_cstr(b, "ERROR");
    b.push_back('V'); put_cstr(b, "ERROR");
    b.push_back('C'); put_cstr(b, sqlstate);
    b.push_back('M'); put_cstr(b, msg);
    b.push_back(0);
    send_msg(fd, 'E', b);
}

void send_command_complete(int fd, std::string_view tag) {
    std::vector<uint8_t> b;
    put_cstr(b, tag);
    send_msg(fd, 'C', b);
}

std::string format_cell_pg_text(const ResultColumn& col, int64_t row) {
    if (is_nested(col.dtype)) return format_nested_cell(col, row, true);
    return format_cell_value(col, row, /*json_mode=*/false, /*pg_bool=*/true);
}

void encode_cell_pg_binary(const ResultColumn& col, int64_t row, std::vector<uint8_t>& dst) {
    switch (col.dtype) {
        case WarpType::BOOL:
            dst.push_back(col.data[static_cast<size_t>(row)] ? 1 : 0);
            break;
        case WarpType::INT32:
            put_i32_be(dst, reinterpret_cast<const int32_t*>(col.data.data())[row]);
            break;
        case WarpType::INT64:
            put_i64_be(dst, reinterpret_cast<const int64_t*>(col.data.data())[row]);
            break;
        case WarpType::FLOAT32: {
            float f = reinterpret_cast<const float*>(col.data.data())[row];
            uint32_t u = 0; std::memcpy(&u, &f, 4);
            put_i32_be(dst, static_cast<int32_t>(u));
            break;
        }
        case WarpType::FLOAT64: {
            double d = reinterpret_cast<const double*>(col.data.data())[row];
            uint64_t u = 0; std::memcpy(&u, &d, 8);
            put_i64_be(dst, static_cast<int64_t>(u));
            break;
        }
        case WarpType::DATE32: {
            int32_t d = reinterpret_cast<const int32_t*>(col.data.data())[row];
            put_i32_be(dst, d - kPgEpochDateOffsetDays);
            break;
        }
        case WarpType::TIME:
            put_i64_be(dst, reinterpret_cast<const int64_t*>(col.data.data())[row]);
            break;
        case WarpType::TIMESTAMP:
        case WarpType::TIMESTAMPTZ: {
            int64_t us = reinterpret_cast<const int64_t*>(col.data.data())[row];
            put_i64_be(dst, us - kPgEpochTimestampOffsetUs);
            break;
        }
        default: {
            std::string s = format_cell_pg_text(col, row);
            dst.insert(dst.end(), reinterpret_cast<const uint8_t*>(s.data()), reinterpret_cast<const uint8_t*>(s.data() + s.size()));
            break;
        }
    }
}

void send_row_description(int fd, const ResultTable& tbl, const std::vector<int16_t>& col_fmts) {
    std::vector<uint8_t> b;
    put_u16_be(b, static_cast<uint16_t>(tbl.columns.size()));
    for (size_t c = 0; c < tbl.columns.size(); ++c) {
        const auto& col = tbl.columns[c];
        put_cstr(b, col.name);
        put_i32_be(b, 0);                              // table OID
        put_u16_be(b, static_cast<uint16_t>(c + 1));   // attr num
        put_i32_be(b, warp_type_to_pg_oid(col.dtype)); // type OID
        put_u16_be(b, static_cast<uint16_t>(warp_type_to_pg_size(col.dtype)));
        put_i32_be(b, -1);                             // typmod
        int16_t fmt = 0;
        if (col_fmts.size() == 1) fmt = col_fmts[0];
        else if (c < col_fmts.size()) fmt = col_fmts[c];
        // DECIMAL uses text format cleanly to avoid Postgres base-10000 numeric binary packing surprises
        if (is_decimal(col.dtype)) fmt = 0;
        put_u16_be(b, static_cast<uint16_t>(fmt));
    }
    send_msg(fd, 'T', b);
}

void send_data_rows(int fd, const ResultTable& tbl, const std::vector<int16_t>& col_fmts) {
    size_t ncols = tbl.columns.size();
    std::vector<uint8_t> b;
    std::vector<uint8_t> cell;
    for (int64_t r = 0; r < tbl.num_rows; ++r) {
        b.clear();
        put_u16_be(b, static_cast<uint16_t>(ncols));
        for (size_t c = 0; c < ncols; ++c) {
            const auto& col = tbl.columns[c];
            if (col.nullable && static_cast<size_t>(r) < col.valid.size() && col.valid[static_cast<size_t>(r)] == 0) {
                put_i32_be(b, -1);
                continue;
            }
            int16_t fmt = 0;
            if (col_fmts.size() == 1) fmt = col_fmts[0];
            else if (c < col_fmts.size()) fmt = col_fmts[c];
            if (is_decimal(col.dtype)) fmt = 0;

            if (fmt == 1) {
                cell.clear();
                encode_cell_pg_binary(col, r, cell);
                put_i32_be(b, static_cast<int32_t>(cell.size()));
                b.insert(b.end(), cell.begin(), cell.end());
            } else {
                std::string s = format_cell_pg_text(col, r);
                put_i32_be(b, static_cast<int32_t>(s.size()));
                b.insert(b.end(), reinterpret_cast<const uint8_t*>(s.data()), reinterpret_cast<const uint8_t*>(s.data() + s.size()));
            }
        }
        if (!send_msg(fd, 'D', b)) return;
    }
}

std::string trim_sql(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

// Uses warpdb::split_sql_statements() from warpdb/parser.hpp

std::string first_sql_keyword(std::string_view s) {
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        while (i < n && (std::isspace(static_cast<unsigned char>(s[i])) || s[i] == '(')) ++i;
        if (i + 1 < n && s[i] == '-' && s[i + 1] == '-') {
            i += 2;
            while (i < n && s[i] != '\n') ++i;
            continue;
        }
        if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) ++i;
            i = (i + 1 < n) ? (i + 2) : n;
            continue;
        }
        break;
    }
    size_t st = i;
    while (i < n && (std::isalpha(static_cast<unsigned char>(s[i])) || s[i] == '_')) ++i;
    return to_upper(s.substr(st, i - st));
}

std::string make_command_tag(const std::string& sql, const ResultTable& tbl) {
    std::string kw = first_sql_keyword(sql);
    if (kw == "SELECT" || kw == "WITH" || kw == "SHOW" || kw == "PRAGMA" ||
        kw == "DESCRIBE" || kw == "DESC" || kw == "EXPLAIN" || kw == "SUMMARIZE" || kw == "VALUES") {
        return "SELECT " + std::to_string(tbl.num_rows);
    }
    auto dml_count = [&]() -> int64_t {
        if (tbl.num_rows == 1 && !tbl.columns.empty() && tbl.columns[0].dtype == WarpType::GERMAN_STRING) {
            std::string s = format_cell_pg_text(tbl.columns[0], 0);
            char* ep = nullptr;
            long long v = std::strtoll(s.c_str(), &ep, 10);
            if (ep && *ep == '\0' && ep != s.c_str()) return std::max<int64_t>(0, static_cast<int64_t>(v));
        }
        return std::max<int64_t>(0, tbl.num_rows);
    };
    if (kw == "INSERT") return "INSERT 0 " + std::to_string(dml_count());
    if (kw == "UPDATE") return "UPDATE " + std::to_string(dml_count());
    if (kw == "DELETE") return "DELETE " + std::to_string(dml_count());
    if (kw == "BEGIN" || kw == "START") return "BEGIN";
    if (kw == "COMMIT" || kw == "END") return "COMMIT";
    if (kw == "ROLLBACK" || kw == "ABORT") return "ROLLBACK";
    if (kw == "CREATE") return "CREATE";
    if (kw == "DROP") return "DROP";
    if (kw == "ALTER") return "ALTER TABLE";
    if (kw == "TRUNCATE") return "TRUNCATE TABLE";
    if (kw == "SET") return "SET";
    if (kw == "COPY") return "COPY";
    if (kw == "VACUUM") return "VACUUM";
    if (kw == "CHECKPOINT") return "CHECKPOINT";
    return "SELECT " + std::to_string(tbl.num_rows);
}

bool is_row_returning_sql(const std::string& sql) {
    std::string kw = first_sql_keyword(sql);
    return kw == "SELECT" || kw == "WITH" || kw == "SHOW" || kw == "PRAGMA" ||
           kw == "DESCRIBE" || kw == "DESC" || kw == "EXPLAIN" || kw == "SUMMARIZE" || kw == "VALUES";
}

void push_gs_col(ResultColumn& rc, std::string_view s) {
    GermanString g = gs_encode(s, rc.blob);
    rc.data.insert(rc.data.end(), reinterpret_cast<const uint8_t*>(&g),
                   reinterpret_cast<const uint8_t*>(&g) + sizeof(GermanString));
}

ResultTable make_single_text_table(const std::string& col_name, const std::string& val) {
    ResultTable rt;
    rt.num_rows = 1;
    ResultColumn rc;
    rc.name = col_name;
    rc.dtype = WarpType::GERMAN_STRING;
    push_gs_col(rc, val);
    rt.columns.push_back(std::move(rc));
    return rt;
}

std::string warp_type_to_pg_typename(WarpType dt, int32_t prec = 0, int32_t scale = 0) {
    switch (dt) {
        case WarpType::BOOL: return "boolean";
        case WarpType::INT32: return "integer";
        case WarpType::INT64: return "bigint";
        case WarpType::FLOAT32: return "real";
        case WarpType::FLOAT64: return "double precision";
        case WarpType::DATE32: return "date";
        case WarpType::TIME: return "time without time zone";
        case WarpType::TIMESTAMP: return "timestamp without time zone";
        case WarpType::TIMESTAMPTZ: return "timestamp with time zone";
        case WarpType::DECIMAL64:
        case WarpType::DECIMAL128:
            if (prec > 0) return "numeric(" + std::to_string(prec) + "," + std::to_string(scale) + ")";
            return "numeric";
        case WarpType::DICT_STRING:
        case WarpType::GERMAN_STRING: return "text";
        case WarpType::LIST: return "json";
        case WarpType::STRUCT: return "json";
        case WarpType::MAP: return "json";
    }
    return "text";
}

struct PgRelEntry {
    int32_t oid = 0;
    char relkind = 'r'; // 'r' table, 'v' view
    std::string name;
    std::shared_ptr<TableMeta> meta;
    std::string view_sql;
};

int32_t stable_pg_oid(char kind, std::string_view lower_name, std::unordered_set<int32_t>& used) {
    uint32_t h = 2166136261U;
    h ^= static_cast<uint8_t>(kind);
    h *= 16777619U;
    h ^= static_cast<uint8_t>(':');
    h *= 16777619U;
    for (unsigned char ch : lower_name) {
        h ^= ch;
        h *= 16777619U;
    }
    int32_t oid = 10000 + static_cast<int32_t>(h & 0x3FFFFFFFU);
    while (used.contains(oid)) {
        oid = (oid >= 0x7FFFFFFE) ? 10000 : (oid + 1);
    }
    used.insert(oid);
    return oid;
}

uint64_t dir_total_bytes(const std::string& p) {
    if (p.empty()) return 0;
    std::error_code ec;
    if (!std::filesystem::exists(p, ec)) return 0;
    if (std::filesystem::is_regular_file(p, ec)) {
        auto sz = std::filesystem::file_size(p, ec);
        return ec ? 0 : static_cast<uint64_t>(sz);
    }
    uint64_t total = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(p, ec)) {
        if (ec) break;
        std::error_code fec;
        if (entry.is_regular_file(fec) && !fec) {
            auto sz = entry.file_size(fec);
            if (!fec) total += static_cast<uint64_t>(sz);
        }
    }
    return total;
}

std::vector<PgRelEntry> build_pg_relations(const Session& sess) {
    std::vector<PgRelEntry> rels;
    std::unordered_set<int32_t> used_oids;
    std::vector<std::string> tkeys;
    tkeys.reserve(sess.tables().size());
    for (const auto& kv : sess.tables()) tkeys.push_back(kv.first);
    std::sort(tkeys.begin(), tkeys.end());
    for (const auto& k : tkeys) {
        const auto& tm = sess.tables().at(k);
        PgRelEntry e;
        e.oid = stable_pg_oid('r', k, used_oids);
        e.relkind = 'r';
        e.name = tm->name;
        e.meta = tm;
        rels.push_back(std::move(e));
    }
    std::vector<std::string> vkeys;
    vkeys.reserve(sess.views().size());
    for (const auto& kv : sess.views()) vkeys.push_back(kv.first);
    std::sort(vkeys.begin(), vkeys.end());
    for (const auto& k : vkeys) {
        PgRelEntry e;
        e.oid = stable_pg_oid('v', k, used_oids);
        e.relkind = 'v';
        e.name = k;
        e.view_sql = sess.views().at(k);
        rels.push_back(std::move(e));
    }
    return rels;
}

std::string strip_sql_literals_and_comments_lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool in_ws = false;
    auto push_sp = [&]() {
        if (!in_ws && !out.empty()) { out.push_back(' '); in_ws = true; }
    };
    const size_t n = s.size();
    for (size_t i = 0; i < n; ) {
        char c = s[i];
        if (c == '-' && i + 1 < n && s[i + 1] == '-') {
            i += 2;
            while (i < n && s[i] != '\n') ++i;
            push_sp();
            continue;
        }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) ++i;
            i = (i + 1 < n) ? (i + 2) : n;
            push_sp();
            continue;
        }
        if (c == '$' && i + 1 < n && s[i + 1] == '$') {
            i += 2;
            while (i + 1 < n && !(s[i] == '$' && s[i + 1] == '$')) ++i;
            i = (i + 1 < n) ? (i + 2) : n;
            push_sp();
            continue;
        }
        if (c == '\'') {
            ++i;
            while (i < n) {
                if (s[i] == '\'') {
                    if (i + 1 < n && s[i + 1] == '\'') { i += 2; continue; }
                    ++i;
                    break;
                }
                ++i;
            }
            push_sp();
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) {
            push_sp();
            ++i;
        } else {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            in_ws = false;
            ++i;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool contains_sql_ident(std::string_view code_low, std::string_view ident) {
    auto is_id = [](char ch) {
        unsigned char u = static_cast<unsigned char>(ch);
        return std::isalnum(u) || u == '_' || u == '.';
    };
    size_t pos = 0;
    while ((pos = code_low.find(ident, pos)) != std::string_view::npos) {
        bool left_ok = (pos == 0 || !is_id(code_low[pos - 1]) || code_low[pos - 1] == '.');
        size_t end = pos + ident.size();
        bool right_ok = (end == code_low.size() || !is_id(code_low[end]));
        if (left_ok && right_ok) return true;
        pos = end;
    }
    return false;
}

std::string normalize_sql_ws(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool in_ws = false;
    for (unsigned char c : s) {
        if (std::isspace(c)) {
            if (!in_ws && !out.empty()) { out.push_back(' '); in_ws = true; }
        } else {
            out.push_back(static_cast<char>(std::tolower(c)));
            in_ws = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::optional<std::string> extract_pg_regex_pattern(const std::string& norm_sql, std::string_view col_hint) {
    size_t search_from = norm_sql.find(" where ");
    if (search_from == std::string::npos) search_from = 0;
    size_t pos = norm_sql.find(col_hint, search_from);
    if (pos == std::string::npos) return std::nullopt;
    size_t tilde = norm_sql.find('~', pos);
    if (tilde == std::string::npos || tilde > pos + 48) return std::nullopt;
    size_t q1 = norm_sql.find('\'', tilde);
    if (q1 == std::string::npos) return std::nullopt;
    size_t q2 = norm_sql.find('\'', q1 + 1);
    if (q2 == std::string::npos) return std::nullopt;
    return norm_sql.substr(q1 + 1, q2 - q1 - 1);
}

bool match_pg_pattern(const std::string& name, const std::optional<std::string>& pat) {
    if (!pat.has_value() || pat->empty()) return true;
    if (pat->size() > 256) return false;
    regex_t rx;
    if (::regcomp(&rx, pat->c_str(), REG_EXTENDED | REG_ICASE | REG_NOSUB) == 0) {
        int rc = ::regexec(&rx, name.c_str(), 0, nullptr, 0);
        ::regfree(&rx);
        return rc == 0;
    }
    return to_lower(name) == to_lower(*pat);
}

std::optional<int32_t> extract_pg_oid_filter(const std::string& norm_sql) {
    static const char* kKeys[] = {"c.oid = '", "c.oid = ", "a.attrelid = '", "a.attrelid = ", "oid = '", "oid = "};
    for (const char* k : kKeys) {
        size_t pos = norm_sql.find(k);
        if (pos != std::string::npos) {
            size_t p = pos + std::strlen(k);
            char* ep = nullptr;
            long v = std::strtol(norm_sql.c_str() + p, &ep, 10);
            if (ep != norm_sql.c_str() + p && v >= 10000) return static_cast<int32_t>(v);
        }
    }
    return std::nullopt;
}

std::string format_pretty_bytes(uint64_t bytes) {
    char buf[64];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%llu kB", static_cast<unsigned long long>(bytes / 1024ULL));
    } else {
        std::snprintf(buf, sizeof(buf), "%llu bytes", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

ResultTable make_empty_text_cols(std::initializer_list<const char*> names) {
    ResultTable rt;
    for (const char* nm : names) {
        ResultColumn c; c.name = nm; c.dtype = WarpType::GERMAN_STRING;
        rt.columns.push_back(std::move(c));
    }
    return rt;
}

struct PreparedStmt {
    std::string sql;
    std::vector<int32_t> param_oids;
};

struct PortalState {
    std::string stmt_name;
    std::string sql;
    std::map<int32_t, ParamValue> params;
    std::vector<int16_t> res_formats;
    std::optional<ExecResult> cached_exec;
    std::optional<std::pair<ResultTable, std::string>> cached_builtin;
    bool executed = false;
    bool described = false;
};

// Handle Postgres catalog / psql backslash / BI introspection queries cleanly
std::optional<std::pair<ResultTable, std::string>> try_handle_pg_builtin(
    const std::string& sql,
    const Session& sess,
    const std::string& db_name,
    std::unordered_map<std::string, PreparedStmt>& stmts,
    std::unordered_map<std::string, PortalState>& portals) {
    std::string low = normalize_sql_ws(sql);
    std::string code_low = strip_sql_literals_and_comments_lower(sql);
    std::string kw = first_sql_keyword(sql);

    if (kw == "DEALLOCATE") {
        // Parse DEALLOCATE [PREPARE] ALL | <name>
        std::istringstream iss(code_low);
        std::string tok, target;
        iss >> tok; // deallocate
        if (iss >> target) {
            if (target == "prepare") iss >> target;
        }
        while (!target.empty() && (target.back() == ';' || target.back() == '"')) target.pop_back();
        while (!target.empty() && target.front() == '"') target.erase(target.begin());
        if (target.empty() || target == "all") {
            stmts.clear();
        } else {
            stmts.erase(target);
            for (auto it = stmts.begin(); it != stmts.end(); ) {
                if (to_lower(it->first) == target) it = stmts.erase(it);
                else ++it;
            }
        }
        return std::make_pair(ResultTable{}, std::string("DEALLOCATE"));
    }
    if (kw == "DISCARD") {
        stmts.clear();
        portals.clear();
        return std::make_pair(ResultTable{}, std::string("DISCARD ALL"));
    }
    if (kw == "RESET") {
        return std::make_pair(ResultTable{}, std::string("RESET"));
    }

    if (code_low == "select version()" || code_low == "select pg_catalog.version()") {
        return std::make_pair(
            make_single_text_table("version", std::string("PostgreSQL 16.0 on WarpDB ") + WARPDB_VERSION + " (native C++23)"),
            std::string("SELECT 1"));
    }
    if (code_low == "select current_database()" || code_low == "select pg_catalog.current_database()") {
        return std::make_pair(make_single_text_table("current_database", db_name.empty() ? "warpdb" : db_name),
                              std::string("SELECT 1"));
    }
    if (code_low == "select current_schema()" || code_low == "select pg_catalog.current_schema()") {
        return std::make_pair(make_single_text_table("current_schema", "public"), std::string("SELECT 1"));
    }
    if (code_low == "show server_version") {
        return std::make_pair(make_single_text_table("server_version", std::string("16.0 (WarpDB ") + WARPDB_VERSION + ")"),
                              std::string("SHOW"));
    }
    if (code_low == "show transaction_isolation" || code_low == "show default_transaction_isolation") {
        return std::make_pair(make_single_text_table("transaction_isolation", "read committed"), std::string("SHOW"));
    }
    if (code_low == "show standard_conforming_strings") {
        return std::make_pair(make_single_text_table("standard_conforming_strings", "on"), std::string("SHOW"));
    }
    if (code_low == "show client_encoding") {
        return std::make_pair(make_single_text_table("client_encoding", "UTF8"), std::string("SHOW"));
    }

    if (kw != "SELECT") return std::nullopt;
    // Never hijack scalar queries without a FROM clause (e.g. SELECT 'pg_class')
    if (!code_low.contains(" from ") && !contains_sql_ident(code_low, "pg_get_viewdef")) {
        return std::nullopt;
    }

    // 1. information_schema.columns (DBeaver, DataGrip, SQLAlchemy, psycopg introspection)
    if (contains_sql_ident(code_low, "information_schema.columns")) {
        std::optional<std::string> filter_tbl;
        size_t wp = low.find("table_name = '");
        if (wp != std::string::npos) {
            size_t s = wp + 14;
            size_t e = low.find('\'', s);
            if (e != std::string::npos) filter_tbl = low.substr(s, e - s);
        }
        ResultTable rt;
        ResultColumn c_sch;  c_sch.name = "table_schema";     c_sch.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_tbl;  c_tbl.name = "table_name";       c_tbl.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_col;  c_col.name = "column_name";      c_col.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_ord;  c_ord.name = "ordinal_position"; c_ord.dtype = WarpType::INT32;
        ResultColumn c_null; c_null.name = "is_nullable";     c_null.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_dt;   c_dt.name = "data_type";         c_dt.dtype = WarpType::GERMAN_STRING;

        auto rels = build_pg_relations(sess);
        for (const auto& r : rels) {
            if (r.relkind != 'r' || !r.meta) continue;
            if (filter_tbl.has_value() && to_lower(r.name) != to_lower(*filter_tbl)) continue;
            for (size_t ci = 0; ci < r.meta->columns.size(); ++ci) {
                const auto& cm = r.meta->columns[ci];
                push_gs_col(c_sch, "public");
                push_gs_col(c_tbl, r.name);
                push_gs_col(c_col, cm.name);
                int32_t ord = static_cast<int32_t>(ci + 1);
                c_ord.data.insert(c_ord.data.end(), reinterpret_cast<const uint8_t*>(&ord), reinterpret_cast<const uint8_t*>(&ord) + 4);
                push_gs_col(c_null, cm.has_nulls ? "YES" : "NO");
                push_gs_col(c_dt, warp_type_to_pg_typename(cm.dtype, cm.decimal_precision, cm.decimal_scale));
                ++rt.num_rows;
            }
        }
        size_t from_pos = low.find(" from ");
        std::string proj = (from_pos != std::string::npos) ? low.substr(6, from_pos - 6) : "*";
        bool want_all = proj.contains('*');
        bool w_sch  = want_all || proj.contains("table_schema");
        bool w_tbl  = want_all || proj.contains("table_name");
        bool w_col  = want_all || proj.contains("column_name");
        bool w_ord  = want_all || proj.contains("ordinal_position");
        bool w_null = want_all || proj.contains("is_nullable");
        bool w_dt   = want_all || proj.contains("data_type");
        if (!w_sch && !w_tbl && !w_col && !w_ord && !w_null && !w_dt) {
            w_sch = w_tbl = w_col = w_ord = w_null = w_dt = true;
        }
        rt.columns.clear();
        if (w_sch) rt.columns.push_back(std::move(c_sch));
        if (w_tbl) rt.columns.push_back(std::move(c_tbl));
        if (w_col) rt.columns.push_back(std::move(c_col));
        if (w_ord) rt.columns.push_back(std::move(c_ord));
        if (w_null) rt.columns.push_back(std::move(c_null));
        if (w_dt) rt.columns.push_back(std::move(c_dt));
        return std::make_pair(std::move(rt), "SELECT " + std::to_string(rt.num_rows));
    }

    // 2. pg_tables & information_schema.tables catalog view
    if (contains_sql_ident(code_low, "pg_tables") || contains_sql_ident(code_low, "information_schema.tables")) {
        bool info_sch = contains_sql_ident(code_low, "information_schema.tables");
        size_t from_pos = code_low.find(" from ");
        std::string proj = (from_pos != std::string::npos) ? code_low.substr(6, from_pos - 6) : "*";
        bool want_all = proj.contains('*');
        bool want_sch = want_all || proj.contains("schemaname") || proj.contains("table_schema");
        bool want_nm  = want_all || proj.contains("tablename") || proj.contains("table_name");
        bool want_tp  = want_all || proj.contains("tableowner") || proj.contains("table_type");
        if (!want_sch && !want_nm && !want_tp) { want_sch = want_nm = want_tp = true; }

        ResultTable rt;
        ResultColumn c_sch; c_sch.name = info_sch ? "table_schema" : "schemaname"; c_sch.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_nm;  c_nm.name  = info_sch ? "table_name" : "tablename";   c_nm.dtype  = WarpType::GERMAN_STRING;
        ResultColumn c_tp;  c_tp.name  = info_sch ? "table_type" : "tableowner";  c_tp.dtype  = WarpType::GERMAN_STRING;
        auto rels = build_pg_relations(sess);
        for (const auto& r : rels) {
            if (!info_sch && r.relkind != 'r') continue;
            if (want_sch) push_gs_col(c_sch, "public");
            if (want_nm) push_gs_col(c_nm, r.name);
            if (want_tp) push_gs_col(c_tp, info_sch ? (r.relkind == 'v' ? "VIEW" : "BASE TABLE") : "warpdb");
            ++rt.num_rows;
        }
        if (want_sch) rt.columns.push_back(std::move(c_sch));
        if (want_nm) rt.columns.push_back(std::move(c_nm));
        if (want_tp) rt.columns.push_back(std::move(c_tp));
        return std::make_pair(std::move(rt), "SELECT " + std::to_string(rt.num_rows));
    }

    // 3. psql \l (pg_database)
    if (contains_sql_ident(code_low, "pg_database")) {
        ResultTable rt;
        rt.num_rows = 1;
        auto add_col = [&](const char* nm, const std::string& val) {
            ResultColumn c; c.name = nm; c.dtype = WarpType::GERMAN_STRING;
            push_gs_col(c, val);
            rt.columns.push_back(std::move(c));
        };
        add_col("Name", db_name.empty() ? "warpdb" : db_name);
        add_col("Owner", "warpdb");
        add_col("Encoding", "UTF8");
        if (low.contains("datlocprovider")) add_col("Locale Provider", "libc");
        add_col("Collate", "C");
        add_col("Ctype", "C");
        if (low.contains("daticulocale")) add_col("Locale", "");
        if (low.contains("daticurules")) add_col("ICU Rules", "");
        add_col("Access privileges", "");
        if (low.contains("pg_database_size")) add_col("Size", "0 bytes");
        if (low.contains("pg_tablespace")) add_col("Tablespace", "pg_default");
        if (low.contains("shobj_description")) add_col("Description", "WarpDB compiled analytical engine");
        return std::make_pair(std::move(rt), std::string("SELECT 1"));
    }

    // 4. psql \df (pg_proc: lists live inline C++23 UDFs and UDAFs)
    if (contains_sql_ident(code_low, "pg_proc")) {
        auto pat = extract_pg_regex_pattern(low, "p.proname");
        ResultTable rt;
        ResultColumn c_sch; c_sch.name = "Schema"; c_sch.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_nm;  c_nm.name = "Name"; c_nm.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_ret; c_ret.name = "Result data type"; c_ret.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_arg; c_arg.name = "Argument data types"; c_arg.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_tp;  c_tp.name = "Type"; c_tp.dtype = WarpType::GERMAN_STRING;
        std::vector<std::string> unames;
        for (const auto& kv : sess.udfs()) unames.push_back(kv.first);
        std::sort(unames.begin(), unames.end());
        for (const auto& k : unames) {
            const auto& u = sess.udfs().at(k);
            if (!u || !match_pg_pattern(u->name, pat)) continue;
            push_gs_col(c_sch, "public");
            push_gs_col(c_nm, u->name);
            push_gs_col(c_ret, warp_type_to_pg_typename(u->ret_type));
            std::string args_s;
            for (size_t i = 0; i < u->args.size(); ++i) {
                if (i) args_s += ", ";
                args_s += u->args[i].first + " " + warp_type_to_pg_typename(u->args[i].second);
            }
            push_gs_col(c_arg, args_s);
            push_gs_col(c_tp, u->is_aggregate ? "agg" : "func");
            ++rt.num_rows;
        }
        rt.columns = {std::move(c_sch), std::move(c_nm), std::move(c_ret), std::move(c_arg), std::move(c_tp)};
        return std::make_pair(std::move(rt), "SELECT " + std::to_string(rt.num_rows));
    }

    // 5. Auxiliary \d / \d+ catalog tables (check BEFORE pg_class / pg_attribute because they join them!)
    if (contains_sql_ident(code_low, "pg_publication")) {
        return std::make_pair(make_empty_text_cols({"pubname", "prqual", "prattrs"}), std::string("SELECT 0"));
    }
    if (contains_sql_ident(code_low, "pg_constraint")) {
        return std::make_pair(make_empty_text_cols({"conname", "ontable", "condef"}), std::string("SELECT 0"));
    }
    if (contains_sql_ident(code_low, "pg_index") && !code_low.contains("relhasindex")) {
        return std::make_pair(make_empty_text_cols({"relname", "indisprimary", "indisunique", "indisclustered", "indisvalid", "pg_get_indexdef"}), std::string("SELECT 0"));
    }
    if (contains_sql_ident(code_low, "pg_inherits")) {
        return std::make_pair(make_empty_text_cols({"oid"}), std::string("SELECT 0"));
    }
    if (contains_sql_ident(code_low, "pg_policy")) {
        return std::make_pair(make_empty_text_cols({"polname", "polpermissive", "roles", "qual", "withcheck", "cmd"}), std::string("SELECT 0"));
    }
    if (contains_sql_ident(code_low, "pg_statistic_ext")) {
        return std::make_pair(make_empty_text_cols({"oid", "stxrelid", "nsp", "stxname", "columns"}), std::string("SELECT 0"));
    }
    if (contains_sql_ident(code_low, "pg_rewrite") || contains_sql_ident(code_low, "pg_trigger") || contains_sql_ident(code_low, "pg_rules")) {
        return std::make_pair(make_empty_text_cols({"name"}), std::string("SELECT 0"));
    }
    if (contains_sql_ident(code_low, "pg_get_viewdef")) {
        auto oid_f = extract_pg_oid_filter(low);
        auto rels = build_pg_relations(sess);
        std::string vsql;
        for (const auto& r : rels) {
            if (r.relkind == 'v' && (!oid_f.has_value() || r.oid == *oid_f)) { vsql = r.view_sql; break; }
        }
        return std::make_pair(make_single_text_table("pg_get_viewdef", vsql), std::string("SELECT 1"));
    }

    // 6. psql \d <table> / \d+ <table> step 3: pg_attribute column listing
    if (contains_sql_ident(code_low, "pg_attribute")) {
        auto oid_f = extract_pg_oid_filter(low);
        auto rels = build_pg_relations(sess);
        const PgRelEntry* target = nullptr;
        if (oid_f.has_value()) {
            for (const auto& r : rels) {
                if (r.oid == *oid_f) { target = &r; break; }
            }
        }
        bool verbose = low.contains("attstorage");
        ResultTable rt;
        ResultColumn c_nm;   c_nm.name = "attname"; c_nm.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_tp;   c_tp.name = "format_type"; c_tp.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_def;  c_def.name = "default"; c_def.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_nn;   c_nn.name = "attnotnull"; c_nn.dtype = WarpType::BOOL;
        ResultColumn c_coll; c_coll.name = "attcollation"; c_coll.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_id;   c_id.name = "attidentity"; c_id.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_gen;  c_gen.name = "attgenerated"; c_gen.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_sto;  c_sto.name = "attstorage"; c_sto.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_cmp;  c_cmp.name = "attcompression"; c_cmp.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_stat; c_stat.name = "attstattarget"; c_stat.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_desc; c_desc.name = "description"; c_desc.dtype = WarpType::GERMAN_STRING;

        if (target && target->meta) {
            for (const auto& cm : target->meta->columns) {
                push_gs_col(c_nm, cm.name);
                push_gs_col(c_tp, warp_type_to_pg_typename(cm.dtype, cm.decimal_precision, cm.decimal_scale));
                push_gs_col(c_def, "");
                c_nn.data.push_back(cm.has_nulls ? 0 : 1);
                push_gs_col(c_coll, "");
                push_gs_col(c_id, "");
                push_gs_col(c_gen, "");
                if (verbose) {
                    bool is_var = is_string(cm.dtype) || is_nested(cm.dtype);
                    push_gs_col(c_sto, is_var ? "x" : "p");
                    push_gs_col(c_cmp, "");
                    push_gs_col(c_stat, "");
                    push_gs_col(c_desc, "");
                }
                ++rt.num_rows;
            }
        }
        rt.columns = {std::move(c_nm), std::move(c_tp), std::move(c_def), std::move(c_nn),
                      std::move(c_coll), std::move(c_id), std::move(c_gen)};
        if (verbose) {
            rt.columns.push_back(std::move(c_sto));
            rt.columns.push_back(std::move(c_cmp));
            rt.columns.push_back(std::move(c_stat));
            rt.columns.push_back(std::move(c_desc));
        }
        return std::make_pair(std::move(rt), "SELECT " + std::to_string(rt.num_rows));
    }

    // 7. psql \d <table> step 2: pg_class metadata detail (SELECT c.relchecks, c.relkind, ...)
    if (contains_sql_ident(code_low, "pg_class") && code_low.contains("c.relchecks")) {
        auto oid_f = extract_pg_oid_filter(low);
        auto rels = build_pg_relations(sess);
        const PgRelEntry* target = nullptr;
        if (oid_f.has_value()) {
            for (const auto& r : rels) {
                if (r.oid == *oid_f) { target = &r; break; }
            }
        }
        ResultTable rt;
        auto add_col = [&](const char* nm, const std::string& val, bool has_row) {
            ResultColumn c; c.name = nm; c.dtype = WarpType::GERMAN_STRING;
            if (has_row) push_gs_col(c, val);
            rt.columns.push_back(std::move(c));
        };
        bool found = (target != nullptr);
        std::string rk = found ? std::string(1, target->relkind) : "r";
        std::string am = (found && target->relkind == 'r') ? "warpdb" : "";
        add_col("relchecks", "0", found);
        add_col("relkind", rk, found);
        add_col("relhasindex", "f", found);
        add_col("relhasrules", "f", found);
        add_col("relhastriggers", "f", found);
        add_col("relrowsecurity", "f", found);
        add_col("relforcerowsecurity", "f", found);
        add_col("relhasoids", "f", found);
        add_col("relispartition", "f", found);
        add_col("reloptions", "", found);
        add_col("reltablespace", "0", found);
        add_col("reloftype", "", found);
        add_col("relpersistence", "p", found);
        add_col("relreplident", "d", found);
        add_col("amname", am, found);
        rt.num_rows = found ? 1 : 0;
        return std::make_pair(std::move(rt), "SELECT " + std::to_string(rt.num_rows));
    }

    // 8. psql \d <table> step 1: relation OID lookup (SELECT c.oid, n.nspname, c.relname FROM pg_class ...)
    if (contains_sql_ident(code_low, "pg_class") && code_low.contains("select c.oid")) {
        auto pat = extract_pg_regex_pattern(low, "c.relname");
        auto rels = build_pg_relations(sess);
        ResultTable rt;
        ResultColumn c_oid; c_oid.name = "oid"; c_oid.dtype = WarpType::INT32;
        ResultColumn c_nsp; c_nsp.name = "nspname"; c_nsp.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_rel; c_rel.name = "relname"; c_rel.dtype = WarpType::GERMAN_STRING;
        for (const auto& r : rels) {
            if (!match_pg_pattern(r.name, pat)) continue;
            c_oid.data.insert(c_oid.data.end(), reinterpret_cast<const uint8_t*>(&r.oid),
                              reinterpret_cast<const uint8_t*>(&r.oid) + 4);
            push_gs_col(c_nsp, "public");
            push_gs_col(c_rel, r.name);
            ++rt.num_rows;
        }
        rt.columns = {std::move(c_oid), std::move(c_nsp), std::move(c_rel)};
        return std::make_pair(std::move(rt), "SELECT " + std::to_string(rt.num_rows));
    }

    // 9. psql \dt, \dt+, \dv, \d (no arg) relation list from pg_class
    if (contains_sql_ident(code_low, "pg_class")) {
        bool want_tables = true;
        bool want_views = true;
        size_t in_pos = low.find("relkind in (");
        if (in_pos != std::string::npos) {
            size_t end_p = low.find(')', in_pos);
            std::string klist = (end_p != std::string::npos) ? low.substr(in_pos, end_p - in_pos + 1) : "";
            want_tables = klist.contains("'r'");
            want_views = klist.contains("'v'");
        }
        auto pat = extract_pg_regex_pattern(low, "c.relname");
        bool verbose = code_low.contains("pg_table_size") || code_low.contains("relpersistence");
        auto rels = build_pg_relations(sess);

        ResultTable rt;
        ResultColumn c_sch;  c_sch.name = "Schema"; c_sch.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_nm;   c_nm.name = "Name"; c_nm.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_tp;   c_tp.name = "Type"; c_tp.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_own;  c_own.name = "Owner"; c_own.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_per;  c_per.name = "Persistence"; c_per.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_am;   c_am.name = "Access method"; c_am.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_sz;   c_sz.name = "Size"; c_sz.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_desc; c_desc.name = "Description"; c_desc.dtype = WarpType::GERMAN_STRING;

        for (const auto& r : rels) {
            if (r.relkind == 'r' && !want_tables) continue;
            if (r.relkind == 'v' && !want_views) continue;
            if (!match_pg_pattern(r.name, pat)) continue;
            push_gs_col(c_sch, "public");
            push_gs_col(c_nm, r.name);
            push_gs_col(c_tp, r.relkind == 'v' ? "view" : "table");
            push_gs_col(c_own, "warpdb");
            if (verbose) {
                push_gs_col(c_per, "permanent");
                push_gs_col(c_am, r.relkind == 'r' ? "warpdb" : "");
                uint64_t disk_b = 0;
                if (r.meta && !r.meta->is_inmem_shm) {
                    const std::string& p = !r.meta->v4_root_dir.empty() ? r.meta->v4_root_dir : r.meta->path;
                    disk_b = dir_total_bytes(p);
                }
                push_gs_col(c_sz, r.relkind == 'r' ? format_pretty_bytes(disk_b) : "0 bytes");
                push_gs_col(c_desc, "");
            }
            ++rt.num_rows;
        }
        rt.columns = {std::move(c_sch), std::move(c_nm), std::move(c_tp), std::move(c_own)};
        if (verbose) {
            rt.columns.push_back(std::move(c_per));
            rt.columns.push_back(std::move(c_am));
            rt.columns.push_back(std::move(c_sz));
            rt.columns.push_back(std::move(c_desc));
        }
        return std::make_pair(std::move(rt), "SELECT " + std::to_string(rt.num_rows));
    }

    // 10. psql \dn (pg_namespace)
    if (contains_sql_ident(code_low, "pg_namespace")) {
        ResultTable rt;
        rt.num_rows = 1;
        ResultColumn c_nm;  c_nm.name = "Name"; c_nm.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_own; c_own.name = "Owner"; c_own.dtype = WarpType::GERMAN_STRING;
        push_gs_col(c_nm, "public");
        push_gs_col(c_own, "warpdb");
        rt.columns = {std::move(c_nm), std::move(c_own)};
        return std::make_pair(std::move(rt), std::string("SELECT 1"));
    }

    // 11. Minimal pg_type catalog view
    if (contains_sql_ident(code_low, "pg_type")) {
        struct PgTy { int32_t oid; const char* name; };
        static constexpr PgTy kTypes[] = {
            {kOidBool, "bool"}, {kOidInt8, "int8"}, {kOidInt2, "int2"}, {kOidInt4, "int4"},
            {kOidText, "text"}, {kOidFloat4, "float4"}, {kOidFloat8, "float8"},
            {kOidVarchar, "varchar"}, {kOidDate, "date"}, {kOidTime, "time"},
            {kOidTimestamp, "timestamp"}, {kOidTimestamptz, "timestamptz"}, {kOidNumeric, "numeric"}
        };
        ResultTable rt;
        ResultColumn c_oid; c_oid.name = "oid"; c_oid.dtype = WarpType::INT32;
        ResultColumn c_nm;  c_nm.name = "typname"; c_nm.dtype = WarpType::GERMAN_STRING;
        for (const auto& t : kTypes) {
            c_oid.data.insert(c_oid.data.end(), reinterpret_cast<const uint8_t*>(&t.oid),
                              reinterpret_cast<const uint8_t*>(&t.oid) + 4);
            push_gs_col(c_nm, t.name);
            ++rt.num_rows;
        }
        rt.columns = {std::move(c_oid), std::move(c_nm)};
        return std::make_pair(std::move(rt), "SELECT " + std::to_string(rt.num_rows));
    }

    return std::nullopt;
}

ParamValue decode_pg_param(const uint8_t* data, int32_t len, int16_t fmt, int32_t oid) {
    ParamValue pv;
    if (len < 0) {
        pv.is_null = true;
        return pv;
    }
    if (fmt == 1) {
        if (oid == kOidBool && len == 1) {
            pv.dtype = WarpType::BOOL;
            pv.ival = data[0] ? 1 : 0;
            pv.dval = static_cast<double>(pv.ival);
            pv.sval = pv.ival ? "true" : "false";
            return pv;
        }
        if (oid == kOidInt2 && len == 2) {
            int16_t v = static_cast<int16_t>(get_u16_be(data));
            pv.dtype = WarpType::INT64; pv.ival = v; pv.dval = static_cast<double>(v); pv.sval = std::to_string(v);
            return pv;
        }
        if (oid == kOidInt4 && len == 4) {
            int32_t v = get_i32_be(data);
            pv.dtype = WarpType::INT64; pv.ival = v; pv.dval = static_cast<double>(v); pv.sval = std::to_string(v);
            return pv;
        }
        if (oid == kOidInt8 && len == 8) {
            int64_t v = get_i64_be(data);
            pv.dtype = WarpType::INT64; pv.ival = v; pv.dval = static_cast<double>(v); pv.sval = std::to_string(v);
            return pv;
        }
        if (oid == kOidFloat4 && len == 4) {
            uint32_t u = static_cast<uint32_t>(get_i32_be(data));
            float f = 0.0f; std::memcpy(&f, &u, 4);
            pv.dtype = WarpType::FLOAT64; pv.dval = static_cast<double>(f); pv.ival = static_cast<int64_t>(f);
            pv.sval = std::to_string(pv.dval);
            return pv;
        }
        if (oid == kOidFloat8 && len == 8) {
            uint64_t u = static_cast<uint64_t>(get_i64_be(data));
            double d = 0.0; std::memcpy(&d, &u, 8);
            pv.dtype = WarpType::FLOAT64; pv.dval = d; pv.ival = static_cast<int64_t>(d);
            pv.sval = std::to_string(d);
            return pv;
        }
        if (oid == kOidDate && len == 4) {
            int32_t d = get_i32_be(data) + kPgEpochDateOffsetDays;
            pv.dtype = WarpType::DATE32; pv.ival = d; pv.dval = static_cast<double>(d); pv.sval = format_date_literal(d);
            return pv;
        }
        if ((oid == kOidTimestamp || oid == kOidTimestamptz) && len == 8) {
            int64_t us = get_i64_be(data) + kPgEpochTimestampOffsetUs;
            pv.dtype = (oid == kOidTimestamptz) ? WarpType::TIMESTAMPTZ : WarpType::TIMESTAMP;
            pv.ival = us; pv.dval = static_cast<double>(us);
            pv.sval = format_timestamp_literal(us, oid == kOidTimestamptz);
            return pv;
        }
        if (oid == kOidTime && len == 8) {
            int64_t us = get_i64_be(data);
            pv.dtype = WarpType::TIME; pv.ival = us; pv.dval = static_cast<double>(us); pv.sval = format_time_literal(us);
            return pv;
        }
    }

    // Text format (or binary UTF-8 text); guard len == 0 so data == nullptr is never passed to std::string
    std::string txt = (len > 0 && data)
        ? std::string(reinterpret_cast<const char*>(data), static_cast<size_t>(len))
        : std::string();
    pv.sval = txt;
    if (oid == kOidBool) {
        std::string lo = to_lower(txt);
        pv.dtype = WarpType::BOOL;
        pv.ival = (lo == "t" || lo == "true" || lo == "1" || lo == "yes") ? 1 : 0;
        pv.dval = static_cast<double>(pv.ival);
        return pv;
    }
    if (oid == kOidInt2 || oid == kOidInt4 || oid == kOidInt8) {
        pv.dtype = WarpType::INT64;
        pv.ival = std::strtoll(txt.c_str(), nullptr, 10);
        pv.dval = static_cast<double>(pv.ival);
        return pv;
    }
    if (oid == kOidFloat4 || oid == kOidFloat8 || oid == kOidNumeric) {
        pv.dtype = WarpType::FLOAT64;
        pv.dval = std::strtod(txt.c_str(), nullptr);
        pv.ival = static_cast<int64_t>(pv.dval);
        return pv;
    }
    if (oid == kOidDate) {
        pv.dtype = WarpType::DATE32;
        pv.ival = parse_date_literal(txt);
        pv.dval = static_cast<double>(pv.ival);
        return pv;
    }
    if (oid == kOidTimestamp || oid == kOidTimestamptz) {
        pv.dtype = (oid == kOidTimestamptz) ? WarpType::TIMESTAMPTZ : WarpType::TIMESTAMP;
        pv.ival = parse_timestamp_literal(txt);
        pv.dval = static_cast<double>(pv.ival);
        return pv;
    }
    if (oid == kOidTime) {
        pv.dtype = WarpType::TIME;
        pv.ival = parse_time_literal(txt);
        pv.dval = static_cast<double>(pv.ival);
        return pv;
    }
    if (oid == kOidText || oid == kOidVarchar) {
        pv.dtype = WarpType::GERMAN_STRING;
        return pv;
    }

    // Untyped (oid == 0): populate ival / dval alongside sval so format_param_str works for any target SQL type
    if (!txt.empty()) {
        char* ep = nullptr;
        long long iv = std::strtoll(txt.c_str(), &ep, 10);
        if (ep == txt.c_str() + txt.size()) {
            pv.dtype = WarpType::INT64;
            pv.ival = static_cast<int64_t>(iv);
            pv.dval = static_cast<double>(iv);
            return pv;
        }
        char* ep2 = nullptr;
        double dv = std::strtod(txt.c_str(), &ep2);
        if (ep2 == txt.c_str() + txt.size()) {
            pv.dtype = WarpType::FLOAT64;
            pv.dval = dv;
            pv.ival = static_cast<int64_t>(dv);
            return pv;
        }
    }
    pv.dtype = WarpType::GERMAN_STRING;
    return pv;
}

// Active backend registry for Postgres CancelRequest (code 80877102)
struct ActiveConnEntry {
    int32_t pid = 0;
    int32_t secret_key = 0;
    Session* sess = nullptr;
};

std::mutex g_conns_mu;
std::vector<ActiveConnEntry> g_active_conns;
std::atomic<int32_t> g_next_conn_pid{1000};

void register_conn(int32_t pid, int32_t key, Session* sess) {
    std::lock_guard<std::mutex> lk(g_conns_mu);
    g_active_conns.push_back(ActiveConnEntry{pid, key, sess});
}

void unregister_conn(int32_t pid) {
    std::lock_guard<std::mutex> lk(g_conns_mu);
    g_active_conns.erase(
        std::remove_if(g_active_conns.begin(), g_active_conns.end(),
                       [pid](const ActiveConnEntry& e) { return e.pid == pid; }),
        g_active_conns.end());
}

void cancel_conn(int32_t pid, int32_t key) {
    std::lock_guard<std::mutex> lk(g_conns_mu);
    for (const auto& e : g_active_conns) {
        if (e.pid == pid && e.secret_key == key && e.sess) {
            e.sess->cancel();
            break;
        }
    }
}

bool is_loopback_bind_host(std::string_view h) {
    return h == "127.0.0.1" || h == "localhost" || h == "::1" || h == "[::1]";
}

bool const_time_eq(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
}

void handle_client(int cfd, PgWireConfig cfg) {
    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) ::close(fd); }
    } fdg{cfd};

    int one = 1;
    ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (cfg.io_timeout_sec > 0) {
        struct timeval tv{};
        tv.tv_sec = cfg.io_timeout_sec;
        tv.tv_usec = 0;
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }

    // Startup handshake loop (handles SSLRequest / GSSENCRequest / CancelRequest / StartupMessage)
    std::string db_name = "warpdb";
    for (;;) {
        uint8_t hdr[8];
        if (!sock_read_exact(cfd, hdr, 8, cfg.io_timeout_sec)) return;
        int32_t msg_len = get_i32_be(hdr);
        int32_t code = get_i32_be(hdr + 4);
        if (msg_len < 8 || msg_len > 65536) return;

        if (code == 80877103 || code == 80877104) {
            // SSLRequest / GSSENCRequest -> reject cleanly ('N') so client proceeds in cleartext
            if (msg_len != 8) return;
            uint8_t no = 'N';
            if (!sock_write_all(cfd, &no, 1)) return;
            continue;
        }
        if (code == 80877102) {
            // CancelRequest: exact 16-byte message (4 len + 4 code + 4 pid + 4 secret_key)
            if (msg_len == 16) {
                uint8_t cbuf[8];
                if (sock_read_exact(cfd, cbuf, 8, cfg.io_timeout_sec)) {
                    cancel_conn(get_i32_be(cbuf), get_i32_be(cbuf + 4));
                }
            }
            return;
        }
        if (code == 196608) {
            // Protocol v3.0 StartupMessage
            size_t rem = static_cast<size_t>(msg_len - 8);
            std::vector<uint8_t> body(rem);
            if (rem > 0 && !sock_read_exact(cfd, body.data(), rem, cfg.io_timeout_sec)) return;
            size_t pos = 0;
            while (pos < rem && body[pos] != 0) {
                std::string k, v;
                if (!read_cstr_bounded(body.data(), rem, pos, k)) return;
                if (!read_cstr_bounded(body.data(), rem, pos, v)) return;
                if (k == "database" && !v.empty()) db_name = std::move(v);
            }
            break;
        }
        return;
    }

    std::string req_pw = cfg.password;
    if (req_pw.empty()) {
        if (const char* ep = std::getenv("WARPDB_PASSWORD"); ep && *ep) req_pw = ep;
    }
    if (!req_pw.empty()) {
        // AuthenticationCleartextPassword (auth code 3)
        std::vector<uint8_t> auth_req;
        put_i32_be(auth_req, 3);
        if (!send_msg(cfd, 'R', auth_req)) return;
        uint8_t phdr[5];
        if (!sock_read_exact(cfd, phdr, 5, cfg.io_timeout_sec)) return;
        if (static_cast<char>(phdr[0]) != 'p') {
            send_error(cfd, "28P01", "password authentication failed");
            return;
        }
        int32_t plen = get_i32_be(phdr + 1);
        if (plen < 4 || plen > 4096) {
            send_error(cfd, "28P01", "password authentication failed");
            return;
        }
        size_t pbody_len = static_cast<size_t>(plen - 4);
        std::vector<uint8_t> pbody(pbody_len);
        if (pbody_len > 0 && !sock_read_exact(cfd, pbody.data(), pbody_len, cfg.io_timeout_sec)) return;
        std::string got_pw;
        size_t ppos = 0;
        if (!read_cstr_bounded(pbody.data(), pbody_len, ppos, got_pw) || !const_time_eq(got_pw, req_pw)) {
            send_error(cfd, "28P01", "password authentication failed");
            return;
        }
    }

    int32_t conn_pid = g_next_conn_pid.fetch_add(1, std::memory_order_relaxed);
    int32_t conn_key = generate_csprng_key();

    std::unique_ptr<Session> sess;
    try {
        sess = std::make_unique<Session>(cfg.db_dir, cfg.backend, "", cfg.threads, true);
        UdfPolicy pol = cfg.udf_policy;
        if (pol == UdfPolicy::Off && cfg.allow_cpp_udf) pol = UdfPolicy::Unrestricted;
        sess->set_udf_policy(pol);
        bool local_io = cfg.allow_local_io_explicit ? cfg.allow_local_io : is_loopback_bind_host(cfg.host);
        sess->set_allow_local_io(local_io);
    } catch (const std::exception& ex) {
        send_error(cfd, "08006", ex.what());
        return;
    }

    register_conn(conn_pid, conn_key, sess.get());
    struct ConnUnreg {
        int32_t pid;
        ~ConnUnreg() { unregister_conn(pid); }
    } cur{conn_pid};

    // AuthenticationOk
    {
        std::vector<uint8_t> ok;
        put_i32_be(ok, 0);
        if (!send_msg(cfd, 'R', ok)) return;
    }
    send_param_status(cfd, "server_version", std::string("16.0 (WarpDB ") + WARPDB_VERSION + ")");
    send_param_status(cfd, "server_encoding", "UTF8");
    send_param_status(cfd, "client_encoding", "UTF8");
    send_param_status(cfd, "DateStyle", "ISO, MDY");
    send_param_status(cfd, "TimeZone", "UTC");
    send_param_status(cfd, "standard_conforming_strings", "on");
    send_param_status(cfd, "integer_datetimes", "on");
    send_param_status(cfd, "is_superuser", "on");
    {
        std::vector<uint8_t> bkd;
        put_i32_be(bkd, conn_pid);
        put_i32_be(bkd, conn_key);
        if (!send_msg(cfd, 'K', bkd)) return;
    }
    send_ready(cfd, 'I');

    char tx_state = 'I';
    bool tx_aborted = false;
    bool skip_until_sync = false;
    std::unordered_map<std::string, PreparedStmt> stmts;
    std::unordered_map<std::string, PortalState> portals;

    auto refresh_tx_state = [&]() {
        if (!sess->in_transaction()) tx_aborted = false;
        tx_state = tx_aborted ? 'E' : (sess->in_transaction() ? 'T' : 'I');
    };
    auto check_tx_aborted_for_sql = [&](const std::string& qsql) -> bool {
        if (!tx_aborted) return false;
        std::string kw = first_sql_keyword(qsql);
        if (kw == "ROLLBACK" || kw == "ABORT" || kw == "END") {
            return false;
        }
        return true;
    };

    constexpr size_t kMaxStmtsPerConn = 1024;
    constexpr size_t kMaxPortalsPerConn = 1024;
    auto exec_portal = [&](PortalState& portal) {
        if (portal.executed) return;
        const std::string& qsql = portal.sql;
        if (check_tx_aborted_for_sql(qsql)) {
            throw std::runtime_error("25P02: current transaction is aborted, commands ignored until end of transaction block");
        }
        if (tx_aborted && first_sql_keyword(qsql) == "END") {
            sess->rollback_transaction();
            tx_aborted = false;
            tx_state = 'I';
            portal.cached_builtin = std::make_pair(ResultTable{}, std::string("ROLLBACK"));
            portal.executed = true;
            return;
        }
        if (auto bi = try_handle_pg_builtin(qsql, *sess, db_name, stmts, portals)) {
            portal.cached_builtin = std::move(*bi);
            portal.executed = true;
            return;
        }
        ExecOptions eopts;
        eopts.params = portal.params;
        portal.cached_exec = sess->execute(qsql, eopts);
        refresh_tx_state();
        portal.executed = true;
    };

    constexpr int32_t kMaxPgFrameBytes = 16 * 1024 * 1024;
    for (;;) {
        uint8_t hdr[5];
        if (!sock_read_exact(cfd, hdr, 5, cfg.io_timeout_sec)) break;
        char mtype = static_cast<char>(hdr[0]);
        int32_t mlen = get_i32_be(hdr + 1);
        if (mlen < 4 || mlen > kMaxPgFrameBytes) break;
        size_t body_len = static_cast<size_t>(mlen - 4);
        std::vector<uint8_t> body(body_len);
        if (body_len > 0 && !sock_read_exact(cfd, body.data(), body_len, cfg.io_timeout_sec)) break;

        if (mtype == 'X') break; // Terminate

        if (skip_until_sync) {
            if (mtype == 'S') {
                skip_until_sync = false;
                refresh_tx_state();
                send_ready(cfd, tx_state);
            }
            continue;
        }

        if (mtype == 'Q') {
            // Simple Query
            std::string qstr;
            if (body_len > 0) {
                const void* nul = std::memchr(body.data(), 0, body_len);
                size_t slen = nul ? static_cast<size_t>(static_cast<const uint8_t*>(nul) - body.data()) : body_len;
                qstr.assign(reinterpret_cast<const char*>(body.data()), slen);
            }
            auto parts = split_sql_statements(qstr);
            if (parts.empty()) {
                send_msg(cfd, 'I', {}); // EmptyQueryResponse
                send_ready(cfd, tx_state);
                continue;
            }
            for (const auto& s : parts) {
                try {
                    if (check_tx_aborted_for_sql(s)) {
                        send_error(cfd, "25P02", "current transaction is aborted, commands ignored until end of transaction block");
                        break;
                    }
                    if (tx_aborted && first_sql_keyword(s) == "END") {
                        sess->rollback_transaction();
                        tx_aborted = false;
                        tx_state = 'I';
                        send_command_complete(cfd, "ROLLBACK");
                        continue;
                    }
                    if (auto bi = try_handle_pg_builtin(s, *sess, db_name, stmts, portals)) {
                        if (!bi->first.columns.empty()) {
                            send_row_description(cfd, bi->first, {});
                            send_data_rows(cfd, bi->first, {});
                        }
                        send_command_complete(cfd, bi->second);
                    } else {
                        ExecResult er = sess->execute(s);
                        refresh_tx_state();
                        if (is_row_returning_sql(s) && !er.table.columns.empty()) {
                            send_row_description(cfd, er.table, {});
                            send_data_rows(cfd, er.table, {});
                        }
                        send_command_complete(cfd, make_command_tag(s, er.table));
                    }
                } catch (const std::exception& ex) {
                    std::string em = ex.what();
                    if (sess->in_transaction()) tx_aborted = true;
                    refresh_tx_state();
                    send_error(cfd, sqlstate_for_error(em), em);
                    break;
                }
            }
            send_ready(cfd, tx_state);
            continue;
        }

        if (mtype == 'P') {
            // Parse: stmt_name\0 query\0 int16 n_param_oids int32[n]
            try {
                size_t pos = 0;
                std::string sname, qsql;
                if (!read_cstr_bounded(body.data(), body_len, pos, sname)) {
                    throw std::runtime_error("Malformed Parse message (statement name)");
                }
                if (!read_cstr_bounded(body.data(), body_len, pos, qsql)) {
                    throw std::runtime_error("Malformed Parse message (query string)");
                }
                PreparedStmt ps;
                ps.sql = trim_sql(qsql);
                if (pos + 2 <= body_len) {
                    uint16_t n_oids = get_u16_be(body.data() + pos);
                    pos += 2;
                    if (static_cast<size_t>(n_oids) * 4 > body_len - pos) {
                        throw std::runtime_error("Malformed Parse message (param OIDs truncated)");
                    }
                    ps.param_oids.reserve(n_oids);
                    for (uint16_t k = 0; k < n_oids; ++k) {
                        ps.param_oids.push_back(get_i32_be(body.data() + pos));
                        pos += 4;
                    }
                }
                if (!stmts.contains(sname) && stmts.size() >= kMaxStmtsPerConn) {
                    throw std::runtime_error("Too many prepared statements on connection (limit 1024)");
                }
                stmts[sname] = std::move(ps);
                send_msg(cfd, '1', {}); // ParseComplete
            } catch (const std::exception& ex) {
                send_error(cfd, "08P01", ex.what());
                skip_until_sync = true;
            }
            continue;
        }

        if (mtype == 'B') {
            // Bind: portal\0 stmt\0 int16 n_pfmts int16[n] int16 n_pvals (int32 len + bytes)... int16 n_rfmts int16[n]
            try {
                size_t pos = 0;
                std::string pname, sname;
                if (!read_cstr_bounded(body.data(), body_len, pos, pname)) {
                    throw std::runtime_error("Malformed Bind (portal name)");
                }
                if (!read_cstr_bounded(body.data(), body_len, pos, sname)) {
                    throw std::runtime_error("Malformed Bind (statement name)");
                }
                auto sit = stmts.find(sname);
                if (sit == stmts.end()) throw std::runtime_error("Unknown prepared statement: " + sname);

                PortalState ps;
                ps.stmt_name = sname;
                ps.sql = sit->second.sql;

                if (pos + 2 > body_len) throw std::runtime_error("Malformed Bind (param formats)");
                uint16_t n_pf = get_u16_be(body.data() + pos); pos += 2;
                if (static_cast<size_t>(n_pf) * 2 > body_len - pos) {
                    throw std::runtime_error("Malformed Bind (param formats truncated)");
                }
                std::vector<int16_t> pfmts(n_pf);
                for (uint16_t k = 0; k < n_pf; ++k) {
                    pfmts[k] = static_cast<int16_t>(get_u16_be(body.data() + pos)); pos += 2;
                }

                if (pos + 2 > body_len) throw std::runtime_error("Malformed Bind (param values)");
                uint16_t n_pv = get_u16_be(body.data() + pos); pos += 2;
                for (uint16_t k = 0; k < n_pv; ++k) {
                    if (pos + 4 > body_len) throw std::runtime_error("Malformed Bind (param length truncated)");
                    int32_t vlen = get_i32_be(body.data() + pos); pos += 4;
                    if (vlen < -1) throw std::runtime_error("Malformed Bind (invalid param length)");
                    if (vlen > 0 && static_cast<size_t>(vlen) > body_len - pos) {
                        throw std::runtime_error("Malformed Bind (param value truncated)");
                    }
                    int16_t fmt = (n_pf == 0) ? 0 : (n_pf == 1 ? pfmts[0] : (k < n_pf ? pfmts[k] : 0));
                    int32_t oid = (k < sit->second.param_oids.size()) ? sit->second.param_oids[k] : 0;
                    const uint8_t* vptr = (vlen > 0) ? (body.data() + pos) : nullptr;
                    if (vlen > 0) pos += static_cast<size_t>(vlen);
                    ps.params[static_cast<int32_t>(k + 1)] = decode_pg_param(vptr, vlen, fmt, oid);
                }

                if (pos + 2 <= body_len) {
                    uint16_t n_rf = get_u16_be(body.data() + pos); pos += 2;
                    if (static_cast<size_t>(n_rf) * 2 > body_len - pos) {
                        throw std::runtime_error("Malformed Bind (result formats truncated)");
                    }
                    ps.res_formats.resize(n_rf);
                    for (uint16_t k = 0; k < n_rf; ++k) {
                        ps.res_formats[k] = static_cast<int16_t>(get_u16_be(body.data() + pos)); pos += 2;
                    }
                }
                if (!portals.contains(pname) && portals.size() >= kMaxPortalsPerConn) {
                    throw std::runtime_error("Too many active portals on connection (limit 1024)");
                }
                portals[pname] = std::move(ps);
                send_msg(cfd, '2', {}); // BindComplete
            } catch (const std::exception& ex) {
                send_error(cfd, "08P01", ex.what());
                skip_until_sync = true;
            }
            continue;
        }

        if (mtype == 'D') {
            // Describe: 'S' or 'P' + name\0
            try {
                if (body_len < 2) throw std::runtime_error("Malformed Describe");
                char dkind = static_cast<char>(body[0]);
                if (dkind != 'S' && dkind != 'P') throw std::runtime_error("Malformed Describe kind");
                size_t pos = 1;
                std::string dname;
                if (!read_cstr_bounded(body.data(), body_len, pos, dname)) {
                    throw std::runtime_error("Malformed Describe (unterminated name)");
                }
                if (dkind == 'S') {
                    auto sit = stmts.find(dname);
                    if (sit == stmts.end()) throw std::runtime_error("Unknown statement: " + dname);
                    std::vector<uint8_t> pd;
                    put_u16_be(pd, static_cast<uint16_t>(sit->second.param_oids.size()));
                    for (int32_t oid : sit->second.param_oids) put_i32_be(pd, oid);
                    send_msg(cfd, 't', pd); // ParameterDescription
                    send_msg(cfd, 'n', {}); // NoData (portal Describe supplies exact RowDescription)
                } else {
                    auto pit = portals.find(dname);
                    if (pit == portals.end()) throw std::runtime_error("Unknown portal: " + dname);
                    PortalState& ps = pit->second;
                    exec_portal(ps);
                    ps.described = true;
                    const std::string& qsql = ps.sql;
                    if (ps.cached_builtin.has_value()) {
                        if (!ps.cached_builtin->first.columns.empty()) {
                            send_row_description(cfd, ps.cached_builtin->first, ps.res_formats);
                        } else {
                            send_msg(cfd, 'n', {});
                        }
                    } else if (ps.cached_exec.has_value() && is_row_returning_sql(qsql) && !ps.cached_exec->table.columns.empty()) {
                        send_row_description(cfd, ps.cached_exec->table, ps.res_formats);
                    } else {
                        send_msg(cfd, 'n', {});
                    }
                }
            } catch (const std::exception& ex) {
                std::string em = ex.what();
                if (sess->in_transaction()) tx_aborted = true;
                refresh_tx_state();
                send_error(cfd, em.starts_with("25P02:") ? "25P02" : sqlstate_for_error(em), em);
                skip_until_sync = true;
            }
            continue;
        }

        if (mtype == 'E') {
            // Execute: portal\0 int32 max_rows
            try {
                size_t pos = 0;
                std::string pname;
                if (!read_cstr_bounded(body.data(), body_len, pos, pname) || pos + 4 > body_len) {
                    throw std::runtime_error("Malformed Execute message");
                }
                auto pit = portals.find(pname);
                if (pit == portals.end()) throw std::runtime_error("Unknown portal: " + pname);
                PortalState& ps = pit->second;
                const std::string& qsql = ps.sql;
                if (qsql.empty()) {
                    send_msg(cfd, 'I', {});
                    continue;
                }
                exec_portal(ps);
                if (ps.cached_builtin.has_value()) {
                    if (!ps.cached_builtin->first.columns.empty()) {
                        if (!ps.described) send_row_description(cfd, ps.cached_builtin->first, ps.res_formats);
                        send_data_rows(cfd, ps.cached_builtin->first, ps.res_formats);
                    }
                    send_command_complete(cfd, ps.cached_builtin->second);
                } else if (ps.cached_exec.has_value()) {
                    if (is_row_returning_sql(qsql) && !ps.cached_exec->table.columns.empty()) {
                        if (!ps.described) send_row_description(cfd, ps.cached_exec->table, ps.res_formats);
                        send_data_rows(cfd, ps.cached_exec->table, ps.res_formats);
                    }
                    send_command_complete(cfd, make_command_tag(qsql, ps.cached_exec->table));
                }
            } catch (const std::exception& ex) {
                std::string em = ex.what();
                if (sess->in_transaction()) tx_aborted = true;
                refresh_tx_state();
                send_error(cfd, em.starts_with("25P02:") ? "25P02" : sqlstate_for_error(em), em);
                skip_until_sync = true;
            }
            continue;
        }

        if (mtype == 'C') {
            // Close: 'S' or 'P' + name\0
            if (body_len < 2) {
                send_error(cfd, "08P01", "Malformed Close message");
                skip_until_sync = true;
                continue;
            }
            char ckind = static_cast<char>(body[0]);
            size_t pos = 1;
            std::string cname;
            if ((ckind != 'S' && ckind != 'P') || !read_cstr_bounded(body.data(), body_len, pos, cname)) {
                send_error(cfd, "08P01", "Malformed Close message");
                skip_until_sync = true;
                continue;
            }
            if (ckind == 'S') stmts.erase(cname);
            else portals.erase(cname);
            send_msg(cfd, '3', {}); // CloseComplete
            continue;
        }

        if (mtype == 'H') {
            // Flush
            continue;
        }

        if (mtype == 'S') {
            // Sync
            send_ready(cfd, tx_state);
            continue;
        }

        send_error(cfd, "08P01", "Unsupported pgwire message type");
        skip_until_sync = true;
    }
}

}  // namespace

int run_pgwire_server(const PgWireConfig& cfg) {
    g_pgwire_stop.store(false, std::memory_order_release);
    struct sigaction sa{};
    sa.sa_handler = pgwire_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    struct addrinfo* res = nullptr;
    std::string port_s = std::to_string(cfg.port);
    int rc = ::getaddrinfo(cfg.host.c_str(), port_s.c_str(), &hints, &res);
    if (rc != 0 || !res) {
        std::fprintf(stderr, "warpdb serve: getaddrinfo failed for %s:%d\n", cfg.host.c_str(), cfg.port);
        return 1;
    }

    int lfd = -1;
    for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        lfd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (lfd < 0) continue;
        int one = 1;
        ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (::bind(lfd, rp->ai_addr, rp->ai_addrlen) == 0 && ::listen(lfd, 128) == 0) break;
        ::close(lfd);
        lfd = -1;
    }
    ::freeaddrinfo(res);
    if (lfd < 0) {
        std::fprintf(stderr, "warpdb serve: failed to bind/listen on %s:%d (%s)\n",
                     cfg.host.c_str(), cfg.port, std::strerror(errno));
        return 1;
    }

    if (!cfg.quiet) {
        std::printf("WarpDB %s pgwire v3 server listening on %s:%d (db=%s)\n",
                    WARPDB_VERSION, cfg.host.c_str(), cfg.port, cfg.db_dir.empty() ? ":memory:" : cfg.db_dir.c_str());
        std::fflush(stdout);
    }
    const char* env_pw = std::getenv("WARPDB_PASSWORD");
    bool has_pw = !cfg.password.empty() || (env_pw && *env_pw);
    if (!is_loopback_bind_host(cfg.host) && !has_pw) {
        std::fprintf(stderr, "warpdb serve WARNING: binding non-loopback address %s without --password/WARPDB_PASSWORD (local file I/O is disabled by default)\n",
                     cfg.host.c_str());
    }

    int32_t max_conns = cfg.max_connections > 0 ? cfg.max_connections : 128;
    std::mutex active_mu;
    std::condition_variable active_cv;
    int32_t active_workers = 0;

    while (!g_pgwire_stop.load(std::memory_order_acquire)) {
        struct pollfd pfd{};
        pfd.fd = lfd;
        pfd.events = POLLIN;
        int prc = ::poll(&pfd, 1, 100);
        if (prc <= 0) continue;
        if (pfd.revents & POLLIN) {
            struct sockaddr_storage ss{};
            socklen_t slen = sizeof(ss);
            int cfd = ::accept(lfd, reinterpret_cast<struct sockaddr*>(&ss), &slen);
            if (cfd >= 0) {
                bool accepted = false;
                {
                    std::lock_guard<std::mutex> lk(active_mu);
                    if (active_workers < max_conns) {
                        ++active_workers;
                        accepted = true;
                    }
                }
                if (!accepted) {
                    send_error(cfd, "53300", "too many connections");
                    ::close(cfd);
                    continue;
                }
                std::thread([cfd, cfg, &active_mu, &active_cv, &active_workers]() {
                    try {
                        handle_client(cfd, cfg);
                    } catch (...) {}
                    {
                        std::lock_guard<std::mutex> lk(active_mu);
                        --active_workers;
                        active_cv.notify_all();
                    }
                }).detach();
            }
        }
    }

    ::close(lfd);
    {
        std::unique_lock<std::mutex> lk(active_mu);
        active_cv.wait(lk, [&]() { return active_workers == 0; });
    }
    return 0;
}

}  // namespace warpdb
