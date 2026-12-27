#include "warpdb/pgwire.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unordered_map>
#include <vector>
#include <unistd.h>

#include "warpdb/german_string.hpp"
#include "warpdb/runtime.hpp"
#include "warpdb/storage.hpp"
#include "warpdb/types.hpp"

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

bool sock_read_exact(int fd, void* dst, size_t len) {
    auto* p = static_cast<uint8_t*>(dst);
    size_t got = 0;
    while (got < len) {
        if (g_pgwire_stop.load(std::memory_order_acquire)) return false;
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int prc = ::poll(&pfd, 1, 200);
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
    char buf[64];
    switch (col.dtype) {
        case WarpType::BOOL:
            return col.data[static_cast<size_t>(row)] ? "t" : "f";
        case WarpType::INT32:
            std::snprintf(buf, sizeof(buf), "%d", reinterpret_cast<const int32_t*>(col.data.data())[row]);
            return buf;
        case WarpType::INT64:
            std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(reinterpret_cast<const int64_t*>(col.data.data())[row]));
            return buf;
        case WarpType::FLOAT32:
            std::snprintf(buf, sizeof(buf), "%.9g", static_cast<double>(reinterpret_cast<const float*>(col.data.data())[row]));
            return buf;
        case WarpType::FLOAT64:
            std::snprintf(buf, sizeof(buf), "%.17g", reinterpret_cast<const double*>(col.data.data())[row]);
            return buf;
        case WarpType::DATE32:
            return format_date_literal(reinterpret_cast<const int32_t*>(col.data.data())[row]);
        case WarpType::TIME:
            return format_time_literal(reinterpret_cast<const int64_t*>(col.data.data())[row]);
        case WarpType::TIMESTAMP:
            return format_timestamp_literal(reinterpret_cast<const int64_t*>(col.data.data())[row], false);
        case WarpType::TIMESTAMPTZ:
            return format_timestamp_literal(reinterpret_cast<const int64_t*>(col.data.data())[row], true);
        case WarpType::DECIMAL64:
            return format_decimal_i128(static_cast<__int128>(reinterpret_cast<const int64_t*>(col.data.data())[row]), col.decimal_scale);
        case WarpType::DECIMAL128:
            return format_decimal_i128(reinterpret_cast<const __int128*>(col.data.data())[row], col.decimal_scale);
        case WarpType::DICT_STRING: {
            int32_t code = reinterpret_cast<const int32_t*>(col.data.data())[row];
            if (code >= 0 && static_cast<size_t>(code) < col.dict_values.size()) return col.dict_values[static_cast<size_t>(code)];
            return "";
        }
        case WarpType::GERMAN_STRING:
            return gs_decode(reinterpret_cast<const GermanString*>(col.data.data())[row], col.blob.data());
        case WarpType::LIST:
        case WarpType::STRUCT:
        case WarpType::MAP:
            return format_nested_cell(col, row, true);
    }
    return "";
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

// Split semicolon-delimited SQL statements respecting '...', "...", and $$...$$
std::vector<std::string> split_sql_statements(std::string_view sql) {
    std::vector<std::string> stmts;
    size_t start = 0;
    size_t i = 0;
    bool in_sq = false, in_dq = false, in_dollar = false;
    while (i < sql.size()) {
        char c = sql[i];
        if (in_dollar) {
            if (c == '$' && i + 1 < sql.size() && sql[i + 1] == '$') {
                in_dollar = false;
                i += 2;
                continue;
            }
            ++i;
            continue;
        }
        if (in_sq) {
            if (c == '\'' && i + 1 < sql.size() && sql[i + 1] == '\'') { i += 2; continue; }
            if (c == '\'') in_sq = false;
            ++i;
            continue;
        }
        if (in_dq) {
            if (c == '"') in_dq = false;
            ++i;
            continue;
        }
        if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
            while (i < sql.size() && sql[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
            i += 2;
            while (i + 1 < sql.size() && !(sql[i] == '*' && sql[i + 1] == '/')) ++i;
            if (i + 1 < sql.size()) i += 2;
            continue;
        }
        if (c == '\'') { in_sq = true; ++i; continue; }
        if (c == '"') { in_dq = true; ++i; continue; }
        if (c == '$' && i + 1 < sql.size() && sql[i + 1] == '$') { in_dollar = true; i += 2; continue; }
        if (c == ';') {
            std::string part = trim_sql(sql.substr(start, i - start));
            if (!part.empty()) stmts.push_back(std::move(part));
            start = i + 1;
        }
        ++i;
    }
    std::string tail = trim_sql(sql.substr(start));
    if (!tail.empty()) stmts.push_back(std::move(tail));
    return stmts;
}

std::string first_sql_keyword(std::string_view s) {
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    size_t st = i;
    while (i < s.size() && (std::isalpha(static_cast<unsigned char>(s[i])) || s[i] == '_')) ++i;
    return to_upper(s.substr(st, i - st));
}

std::string make_command_tag(const std::string& sql, const ResultTable& tbl) {
    std::string kw = first_sql_keyword(sql);
    if (kw == "SELECT" || kw == "WITH" || kw == "SHOW" || kw == "PRAGMA" || kw == "DESCRIBE" || kw == "EXPLAIN") {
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
    return kw == "SELECT" || kw == "WITH" || kw == "SHOW" || kw == "PRAGMA" || kw == "DESCRIBE" || kw == "EXPLAIN";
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

// Handle Postgres catalog / startup introspection queries cleanly
std::optional<std::pair<ResultTable, std::string>> try_handle_pg_builtin(
    const std::string& sql,
    const Session& sess,
    const std::string& db_name) {
    std::string low = to_lower(trim_sql(sql));
    std::string kw = first_sql_keyword(sql);

    if (kw == "DEALLOCATE") {
        return std::make_pair(ResultTable{}, std::string("DEALLOCATE"));
    }
    if (kw == "DISCARD") {
        return std::make_pair(ResultTable{}, std::string("DISCARD ALL"));
    }
    if (kw == "RESET") {
        return std::make_pair(ResultTable{}, std::string("RESET"));
    }

    if (low == "select version()" || low == "select pg_catalog.version()") {
        return std::make_pair(make_single_text_table("version", "PostgreSQL 16.0 on WarpDB 1.3.0 (native C++23)"),
                              std::string("SELECT 1"));
    }
    if (low == "select current_database()" || low == "select pg_catalog.current_database()") {
        return std::make_pair(make_single_text_table("current_database", db_name.empty() ? "warpdb" : db_name),
                              std::string("SELECT 1"));
    }
    if (low == "select current_schema()" || low == "select pg_catalog.current_schema()") {
        return std::make_pair(make_single_text_table("current_schema", "public"), std::string("SELECT 1"));
    }
    if (low == "show server_version") {
        return std::make_pair(make_single_text_table("server_version", "16.0 (WarpDB 1.3.0)"), std::string("SHOW"));
    }
    if (low == "show transaction_isolation" || low == "show default_transaction_isolation") {
        return std::make_pair(make_single_text_table("transaction_isolation", "read committed"), std::string("SHOW"));
    }
    if (low == "show standard_conforming_strings") {
        return std::make_pair(make_single_text_table("standard_conforming_strings", "on"), std::string("SHOW"));
    }
    if (low == "show client_encoding") {
        return std::make_pair(make_single_text_table("client_encoding", "UTF8"), std::string("SHOW"));
    }

    // Minimal pg_tables & information_schema.tables catalog view
    if (kw == "SELECT" && (low.contains("pg_tables") || low.contains("information_schema.tables"))) {
        bool info_sch = low.contains("information_schema");
        size_t from_pos = low.find(" from ");
        std::string proj = (from_pos != std::string::npos) ? low.substr(6, from_pos - 6) : "*";
        bool want_all = proj.contains('*');
        bool want_sch = want_all || proj.contains("schemaname") || proj.contains("table_schema");
        bool want_nm  = want_all || proj.contains("tablename") || proj.contains("table_name");
        bool want_tp  = want_all || proj.contains("tableowner") || proj.contains("table_type");
        if (!want_sch && !want_nm && !want_tp) { want_sch = want_nm = want_tp = true; }

        ResultTable rt;
        ResultColumn c_sch; c_sch.name = info_sch ? "table_schema" : "schemaname"; c_sch.dtype = WarpType::GERMAN_STRING;
        ResultColumn c_nm;  c_nm.name  = info_sch ? "table_name" : "tablename";   c_nm.dtype  = WarpType::GERMAN_STRING;
        ResultColumn c_tp;  c_tp.name  = info_sch ? "table_type" : "tableowner";  c_tp.dtype  = WarpType::GERMAN_STRING;
        std::vector<std::string> tnames;
        for (const auto& kv : sess.tables()) tnames.push_back(kv.second->name);
        std::sort(tnames.begin(), tnames.end());
        for (const auto& tn : tnames) {
            if (want_sch) push_gs_col(c_sch, "public");
            if (want_nm) push_gs_col(c_nm, tn);
            if (want_tp) push_gs_col(c_tp, info_sch ? "BASE TABLE" : "warpdb");
            ++rt.num_rows;
        }
        if (want_sch) rt.columns.push_back(std::move(c_sch));
        if (want_nm) rt.columns.push_back(std::move(c_nm));
        if (want_tp) rt.columns.push_back(std::move(c_tp));
        return std::make_pair(std::move(rt), "SELECT " + std::to_string(rt.num_rows));
    }

    // Minimal pg_type catalog view
    if (kw == "SELECT" && low.contains("pg_type")) {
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

    // Text format (or binary UTF-8 text)
    std::string txt(reinterpret_cast<const char*>(data), static_cast<size_t>(len));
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

struct PreparedStmt {
    std::string sql;
    std::vector<int32_t> param_oids;
};

struct PortalState {
    std::string stmt_name;
    std::map<int32_t, ParamValue> params;
    std::vector<int16_t> res_formats;
    std::optional<ExecResult> cached_exec;
    std::optional<std::pair<ResultTable, std::string>> cached_builtin;
    bool executed = false;
    bool described = false;
};

void handle_client(int cfd, PgWireConfig cfg) {
    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) ::close(fd); }
    } fdg{cfd};

    int one = 1;
    ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    // Startup handshake loop (handles SSLRequest / GSSENCRequest / CancelRequest / StartupMessage)
    std::string db_name = "warpdb";
    for (;;) {
        uint8_t hdr[8];
        if (!sock_read_exact(cfd, hdr, 8)) return;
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
                if (sock_read_exact(cfd, cbuf, 8)) {
                    cancel_conn(get_i32_be(cbuf), get_i32_be(cbuf + 4));
                }
            }
            return;
        }
        if (code == 196608) {
            // Protocol v3.0 StartupMessage
            size_t rem = static_cast<size_t>(msg_len - 8);
            std::vector<uint8_t> body(rem);
            if (rem > 0 && !sock_read_exact(cfd, body.data(), rem)) return;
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

    int32_t conn_pid = g_next_conn_pid.fetch_add(1, std::memory_order_relaxed);
    int32_t conn_key = generate_csprng_key();

    std::unique_ptr<Session> sess;
    try {
        sess = std::make_unique<Session>(cfg.db_dir, cfg.backend, "", cfg.threads, true);
        UdfPolicy pol = cfg.udf_policy;
        if (pol == UdfPolicy::Off && cfg.allow_cpp_udf) pol = UdfPolicy::Unrestricted;
        sess->set_udf_policy(pol);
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
    send_param_status(cfd, "server_version", "16.0 (WarpDB 1.3.0)");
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
    bool skip_until_sync = false;
    std::unordered_map<std::string, PreparedStmt> stmts;
    std::unordered_map<std::string, PortalState> portals;

    auto exec_portal = [&](PortalState& portal) {
        if (portal.executed) return;
        auto sit = stmts.find(portal.stmt_name);
        if (sit == stmts.end()) throw std::runtime_error("Unknown prepared statement: " + portal.stmt_name);
        const std::string& qsql = sit->second.sql;
        if (auto bi = try_handle_pg_builtin(qsql, *sess, db_name)) {
            portal.cached_builtin = std::move(*bi);
            portal.executed = true;
            return;
        }
        ExecOptions eopts;
        eopts.params = portal.params;
        portal.cached_exec = sess->execute(qsql, eopts);
        tx_state = sess->in_transaction() ? 'T' : 'I';
        portal.executed = true;
    };

    constexpr int32_t kMaxPgFrameBytes = 16 * 1024 * 1024;
    for (;;) {
        uint8_t hdr[5];
        if (!sock_read_exact(cfd, hdr, 5)) break;
        char mtype = static_cast<char>(hdr[0]);
        int32_t mlen = get_i32_be(hdr + 1);
        if (mlen < 4 || mlen > kMaxPgFrameBytes) break;
        size_t body_len = static_cast<size_t>(mlen - 4);
        std::vector<uint8_t> body(body_len);
        if (body_len > 0 && !sock_read_exact(cfd, body.data(), body_len)) break;

        if (mtype == 'X') break; // Terminate

        if (skip_until_sync) {
            if (mtype == 'S') {
                skip_until_sync = false;
                tx_state = sess->in_transaction() ? 'T' : 'I';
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
                    if (auto bi = try_handle_pg_builtin(s, *sess, db_name)) {
                        if (!bi->first.columns.empty()) {
                            send_row_description(cfd, bi->first, {});
                            send_data_rows(cfd, bi->first, {});
                        }
                        send_command_complete(cfd, bi->second);
                    } else {
                        ExecResult er = sess->execute(s);
                        tx_state = sess->in_transaction() ? 'T' : 'I';
                        if (is_row_returning_sql(s) && !er.table.columns.empty()) {
                            send_row_description(cfd, er.table, {});
                            send_data_rows(cfd, er.table, {});
                        }
                        send_command_complete(cfd, make_command_tag(s, er.table));
                    }
                } catch (const std::exception& ex) {
                    std::string em = ex.what();
                    tx_state = sess->in_transaction() ? 'T' : 'I';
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
                    const std::string& qsql = stmts.at(ps.stmt_name).sql;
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
                tx_state = sess->in_transaction() ? 'T' : 'I';
                send_error(cfd, sqlstate_for_error(em), em);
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
                const std::string& qsql = stmts.at(ps.stmt_name).sql;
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
                tx_state = sess->in_transaction() ? 'T' : 'I';
                send_error(cfd, sqlstate_for_error(em), em);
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
        std::printf("WarpDB 1.3.0 pgwire v3 server listening on %s:%d (db=%s)\n",
                    cfg.host.c_str(), cfg.port, cfg.db_dir.empty() ? ":memory:" : cfg.db_dir.c_str());
        std::fflush(stdout);
    }

    std::vector<std::thread> workers;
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
                workers.emplace_back([cfd, cfg]() { handle_client(cfd, cfg); });
            }
        }
    }

    ::close(lfd);
    for (auto& th : workers) {
        if (th.joinable()) th.join();
    }
    return 0;
}

}  // namespace warpdb
