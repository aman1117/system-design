/// Schema evolution (schema_evolution.hpp): the bytes on the wire, who can read whom, an old service
/// in the middle, a reused field number, and a schema registry.
///
///     ./run api_design/schema_evolution
#include "api_design/schema_evolution.hpp"

using namespace api_design;

/// "ac 02"
std::string show_bytes(const std::string& bytes) {
    std::vector<std::string> out;
    for (const char c : bytes) out.push_back(hex(std::string(1, c)));
    return join(out, " ");
}
/// "v3 (reuses #3)" for "User v3 (reuses #3)"
std::string version(const Schema& s) { return s.name.substr(5); }

int main() {
    print("1. The bytes");
    for (const u64 n : {u64{1}, u64{127}, u64{128}, u64{300}, u64{1} << 32})
        print("  varint({:>10}) = {}", n, show_bytes(encode_varint(n)));
    for (const i64 n : {0, -1, 1, -2, 2, -64}) out("  zigzag({:>3}) = {}", n, zigzag(n));
    print();
    const Message m = Json::object({{"id", 42},
                                    {"name", "Ada"},
                                    {"email", "ada@example.com"},
                                    {"display_name", "Ada L."},
                                    {"karma", -3},
                                    {"tags", Json::array({"admin", "beta"})}});
    const std::string wire = encode(V2, m), json = m.dump({-1, ",", ":", false, true});
    print("  User v2 TLV {} bytes vs compact JSON {} bytes", wire.size(), json.size());
    print("  {}", show_bytes(wire));

    print("\n2. Compatibility matrix (rows: writer, columns: reader), 200 random messages each");
    for (const Encoding encoding : {Encoding::Tlv, Encoding::Positional}) {
        print("  {}", encoding == Encoding::Tlv ? "tlv" : "positional");
        std::string header;
        for (const Schema& reader : VERSIONS) header += rjust(version(reader), 22);
        print("  {:<22}{}", "", header);
        for (const Schema& writer : VERSIONS) {
            std::string row;
            for (const Schema& reader : VERSIONS) row += rjust(name(compatibility(writer, reader, encoding)), 22);
            print("  {:<22}{}", version(writer), row);
        }
    }

    print("\n3. An old service in the middle (v1) that edits `name` and passes the message on");
    Decoded seen = decode(V1, wire);
    seen.message["name"] = "Ada Lovelace";
    for (const bool keep : {true, false}) {
        const Message after = decode(V2, encode(V1, seen.message, keep ? seen.unknown : "")).message;
        std::vector<std::string> tags;
        for (const Json& t : after["tags"].items()) tags.push_back(t.str());
        print("  preserve unknown fields={:<5s} -> display_name={!r}, karma={}, tags={}", keep,
              after["display_name"].str(), after["karma"].integer(), tags);
    }

    print("\n4. Reusing a deleted field number");
    const std::string old = encode(V1, Json::object({{"id", 7}, {"name", "Bob"}, {"email", "bob@example.com"}}));
    print("  v1 bytes read by '{}': phone = {!r}   (no error, wrong data)", V3_REUSED.name,
          decode(V3_REUSED, old).message["phone"].str());
    try {
        Schema("bad", {{"phone", 3, Type::String}}, {3});
    } catch (const std::invalid_argument& e) {
        print("  with `reserved 3;` the schema itself is rejected: {}", e.what());
    }

    print("\n5. A schema registry guarding a topic: v1 -> drop email (no reserve) -> phone as #3");
    for (const char* mode : {"BACKWARD", "BACKWARD_TRANSITIVE", "FULL_TRANSITIVE"}) {
        const std::vector<Schema> accepted = register_all(mode, {V1, V1_NO_EMAIL, V1_PHONE_3});
        std::vector<std::string> names;
        for (const Schema& s : accepted) names.push_back(s.name.substr(0, s.name.find(" (")));
        print("  {:<20} registers {}/3: {}", mode, accepted.size(), join(names, ", "));
    }
    print("  a consumer on v1c replaying v1 data: {} (email decodes as phone)",
          name(compatibility(V1, V1_PHONE_3, Encoding::Tlv)));
}
