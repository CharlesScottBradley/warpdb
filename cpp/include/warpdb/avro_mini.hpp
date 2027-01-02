#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "warpdb/deflate_mini.hpp"
#include "warpdb/json_mini.hpp"
#include "warpdb/snappy_mini.hpp"
#include "warpdb/zstd_mini.hpp"

namespace warpdb::avro_mini {

struct AvroSchema;
using AvroSchemaPtr = std::shared_ptr<AvroSchema>;

struct AvroField {
    std::string name;
    AvroSchemaPtr schema;
};

struct AvroSchema {
    enum class Kind {
        Null,
        Boolean,
        Int,
        Long,
        Float,
        Double,
        Bytes,
        String,
        Fixed,
        Enum,
        Array,
        Map,
        Union,
        Record,
        Ref,
    };

    std::string name;
    std::vector<AvroField> fields;
    std::vector<std::string> symbols;
    std::vector<AvroSchemaPtr> branches;
    AvroSchemaPtr items;
    std::weak_ptr<AvroSchema> ref_target;
    size_t fixed_size = 0;
    Kind kind = Kind::Null;
};

struct AvroVal {
    enum class Kind {
        Null,
        Bool,
        Int64,
        Double,
        String,
        Bytes,
        Array,
        Map,
        Record,
    };

    int64_t ival = 0;
    double dval = 0.0;
    std::string sval;
    std::vector<uint8_t> bytes;
    std::vector<AvroVal> arr;
    std::map<std::string, AvroVal> obj;
    Kind kind = Kind::Null;
    bool bval = false;

    bool is_null() const { return kind == Kind::Null; }
    bool is_record() const { return kind == Kind::Record; }
    bool is_array() const { return kind == Kind::Array; }
    bool is_map() const { return kind == Kind::Map; }

    static AvroVal make_null() { AvroVal v; v.kind = Kind::Null; return v; }
    static AvroVal make_bool(bool b) { AvroVal v; v.kind = Kind::Bool; v.bval = b; return v; }
    static AvroVal make_i64(int64_t x) { AvroVal v; v.kind = Kind::Int64; v.ival = x; return v; }
    static AvroVal make_double(double d) { AvroVal v; v.kind = Kind::Double; v.dval = d; return v; }
    static AvroVal make_str(std::string s) { AvroVal v; v.kind = Kind::String; v.sval = std::move(s); return v; }
    static AvroVal make_bytes(std::vector<uint8_t> b) { AvroVal v; v.kind = Kind::Bytes; v.bytes = std::move(b); return v; }
    static AvroVal make_array(std::vector<AvroVal> a) { AvroVal v; v.kind = Kind::Array; v.arr = std::move(a); return v; }
    static AvroVal make_map(std::map<std::string, AvroVal> m) { AvroVal v; v.kind = Kind::Map; v.obj = std::move(m); return v; }
    static AvroVal make_record(std::map<std::string, AvroVal> m) { AvroVal v; v.kind = Kind::Record; v.obj = std::move(m); return v; }

    const AvroVal* field(const std::string& k) const {
        if (kind != Kind::Record && kind != Kind::Map) return nullptr;
        auto it = obj.find(k);
        return (it == obj.end()) ? nullptr : &it->second;
    }

    int64_t as_i64(int64_t def = 0) const {
        if (kind == Kind::Int64) return ival;
        if (kind == Kind::Double) {
            if (!std::isfinite(dval) || dval < -9223372036854775808.0 || dval >= 9223372036854775808.0) {
                throw std::runtime_error("Avro double value out of int64 range");
            }
            return static_cast<int64_t>(dval);
        }
        if (kind == Kind::Bool) return bval ? 1 : 0;
        return def;
    }

    std::string as_str(const std::string& def = "") const {
        if (kind == Kind::String) return sval;
        if (kind == Kind::Bytes) return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        return def;
    }
};

namespace detail {

struct BinReader {
    const uint8_t* data = nullptr;
    size_t len = 0;
    size_t pos = 0;

    uint8_t read_u8() {
        if (pos >= len) throw std::runtime_error("Avro unexpected EOF");
        return data[pos++];
    }

    void read_bytes(void* dst, size_t n) {
        if (n > len - pos) throw std::runtime_error("Avro unexpected EOF reading bytes");
        if (n > 0) std::memcpy(dst, data + pos, n);
        pos += n;
    }

