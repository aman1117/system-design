#pragma once
/// @file
/// Gorilla time-series compression from scratch: delta-of-delta timestamps + XOR floats.
///
/// A metrics system stores (timestamp, float64) pairs: 16 bytes raw. Facebook's Gorilla
/// (Pelkonen et al., VLDB 2015) noticed two regularities in monitoring data and turned them into
/// a bit-level encoding that averaged ~1.37 bytes per point in their production data:
///
///   1. Timestamps arrive at a fixed interval (a scrape every 60 s), so the *delta of the
///      delta* is almost always 0 and costs one bit.
///   2. Consecutive values are close or identical, so `bits(v) XOR bits(prev)` is 0 (one bit)
///      or has a short run of meaningful bits in the middle, surrounded by zeros.
///
///   BitWriter / BitReader      pack and unpack fields of any width into bytes
///   encode(points) -> bytes    header (count: 32 bits, t0: 64 bits, first value: 64 bits), the
///                              first delta (14 bits), then per point: delta-of-delta code + XOR code
///   decode(bytes) -> points    exact inverse, bit for bit (NaN payloads and -0.0 included)
///   realistic_series()         counters, gauges, constants and noise with scrape jitter
///
/// Timestamp codes (delta-of-delta D, in seconds, as in the paper):
///     D == 0                '0'
///     -63   <= D <= 64      '10'   + 7 bits
///     -255  <= D <= 256     '110'  + 9 bits
///     -2047 <= D <= 2048    '1110' + 12 bits
///     otherwise             '1111' + 32 bits
/// Value codes (X = bits XOR previous bits):
///     X == 0                                         '0'
///     meaningful bits fit in the previous window     '10' + the bits of that window
///     otherwise                                      '11' + 5 bits leading zeros
///                                                         + 6 bits length + the bits
///
/// Simplification vs the paper: we store the point count in the header instead of an
/// end-of-stream marker, so a block decodes without knowing its length in advance.
///
///     ./run observability/gorilla

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"

namespace observability {

using namespace lab;

// ---------------------------------------------------------------- bits

/// Appends fields of 0 to 64 bits, highest bit first. The last byte is padded with zeros.
class BitWriter {
  public:
    void write(u64 value, int bits) {
        if (bits < 64 && value >> bits) throw std::invalid_argument("BitWriter: the value does not fit in the field");
        bits_ += bits;
        while (bits > 0) {
            if (free_ == 0) bytes_ += '\0', free_ = 8;
            const int take = std::min(free_, bits);
            const u64 chunk = value >> (bits - take) & ((1u << take) - 1);
            bytes_.back() = static_cast<char>(static_cast<u8>(bytes_.back()) | chunk << (free_ - take));
            free_ -= take;
            bits -= take;
        }
    }
    i64 bits() const { return bits_; }
    const std::string& bytes() const { return bytes_; }

  private:
    std::string bytes_;
    int free_ = 0;  // unused low bits of the last byte
    i64 bits_ = 0;
};

class BitReader {
  public:
    explicit BitReader(std::string_view data) : data_(data) {}
    u64 read(int bits) {
        if (at_ + static_cast<std::size_t>(bits) > 8 * data_.size())
            throw std::out_of_range("BitReader: past the end of the data");
        u64 out = 0;
        while (bits > 0) {
            const int left = 8 - static_cast<int>(at_ % 8),
                      take = std::min(left, bits);  // left: unread bits of this byte
            out = out << take | (static_cast<u8>(data_[at_ / 8]) >> (left - take) & ((1u << take) - 1));
            at_ += static_cast<std::size_t>(take);
            bits -= take;
        }
        return out;
    }

