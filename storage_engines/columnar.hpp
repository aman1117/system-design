#pragma once
/// @file
/// Row store vs column store, and the encodings that make column stores small and fast (the ideas
/// inside Parquet, ORC, Dremel/BigQuery, Snowflake, ClickHouse, DuckDB and Redshift).
///
/// Key idea: an analytical query touches few columns of many rows, e.g.
///
///     SELECT SUM(amount) FROM events WHERE country = 'IN'
///
/// A row store reads every byte of every row; a column store reads two columns. Then, because a
/// column holds values of ONE type that are often repetitive or sorted, it compresses far better:
///
///     dictionary   'United States' -> 3            (+ a 20-entry dictionary per column chunk)
///     bit-packing  codes 0..19 need 5 bits, not 8, 32 or 128
///     RLE          runs (value, count): a sorted column of 20 distinct values = 20 runs
///     delta+varint sorted timestamps 1700000000, 1700000003, ... -> deltas 3, 1, 4 -> 1 byte each
///     zone maps    min/max per row group: skip groups that cannot match (Parquet statistics)
///
/// and the predicate can run on the *encoded* data (compare the code 7, not the string 'IN'), one
/// tight loop per column ("vectorized execution": the CPU compares 16 or more codes with one
/// instruction) instead of one decoded row after another.
///
///     ./run storage_engines/columnar

#include <algorithm>
#include <bit>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/random.hpp"