    uint64_t read_varint() {
        uint64_t v = 0;
        int sh = 0;
        while (pos < len) {
            uint8_t b = data[pos++];
            if (sh == 63 && (b & 0xFEU) != 0U) throw std::runtime_error("Avro varint overflow");
            v |= static_cast<uint64_t>(b & 0x7FU) << sh;
            if ((b & 0x80U) == 0) return v;
            sh += 7;
            if (sh > 63) throw std::runtime_error("Avro varint overflow");
        }
        throw std::runtime_error("Avro varint EOF");
    }

    int64_t read_long() {
        uint64_t u = read_varint();
        return static_cast<int64_t>((u >> 1) ^ (~(u & 1ULL) + 1ULL));
    }

    std::string read_string(size_t max_bytes = 64ULL * 1024ULL * 1024ULL) {
        int64_t n = read_long();
        if (n < 0 || static_cast<size_t>(n) > max_bytes || static_cast<size_t>(n) > len - pos) {
            throw std::runtime_error("Avro invalid string length");
        }
        std::string s(reinterpret_cast<const char*>(data + pos), static_cast<size_t>(n));
        pos += static_cast<size_t>(n);
        return s;
    }

    std::vector<uint8_t> read_bytes_vec(size_t max_bytes = 64ULL * 1024ULL * 1024ULL) {
        int64_t n = read_long();
        if (n < 0 || static_cast<size_t>(n) > max_bytes || static_cast<size_t>(n) > len - pos) {
            throw std::runtime_error("Avro invalid bytes length");
        }
        std::vector<uint8_t> out(data + pos, data + pos + static_cast<size_t>(n));
        pos += static_cast<size_t>(n);
        return out;
    }
};

constexpr int kMaxAvroDepth = 64;
constexpr size_t kMaxAvroFixedSize = 64ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxAvroBlockBytes = 64ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxAvroTotalBytes = 256ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxAvroTotalNodes = 2000000ULL;

struct DecodeBudget {
    size_t nodes_used = 0;
    size_t bytes_used = 0;
    size_t max_nodes = 4096ULL;
    size_t max_bytes = kMaxAvroTotalBytes;

    void add_input_bytes(size_t pay_bytes) {
        size_t add_nodes = (pay_bytes <= kMaxAvroTotalNodes / 16ULL) ? (pay_bytes * 16ULL) : kMaxAvroTotalNodes;
        if (max_nodes < kMaxAvroTotalNodes) {
            size_t room = kMaxAvroTotalNodes - max_nodes;
            max_nodes += std::min(room, add_nodes);
        }
    }

    void consume_node(size_t count = 1) {
        if (count > max_nodes || nodes_used > max_nodes - count) {
            throw std::runtime_error("Avro decoded node budget exceeded (amplification limit)");
        }
        nodes_used += count;
    }

