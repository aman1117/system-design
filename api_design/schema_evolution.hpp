#pragma once
/// @file
/// Schema evolution from scratch: a protobuf-style tag-length-value encoding, and why it lets a
/// ten-year-old client talk to today's server.
///
/// The key idea: every field on the wire carries its FIELD NUMBER and WIRE TYPE, never its position
/// and never its name:
///
///     key   = varint(field_number << 3 | wire_type)        wire types: 0 varint, 1 fixed64, 2 length-delimited
///     value = varint | 8 bytes | varint(length) + bytes
///
/// So a reader can skip any field it doesn't know (it knows how long it is from the wire type), and
/// a missing field simply decodes to its default. That gives the two rules of compatible change:
///
///     adding a field     old readers skip it (forward compatible), new readers see the default
///                        when reading old data (backward compatible)
///     removing a field   fine, AS LONG AS its number is reserved forever: if a later version reuses
///                        number 3 for a different string, every old message's `email` silently
///                        decodes as the new field (no error, wrong data)
///
/// A positional encoding (CSV columns, a tuple, a struct dump) has neither property: insert or
/// remove a column and every later column is read from the wrong place.
///
/// A schema registry turns these rules into a gate on every new version (`registry_accepts`): the
/// BACKWARD / FORWARD / FULL modes, checked against the latest version or, *_TRANSITIVE, against
/// all of them, which is the only mode that catches "drop a field, later reuse its number".
///
///     ./run api_design/schema_evolution     (the demo, schema_evolution.cpp)

#include <algorithm>
#include <bit>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "common/hash.hpp"
#include "common/json.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace api_design {

using namespace lab;

struct DecodeError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---------------------------------------------------------------- primitives

/// 7 bits per byte, the lowest group first, high bit = "more bytes follow". 300 = 2 * 128 + 44 -> ac 02.
inline std::string encode_varint(u64 n) {
    std::string out;
    while (n >= 0x80) {
        out += static_cast<char>((n & 0x7F) | 0x80);
        n >>= 7;
    }
    return out + static_cast<char>(n);
}

/// Reads one encoded message from front to back. Every read is checked against the end of the
/// buffer: the lengths come from the network, so they can be wrong or hostile.
class Reader {
  public:
    explicit Reader(std::string_view buf) : buf_(buf) {}
    bool done() const { return pos_ == buf_.size(); }
    std::size_t position() const { return pos_; }

    u64 varint() {
        u64 result = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            const auto byte = static_cast<unsigned char>(bytes(1)[0]);
            result |= static_cast<u64>(byte & 0x7F) << shift;
            if (!(byte & 0x80)) return result;
        }
        throw DecodeError("varint too long");
    }
    std::string_view bytes(u64 n) {
        if (n > buf_.size() - pos_) throw DecodeError("truncated message");
        const std::string_view out = buf_.substr(pos_, n);
        pos_ += n;
        return out;
    }

  private:
    std::string_view buf_;
    std::size_t pos_ = 0;
};

/// Map signed to unsigned so small magnitudes stay short: 0, -1, 1, -2, 2 -> 0, 1, 2, 3, 4. That is
/// 2n for n >= 0 and -2n - 1 for n < 0; the shifts below are the same thing without overflow.
inline u64 zigzag(i64 n) { return (static_cast<u64>(n) << 1) ^ (n < 0 ? ~u64{0} : u64{0}); }
inline i64 unzigzag(u64 z) { return static_cast<i64>((z >> 1) ^ (z & 1 ? ~u64{0} : u64{0})); }

/// Truncated, overlong or surrogate characters are not text.
inline bool valid_utf8(std::string_view s) {
    const std::u32string chars = utf8_decode(s);
    for (const char32_t c : chars)
        if ((c >= 0xD800 && c < 0xE000) || c > 0x10FFFF) return false;
    return utf8_encode(chars) == s;  // a malformed character does not survive the round trip
}

// ---------------------------------------------------------------- schemas

enum class Type { Uint, Sint, Bool, Double, String, Bytes };
enum WireType { WT_VARINT = 0, WT_I64 = 1, WT_LEN = 2 };

inline WireType wire_type(Type t) {
    return t == Type::Double ? WT_I64 : t == Type::String || t == Type::Bytes ? WT_LEN : WT_VARINT;
}

struct Field {
    std::string name;
    u32 number = 0;
    Type type = Type::Uint;
    bool repeated = false;