  private:
    std::string_view data_;
    std::size_t at_ = 0;  // position in bits
};

inline u64 float_to_bits(double x) { return std::bit_cast<u64>(x); }
inline double bits_to_float(u64 b) { return std::bit_cast<double>(b); }

// ---------------------------------------------------------------- the encoding

struct Point {
    i64 t;  ///< unix seconds
    double value;
};

/// How often encode() took each code path, and how many bits went where.
struct CodeStats {
    i64 dod_zero = 0, dod_7bit = 0, dod_9bit = 0, dod_12bit = 0, dod_32bit = 0;
    i64 value_same = 0, value_reuse_window = 0, value_new_window = 0;
    i64 timestamp_bits = 0, value_bits = 0;
};

/// Write a delta-of-delta: the more unusual it is, the longer its code.
inline void write_dod(BitWriter& w, i64 d, CodeStats& stats) {
    if (d == 0) w.write(0b0, 1), ++stats.dod_zero;
    else if (-63 <= d && d <= 64) w.write(0b10, 2), w.write(static_cast<u64>(d + 63), 7), ++stats.dod_7bit;
    else if (-255 <= d && d <= 256) w.write(0b110, 3), w.write(static_cast<u64>(d + 255), 9), ++stats.dod_9bit;
    else if (-2047 <= d && d <= 2048) w.write(0b1110, 4), w.write(static_cast<u64>(d + 2047), 12), ++stats.dod_12bit;
    else w.write(0b1111, 4), w.write(static_cast<u32>(d), 32), ++stats.dod_32bit;
}
/// The prefix is a run of 1s ended by a 0, so read one bit at a time until the code is known.
inline i64 read_dod(BitReader& r) {
    if (r.read(1) == 0) return 0;
    if (r.read(1) == 0) return static_cast<i64>(r.read(7)) - 63;
    if (r.read(1) == 0) return static_cast<i64>(r.read(9)) - 255;
    if (r.read(1) == 0) return static_cast<i64>(r.read(12)) - 2047;
    return static_cast<i32>(static_cast<u32>(r.read(32)));
}

/// Compress a block of (unix seconds, float64) points into bytes: count, first point raw, then
/// delta-of-delta timestamp codes and XOR value codes (Gorilla, VLDB 2015). `stats`, if given, is
/// increased by how many points took each code path (that is what make_figures.cpp plots).
/// README section 7. Graded by observability_check.cpp section 3: "decode(encode(x)) == x ...",
/// "every timestamp and value code path exercised", "compression on realistic series".
inline std::string encode(const std::vector<Point>& points, CodeStats* stats = nullptr) {
    CodeStats unused;
    CodeStats& st = stats ? *stats : unused;
    BitWriter w;
    w.write(points.size(), 32);
    if (points.empty()) return w.bytes();
    u64 prev_bits = float_to_bits(points[0].value);
    w.write(static_cast<u64>(points[0].t), 64);
    w.write(prev_bits, 64);
    i64 prev_delta = 0;
    int prev_lead = -1, prev_trail = -1;  // zeros around the last window; -1: no window yet
    for (std::size_t i = 1; i < points.size(); ++i) {
        const i64 start = w.bits(), delta = points[i].t - points[i - 1].t;
        if (i > 1) write_dod(w, delta - prev_delta, st);
        else if (0 <= delta && delta < 1 << 14) w.write(static_cast<u64>(delta), 14);
        else throw std::invalid_argument("the first delta must fit 14 bits (a 2 h block)");
        prev_delta = delta;
        const i64 middle = w.bits();
        st.timestamp_bits += middle - start;

        const u64 bits = float_to_bits(points[i].value), x = bits ^ prev_bits;
        const int lead = std::min(std::countl_zero(x), 31), trail = std::countr_zero(x);
        if (x == 0) {
            w.write(0b0, 1);  // same value: 1 bit
            ++st.value_same;
        } else if (prev_lead >= 0 && lead >= prev_lead && trail >= prev_trail) {
            w.write(0b10, 2);  // fits the previous window
            w.write(x >> prev_trail, 64 - prev_lead - prev_trail);
            ++st.value_reuse_window;
        } else {
            const int length = 64 - lead - trail;
            w.write(0b11, 2);  // new window
            w.write(static_cast<u64>(lead), 5);
            w.write(static_cast<u64>(length & 63), 6);  // 64 meaningful bits is stored as 0
            w.write(x >> trail, length);
            prev_lead = lead, prev_trail = trail;
            ++st.value_new_window;
        }
        prev_bits = bits;
        st.value_bits += w.bits() - middle;
    }
    return w.bytes();
}

/// Inverse of encode(): returns the exact (unix seconds, float64) points, bit for bit (NaN
/// payloads, -0.0 and infinities included). Read the 32-bit count, the first timestamp and value
/// raw, a 14-bit first delta, then per point a delta-of-delta code (read_dod()) and an XOR value code
/// ('0' same, '10' reuse the previous leading/trailing window, '11' new window).
/// README section 7. Graded by observability_check.cpp section 3: "decode(encode(x)) == x ...".
inline std::vector<Point> decode(std::string_view data) {
    BitReader r(data);
    const u64 n = r.read(32);
    if (n == 0) return {};
    auto t = static_cast<i64>(r.read(64));
    u64 bits = r.read(64);
    std::vector<Point> out = {{t, bits_to_float(bits)}};
    i64 delta = 0;
    int lead = 0, trail = 0;
    for (u64 i = 1; i < n; ++i) {
        if (i == 1) delta = static_cast<i64>(r.read(14));
        else delta += read_dod(r);
        t += delta;
        if (r.read(1) == 1) {
            if (r.read(1) == 1) {
                lead = static_cast<int>(r.read(5));
                const auto length = static_cast<int>(r.read(6));
                trail = 64 - lead - (length ? length : 64);
            }
            bits ^= r.read(64 - lead - trail) << trail;
        }
        out.push_back({t, bits_to_float(bits)});
    }
    return out;
}

// ---------------------------------------------------------------- realistic series

/// Scrapes every `interval` seconds; occasionally 1 s late (and back on schedule next time); rarely a
/// missed scrape (a 2x gap).
inline std::vector<i64> scrape_times(Random& rng, int n, i64 start = 1'700'000'000, i64 interval = 60) {
    const double late = 0.03, missed = 0.005;
    std::vector<i64> ts;
    for (i64 t = start; n > 0; --n) {
        ts.push_back(t + (rng.random() < late ? 1 : 0));
        t += interval * (rng.random() < missed ? 2 : 1);
    }
    return ts;
}

/// Twelve hours at a 60 s scrape interval of five kinds of series.
inline Dict<std::string, std::vector<Point>> realistic_series(int n = 720, i64 seed = 0) {
    Random rng(seed);
    const std::vector<i64> ts = scrape_times(rng, n);
    Dict<std::string, std::vector<Point>> out;
    const auto series = [&](const std::string& name, auto value_at) {
        std::vector<Point>& points = out[name];
        for (std::size_t i = 0; i < ts.size(); ++i) points.push_back({ts[i], value_at(static_cast<double>(i))});
    };
    series("constant (up, limits)", [](double) { return 1.0; });
    double total = 0;
    series("counter (requests_total)", [&](double) { return total += static_cast<double>(rng.randint(900, 1100)); });
    const std::vector<double> moves = {-1, 0, 0, 0, 1};
    double open = 52;
    series("integer gauge (connections)",
           [&](double) { return open = std::clamp(open + rng.choice(moves), 0.0, 100.0); });
    series("gauge 1 decimal (cpu %)",
           [&](double i) { return round_to(40 + 15 * std::sin(i / 120) + rng.gauss(0, 2), 1); });
    series("random float64 (worst case)", [&](double) { return rng.random() * 1000; });
    return out;
}

struct Measured {
    double bits_per_point;
    CodeStats stats;
};
inline Measured bits_per_point(const std::vector<Point>& points) {
    Measured m{};
    const std::string data = encode(points, &m.stats);
    m.bits_per_point = 8 * static_cast<double>(data.size()) / static_cast<double>(points.size());
    return m;
}

}  // namespace observability