namespace storage_engines {

using namespace lab;

struct Event {
    i64 event_id = 0, ts = 0;
    i32 user_id = 0;
    std::string country, device;
    i32 amount = 0;
};

/// Rows sorted by time, country skewed (Zipf-like), like a real clickstream.
inline std::vector<Event> make_events(int n, i64 seed = 0) {
    const std::vector<std::string> countries = {"US", "IN", "BR", "GB", "DE", "FR", "JP", "ID", "MX", "CA",
                                                "NG", "PH", "VN", "TR", "IT", "ES", "KR", "AR", "EG", "PL"};
    const std::vector<std::string> devices = {"android", "ios", "web"};
    const std::vector<int> gaps = {0, 1, 1, 2, 3, 5};  // seconds between two events
    std::vector<double> weights;
    for (std::size_t i = 0; i < countries.size(); ++i) weights.push_back(1.0 / static_cast<double>(i + 1));

    Random rng(seed);
    const std::vector<std::string> country = rng.choices(countries, weights, n);
    std::vector<Event> rows(n);
    i64 ts = 1'700'000'000;
    for (int i = 0; i < n; ++i) {
        Event& e = rows[i];
        ts += rng.choice(gaps);
        e.event_id = i, e.ts = ts, e.country = country[i];
        e.user_id = static_cast<i32>(rng.randrange(1, 100'000));
        e.device = rng.choice(devices);
        e.amount = static_cast<i32>(rng.randrange(100, 100'000));
    }
    return rows;
}

// ---------------------------------------------------------------- encodings

/// Run-length encoding: (value, how often it repeats).
template <class T>
std::vector<std::pair<T, i64>> rle_encode(const std::vector<T>& values) {
    std::vector<std::pair<T, i64>> runs;
    for (const T& v : values) {
        if (!runs.empty() && runs.back().first == v) ++runs.back().second;
        else runs.emplace_back(v, 1);
    }
    return runs;
}
template <class T>
std::vector<T> rle_decode(const std::vector<std::pair<T, i64>>& runs) {
    std::vector<T> out;
    for (const auto& [v, n] : runs) out.insert(out.end(), n, v);
    return out;
}

template <class T>
struct DictEncoded {
    std::vector<T> dictionary;  ///< the distinct values, in the order of their first appearance
    std::vector<int> codes;     ///< per row: position of its value in the dictionary
};
template <class T>
DictEncoded<T> dict_encode(const std::vector<T>& values) {
    DictEncoded<T> out;
    std::map<T, int> code_of;
    for (const T& v : values) {
        const auto [it, is_new] = code_of.try_emplace(v, static_cast<int>(out.dictionary.size()));
        if (is_new) out.dictionary.push_back(v);
        out.codes.push_back(it->second);
    }
    return out;
}

/// Write each code with exactly `bits` bits, one directly behind the other.
inline std::vector<u8> bitpack(const std::vector<int>& codes, int bits) {
    std::vector<u8> out;
    u64 pending = 0;  // bits not written yet, the oldest at the bottom
    int n = 0;
    for (const int c : codes) {
        pending |= static_cast<u64>(c) << n;
        for (n += bits; n >= 8; n -= 8, pending >>= 8) out.push_back(static_cast<u8>(pending & 0xFF));
    }
    if (n > 0) out.push_back(static_cast<u8>(pending & 0xFF));
    return out;
}
inline std::vector<int> bitunpack(const std::vector<u8>& data, int bits, std::size_t count) {
    std::vector<int> out;
    u64 pending = 0;
    int n = 0;
    std::size_t pos = 0;
    while (out.size() < count) {
        for (; n < bits; n += 8) pending |= static_cast<u64>(data[pos++]) << n;
        out.push_back(static_cast<int>(pending & ((1u << bits) - 1)));
        pending >>= bits, n -= bits;
    }
    return out;
}

/// 7 bits per byte, lowest first; the top bit says "more bytes follow". Small numbers take 1 byte.
inline void append_varint(std::vector<u8>& out, u64 v) {
    for (; v >= 0x80; v >>= 7) out.push_back(static_cast<u8>(v | 0x80));
    out.push_back(static_cast<u8>(v));
}
/// For sorted integers: store the first value, then the (small) deltas as varints.
inline std::vector<u8> delta_varint_encode(const std::vector<i64>& values) {
    std::vector<u8> out;
    i64 previous = 0;
    for (const i64 x : values) {
        const i64 d = x - previous;
        // Zig-zag: 0, -1, 1, -2 become 0, 1, 2, 3, so negative deltas stay small too.
        append_varint(out, (static_cast<u64>(d) << 1) ^ static_cast<u64>(d >> 63));
        previous = x;
    }
    return out;
}
inline std::vector<i64> delta_varint_decode(const std::vector<u8>& data) {
    std::vector<i64> out;
    i64 previous = 0;
    for (std::size_t pos = 0; pos < data.size(); ++pos) {
        u64 z = data[pos] & 0x7F;
        for (int shift = 7; data[pos] & 0x80; shift += 7) z |= static_cast<u64>(data[++pos] & 0x7F) << shift;
        previous += static_cast<i64>(z >> 1) ^ -static_cast<i64>(z & 1);
        out.push_back(previous);
    }
    return out;
}

// ---------------------------------------------------------------- the two layouts

/// The result of a query and the bytes that had to be read for it.
struct Answer {
    i64 total = 0;
    i64 bytes = 0;
    i64 groups = 0;  ///< row groups read, if zone maps could skip some
};

class RowStore {
  public:
    static constexpr i64 ROW_BYTES = 48;  ///< event_id 8, ts 8, user_id 4, country 16, device 8, amount 4

    explicit RowStore(const std::vector<Event>& rows) {
        data.reserve(rows.size() * ROW_BYTES);
        for (const Event& e : rows)
            data += le_bytes(e.event_id, 8) + le_bytes(e.ts, 8) + le_bytes(e.user_id, 4) + _padded(e.country, 16) +
                    _padded(e.device, 8) + le_bytes(e.amount, 4);
    }
    /// Every byte of every row is read and every row is decoded.
    Answer sum_where_country(const std::string& country) const {
        const std::string wanted = _padded(country, 16);
        Answer a{.bytes = std::ssize(data)};
        for (std::size_t at = 0; at < data.size(); at += ROW_BYTES) {
            const Event e = _decode(std::string_view(data).substr(at, ROW_BYTES));
            if (e.country == wanted) a.total += e.amount;
        }
        return a;
    }

    std::string data;  ///< the rows, one behind the other

  private:
    static std::string _padded(std::string s, std::size_t width) {
        s.resize(width, '\0');
        return s;
    }
    static Event _decode(std::string_view row) {
        Event e;
        e.event_id = from_le(row.substr(0, 8)), e.ts = from_le(row.substr(8, 8));
        e.user_id = static_cast<i32>(from_le(row.substr(16, 4)));
        e.country = row.substr(20, 16), e.device = row.substr(36, 8);
        e.amount = static_cast<i32>(from_le(row.substr(44, 4)));
        return e;
    }
};

/// Each column stored separately; optionally encoded; row groups with min/max zone maps.
class ColumnStore {
  public:
    explicit ColumnStore(const std::vector<Event>& rows, bool encoded = true, i64 group = 10'000)
        : n(std::ssize(rows)), group(group) {
        std::vector<i64> event_id;
        std::vector<std::string> country, device;
        for (const Event& e : rows) {
            event_id.push_back(e.event_id), ts.push_back(e.ts), amount.push_back(e.amount);
            country.push_back(e.country), device.push_back(e.device);
        }
        const DictEncoded<std::string> c = dict_encode(country), d = dict_encode(device);
        country_dict = c.dictionary;
        country_codes.assign(c.codes.begin(), c.codes.end());
        country_bits = std::max(1, static_cast<int>(std::bit_width(country_dict.size() - 1)));
        for (i64 i = 0; i < n; i += group) zones.emplace_back(ts[i], ts[std::min(i + group, n) - 1]);

        raw_sizes = {{"event_id", 8 * n}, {"ts", 8 * n},     {"user_id", 4 * n},
                     {"country", 16 * n}, {"device", 8 * n}, {"amount", 4 * n}};
        sizes = raw_sizes;
        if (!encoded) return;
        const auto dictionary_size = [](const DictEncoded<std::string>& e, int bits) {
            i64 bytes = std::ssize(bitpack(e.codes, bits));
            for (const std::string& s : e.dictionary) bytes += std::ssize(s);
            return bytes;
        };
        sizes["event_id"] = std::ssize(delta_varint_encode(event_id));
        sizes["ts"] = std::ssize(delta_varint_encode(ts));
        sizes["country"] = dictionary_size(c, country_bits);
        sizes["device"] = dictionary_size(d, 2);
    }

    i64 total_bytes() const {
        i64 bytes = 0;
        for (const auto& [column, size] : sizes) bytes += size;
        return bytes;
    }

    /// Read 2 columns; compare 1-byte codes, not 16-byte strings.
    Answer sum_where_country(const std::string& country) const {
        const int code = _code_of(country);
        if (code < 0) return {0, sizes.at("country")};
        i64 total = 0;
        for (i64 i = 0; i < n; ++i)
            if (country_codes[i] == code) total += amount[i];
        return {total, sizes.at("country") + sizes.at("amount")};
    }

    /// The predicate as a tight loop over batches of a contiguous column: vectorized execution. A
    /// batch of 255 codes cannot overflow a one-byte counter, so the compiler can compare and count
    /// 16 or more codes with each SIMD instruction.
    i64 count_where_country_vectorized(const std::string& country) const {
        const int found = _code_of(country);
        if (found < 0) return 0;
        const u8 code = static_cast<u8>(found);
        i64 total = 0;
        for (i64 start = 0; start < n; start += 255) {
            u8 hits = 0;
            for (i64 i = start; i < std::min(start + 255, n); ++i) hits += country_codes[i] == code;
            total += hits;
        }
        return total;
    }

    /// Zone maps: only row groups whose [min, max] overlaps [lo, hi] are read.
    Answer sum_where_ts(i64 lo, i64 hi) const {
        Answer a;
        for (std::size_t g = 0; g < zones.size(); ++g) {
            const auto [lowest, highest] = zones[g];
            if (highest < lo || lowest > hi) continue;
            ++a.groups;
            const i64 start = static_cast<i64>(g) * group;
            for (i64 i = start; i < std::min(start + group, n); ++i)
                if (lo <= ts[i] && ts[i] <= hi) a.total += amount[i];
        }
        const double per_row = static_cast<double>(sizes.at("ts") + sizes.at("amount")) / static_cast<double>(n);
        a.bytes = static_cast<i64>(static_cast<double>(a.groups * group) * per_row);
        return a;
    }

    i64 n, group;  ///< rows, and rows per row group
    std::vector<i64> ts;
    std::vector<i32> amount;
    std::vector<std::string> country_dict;
    std::vector<u8> country_codes;            ///< unpacked to one byte per row for scanning
    int country_bits = 1;                     ///< per code on disk
    std::vector<std::pair<i64, i64>> zones;   ///< (min, max) of ts per row group
    Dict<std::string, i64> raw_sizes, sizes;  ///< bytes per column on disk: fixed width, and as stored

  private:
    /// The code of a country, or -1 if no row has it.
    int _code_of(const std::string& country) const {
        const auto at = std::find(country_dict.begin(), country_dict.end(), country);
        return at == country_dict.end() ? -1 : static_cast<int>(at - country_dict.begin());
    }
};

}  // namespace storage_engines
