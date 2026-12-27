#pragma once

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
    int64_t as_int() const { return kind == Kind::Int ? ival : static_cast<int64_t>(dval); }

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
        skip_ws();
        JsonValue v = parse_val();
        skip_ws();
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
                        if (pos_ + 4 > s_.size()) throw std::runtime_error("Bad \\u escape");
                        unsigned code = 0;
                        for (int k = 0; k < 4; ++k) {
                            char h = s_[pos_++];
                            code <<= 4;
                            if (h >= '0' && h <= '9') code |= static_cast<unsigned>(h - '0');
                            else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned>(h - 'A' + 10);
                        }
                        if (code < 0x80) {
                            out.push_back(static_cast<char>(code));
                        } else if (code < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        }
                        break;
                    }
                    default: out.push_back(e); break;
                }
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
        if (peek() == '-') ++pos_;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (peek() == '.') {
            is_flt = true;
            ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (peek() == 'e' || peek() == 'E') {
            is_flt = true;
            ++pos_;
            if (peek() == '+' || peek() == '-') ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        std::string tok(s_.substr(start, pos_ - start));
        JsonValue v;
        if (is_flt) {
            v.kind = JsonValue::Kind::Double;
            v.dval = std::strtod(tok.c_str(), nullptr);
        } else {
            v.kind = JsonValue::Kind::Int;
            v.ival = std::strtoll(tok.c_str(), nullptr, 10);
        }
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