    /// What a reader sees when the field is absent.
    Json default_value() const {
        if (repeated) return Json::array();
        if (type == Type::Bool) return false;
        if (type == Type::Double) return 0.0;
        return wire_type(type) == WT_LEN ? Json("") : Json(0);
    }
    friend bool operator==(const Field&, const Field&) = default;
};

/// Field name -> value, in schema order. (Json holds integers up to 2^63 - 1, enough for this toy.)
using Message = Json;

struct Schema {
    Schema(std::string name, std::vector<Field> fields, std::vector<u32> reserved = {})
        : name(std::move(name)), fields(std::move(fields)), reserved(std::move(reserved)) {
        std::set<u32> used;
        for (const Field& f : this->fields)
            if (!used.insert(f.number).second) throw std::invalid_argument("duplicate field number");
        for (const u32 n : this->reserved)
            if (used.count(n)) throw std::invalid_argument(this->name + ": field number reuses a reserved number");
    }
    const Field* by_number(u64 number) const {
        for (const Field& f : fields)
            if (f.number == number) return &f;
        return nullptr;
    }
    /// A message with every field at its default.
    Message blank() const {
        Message m = Json::object();
        for (const Field& f : fields) m[f.name] = f.default_value();
        return m;
    }
    friend bool operator==(const Schema&, const Schema&) = default;

    std::string name;
    std::vector<Field> fields;
    std::vector<u32> reserved;  ///< numbers of deleted fields, never to be used again
};

// ---------------------------------------------------------------- tag-length-value

inline std::string encode_value(const Field& f, const Json& v) {
    const std::string key = encode_varint(u64{f.number} << 3 | wire_type(f.type));
    switch (f.type) {
        case Type::Uint: return key + encode_varint(static_cast<u64>(v.integer()));
        case Type::Sint: return key + encode_varint(zigzag(v.integer()));
        case Type::Bool: return key + encode_varint(v.boolean());
        case Type::Double: return key + le_bytes(std::bit_cast<u64>(v.number()), 8);
        default: return key + encode_varint(v.str().size()) + v.str();
    }
}

/// Fields in number order; default values are omitted (proto3 style); `unknown` raw fields from a
/// newer writer are appended unchanged, so a pass-through service doesn't drop them.
inline std::string encode(const Schema& schema, const Message& msg, const std::string& unknown = "") {
    std::vector<Field> fields = schema.fields;
    std::stable_sort(fields.begin(), fields.end(), [](const Field& a, const Field& b) { return a.number < b.number; });
    std::string out;
    for (const Field& f : fields) {
        const Json v = msg.get(f.name, f.default_value());
        if (f.repeated) {
            for (const Json& item : v.items()) out += encode_value(f, item);
        } else if (v != f.default_value()) {
            out += encode_value(f, v);
        }
    }
    return out + unknown;
}

/// Step over the value of a field we don't know: the wire type says how long it is.
inline void skip_value(Reader& in, u64 wire) {
    if (wire == WT_VARINT) in.varint();
    else if (wire == WT_I64) in.bytes(8);
    else if (wire == WT_LEN) in.bytes(in.varint());
    else throw DecodeError(f("unknown wire type {}", wire));
}

/// The value of a known field.
inline Json decode_value(Reader& in, const Field& f) {
    switch (f.type) {
        case Type::Uint: return static_cast<i64>(in.varint());
        case Type::Sint: return unzigzag(in.varint());
        case Type::Bool: return in.varint() != 0;
        case Type::Double: return std::bit_cast<double>(from_le(in.bytes(8)));
        default: {
            const std::string_view data = in.bytes(in.varint());
            if (f.type == Type::String && !valid_utf8(data)) throw DecodeError("field " + f.name + ": invalid UTF-8");
            return data;
        }
    }
}