    void consume_bytes(size_t n) {
        if (n > max_bytes || bytes_used > max_bytes - n) {
            throw std::runtime_error("Avro decoded byte budget exceeded");
        }
        bytes_used += n;
    }
};

inline int64_t checked_avro_block_count(int64_t cnt) {
    if (cnt == std::numeric_limits<int64_t>::min()) {
        throw std::runtime_error("Avro invalid negative block count (INT64_MIN)");
    }
    int64_t mag = (cnt < 0) ? -cnt : cnt;
    if (mag > static_cast<int64_t>(kMaxAvroTotalNodes)) {
        throw std::runtime_error("Avro block count exceeds safety limit");
    }
    return mag;
}

inline AvroSchemaPtr parse_schema_json(
    const JsonValue& j,
    const std::string& ns,
    std::unordered_map<std::string, AvroSchemaPtr>& named,
    std::unordered_set<std::string>& active_records,
    int depth = 0) {
    if (depth > kMaxAvroDepth) throw std::runtime_error("Avro schema nesting depth exceeded");
    auto lookup_named = [&](const std::string& t) -> AvroSchemaPtr {
        auto make_or_ref = [&](const std::string& key, const AvroSchemaPtr& target) -> AvroSchemaPtr {
            if (active_records.contains(key)) {
                auto ref = std::make_shared<AvroSchema>();
                ref->kind = AvroSchema::Kind::Ref;
                ref->name = target->name;
                ref->ref_target = target;
                return ref;
            }
            return target;
        };
        auto it = named.find(t);
        if (it != named.end()) return make_or_ref(t, it->second);
        if (!ns.empty()) {
            std::string q = ns + "." + t;
            it = named.find(q);
            if (it != named.end()) return make_or_ref(q, it->second);
        }
        return nullptr;
    };
    auto prim = [&](const std::string& t) -> AvroSchemaPtr {
        auto s = std::make_shared<AvroSchema>();
        if (t == "null") { s->kind = AvroSchema::Kind::Null; return s; }
        if (t == "boolean") { s->kind = AvroSchema::Kind::Boolean; return s; }
        if (t == "int") { s->kind = AvroSchema::Kind::Int; return s; }
        if (t == "long") { s->kind = AvroSchema::Kind::Long; return s; }
        if (t == "float") { s->kind = AvroSchema::Kind::Float; return s; }
        if (t == "double") { s->kind = AvroSchema::Kind::Double; return s; }
        if (t == "bytes") { s->kind = AvroSchema::Kind::Bytes; return s; }
        if (t == "string") { s->kind = AvroSchema::Kind::String; return s; }
        if (auto found = lookup_named(t)) return found;
        throw std::runtime_error("Unknown Avro schema type: " + t);
    };

    if (j.is_string()) return prim(j.sval);
    if (j.is_array()) {
        if (j.arr.size() > 1024) throw std::runtime_error("Avro union branch count exceeds limit");
        auto s = std::make_shared<AvroSchema>();
        s->kind = AvroSchema::Kind::Union;
        s->branches.reserve(j.arr.size());
        for (const auto& br : j.arr) s->branches.push_back(parse_schema_json(br, ns, named, active_records, depth + 1));
        return s;
    }
    if (!j.is_object() || !j.has("type")) throw std::runtime_error("Invalid Avro schema object");
    const auto& tj = j.at("type");
    if (!tj.is_string()) return parse_schema_json(tj, ns, named, active_records, depth + 1);

    std::string t = tj.sval;
    if (t == "record" || t == "error") {
        auto s = std::make_shared<AvroSchema>();
        s->kind = AvroSchema::Kind::Record;
        std::string rname = (j.has("name") && j.at("name").is_string()) ? j.at("name").sval : "";
        std::string rns = (j.has("namespace") && j.at("namespace").is_string()) ? j.at("namespace").sval : ns;
        std::string full = (!rname.contains('.') && !rns.empty()) ? (rns + "." + rname) : rname;
        s->name = rname;
        if (!full.empty()) { named[full] = s; active_records.insert(full); }
        if (!rname.empty()) { named[rname] = s; active_records.insert(rname); }
        struct ActivePop {
            std::unordered_set<std::string>& set;
            std::string f, r;
            ~ActivePop() {
                if (!f.empty()) set.erase(f);
                if (!r.empty()) set.erase(r);
            }
        } pop{active_records, full, rname};
        if (j.has("fields") && j.at("fields").is_array()) {
            if (j.at("fields").arr.size() > 4096) throw std::runtime_error("Avro record field count exceeds limit");
            s->fields.reserve(j.at("fields").arr.size());
            for (const auto& fj : j.at("fields").arr) {
                if (!fj.is_object() || !fj.has("name") || !fj.at("name").is_string() || !fj.has("type")) {
                    throw std::runtime_error("Invalid Avro record field definition");
                }
                AvroField f;
                f.name = fj.at("name").sval;
                f.schema = parse_schema_json(fj.at("type"), rns, named, active_records, depth + 1);
                s->fields.push_back(std::move(f));
            }
        }
        return s;
    }
    if (t == "enum") {
        auto s = std::make_shared<AvroSchema>();
        s->kind = AvroSchema::Kind::Enum;
        std::string ename = (j.has("name") && j.at("name").is_string()) ? j.at("name").sval : "";
        std::string ens = (j.has("namespace") && j.at("namespace").is_string()) ? j.at("namespace").sval : ns;
        std::string full = (!ename.contains('.') && !ens.empty()) ? (ens + "." + ename) : ename;
        s->name = ename;
        if (j.has("symbols") && j.at("symbols").is_array()) {
            for (const auto& sj : j.at("symbols").arr) {
                if (!sj.is_string()) throw std::runtime_error("Invalid Avro enum symbol");
                s->symbols.push_back(sj.sval);
            }
        }
        if (!full.empty()) named[full] = s;
        if (!ename.empty()) named[ename] = s;
        return s;
    }
    if (t == "fixed") {
        auto s = std::make_shared<AvroSchema>();
        s->kind = AvroSchema::Kind::Fixed;
        std::string fname = (j.has("name") && j.at("name").is_string()) ? j.at("name").sval : "";
        std::string fns = (j.has("namespace") && j.at("namespace").is_string()) ? j.at("namespace").sval : ns;
        std::string full = (!fname.contains('.') && !fns.empty()) ? (fns + "." + fname) : fname;
        s->name = fname;
        if (!j.has("size") || !j.at("size").is_number()) {
            throw std::runtime_error("Avro fixed schema missing numeric size");
        }
        int64_t fsz = j.at("size").as_int();
        if (fsz < 0 || static_cast<size_t>(fsz) > kMaxAvroFixedSize) {
            throw std::runtime_error("Avro fixed schema size out of safe bounds");
        }
        s->fixed_size = static_cast<size_t>(fsz);
        if (!full.empty()) named[full] = s;
        if (!fname.empty()) named[fname] = s;
        return s;
    }
    if (t == "array") {
        auto s = std::make_shared<AvroSchema>();
        s->kind = AvroSchema::Kind::Array;
        s->items = parse_schema_json(j.at("items"), ns, named, active_records, depth + 1);
        return s;
    }
    if (t == "map") {
        auto s = std::make_shared<AvroSchema>();
        s->kind = AvroSchema::Kind::Map;
        s->items = parse_schema_json(j.at("values"), ns, named, active_records, depth + 1);
        return s;
    }
    return prim(t);
}

inline AvroVal decode_datum(BinReader& r, const AvroSchema& sc, DecodeBudget& budget, int depth = 0) {
    if (depth > kMaxAvroDepth) throw std::runtime_error("Avro value nesting depth exceeded");
    budget.consume_node(1);
    AvroVal v;
    switch (sc.kind) {
        case AvroSchema::Kind::Null:
            v.kind = AvroVal::Kind::Null;
            return v;
        case AvroSchema::Kind::Boolean:
            v.kind = AvroVal::Kind::Bool;
            v.bval = (r.read_u8() != 0);
            return v;
        case AvroSchema::Kind::Int: {
            int64_t iv = r.read_long();
            if (iv < std::numeric_limits<int32_t>::min() || iv > std::numeric_limits<int32_t>::max()) {
                throw std::runtime_error("Avro int value out of 32-bit range");
            }
            v.kind = AvroVal::Kind::Int64;
            v.ival = iv;
            return v;
        }
        case AvroSchema::Kind::Long:
            v.kind = AvroVal::Kind::Int64;
            v.ival = r.read_long();
            return v;
        case AvroSchema::Kind::Float: {
            float f = 0.0f;
            r.read_bytes(&f, 4);
            v.kind = AvroVal::Kind::Double;
            v.dval = static_cast<double>(f);
            return v;
        }
        case AvroSchema::Kind::Double: {
            double d = 0.0;
            r.read_bytes(&d, 8);
            v.kind = AvroVal::Kind::Double;
            v.dval = d;
            return v;
        }
        case AvroSchema::Kind::Bytes:
            v.kind = AvroVal::Kind::Bytes;
            v.bytes = r.read_bytes_vec(budget.max_bytes - budget.bytes_used);
            budget.consume_bytes(v.bytes.size());
            return v;
        case AvroSchema::Kind::String:
            v.kind = AvroVal::Kind::String;
            v.sval = r.read_string(budget.max_bytes - budget.bytes_used);
            budget.consume_bytes(v.sval.size());
            return v;
        case AvroSchema::Kind::Fixed:
            // Validate remaining bytes and budget BEFORE allocating v.bytes
            if (sc.fixed_size > r.len - r.pos) {
                throw std::runtime_error("Avro unexpected EOF reading fixed");
            }
            budget.consume_bytes(sc.fixed_size);
            v.kind = AvroVal::Kind::Bytes;
            v.bytes.resize(sc.fixed_size);
            r.read_bytes(v.bytes.data(), sc.fixed_size);
            return v;
        case AvroSchema::Kind::Enum: {
            int64_t idx = r.read_long();
            if (idx < 0 || static_cast<size_t>(idx) >= sc.symbols.size()) {
                throw std::runtime_error("Avro enum index out of range");
            }
            v.kind = AvroVal::Kind::String;
            v.sval = sc.symbols[static_cast<size_t>(idx)];
            budget.consume_bytes(v.sval.size());
            return v;
        }
        case AvroSchema::Kind::Union: {
            int64_t bi = r.read_long();
            if (bi < 0 || static_cast<size_t>(bi) >= sc.branches.size() || !sc.branches[static_cast<size_t>(bi)]) {
                throw std::runtime_error("Avro union branch out of range");
            }
            return decode_datum(r, *sc.branches[static_cast<size_t>(bi)], budget, depth + 1);
        }
        case AvroSchema::Kind::Array: {
            if (!sc.items) throw std::runtime_error("Avro array missing items schema");
            v.kind = AvroVal::Kind::Array;
            for (;;) {
                int64_t raw_cnt = r.read_long();
                if (raw_cnt == 0) break;
                int64_t cnt = checked_avro_block_count(raw_cnt);
                if (raw_cnt < 0) {
                    int64_t blk_bytes = r.read_long();
                    if (blk_bytes < 0 || static_cast<size_t>(blk_bytes) > r.len - r.pos) {
                        throw std::runtime_error("Avro array block byte size out of bounds");
                    }
                }
                if (static_cast<size_t>(cnt) > budget.max_nodes - budget.nodes_used) {
                    throw std::runtime_error("Avro array count exceeds decoded node budget");
                }
                for (int64_t i = 0; i < cnt; ++i) {
                    v.arr.push_back(decode_datum(r, *sc.items, budget, depth + 1));
                }
            }
            return v;
        }
        case AvroSchema::Kind::Map: {
            if (!sc.items) throw std::runtime_error("Avro map missing values schema");
            v.kind = AvroVal::Kind::Map;
            for (;;) {
                int64_t raw_cnt = r.read_long();
                if (raw_cnt == 0) break;
                int64_t cnt = checked_avro_block_count(raw_cnt);
                if (raw_cnt < 0) {
                    int64_t blk_bytes = r.read_long();
                    if (blk_bytes < 0 || static_cast<size_t>(blk_bytes) > r.len - r.pos) {
                        throw std::runtime_error("Avro map block byte size out of bounds");
                    }
                }
                // Each map entry encodes at least a 1-byte string length varint
                if (static_cast<size_t>(cnt) > r.len - r.pos ||
                    static_cast<size_t>(cnt) > budget.max_nodes - budget.nodes_used) {
                    throw std::runtime_error("Avro map count exceeds remaining bytes or budget");
                }
                for (int64_t i = 0; i < cnt; ++i) {
                    std::string k = r.read_string(budget.max_bytes - budget.bytes_used);
                    budget.consume_bytes(k.size());
                    v.obj[std::move(k)] = decode_datum(r, *sc.items, budget, depth + 1);
                }
            }
            return v;
        }
        case AvroSchema::Kind::Record: {
            v.kind = AvroVal::Kind::Record;
            for (const auto& f : sc.fields) {
                if (!f.schema) throw std::runtime_error("Avro record field missing schema");
                v.obj[f.name] = decode_datum(r, *f.schema, budget, depth + 1);
            }
            return v;
        }
        case AvroSchema::Kind::Ref: {
            auto target = sc.ref_target.lock();
            if (!target) throw std::runtime_error("Avro dangling recursive schema reference");
            return decode_datum(r, *target, budget, depth + 1);
        }
    }
    return v;
}

struct BinWriter {
    std::vector<uint8_t> out;

