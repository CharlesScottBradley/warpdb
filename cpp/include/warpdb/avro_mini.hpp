#pragma once

#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "warpdb/deflate_mini.hpp"
#include "warpdb/json_mini.hpp"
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
    };

    std::string name;
    std::vector<AvroField> fields;
    std::vector<std::string> symbols;
    std::vector<AvroSchemaPtr> branches;
    AvroSchemaPtr items;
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
        if (kind == Kind::Double) return static_cast<int64_t>(dval);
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
        if (pos + n > len) throw std::runtime_error("Avro unexpected EOF reading bytes");
        if (n > 0) std::memcpy(dst, data + pos, n);
        pos += n;
    }

    uint64_t read_varint() {
        uint64_t v = 0;
        int sh = 0;
        while (pos < len) {
            uint8_t b = data[pos++];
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

    std::string read_string() {
        int64_t n = read_long();
        if (n < 0 || pos + static_cast<size_t>(n) > len) throw std::runtime_error("Avro invalid string length");
        std::string s(reinterpret_cast<const char*>(data + pos), static_cast<size_t>(n));
        pos += static_cast<size_t>(n);
        return s;
    }

    std::vector<uint8_t> read_bytes_vec() {
        int64_t n = read_long();
        if (n < 0 || pos + static_cast<size_t>(n) > len) throw std::runtime_error("Avro invalid bytes length");
        std::vector<uint8_t> out(data + pos, data + pos + static_cast<size_t>(n));
        pos += static_cast<size_t>(n);
        return out;
    }
};

inline void snappy_decompress_block(const uint8_t* src, size_t src_len, std::vector<uint8_t>& dst) {
    size_t pos = 0;
    uint64_t uncomp_len = 0;
    int shift = 0;
    while (pos < src_len) {
        uint8_t b = src[pos++];
        uncomp_len |= static_cast<uint64_t>(b & 0x7FU) << shift;
        if ((b & 0x80U) == 0) break;
        shift += 7;
    }
    dst.clear();
    dst.reserve(static_cast<size_t>(uncomp_len));
    while (pos < src_len) {
        uint8_t tag = src[pos++];
        uint8_t typ = tag & 0x03U;
        if (typ == 0) {
            uint32_t len = (tag >> 2) & 0x3FU;
            if (len < 60) {
                len += 1;
            } else {
                uint32_t extra = len - 59;
                if (pos + extra > src_len) throw std::runtime_error("Avro snappy literal EOF");
                len = 0;
                for (uint32_t k = 0; k < extra; ++k) len |= static_cast<uint32_t>(src[pos++]) << (8 * k);
                len += 1;
            }
            if (pos + len > src_len) throw std::runtime_error("Avro snappy literal copy EOF");
            dst.insert(dst.end(), src + pos, src + pos + len);
            pos += len;
        } else {
            uint32_t len = 0;
            uint32_t off = 0;
            if (typ == 1) {
                if (pos >= src_len) throw std::runtime_error("Avro snappy copy1 EOF");
                len = ((tag >> 2) & 0x07U) + 4;
                off = (static_cast<uint32_t>(tag & 0xE0U) << 3) | src[pos++];
            } else if (typ == 2) {
                if (pos + 2 > src_len) throw std::runtime_error("Avro snappy copy2 EOF");
                len = ((tag >> 2) & 0x3FU) + 1;
                off = static_cast<uint32_t>(src[pos]) | (static_cast<uint32_t>(src[pos + 1]) << 8);
                pos += 2;
            } else {
                if (pos + 4 > src_len) throw std::runtime_error("Avro snappy copy4 EOF");
                len = ((tag >> 2) & 0x3FU) + 1;
                off = static_cast<uint32_t>(src[pos]) | (static_cast<uint32_t>(src[pos + 1]) << 8) |
                      (static_cast<uint32_t>(src[pos + 2]) << 16) | (static_cast<uint32_t>(src[pos + 3]) << 24);
                pos += 4;
            }
            if (off == 0 || off > dst.size()) throw std::runtime_error("Avro snappy invalid back-reference");
            size_t base = dst.size() - off;
            for (uint32_t k = 0; k < len; ++k) dst.push_back(dst[base + k]);
        }
    }
}

inline AvroSchemaPtr parse_schema_json(
    const JsonValue& j,
    const std::string& ns,
    std::unordered_map<std::string, AvroSchemaPtr>& named) {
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
        auto it = named.find(t);
        if (it != named.end()) return it->second;
        if (!ns.empty()) {
            it = named.find(ns + "." + t);
            if (it != named.end()) return it->second;
        }
        throw std::runtime_error("Unknown Avro schema type: " + t);
    };

    if (j.is_string()) return prim(j.sval);
    if (j.is_array()) {
        auto s = std::make_shared<AvroSchema>();
        s->kind = AvroSchema::Kind::Union;
        s->branches.reserve(j.arr.size());
        for (const auto& br : j.arr) s->branches.push_back(parse_schema_json(br, ns, named));
        return s;
    }
    if (!j.is_object() || !j.has("type")) throw std::runtime_error("Invalid Avro schema object");
    const auto& tj = j.at("type");
    if (!tj.is_string()) return parse_schema_json(tj, ns, named);

    std::string t = tj.sval;
    if (t == "record" || t == "error") {
        auto s = std::make_shared<AvroSchema>();
        s->kind = AvroSchema::Kind::Record;
        std::string rname = j.has("name") ? j.at("name").sval : "";
        std::string rns = j.has("namespace") && j.at("namespace").is_string() ? j.at("namespace").sval : ns;
        std::string full = (!rname.contains('.') && !rns.empty()) ? (rns + "." + rname) : rname;
        s->name = rname;
        if (!full.empty()) named[full] = s;
        if (!rname.empty()) named[rname] = s;
        if (j.has("fields") && j.at("fields").is_array()) {
            s->fields.reserve(j.at("fields").arr.size());
            for (const auto& fj : j.at("fields").arr) {
                AvroField f;
                f.name = fj.at("name").sval;
                f.schema = parse_schema_json(fj.at("type"), rns, named);
                s->fields.push_back(std::move(f));
            }
        }
        return s;
    }
    if (t == "enum") {
        auto s = std::make_shared<AvroSchema>();
        s->kind = AvroSchema::Kind::Enum;
        std::string ename = j.has("name") ? j.at("name").sval : "";
        std::string ens = j.has("namespace") && j.at("namespace").is_string() ? j.at("namespace").sval : ns;
        std::string full = (!ename.contains('.') && !ens.empty()) ? (ens + "." + ename) : ename;
        s->name = ename;
        if (j.has("symbols") && j.at("symbols").is_array()) {
            for (const auto& sj : j.at("symbols").arr) s->symbols.push_back(sj.sval);
        }
        if (!full.empty()) named[full] = s;
        if (!ename.empty()) named[ename] = s;
        return s;
    }
    if (t == "fixed") {
        auto s = std::make_shared<AvroSchema>();
        s->kind = AvroSchema::Kind::Fixed;
        std::string fname = j.has("name") ? j.at("name").sval : "";
        std::string fns = j.has("namespace") && j.at("namespace").is_string() ? j.at("namespace").sval : ns;
        std::string full = (!fname.contains('.') && !fns.empty()) ? (fns + "." + fname) : fname;
        s->name = fname;
        s->fixed_size = static_cast<size_t>(std::max<int64_t>(0, j.at("size").as_int()));
        if (!full.empty()) named[full] = s;
        if (!fname.empty()) named[fname] = s;
        return s;
    }
    if (t == "array") {
        auto s = std::make_shared<AvroSchema>();
        s->kind = AvroSchema::Kind::Array;
        s->items = parse_schema_json(j.at("items"), ns, named);
        return s;
    }
    if (t == "map") {
        auto s = std::make_shared<AvroSchema>();
        s->kind = AvroSchema::Kind::Map;
        s->items = parse_schema_json(j.at("values"), ns, named);
        return s;
    }
    return prim(t);
}

