#pragma once
/// @file
/// Chunking and deduplication: fixed-size blocks vs content-defined chunking (CDC) with a Gear
/// rolling hash, plain and FastCDC-style normalized.
///
/// What it builds:
///   - fixed_chunks(data, size): cut every `size` bytes (what a block device does)
///   - gear_chunks(data, avg, min, max): cut wherever the top log2(avg) bits of the Gear rolling
///     hash are all zero. The hash depends only on the last 64 bytes, so the cut points depend on
///     CONTENT, not on offsets
///   - fastcdc_chunks(...): FastCDC's two tricks. Skip the first `min` bytes of each chunk (a cut is
///     not allowed there anyway), and "normalized chunking": a harder mask before the target size and
///     an easier one after it, which squeezes the chunk sizes around the average
///   - rabin_chunks(...): the classic polynomial rolling hash over a 48-byte window (LBFS, 2001),
///     for comparison: the same idea, more work per byte
///   - make_corpus()/edit(): a deterministic text-like file and random insert/delete/overwrite edits
///   - dedup_stats(): how many bytes of version 2 are already stored after storing version 1
///
/// Key idea: with fixed-size blocks, inserting ONE byte at offset p shifts every block after p, so
/// every later block hash changes and nothing after p deduplicates. With CDC the cut points move
/// with the content: after the edit the hash finds the old cut points again within one chunk, and
/// every later chunk is byte-identical to before. That is why backup systems, Dropbox-style sync
/// and restic/borg use CDC.
///
///     ./run blob_storage/chunking

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace blob_storage {

using namespace lab;
using Bytes = std::string;  ///< raw bytes (the same alias as in gf256.hpp)

// ------------------------------------------------------------------ Gear hash and FastCDC

/// 256 random 64-bit values, one per byte value (fixed seed: every client must agree).
inline std::array<u64, 256> gear_table(int seed = 2016) {
    Random rng(seed);
    std::array<u64, 256> table;
    for (u64& x : table) x = rng.getrandbits(64);
    return table;
}
inline const std::array<u64, 256> GEAR = gear_table();

/// Mask of the TOP `bits` bits of a 64-bit word. With h = (h << 1) + GEAR[byte], bit j of h depends
/// only on the last j + 1 bytes, so the high bits have seen the most context.
constexpr u64 top_mask(int bits) { return bits == 0 ? 0 : ~u64{0} << (64 - bits); }

/// The largest b with 2^b <= n.
constexpr int floor_log2(std::size_t n) { return static_cast<int>(std::bit_width(n)) - 1; }

inline std::vector<Bytes> fixed_chunks(const Bytes& data, std::size_t size = 8192) {
    std::vector<Bytes> chunks;
    for (std::size_t i = 0; i < data.size(); i += size) chunks.push_back(data.substr(i, size));
    return chunks;
}

/// Basic Gear CDC: cut when the top log2(avg) bits of the hash are zero.
inline std::vector<Bytes> gear_chunks(const Bytes& data, std::size_t avg = 8192, std::size_t min_size = 2048,
                                      std::size_t max_size = 65536) {
    const u64 mask = top_mask(floor_log2(avg));
    std::vector<Bytes> chunks;
    std::size_t start = 0, i = 0;
    u64 h = 0;
    while (i < data.size()) {
        h = (h << 1) + GEAR[static_cast<u8>(data[i])];
        ++i;
        const std::size_t length = i - start;
        if ((length >= min_size && (h & mask) == 0) || length >= max_size) {
            chunks.push_back(data.substr(start, length));
            start = i, h = 0;
        }
    }
    if (start < data.size()) chunks.push_back(data.substr(start));
    return chunks;
}

/// Split `data` into content-defined chunks (FastCDC, Xia et al., USENIX ATC 2016). Returns chunks
/// whose concatenation is `data`, each min_size..max_size bytes long (only the last may be shorter).
/// Skip hashing the first min_size bytes of a chunk; then h = (h << 1) + GEAR[byte], and cut after
/// the byte where h & mask is 0. The mask is the harder one (log2(avg) + level top bits) before
/// `avg` bytes and the easier one (log2(avg) - level) after. README section 7; graded by blob_check
/// section 3 ("every chunker is lossless; CDC chunk sizes within [min, max]", "one insertion changes
/// at most 2 chunks", "FastCDC normalized chunking narrows the chunk-size distribution").
inline std::vector<Bytes> fastcdc_chunks(const Bytes& data, std::size_t avg = 8192, std::size_t min_size = 2048,
                                         std::size_t max_size = 65536, int level = 2) {
    const int bits = floor_log2(avg);
    const u64 hard = top_mask(bits + level), easy = top_mask(bits - level);
    std::vector<Bytes> chunks;
    for (std::size_t start = 0; start < data.size();) {
        const std::size_t end = std::min(data.size(), start + max_size), normal = start + avg;
        std::size_t cut = end;
        u64 h = 0;
        for (std::size_t i = start + min_size; i < end; ++i) {
            h = (h << 1) + GEAR[static_cast<u8>(data[i])];
            if ((h & (i < normal ? hard : easy)) == 0) {
                cut = i + 1;
                break;
            }
        }
        chunks.push_back(data.substr(start, cut - start));
        start = cut;
    }
    return chunks;
}

// ------------------------------------------------------------------ Rabin-Karp rolling hash

/// The hash of a window of bytes b_1 ... b_48 is the polynomial sum_j (b_j + 1) * BASE^(48 - j),
/// computed modulo the prime p = 2^61 - 1. The step to the next byte costs one multiplication and
/// one addition; the byte that leaves the window is subtracted again.
inline constexpr u64 RABIN_MOD = (u64{1} << 61) - 1;
inline constexpr int RABIN_WINDOW = 48;

/// x * BASE mod p, with BASE = 257 = 2^8 + 1. Modulo 2^61 - 1 we have 2^61 = 1, so multiplying by 2^8
/// only rotates the 61 bits of x: no product ever needs more than 64 bits.
constexpr u64 times_base(u64 x) {
    const u64 x256 = ((x << 8) & RABIN_MOD) | (x >> 53);
    const u64 y = x256 + x;
    return y >= RABIN_MOD ? y - RABIN_MOD : y;
}

/// LEAVE[b] = (b + 1) * BASE^48 mod p: what byte b still adds to the hash when it leaves the window.
constexpr std::array<u64, 256> leave_table() {
    u64 factor = 1;
    for (int i = 0; i < RABIN_WINDOW; ++i) factor = times_base(factor);
    std::array<u64, 256> table{};
    u64 sum = 0;
    for (u64& x : table) x = sum = (sum + factor) % RABIN_MOD;
    return table;
}
inline constexpr std::array<u64, 256> LEAVE = leave_table();

/// CDC with the polynomial hash: cut when the low log2(avg) bits of the hash are all ones.
inline std::vector<Bytes> rabin_chunks(const Bytes& data, std::size_t avg = 8192, std::size_t min_size = 2048,
                                       std::size_t max_size = 65536) {
    const u64 mask = (u64{1} << floor_log2(avg)) - 1;
    std::vector<Bytes> chunks;
    std::size_t start = 0;
    u64 h = 0;
    for (std::size_t i = 0; i < data.size(); ++i) {
        h = times_base(h) + static_cast<u8>(data[i]) + 1;
        if (h >= RABIN_MOD) h -= RABIN_MOD;
        if (i >= start + RABIN_WINDOW) {
            const u64 old = LEAVE[static_cast<u8>(data[i - RABIN_WINDOW])];
            h = h >= old ? h - old : h + RABIN_MOD - old;
        }
        const std::size_t length = i + 1 - start;
        if ((length >= min_size && (h & mask) == mask) || length >= max_size) {
            chunks.push_back(data.substr(start, length));
            start = i + 1, h = 0;
        }
    }
    if (start < data.size()) chunks.push_back(data.substr(start));
    return chunks;
}

using Chunker = std::function<std::vector<Bytes>(const Bytes&)>;
struct NamedChunker {
    std::string name;
    Chunker chunk;
};
/// The four chunkers with their default sizes (average 8 KiB, minimum 2 KiB, maximum 64 KiB).
inline const std::vector<NamedChunker> CHUNKERS = {{"fixed 8 KiB", [](const Bytes& d) { return fixed_chunks(d); }},
                                                   {"Rabin CDC", [](const Bytes& d) { return rabin_chunks(d); }},
                                                   {"Gear CDC", [](const Bytes& d) { return gear_chunks(d); }},
                                                   {"FastCDC", [](const Bytes& d) { return fastcdc_chunks(d); }}};

// ------------------------------------------------------------------ corpus and edits

inline const std::vector<std::string> WORDS = lab::split(
    "the of and to in is that for it as was with be by on not he this are or his from at which but have an "
    "they you were her she there had been one all we their has would storage object chunk replica parity "
    "shard bucket metadata durability erasure code region disk node repair failure upload version key value "
    "index");

/// `size` bytes of text-like data: random words, sentences and numbers. The same seed gives the
/// same text.
inline Bytes make_corpus(std::size_t size, int seed = 1) {
    Random rng(seed);
    Bytes text;
    while (text.size() < size) {
        const i64 n_words = rng.randint(5, 18);
        std::string sentence;
        for (i64 i = 0; i < n_words; ++i) sentence += (i ? " " : "") + rng.choice(WORDS);
        sentence[0] = upper(sentence.substr(0, 1))[0];
        text += sentence + f(" {}.\n", rng.randint(0, 99999));
    }
    return text.substr(0, size);
}

/// One small edit: insert, delete or overwrite `length` bytes at `pos`, or at a random place.
inline Bytes edit(const Bytes& data, Random& rng, const std::string& kind = "insert", std::size_t length = 16,
                  std::optional<std::size_t> pos = std::nullopt) {
    const std::size_t p = pos ? *pos : static_cast<std::size_t>(rng.randrange(static_cast<i64>(data.size())));
    Bytes junk;
    for (std::size_t i = 0; i < length; ++i) junk += static_cast<char>(rng.randrange(32, 127));
    const Bytes before = data.substr(0, p), after = data.substr(std::min(p + length, data.size()));
    if (kind == "insert") return before + junk + data.substr(p);
    if (kind == "delete") return before + after;
    return before + junk + after;  // overwrite
}

// ------------------------------------------------------------------ deduplication

/// The name of a chunk in a content-addressed store: the SHA-256 of its bytes, in hexadecimal.
inline std::string digest(const Bytes& chunk) { return hex(sha256(chunk)); }

inline std::set<std::string> digests(const std::vector<Bytes>& chunks) {
    std::set<std::string> out;
    for (const Bytes& c : chunks) out.insert(digest(c));
    return out;
}

struct DedupStats {
    double reuse = 0;  ///< fraction of the new bytes whose chunk is stored already
    int fresh = 0;     ///< chunks that must be uploaded
    int chunks = 0;
};
inline DedupStats dedup_stats(const std::set<std::string>& stored, const Bytes& data, const Chunker& chunker) {
    DedupStats s;
    std::size_t reused = 0;
    for (const Bytes& c : chunker(data)) {
        if (stored.count(digest(c))) reused += c.size();
        else ++s.fresh;
        ++s.chunks;
    }
    s.reuse = static_cast<double>(reused) / static_cast<double>(data.size());
    return s;
}

struct SizeStats {
    double mean, sd;
    std::size_t smallest, largest;
};
/// Statistics of the chunk sizes, without the last chunk: it is a leftover, not a real cut.
inline SizeStats size_stats(const std::vector<Bytes>& chunks) {
    std::vector<double> sizes;
    for (std::size_t i = 0; i + 1 < chunks.size(); ++i) sizes.push_back(static_cast<double>(chunks[i].size()));
    double sum = 0, squares = 0;
    for (const double s : sizes) sum += s;
    const double mean = sum / static_cast<double>(sizes.size());
    for (const double s : sizes) squares += (s - mean) * (s - mean);
    const auto [lo, hi] = std::minmax_element(sizes.begin(), sizes.end());
    return {mean, std::sqrt(squares / static_cast<double>(sizes.size())), static_cast<std::size_t>(*lo),
            static_cast<std::size_t>(*hi)};
}

}  // namespace blob_storage
