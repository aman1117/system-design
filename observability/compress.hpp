#pragma once
/// @file
/// A small lossless compressor: LZ77 plus Huffman coding, the two ideas inside gzip, zlib and PNG.
///
/// Log lines repeat themselves: every line of a service has the same field names, and the same routes
/// and hosts come back all the time. Two steps turn that into fewer bytes:
///
///   1. LZ77 (Lempel and Ziv, 1977)   replace a string that appeared before by "copy `length` bytes
///                                    from `distance` bytes back". In "level=info level=info" the
///                                    second "level=info" becomes copy(length 10, distance 11).
///   2. Huffman coding (1952)         give frequent symbols short codes and rare symbols long ones. No
///                                    code is the start of another, so they need no separators.
///
///   lz77(text)             the text as a list of literal bytes and copies
///   code_lengths(counts)   Huffman's algorithm: how many bits each symbol gets
///   HuffmanCode            the codes themselves, written and read one symbol at a time
///   compress(text)         both steps, packed into bytes with gorilla.hpp's BitWriter
///   decompress(data)       the exact inverse
///
/// The alphabets are those of DEFLATE (RFC 1951), the format inside gzip, and the sizes come out about the
/// same. What is simpler here: the header holds the text length instead of an end marker, the code
/// lengths are written plainly, and one code serves the whole text (gzip starts a new one now and then).

#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <queue>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "observability/gorilla.hpp"

namespace observability {

// ---------------------------------------------------------------- step 1: LZ77

/// One instruction for the decoder: a literal byte (length 0), or "copy `length` bytes from
/// `distance` bytes back".
struct Token {
    int length = 0, distance = 0;
    u8 literal = 0;
};
/// A copy costs about 20 bits when it comes from far away, so very short ones do not pay. (On our
/// logs, full of random digits, a minimum of 5 would save another 8%; gzip uses 3.)
inline constexpr int MIN_COPY = 3, MAX_COPY = 258;
inline constexpr int WINDOW = 32 * 1024;  ///< how far back a copy may reach

/// Replace repeats by copies. To find them, all places where the same three bytes occurred are
/// chained together, newest first, and the longest match among them wins.
inline std::vector<Token> lz77(std::string_view text) {
    const auto n = static_cast<int>(text.size());
    std::vector<int> newest(1 << 15, -1), older(text.size(), -1);
    const auto byte = [&](int i) { return static_cast<u32>(static_cast<u8>(text[static_cast<std::size_t>(i)])); };
    const auto chain = [&](int i) -> int& {  // of the three bytes at i, by a 15-bit hash
        return newest[(byte(i) << 16 | byte(i + 1) << 8 | byte(i + 2)) * 2654435761u >> 17];
    };
    const auto remember = [&](int i) {
        if (i + MIN_COPY > n) return;
        older[static_cast<std::size_t>(i)] = chain(i);
        chain(i) = i;
    };
    const auto longest_copy = [&](int i) {
        Token best;
        if (i + MIN_COPY > n) return best;
        int tries = 128;  // looking further is slower and finds little more
        for (int j = chain(i); j >= 0 && i - j <= WINDOW && tries > 0;
             j = older[static_cast<std::size_t>(j)], --tries) {
            int length = 0;
            while (length < MAX_COPY && i + length < n && byte(j + length) == byte(i + length)) ++length;
            if (length >= MIN_COPY && length > best.length) best = {length, i - j, 0};
        }
        return best;
    };

    std::vector<Token> out;
    Token here = longest_copy(0);
    for (int i = 0; i < n;) {
        remember(i);
        const Token next = longest_copy(i + 1);
        if (here.length == 0 || next.length > here.length) {  // no copy, or one byte later there is a longer one
            out.push_back({0, 0, static_cast<u8>(byte(i))});
            ++i;
            here = next;
        } else {
            out.push_back(here);
            for (int k = 1; k < here.length; ++k) remember(i + k);
            i += here.length;
            here = longest_copy(i);
        }
    }
    return out;
}

/// A length or a distance has too many possible values for one code each. So the code names a
/// bucket, and the position inside the bucket follows as plain bits. Buckets widen with the value,
/// 2^p of them per power of two: the layout of the HDR histogram in sketches.hpp.
struct Bucket {
    int index, extra_bits;
    u64 extra;
};
inline Bucket bucket_of(int value, int p) {
    const int shift = std::max(0, std::bit_width(static_cast<u32>(value)) - (p + 1));
    return {(shift << p) + (value >> shift), shift, static_cast<u64>(value & ((1 << shift) - 1))};
}
/// The inverse: the bucket's first value plus the extra bits.
inline int read_bucket(BitReader& r, int index, int p) {
    const int shift = std::max(0, (index >> p) - 1);
    return ((index - (shift << p)) << shift) + static_cast<int>(r.read(shift));
}
inline constexpr int LENGTH_P = 2, DISTANCE_P = 1;
/// Symbols 0 to 255 are literal bytes, the 28 after them are length buckets. Distances have their own code.
inline constexpr std::size_t SYMBOLS = 256 + 28, DISTANCES = 30;

// ---------------------------------------------------------------- step 2: Huffman coding

inline constexpr int MAX_BITS = 15;  ///< longest code allowed

/// Huffman's algorithm: merge the two rarest nodes into one until a single node, the root of a tree, is
/// left. A symbol's code length is its depth in that tree (0 for symbols that never occur).
inline std::vector<int> code_lengths(std::vector<i64> counts) {
    for (;;) {
        using Node = std::pair<i64, std::size_t>;  // (count, index); merged nodes get the indices after the symbols
        std::priority_queue<Node, std::vector<Node>, std::greater<>> rarest_first;
        for (std::size_t s = 0; s < counts.size(); ++s)
            if (counts[s] > 0) rarest_first.push({counts[s], s});
        std::vector<std::size_t> parent(counts.size(), 0);  // 0: no parent
        while (rarest_first.size() > 1) {
            const Node a = rarest_first.top();
            rarest_first.pop();
            const Node b = rarest_first.top();
            rarest_first.pop();
            parent[a.second] = parent[b.second] = parent.size();
            rarest_first.push({a.first + b.first, parent.size()});
            parent.push_back(0);
        }
        std::vector<int> depth(parent.size(), 0);
        for (std::size_t v = parent.size(); v-- > 0;)  // backwards: a parent comes after its children
            if (parent[v]) depth[v] = depth[parent[v]] + 1;
        depth.resize(counts.size());
        for (std::size_t s = 0; s < counts.size(); ++s)
            if (counts[s] > 0) depth[s] = std::max(depth[s], 1);  // a symbol without company still needs one bit
        if (*std::max_element(depth.begin(), depth.end()) <= MAX_BITS) return depth;
        for (i64& c : counts) c = (c + 1) / 2;  // too deep: make the counts more alike and try again
    }
}

/// The codes that follow from the lengths alone ("canonical"): going from short to long, symbols take
/// consecutive numbers. So the decoder needs only the lengths.
///
/// Example: lengths a=1, b=2, c=2 give a=0, b=10, c=11.
class HuffmanCode {
  public:
    explicit HuffmanCode(std::vector<int> lengths) : length_(std::move(lengths)), code_(length_.size()) {
        u64 next = 0;
        for (int bits = 1; bits <= MAX_BITS; ++bits) {
            next *= 2;
            for (std::size_t s = 0; s < length_.size(); ++s)
                if (length_[s] == bits) {
                    code_[s] = next++;
                    by_code_.push_back(static_cast<int>(s));
                    ++how_many_[static_cast<std::size_t>(bits)];
                }
        }
    }
    void write(BitWriter& w, int symbol) const {
        const auto s = static_cast<std::size_t>(symbol);
        w.write(code_[s], length_[s]);
    }
    /// Read bit by bit until the bits so far are one of the codes of that length.
    int read(BitReader& r) const {
        int code = 0, first = 0, shorter = 0;  // the first code of this length; how many symbols have shorter codes
        for (int bits = 1; bits <= MAX_BITS; ++bits) {
            code = 2 * code + static_cast<int>(r.read(1));
            first *= 2;
            const int n = how_many_[static_cast<std::size_t>(bits)];
            if (code - first < n) return by_code_[static_cast<std::size_t>(shorter + code - first)];
            first += n;
            shorter += n;
        }
        throw std::runtime_error("decompress: damaged data");
    }
    /// The header: per symbol one bit (used or not) and, if used, its code length in four.
    void write_lengths(BitWriter& w) const {
        for (const int bits : length_) {
            w.write(bits > 0, 1);
            if (bits > 0) w.write(static_cast<u64>(bits), 4);
        }
    }
    static HuffmanCode read_lengths(BitReader& r, std::size_t symbols) {
        std::vector<int> lengths(symbols);
        for (int& bits : lengths) bits = r.read(1) ? static_cast<int>(r.read(4)) : 0;
        return HuffmanCode(lengths);
    }