inline AvroVal decode_datum(BinReader& r, const AvroSchema& sc) {
    AvroVal v;
    switch (sc.kind) {
        case AvroSchema::Kind::Null:
            v.kind = AvroVal::Kind::Null;
            return v;
        case AvroSchema::Kind::Boolean:
            v.kind = AvroVal::Kind::Bool;
            v.bval = (r.read_u8() != 0);
            return v;
        case AvroSchema::Kind::Int:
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
            v.bytes = r.read_bytes_vec();
            return v;
        case AvroSchema::Kind::String:
            v.kind = AvroVal::Kind::String;
            v.sval = r.read_string();
            return v;
        case AvroSchema::Kind::Fixed:
            v.kind = AvroVal::Kind::Bytes;
            v.bytes.resize(sc.fixed_size);
            r.read_bytes(v.bytes.data(), sc.fixed_size);
            return v;
        case AvroSchema::Kind::Enum: {
            int64_t idx = r.read_long();
            v.kind = AvroVal::Kind::String;
            if (idx >= 0 && static_cast<size_t>(idx) < sc.symbols.size()) v.sval = sc.symbols[static_cast<size_t>(idx)];
            return v;
        }
        case AvroSchema::Kind::Union: {
            int64_t bi = r.read_long();
            if (bi < 0 || static_cast<size_t>(bi) >= sc.branches.size()) {
                throw std::runtime_error("Avro union branch out of range");
            }
            return decode_datum(r, *sc.branches[static_cast<size_t>(bi)]);
        }
        case AvroSchema::Kind::Array: {
            v.kind = AvroVal::Kind::Array;
            for (;;) {
                int64_t cnt = r.read_long();
                if (cnt == 0) break;
                if (cnt < 0) {
                    cnt = -cnt;
                    (void)r.read_long(); // block byte size
                }
                for (int64_t i = 0; i < cnt; ++i) {
                    v.arr.push_back(decode_datum(r, *sc.items));
                }
            }
            return v;
        }
        case AvroSchema::Kind::Map: {
            v.kind = AvroVal::Kind::Map;
            for (;;) {
                int64_t cnt = r.read_long();
                if (cnt == 0) break;
                if (cnt < 0) {
                    cnt = -cnt;
                    (void)r.read_long();
                }
                for (int64_t i = 0; i < cnt; ++i) {
                    std::string k = r.read_string();
                    v.obj[std::move(k)] = decode_datum(r, *sc.items);
                }
            }
            return v;
        }
        case AvroSchema::Kind::Record: {
            v.kind = AvroVal::Kind::Record;
            for (const auto& f : sc.fields) {
                v.obj[f.name] = decode_datum(r, *f.schema);
            }
            return v;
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
    for (;;) {
        int64_t cnt = r.read_long();
        if (cnt == 0) break;
        if (cnt < 0) {
            cnt = -cnt;
            (void)r.read_long();
        }
        for (int64_t i = 0; i < cnt; ++i) {
            std::string k = r.read_string();
            auto bv = r.read_bytes_vec();
            out.metadata[std::move(k)] = std::string(reinterpret_cast<const char*>(bv.data()), bv.size());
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
    out.schema = detail::parse_schema_json(sj, "", named);

    std::vector<uint8_t> decomp;
    while (r.pos < r.len) {
        int64_t obj_cnt = r.read_long();
        int64_t blk_len = r.read_long();
        if (obj_cnt < 0 || blk_len < 0 || r.pos + static_cast<size_t>(blk_len) + 16 > r.len) {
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

        const uint8_t* pay_ptr = blk_ptr;
        size_t pay_sz = blk_sz;
        if (out.codec == "deflate") {
            decomp.clear();
            deflate_mini::BitReader br{blk_ptr, blk_sz, 0, 0, 0};
            deflate_mini::inflate_raw_stream(br, decomp);
            pay_ptr = decomp.data();
            pay_sz = decomp.size();
        } else if (out.codec == "snappy") {
            if (blk_sz < 4) throw std::runtime_error("Avro snappy block too small");
            // Avro snappy codec appends 4-byte CRC32 at end of snappy stream
            detail::snappy_decompress_block(blk_ptr, blk_sz - 4, decomp);
            pay_ptr = decomp.data();
            pay_sz = decomp.size();
        } else if (out.codec == "zstandard" || out.codec == "zstd") {
            decomp.clear();
            zstd_mini::decompress(blk_ptr, blk_sz, decomp);
            pay_ptr = decomp.data();
            pay_sz = decomp.size();
        } else if (out.codec != "null") {
            throw std::runtime_error("Unsupported Avro OCF codec: " + out.codec);
        }

        detail::BinReader br{pay_ptr, pay_sz, 0};
        out.records.reserve(out.records.size() + static_cast<size_t>(obj_cnt));
        for (int64_t i = 0; i < obj_cnt; ++i) {
            out.records.push_back(detail::decode_datum(br, *out.schema));
        }
    }
    return out;
}

}  // namespace warpdb::avro_mini
