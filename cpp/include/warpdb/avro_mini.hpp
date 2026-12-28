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

}  // namespace detail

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