  private:
    std::vector<int> length_;
    std::vector<u64> code_;
    std::vector<int> by_code_;                  // symbols in the order of their codes
    std::array<int, MAX_BITS + 1> how_many_{};  // codes of each length
};

// ---------------------------------------------------------------- both steps

inline std::string compress(std::string_view text) {
    const std::vector<Token> tokens = lz77(text);
    std::vector<i64> symbol_counts(SYMBOLS), distance_counts(DISTANCES);
    const auto symbol_of = [](const Token& t) {
        return t.length ? 256 + bucket_of(t.length - MIN_COPY, LENGTH_P).index : t.literal;
    };
    for (const Token& t : tokens) {
        ++symbol_counts[static_cast<std::size_t>(symbol_of(t))];
        if (t.length) ++distance_counts[static_cast<std::size_t>(bucket_of(t.distance - 1, DISTANCE_P).index)];
    }
    const HuffmanCode symbols(code_lengths(symbol_counts)), distances(code_lengths(distance_counts));

    BitWriter w;
    w.write(text.size(), 32);
    symbols.write_lengths(w);
    distances.write_lengths(w);
    for (const Token& t : tokens) {
        symbols.write(w, symbol_of(t));
        if (t.length == 0) continue;
        const Bucket length = bucket_of(t.length - MIN_COPY, LENGTH_P),
                     distance = bucket_of(t.distance - 1, DISTANCE_P);
        w.write(length.extra, length.extra_bits);
        distances.write(w, distance.index);
        w.write(distance.extra, distance.extra_bits);
    }
    return w.bytes();
}

inline std::string decompress(std::string_view data) {
    BitReader r(data);
    const u64 size = r.read(32);
    const HuffmanCode symbols = HuffmanCode::read_lengths(r, SYMBOLS),
                      distances = HuffmanCode::read_lengths(r, DISTANCES);
    std::string text;
    while (text.size() < size) {
        const int symbol = symbols.read(r);
        if (symbol < 256) {
            text += static_cast<char>(symbol);
            continue;
        }
        const int length = MIN_COPY + read_bucket(r, symbol - 256, LENGTH_P);
        const auto distance = static_cast<std::size_t>(1 + read_bucket(r, distances.read(r), DISTANCE_P));
        if (distance > text.size()) throw std::runtime_error("decompress: damaged data");
        // Byte by byte, because a copy may overlap itself: "a" and copy(length 5, distance 1) is "aaaaaa".
        for (int k = 0; k < length; ++k) text += text[text.size() - distance];
    }
    return text;
}

}  // namespace observability