    void write_u8(uint8_t b) { out.push_back(b); }

    void write_bytes(const void* src, size_t n) {
        if (n == 0) return;
        const auto* p = static_cast<const uint8_t*>(src);
        out.insert(out.end(), p, p + n);
    }

    void write_varint(uint64_t v) {
        while (v >= 0x80ULL) {
            out.push_back(static_cast<uint8_t>((v & 0x7FULL) | 0x80ULL));
            v >>= 7;
        }
        out.push_back(static_cast<uint8_t>(v));
    }

    void write_long(int64_t x) {
        uint64_t u = (static_cast<uint64_t>(x) << 1) ^ static_cast<uint64_t>(x >> 63);
        write_varint(u);
    }

    void write_string(std::string_view s) {
        write_long(static_cast<int64_t>(s.size()));
        write_bytes(s.data(), s.size());
    }

    void write_bytes_vec(const std::vector<uint8_t>& b) {
        write_long(static_cast<int64_t>(b.size()));
        write_bytes(b.data(), b.size());
    }
};

inline bool avro_val_matches_schema(const AvroVal& v, const AvroSchema& sc) {
    switch (sc.kind) {
        case AvroSchema::Kind::Null: return v.kind == AvroVal::Kind::Null;
        case AvroSchema::Kind::Boolean: return v.kind == AvroVal::Kind::Bool;
        case AvroSchema::Kind::Int:
            return v.kind == AvroVal::Kind::Int64 &&
                   v.ival >= static_cast<int64_t>(std::numeric_limits<int32_t>::min()) &&
                   v.ival <= static_cast<int64_t>(std::numeric_limits<int32_t>::max());
        case AvroSchema::Kind::Long: return v.kind == AvroVal::Kind::Int64;
        case AvroSchema::Kind::Float:
        case AvroSchema::Kind::Double: return v.kind == AvroVal::Kind::Double || v.kind == AvroVal::Kind::Int64;
        case AvroSchema::Kind::String:
        case AvroSchema::Kind::Enum: return v.kind == AvroVal::Kind::String;
        case AvroSchema::Kind::Bytes:
        case AvroSchema::Kind::Fixed: return v.kind == AvroVal::Kind::Bytes;
        case AvroSchema::Kind::Array: return v.kind == AvroVal::Kind::Array;
        case AvroSchema::Kind::Map: return v.kind == AvroVal::Kind::Map;
        case AvroSchema::Kind::Record: return v.kind == AvroVal::Kind::Record;
        case AvroSchema::Kind::Ref: {
            auto t = sc.ref_target.lock();
            return t ? avro_val_matches_schema(v, *t) : false;
        }
        case AvroSchema::Kind::Union: return true;
    }
    return false;
}

inline void encode_datum(BinWriter& w, const AvroSchema& sc, const AvroVal& v, int depth = 0) {
    if (depth > kMaxAvroDepth) throw std::runtime_error("Avro encode nesting depth exceeded");
    switch (sc.kind) {
        case AvroSchema::Kind::Null:
            return;
        case AvroSchema::Kind::Boolean:
            w.write_u8(v.bval ? 1U : 0U);
            return;
        case AvroSchema::Kind::Int: {
            int64_t iv = v.as_i64();
            if (iv < static_cast<int64_t>(std::numeric_limits<int32_t>::min()) ||
                iv > static_cast<int64_t>(std::numeric_limits<int32_t>::max())) {
                throw std::runtime_error("Avro int value out of 32-bit range");
            }
            w.write_long(static_cast<int32_t>(iv));
            return;
        }
        case AvroSchema::Kind::Long:
            w.write_long(v.as_i64());
            return;
        case AvroSchema::Kind::Float: {
            float f = static_cast<float>(v.kind == AvroVal::Kind::Double ? v.dval : static_cast<double>(v.ival));
            w.write_bytes(&f, 4);
            return;
        }
        case AvroSchema::Kind::Double: {
            double d = (v.kind == AvroVal::Kind::Double) ? v.dval : static_cast<double>(v.ival);
            w.write_bytes(&d, 8);
            return;
        }
        case AvroSchema::Kind::Bytes:
            w.write_bytes_vec(v.bytes);
            return;
        case AvroSchema::Kind::String:
            w.write_string(v.sval);
            return;
        case AvroSchema::Kind::Fixed:
            if (v.bytes.size() != sc.fixed_size) {
                throw std::runtime_error("Avro fixed field size mismatch");
            }
            w.write_bytes(v.bytes.data(), sc.fixed_size);
            return;
        case AvroSchema::Kind::Enum: {
            for (size_t i = 0; i < sc.symbols.size(); ++i) {
                if (sc.symbols[i] == v.sval) {
                    w.write_long(static_cast<int64_t>(i));
                    return;
                }
            }
            throw std::runtime_error("Avro enum symbol not found: " + v.sval);
        }
        case AvroSchema::Kind::Union: {
            for (size_t bi = 0; bi < sc.branches.size(); ++bi) {
                if (sc.branches[bi] && avro_val_matches_schema(v, *sc.branches[bi])) {
                    w.write_long(static_cast<int64_t>(bi));
                    encode_datum(w, *sc.branches[bi], v, depth + 1);
                    return;
                }
            }
            throw std::runtime_error("Avro union value does not match any schema branch");
        }
        case AvroSchema::Kind::Array: {
            if (!sc.items) throw std::runtime_error("Avro array missing items schema");
            if (!v.arr.empty()) {
                w.write_long(static_cast<int64_t>(v.arr.size()));
                for (const auto& elem : v.arr) {
                    encode_datum(w, *sc.items, elem, depth + 1);
                }
            }
            w.write_long(0);
            return;
        }
        case AvroSchema::Kind::Map: {
            if (!sc.items) throw std::runtime_error("Avro map missing values schema");
            if (!v.obj.empty()) {
                w.write_long(static_cast<int64_t>(v.obj.size()));
                for (const auto& kv : v.obj) {
                    w.write_string(kv.first);
                    encode_datum(w, *sc.items, kv.second, depth + 1);
                }
            }
            w.write_long(0);
            return;
        }
        case AvroSchema::Kind::Record: {
            for (const auto& f : sc.fields) {
                if (!f.schema) throw std::runtime_error("Avro record field missing schema");
                const AvroVal* fv = v.field(f.name);
                if (fv) {
                    encode_datum(w, *f.schema, *fv, depth + 1);
                } else {
                    bool nullable = (f.schema->kind == AvroSchema::Kind::Null);
                    if (f.schema->kind == AvroSchema::Kind::Union) {
                        for (const auto& br : f.schema->branches) {
                            if (br && br->kind == AvroSchema::Kind::Null) { nullable = true; break; }
                        }
                    }
                    if (!nullable) {
                        throw std::runtime_error("Avro required record field missing: " + f.name);
                    }
                    AvroVal null_v = AvroVal::make_null();
                    encode_datum(w, *f.schema, null_v, depth + 1);
                }
            }
            return;
        }
        case AvroSchema::Kind::Ref: {
            auto target = sc.ref_target.lock();
            if (!target) throw std::runtime_error("Avro dangling recursive schema reference");
            encode_datum(w, *target, v, depth + 1);
            return;
        }
    }
}

}  // namespace detail

inline std::vector<uint8_t> write_avro_ocf(
    const std::string& schema_json,
    const std::vector<AvroVal>& records,
    const std::map<std::string, std::string>& extra_meta = {},
    const std::string& codec = "null") {
    if (codec != "null") {
        throw std::runtime_error("write_avro_ocf currently supports codec='null' (got '" + codec + "')");
    }
    JsonValue sj = parse_json(schema_json);
    std::unordered_map<std::string, AvroSchemaPtr> named;
    std::unordered_set<std::string> active_records;
    AvroSchemaPtr schema = detail::parse_schema_json(sj, "", named, active_records);

    detail::BinWriter w;
    w.write_bytes("Obj\x01", 4);

    std::map<std::string, std::string> meta = extra_meta;
    meta["avro.schema"] = schema_json;
    meta["avro.codec"] = codec;
    w.write_long(static_cast<int64_t>(meta.size()));
    for (const auto& kv : meta) {
        w.write_string(kv.first);
        w.write_string(kv.second); // map<bytes> uses same zigzag length + raw bytes framing
    }
    w.write_long(0);

    // Deterministic non-zero 16-byte sync marker derived from schema + record count
    uint8_t sync[16] = {
        0x57, 0x41, 0x52, 0x50, 0x41, 0x56, 0x52, 0x4F,
        0x32, 0x39, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01
    };
    uint64_t h = 0x9e3779b97f4a7c15ULL ^ static_cast<uint64_t>(records.size());
    for (unsigned char c : schema_json) h = (h ^ c) * 0x100000001b3ULL;
    std::memcpy(sync + 8, &h, 8);
    w.write_bytes(sync, 16);

    if (!records.empty()) {
        detail::BinWriter blk;
        for (const auto& rec : records) {
            detail::encode_datum(blk, *schema, rec);
        }
        w.write_long(static_cast<int64_t>(records.size()));
        w.write_long(static_cast<int64_t>(blk.out.size()));
        w.write_bytes(blk.out.data(), blk.out.size());
        w.write_bytes(sync, 16);
    }
    return w.out;
}

struct AvroOcfFile {
    std::map<std::string, std::string> metadata;
    std::string codec = "null";
    AvroSchemaPtr schema;
    std::vector<AvroVal> records;
};

inline AvroOcfFile read_avro_ocf(const uint8_t* data, size_t len) {
    if (!data || len < 20 || std::memcmp(data, "Obj\x01", 4) != 0) {
        throw std::runtime_error("Invalid Avro OCF magic header");
    }
    detail::BinReader r{data, len, 4};
    AvroOcfFile out;

    // Header metadata map<bytes>
    size_t meta_entries = 0;
    size_t meta_bytes = 0;
    constexpr size_t kMaxMetaEntries = 4096;
    constexpr size_t kMaxMetaBytes = 16ULL * 1024ULL * 1024ULL;
    for (;;) {
        int64_t raw_cnt = r.read_long();
        if (raw_cnt == 0) break;
        int64_t cnt = detail::checked_avro_block_count(raw_cnt);
        if (raw_cnt < 0) {
            int64_t blk_bytes = r.read_long();
            if (blk_bytes < 0 || static_cast<size_t>(blk_bytes) > r.len - r.pos) {
                throw std::runtime_error("Avro metadata block byte size out of bounds");
            }
        }
        if (static_cast<size_t>(cnt) > (r.len - r.pos) / 2U || static_cast<size_t>(cnt) > kMaxMetaEntries - meta_entries) {
            throw std::runtime_error("Avro metadata entry count exceeds bounds");
        }
        for (int64_t i = 0; i < cnt; ++i) {
            std::string k = r.read_string(kMaxMetaBytes - meta_bytes);
            meta_bytes += k.size();
            auto bv = r.read_bytes_vec(kMaxMetaBytes - meta_bytes);
            meta_bytes += bv.size();
            out.metadata[std::move(k)] = std::string(reinterpret_cast<const char*>(bv.data()), bv.size());
            ++meta_entries;
        }
    }

    uint8_t sync[16]{};
    r.read_bytes(sync, 16);

    auto sit = out.metadata.find("avro.schema");
    if (sit == out.metadata.end()) throw std::runtime_error("Avro OCF missing avro.schema metadata");
    if (auto cit = out.metadata.find("avro.codec"); cit != out.metadata.end() && !cit->second.empty()) {
        out.codec = cit->second;
    }

    JsonValue sj = parse_json(sit->second);
    std::unordered_map<std::string, AvroSchemaPtr> named;
    std::unordered_set<std::string> active_records;
    out.schema = detail::parse_schema_json(sj, "", named, active_records);

    detail::DecodeBudget budget;
    budget.max_nodes = 1024ULL; // tight base budget; scales with actual decompressed payload bytes
    size_t total_decomp_bytes = 0;
    std::vector<uint8_t> decomp;

    while (r.pos < r.len) {
        int64_t obj_cnt = r.read_long();
        int64_t blk_len = r.read_long();
        if (obj_cnt < 0 || blk_len < 0 || static_cast<size_t>(obj_cnt) > detail::kMaxAvroTotalNodes ||
            static_cast<size_t>(blk_len) > r.len - r.pos ||
            r.len - r.pos - static_cast<size_t>(blk_len) < 16) {
            throw std::runtime_error("Corrupt Avro OCF block header");
        }
        const uint8_t* blk_ptr = r.data + r.pos;
        size_t blk_sz = static_cast<size_t>(blk_len);
        r.pos += blk_sz;

        uint8_t blk_sync[16]{};
        r.read_bytes(blk_sync, 16);
        if (std::memcmp(sync, blk_sync, 16) != 0) {
            throw std::runtime_error("Avro OCF block sync marker mismatch");
        }

        const size_t max_blk = std::min<size_t>(detail::kMaxAvroBlockBytes, detail::kMaxAvroTotalBytes - total_decomp_bytes);
        const uint8_t* pay_ptr = blk_ptr;
        size_t pay_sz = blk_sz;
        if (out.codec == "deflate") {
            decomp.clear();
            deflate_mini::BitReader br{blk_ptr, blk_sz, 0, 0, 0};
            deflate_mini::inflate_raw_stream(br, decomp, max_blk);
            pay_ptr = decomp.data();
            pay_sz = decomp.size();
        } else if (out.codec == "snappy") {
            if (blk_sz < 4) throw std::runtime_error("Avro snappy block too small");
            // Avro snappy codec appends 4-byte big-endian IEEE CRC32 at end of snappy stream
            snappy_mini::decompress(blk_ptr, blk_sz - 4, decomp, max_blk);
            uint32_t expect_crc = (static_cast<uint32_t>(blk_ptr[blk_sz - 4]) << 24) |
                                  (static_cast<uint32_t>(blk_ptr[blk_sz - 3]) << 16) |
                                  (static_cast<uint32_t>(blk_ptr[blk_sz - 2]) << 8) |
                                  static_cast<uint32_t>(blk_ptr[blk_sz - 1]);
            uint32_t actual_crc = deflate_mini::crc32_ieee(decomp.data(), decomp.size());
            if (actual_crc != expect_crc) {
                throw std::runtime_error("Avro snappy block CRC32 mismatch");
            }
            pay_ptr = decomp.data();
            pay_sz = decomp.size();
        } else if (out.codec == "zstandard" || out.codec == "zstd") {
            decomp.clear();
            zstd_mini::decompress(blk_ptr, blk_sz, decomp, max_blk);
            pay_ptr = decomp.data();
            pay_sz = decomp.size();
        } else if (out.codec != "null") {
            throw std::runtime_error("Unsupported Avro OCF codec: " + out.codec);
        }

        if (pay_sz > detail::kMaxAvroTotalBytes - total_decomp_bytes) {
            throw std::runtime_error("Avro total decompressed payload exceeds limit");
        }
        total_decomp_bytes += pay_sz;
        budget.add_input_bytes(pay_sz);

        // Guard against zero-byte / null-schema amplification before reserving records
        if (static_cast<size_t>(obj_cnt) > budget.max_nodes - budget.nodes_used) {
            throw std::runtime_error("Avro block object count exceeds decoded node budget");
        }
        size_t safe_reserve = std::min<size_t>(static_cast<size_t>(obj_cnt), std::max<size_t>(pay_sz, 64ULL));
        out.records.reserve(out.records.size() + safe_reserve);

        detail::BinReader br{pay_ptr, pay_sz, 0};
        for (int64_t i = 0; i < obj_cnt; ++i) {
            out.records.push_back(detail::decode_datum(br, *out.schema, budget));
        }
    }
    return out;
}

}  // namespace warpdb::avro_mini