struct Decoded {
    Message message;
    std::string unknown;  ///< raw bytes of the fields the reader doesn't know
};
/// Parse TLV bytes written by ANY version: returns the message, with the reader schema's default for
/// every absent field, and the raw bytes of fields whose number the reader doesn't know, in order.
/// Must skip unknown numbers by wire type, let the last value of a non-repeated field win, and throw
/// DecodeError on truncation, a wire-type mismatch or invalid UTF-8. Variant: proto3. Graded by
/// README section 9 and the check lines "decode(encode(m)) == m ...", "... all 9 version pairs
/// decode correctly", "unknown fields survive a v1 middleman ..." and "schema registry ...".
inline Decoded decode(const Schema& schema, std::string_view buf) {
    Decoded out{schema.blank(), ""};
    Reader in(buf);
    while (!in.done()) {
        const std::size_t start = in.position();
        const u64 key = in.varint(), number = key >> 3, wire = key & 7;
        const Field* field = schema.by_number(number);
        if (!field) {
            skip_value(in, wire);
            out.unknown += buf.substr(start, in.position() - start);
            continue;
        }
        if (wire != wire_type(field->type))
            throw DecodeError(
                f("field {}={}: wire type {}, schema says {}", field->name, number, wire, wire_type(field->type)));
        const Json value = decode_value(in, *field);
        if (field->repeated) out.message[field->name].push_back(value);
        else out.message[field->name] = value;  // last one wins, as in protobuf
    }
    return out;
}

// ---------------------------------------------------------------- positional (the contrast)

/// Values in declaration order, no tags: what a CSV row or a packed struct does.
inline std::string encode_positional(const Schema& schema, const Message& msg) {
    std::string out;
    for (const Field& f : schema.fields) {
        const Json v = msg.get(f.name, f.default_value());
        const std::string data = f.type == Type::Bytes ? Json(hex(v.str())).dump() : v.dump();
        out += encode_varint(data.size()) + data;
    }
    return out;
}
inline Message decode_positional(const Schema& schema, std::string_view buf) {
    Message msg = schema.blank();
    Reader in(buf);
    for (const Field& f : schema.fields) {
        if (in.done()) throw DecodeError("ran out of columns");
        const Json v = Json::parse(in.bytes(in.varint()));
        msg[f.name] = f.type == Type::Bytes ? Json(unhex(v.str())) : v;
    }
    return msg;
}

// ---------------------------------------------------------------- versions of one message

/// The fields of `schema` without the one called `dropped`, plus `added`.
inline std::vector<Field> edit_fields(const Schema& schema, const std::string& dropped,
                                      const std::vector<Field>& added) {
    std::vector<Field> out;
    for (const Field& f : schema.fields)
        if (f.name != dropped) out.push_back(f);
    out.insert(out.end(), added.begin(), added.end());
    return out;
}

inline const Schema V1("User v1", {{"id", 1, Type::Uint}, {"name", 2, Type::String}, {"email", 3, Type::String}});
inline const Schema V2("User v2", edit_fields(V1, "",
                                              {{"display_name", 4, Type::String},
                                               {"karma", 5, Type::Sint},
                                               {"tags", 6, Type::String, true}}));
inline const Schema V3("User v3", edit_fields(V2, "email", {{"phone", 7, Type::String}}), {3});
inline const Schema V3_REUSED("User v3 (reuses #3)", edit_fields(V2, "email", {{"phone", 3, Type::String}}));
inline const std::vector<Schema> VERSIONS = {V1, V2, V3, V3_REUSED};

// Two steps that each look harmless: drop `email` WITHOUT reserving #3, then add `phone` as #3.
inline const Schema V1_NO_EMAIL("User v1b (drops email, no reserve)", edit_fields(V1, "email", {}));
inline const Schema V1_PHONE_3("User v1c (phone takes #3)", edit_fields(V1_NO_EMAIL, "", {{"phone", 3, Type::String}}));

inline Json random_value(Type type, Random& rng) {
    if (type == Type::Uint) {
        const i64 any = rng.randrange(1'000'000'000'000);
        return rng.choice(std::vector<i64>{0, 1, 127, 128, 300, i64{1} << 32, INT64_MAX, any});
    }
    if (type == Type::Sint) {
        const i64 any = rng.randrange(-999, 999);
        return rng.choice(std::vector<i64>{0, -1, 1, -64, 64, -(i64{1} << 40), any});
    }
    if (type == Type::Bool) return rng.random() < 0.5;
    if (type == Type::Double) {
        const double any = rng.uniform(-1e6, 1e6);
        return rng.choice(std::vector<double>{0.0, -1.5, 3.14159, 1e300, any});
    }
    std::string out;
    if (type == Type::String) {
        static const std::vector<std::string> alphabet = utf8_chars("abcdeé漢🙂");
        for (i64 n = rng.randrange(8); n > 0; --n) out += rng.choice(alphabet);
    } else {
        for (i64 n = rng.randrange(5); n > 0; --n) out += static_cast<char>(rng.randrange(256));
    }
    return out;
}
inline Message random_message(const Schema& schema, Random& rng) {
    Message msg = Json::object();
    for (const Field& f : schema.fields) {
        if (f.repeated) {
            Json list = Json::array();
            for (i64 n = rng.randrange(4); n > 0; --n) list.push_back(random_value(f.type, rng));
            msg[f.name] = list;
        } else {
            msg[f.name] = random_value(f.type, rng);
        }
    }
    return msg;
}

