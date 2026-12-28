#pragma once

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace warpdb {

struct JsonValue {
    enum class Kind { Null, Bool, Int, Double, String, Array, Object };
    Kind kind = Kind::Null;
    bool bval = false;
    int64_t ival = 0;
    double dval = 0.0;
    std::string sval;
    std::vector<JsonValue> arr;
    std::map<std::string, JsonValue> obj;

    bool is_null() const { return kind == Kind::Null; }
    bool is_bool() const { return kind == Kind::Bool; }
    bool is_int() const { return kind == Kind::Int; }
    bool is_double() const { return kind == Kind::Double; }
    bool is_number() const { return kind == Kind::Int || kind == Kind::Double; }
    bool is_string() const { return kind == Kind::String; }
    bool is_array() const { return kind == Kind::Array; }
    bool is_object() const { return kind == Kind::Object; }

    double as_double() const { return kind == Kind::Int ? static_cast<double>(ival) : dval; }
    int64_t as_int() const {
        if (kind == Kind::Int) return ival;
        if (kind == Kind::Double) {
            if (!std::isfinite(dval) || dval < -9223372036854775808.0 || dval >= 9223372036854775808.0) {
                throw std::runtime_error("JSON number out of int64 range");
            }
            return static_cast<int64_t>(dval);
        }
        return 0;
    }

    bool has(const std::string& k) const { return kind == Kind::Object && obj.contains(k); }
    const JsonValue& at(const std::string& k) const {
        auto it = obj.find(k);
        if (it == obj.end()) throw std::runtime_error("JSON missing key: " + k);
        return it->second;
    }
};

class JsonParser {
public:
    explicit JsonParser(std::string_view src) : s_(src), pos_(0) {}

    JsonValue parse() {
        // Strip optional UTF-8 BOM
        if (s_.size() >= 3 &&
            static_cast<uint8_t>(s_[0]) == 0xEF &&
            static_cast<uint8_t>(s_[1]) == 0xBB &&
            static_cast<uint8_t>(s_[2]) == 0xBF) {
            pos_ = 3;
        }
        skip_ws();
        JsonValue v = parse_val();
        skip_ws();
        if (pos_ != s_.size()) {
            throw std::runtime_error("Unexpected trailing characters in JSON");
        }
        return v;
    }

private:
    static constexpr int kMaxJsonDepth = 128;
    std::string_view s_;
    size_t pos_;
    int depth_ = 0;

    void skip_ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' || s_[pos_] == '\r')) {
            ++pos_;
        }
    }

    char peek() const { return pos_ < s_.size() ? s_[pos_] : '\0'; }

    JsonValue parse_val() {
        if (++depth_ > kMaxJsonDepth) {
            --depth_;
            throw std::runtime_error("Maximum JSON nesting depth (128) exceeded");
        }
        struct Pop { int& d; ~Pop() { --d; } } pop{depth_};
        skip_ws();
        char c = peek();
        if (c == '{') return parse_obj();
        if (c == '[') return parse_arr();
        if (c == '"') return parse_str_val();
        if (c == 't') { expect("true"); JsonValue v; v.kind = JsonValue::Kind::Bool; v.bval = true; return v; }
        if (c == 'f') { expect("false"); JsonValue v; v.kind = JsonValue::Kind::Bool; v.bval = false; return v; }
        if (c == 'n') { expect("null"); return JsonValue{}; }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return parse_num();
        throw std::runtime_error(std::string("Unexpected JSON char: ") + c);
    }

    void expect(const char* lit) {
        while (*lit) {
            if (pos_ >= s_.size() || s_[pos_] != *lit) throw std::runtime_error("Invalid JSON literal");
            ++pos_;
            ++lit;
        }
    }

    std::string parse_str() {
        if (peek() != '"') throw std::runtime_error("Expected JSON string");
        ++pos_;
        std::string out;
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return out;
            if (c == '\\') {
                if (pos_ >= s_.size()) throw std::runtime_error("Unterminated JSON escape");
                char e = s_[pos_++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        auto parse_hex4 = [&](size_t at, uint32_t& val) -> bool {
                            if (at + 4 > s_.size()) return false;
                            uint32_t v = 0;
                            for (int k = 0; k < 4; ++k) {
                                char h = s_[at + static_cast<size_t>(k)];
                                v <<= 4;
                                if (h >= '0' && h <= '9') v |= static_cast<uint32_t>(h - '0');
                                else if (h >= 'a' && h <= 'f') v |= static_cast<uint32_t>(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') v |= static_cast<uint32_t>(h - 'A' + 10);
                                else return false;
                            }
                            val = v;
                            return true;
                        };
                        uint32_t code = 0;
                        if (!parse_hex4(pos_, code)) throw std::runtime_error("Bad \\u escape");
                        pos_ += 4;
                        if (code >= 0xD800U && code <= 0xDBFFU) {
                            uint32_t lo = 0;
                            if (pos_ + 6 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u' &&
                                parse_hex4(pos_ + 2, lo) && lo >= 0xDC00U && lo <= 0xDFFFU) {
                                pos_ += 6;
                                code = 0x10000U + ((code - 0xD800U) << 10) + (lo - 0xDC00U);
                            } else {
                                code = 0xFFFDU;
                            }
                        } else if (code >= 0xDC00U && code <= 0xDFFFU) {
                            code = 0xFFFDU;
                        }
                        if (code < 0x80U) {
                            out.push_back(static_cast<char>(code));
                        } else if (code < 0x800U) {
                            out.push_back(static_cast<char>(0xC0U | (code >> 6)));
                            out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
                        } else if (code < 0x10000U) {
                            out.push_back(static_cast<char>(0xE0U | (code >> 12)));
                            out.push_back(static_cast<char>(0x80U | ((code >> 6) & 0x3FU)));
                            out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
                        } else {
                            out.push_back(static_cast<char>(0xF0U | (code >> 18)));
                            out.push_back(static_cast<char>(0x80U | ((code >> 12) & 0x3FU)));
                            out.push_back(static_cast<char>(0x80U | ((code >> 6) & 0x3FU)));
                            out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
                        }
                        break;
                    }
                    default:
                        throw std::runtime_error(std::string("Invalid JSON escape sequence: \\") + e);
                }
            } else if (static_cast<unsigned char>(c) < 0x20U) {
                throw std::runtime_error("Unescaped control character in JSON string");
            } else {
                out.push_back(c);
            }
        }
        throw std::runtime_error("Unterminated JSON string");
    }

    JsonValue parse_str_val() {
        JsonValue v;
        v.kind = JsonValue::Kind::String;
        v.sval = parse_str();
        return v;
    }

    JsonValue parse_num() {
        size_t start = pos_;
        bool is_flt = false;
        bool neg = false;
        if (peek() == '-') {
            neg = true;
            ++pos_;
        }
        size_t int_start = pos_;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (pos_ == int_start) {
            throw std::runtime_error("Invalid JSON number (missing digits)");
        }
        if (peek() == '.') {
            is_flt = true;
            ++pos_;
            size_t frac_start = pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
            if (pos_ == frac_start) {
                throw std::runtime_error("Invalid JSON number (missing fractional digits)");
            }
        }
        if (peek() == 'e' || peek() == 'E') {
            is_flt = true;
            ++pos_;
            if (peek() == '+' || peek() == '-') ++pos_;
            size_t exp_start = pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
            if (pos_ == exp_start) {
                throw std::runtime_error("Invalid JSON number (missing exponent digits)");
            }
        }
        std::string_view sv = s_.substr(start, pos_ - start);
        JsonValue v;
        if (!is_flt) {
            // Exact overflow-safe unsigned accumulation into int64_t; widen to double on overflow.
            uint64_t acc = 0;
            bool overflow = false;
            constexpr uint64_t kAbsMin = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1ULL;
            const uint64_t limit = neg ? kAbsMin : static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
            for (size_t i = int_start; i < pos_; ++i) {
                uint64_t d = static_cast<uint64_t>(s_[i] - '0');
                if (acc > (limit - d) / 10ULL) {
                    overflow = true;
                    break;
                }
                acc = acc * 10ULL + d;
            }
            if (!overflow) {
                v.kind = JsonValue::Kind::Int;
                if (neg) {
                    v.ival = (acc == kAbsMin) ? std::numeric_limits<int64_t>::min()
                                              : -static_cast<int64_t>(acc);
                } else {
                    v.ival = static_cast<int64_t>(acc);
                }
                return v;
            }
        }
        std::string tok(sv);
        errno = 0;
        char* endp = nullptr;
        double dv = std::strtod(tok.c_str(), &endp);
        if (endp != tok.c_str() + tok.size() || !std::isfinite(dv)) {
            throw std::runtime_error("Invalid or out-of-range JSON number: " + tok);
        }
        v.kind = JsonValue::Kind::Double;
        v.dval = dv;
        return v;
    }

    JsonValue parse_arr() {
        ++pos_;
        JsonValue v;
        v.kind = JsonValue::Kind::Array;
        skip_ws();
        if (peek() == ']') { ++pos_; return v; }
        for (;;) {
            v.arr.push_back(parse_val());
            skip_ws();
            if (peek() == ',') { ++pos_; continue; }
            if (peek() == ']') { ++pos_; break; }
            throw std::runtime_error("Expected ',' or ']' in JSON array");
        }
        return v;
    }

    JsonValue parse_obj() {
        ++pos_;
        JsonValue v;
        v.kind = JsonValue::Kind::Object;
        skip_ws();
        if (peek() == '}') { ++pos_; return v; }
        for (;;) {
            skip_ws();
            std::string k = parse_str();
            skip_ws();
            if (peek() != ':') throw std::runtime_error("Expected ':' in JSON object");
            ++pos_;
            v.obj[k] = parse_val();
            skip_ws();
            if (peek() == ',') { ++pos_; continue; }
            if (peek() == '}') { ++pos_; break; }
            throw std::runtime_error("Expected ',' or '}' in JSON object");
        }
        return v;
    }
};

inline JsonValue parse_json(std::string_view src) {
    return JsonParser(src).parse();
}

inline std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

}  // namespace warpdb