// ---------------------------------------------------------------- can this reader read that writer?

/// From harmless to worst: an error is loud and gets fixed; corruption is wrong data that nobody notices.
enum class Compat { Ok, Error, Corrupt };
inline std::string name(Compat c) { return c == Compat::Ok ? "ok" : c == Compat::Error ? "error" : "corrupt"; }

enum class Encoding { Tlv, Positional };

/// Ok if every reader field equals what the writer meant by that field (or the default if the
/// writer doesn't have it), else Corrupt. In TLV a field is identified by name AND number; a
/// positional format has no numbers, so there only the name counts.
inline Compat judge(const Schema& writer, const Schema& reader, const Message& written, const Message& read,
                    bool by_number) {
    for (const Field& f : reader.fields) {
        const bool same = std::any_of(writer.fields.begin(), writer.fields.end(), [&](const Field& w) {
            return w.name == f.name && (!by_number || w.number == f.number);
        });
        if (read[f.name] != (same ? written[f.name] : f.default_value())) return Compat::Corrupt;
    }
    return Compat::Ok;
}

/// The worst outcome over random messages of the writer.
inline Compat compatibility(const Schema& writer, const Schema& reader, Encoding encoding, int trials = 200,
                            u64 seed = 0) {
    Random rng(seed);
    Compat worst = Compat::Ok;
    for (int i = 0; i < trials; ++i) {
        const Message m = random_message(writer, rng);
        Compat outcome = Compat::Error;
        try {
            const bool tlv = encoding == Encoding::Tlv;
            const Message got = tlv ? decode(reader, encode(writer, m)).message
                                    : decode_positional(reader, encode_positional(writer, m));
            outcome = judge(writer, reader, m, got, tlv);
        } catch (const std::exception&) {
            // unreadable for this reader, and it says so
        }
        worst = std::max(worst, outcome);
    }
    return worst;
}

// ---------------------------------------------------------------- schema-registry compatibility

inline const std::vector<std::string> REGISTRY_MODES = {
    "NONE", "BACKWARD", "BACKWARD_TRANSITIVE", "FORWARD", "FORWARD_TRANSITIVE", "FULL", "FULL_TRANSITIVE"};

/// A schema registry's compatibility rule (Confluent's mode names). BACKWARD: the candidate can READ
/// data written with the latest registered schema (upgrade consumers first). FORWARD: the latest
/// schema can read data the candidate WRITES (upgrade producers first). FULL: both. *_TRANSITIVE:
/// against every registered version, not just the latest; that is what a consumer replaying a topic
/// from the beginning needs.
inline bool registry_accepts(const std::string& mode, const std::vector<Schema>& history, const Schema& candidate,
                             int trials = 60) {
    if (std::find(REGISTRY_MODES.begin(), REGISTRY_MODES.end(), mode) == REGISTRY_MODES.end())
        throw std::invalid_argument("unknown registry mode " + mode);
    if (mode == "NONE" || history.empty()) return true;
    const bool reads_old = mode.starts_with("BACKWARD") || mode.starts_with("FULL");
    const bool readable_by_old = mode.starts_with("FORWARD") || mode.starts_with("FULL");
    for (auto old = mode.ends_with("_TRANSITIVE") ? history.begin() : history.end() - 1; old != history.end(); ++old) {
        if (reads_old && compatibility(*old, candidate, Encoding::Tlv, trials) != Compat::Ok) return false;
        if (readable_by_old && compatibility(candidate, *old, Encoding::Tlv, trials) != Compat::Ok) return false;
    }
    return true;
}

/// Try to register each schema of `chain` in order; returns the ones the registry accepted.
inline std::vector<Schema> register_all(const std::string& mode, const std::vector<Schema>& chain) {
    std::vector<Schema> accepted;
    for (const Schema& s : chain)
        if (registry_accepts(mode, accepted, s)) accepted.push_back(s);
    return accepted;
}

}  // namespace api_design
