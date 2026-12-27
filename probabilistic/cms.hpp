#pragma once
/// @file
/// Count-Min sketch and Count sketch: approximate frequencies of every item in O(1/eps) memory.
///
/// Builds, from scratch:
///
///   CountMinSketch(width w, depth d)   d rows of w counters; each row has its own hash.
///       update(x, c): add c to one counter per row.      estimate(x): MIN over the rows.
///       Guarantee (Cormode & Muthukrishnan 2005): with w = ceil(e / eps), d = ceil(ln 1/delta),
///           f(x) <= estimate(x) <= f(x) + eps * N   with probability >= 1 - delta
///       (N = total count). It never underestimates: every row's counter holds f(x) plus whatever
///       collided with x, and collisions only add.
///   conservative = true                "conservative update" (Estan & Varghese 2002): only raise
///       the counters that are below the new lower bound est(x) + c. Still never underestimates,
///       never worse than plain CMS, about twice as accurate on the streams measured here.
///   CountSketch(width, depth)          (Charikar, Chen, Farach-Colton 2002) each row also has a
///       +-1 sign hash; estimate = MEDIAN of sign * counter. Unbiased, can underestimate, error
///       ~ eps * ||f||_2 with w = 3/eps^2, where ||f||_2 = sqrt(sum of f(y)^2): much better than
///       eps * N when many items share the stream and none dominates it.
///   merge()                            sketches with the same (w, d, seed) add cell by cell, so
///       per-shard / per-minute sketches can be combined later (ad clicks, trending).
///
/// Key idea: a hash table with collisions you refuse to resolve. Each row overestimates by the mass
/// that collided with you, about N/w on average; the MIN over d independent rows makes a large
/// overestimate exponentially unlikely.
///
/// cms.cpp prints error vs eps*N on a Zipf stream, CMS vs CU vs Count sketch.

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <vector>

#include "probabilistic/hashing.hpp"
#include "probabilistic/streams.hpp"

namespace probabilistic {

/// The hash of one row: h -> ((a*h + b) mod 2^64) >> 32, i.e. the top 32 of the 64 bits (the
/// multiply-shift family of Dietzfelbinger et al.). a is odd.
struct RowHash {
    u64 a, b;
    u32 operator()(u64 h) const { return static_cast<u32>((a * h + b) >> 32); }
};

/// One random hash per row. Same seed => same rows, which is what makes two sketches mergeable.
inline std::vector<RowHash> make_rows(int depth, u64 seed) {
    Random rng(seed * 1'000'003 + static_cast<u64>(depth));
    std::vector<RowHash> rows;
    for (int r = 0; r < depth; ++r) {
        const u64 a = rng.getrandbits(64) | 1;
        rows.push_back({a, rng.getrandbits(64)});
    }
    return rows;
}

class CountMinSketch {
  public:
    CountMinSketch(int width, int depth, u64 seed = 0, bool conservative = false)
        : w(width),
          d(depth),
          seed(seed),
          conservative(conservative),
          rows(make_rows(d, seed)),
          table(d, std::vector<i64>(w)) {}
    virtual ~CountMinSketch() = default;

    static CountMinSketch from_error(double eps, double delta, u64 seed = 0, bool conservative = false) {
        return CountMinSketch(static_cast<int>(std::ceil(std::numbers::e / eps)),
                              static_cast<int>(std::ceil(std::log(1.0 / delta))), seed, conservative);
    }

    /// Add `count` occurrences of item: one counter per row (its column comes from columns()).
    /// Plain: add count to all d counters. Conservative: raise each counter only up to
    /// min(row counters) + count. Keeps total = N, and never lets an estimate fall below the true
    /// count. README section 6. Graded by probabilistic_check.cpp section 4: "CMS and CU never
    /// underestimate", "P(error > eps N) <= delta", "conservative update is never worse ...",
    /// "merge (cell-wise sum) == sketch of the concatenated stream".
    void update(Key item, i64 count = 1) {
        total += count;
        const std::vector<int> col = columns(item);
        if (!conservative) {
            for (int r = 0; r < d; ++r) table[r][col[r]] += count;
            return;
        }
        const i64 target = lowest(col) + count;  // new lower bound on f(item)
        for (int r = 0; r < d; ++r) table[r][col[r]] = std::max(table[r][col[r]], target);
    }

    i64 estimate(Key item) const { return lowest(columns(item)); }

    /// The sketch of both streams together: add cell by cell.
    CountMinSketch merge(const CountMinSketch& other) const {
        if (w != other.w || d != other.d || seed != other.seed)
            throw std::invalid_argument("can only merge sketches with identical width, depth and seed");
        if (conservative || other.conservative)
            throw std::invalid_argument("conservative-update sketches are not exactly mergeable");
        CountMinSketch out = *this;
        for (int r = 0; r < d; ++r)
            for (int j = 0; j < w; ++j) out.table[r][j] += other.table[r][j];
        out.total += other.total;
        return out;
    }

    double eps() const { return std::numbers::e / w; }
    double delta() const { return std::exp(-d); }
    i64 size_bytes(int counter_bytes = 4) const { return static_cast<i64>(w) * d * counter_bytes; }

    int w, d;
    u64 seed;
    bool conservative;
    std::vector<RowHash> rows;
    std::vector<std::vector<i64>> table;  ///< d rows of w counters
    i64 total = 0;                        ///< N

  protected:
    /// Which counter of each row belongs to the item.
    ///
    /// Every row has its own hash of one 64-bit base hash. Not g_r = h1 + r*h2 (the Bloom filter
    /// trick): with that, two items that agree on (h1 mod w, h2 mod w), probability ~1/w^2, collide
    /// in EVERY row, and the min over rows no longer helps. CorrelatedRowsCMS below does exactly
    /// that; cms.cpp shows its max error.
    virtual std::vector<int> columns(Key item) const {
        const u64 h = hash64(item, seed);
        std::vector<int> col;
        for (const RowHash& row : rows) col.push_back(static_cast<int>(row(h) % static_cast<u32>(w)));
        return col;
    }

  private:
    i64 lowest(const std::vector<int>& col) const {
        i64 low = std::numeric_limits<i64>::max();
        for (int r = 0; r < d; ++r) low = std::min(low, table[r][col[r]]);
        return low;
    }
};

/// Pitfall: rows from double hashing, column_r = (h1 + r*h2) mod w. Items that collide in h1 and h2
/// modulo w collide in every row, so the MIN cannot rescue them.
class CorrelatedRowsCMS : public CountMinSketch {
  public:
    using CountMinSketch::CountMinSketch;

  protected:
    std::vector<int> columns(Key item) const override {
        const auto [h1, h2] = hash_pair(item, seed);
        std::vector<int> col;
        for (int r = 0; r < d; ++r)
            col.push_back(static_cast<int>((h1 + static_cast<u64>(r) * h2) % static_cast<u64>(w)));
        return col;
    }
};

class CountSketch {
  public:
    CountSketch(int width, int depth, u64 seed = 0)
        : w(width), d(depth), seed(seed), rows(make_rows(d, seed)), table(d, std::vector<i64>(w)) {}

    void update(Key item, i64 count = 1) {
        const std::vector<Cell> cell = cells(item);
        for (int r = 0; r < d; ++r) table[r][cell[r].column] += cell[r].sign * count;
    }
    /// The median over the rows of sign * counter.
    double estimate(Key item) const {
        const std::vector<Cell> cell = cells(item);
        std::vector<i64> values;
        for (int r = 0; r < d; ++r) values.push_back(cell[r].sign * table[r][cell[r].column]);
        std::sort(values.begin(), values.end());
        return static_cast<double>(values[(d - 1) / 2] + values[d / 2]) / 2;  // the same element twice when d is odd
    }

    int w, d;
    u64 seed;
    std::vector<RowHash> rows;
    std::vector<std::vector<i64>> table;

  private:
    struct Cell {
        int column, sign;
    };
    /// The column comes from the high bits, the sign from the lowest bit of the 32-bit row hash.
    std::vector<Cell> cells(Key item) const {
        const u64 base = hash64(item, seed);
        std::vector<Cell> out;
        for (const RowHash& row : rows) {
            const u32 h = row(base);
            out.push_back({static_cast<int>((h >> 1) % static_cast<u32>(w)), h & 1 ? 1 : -1});
        }
        return out;
    }
};

/// The sketch after it has seen the whole stream.
template <class Sketch>
Sketch build(const std::vector<Item>& stream, Sketch sketch) {
    for (const Item x : stream) sketch.update(x);
    return sketch;
}

struct ErrorSummary {
    double mean_abs = 0, max_abs = 0;
    double min_signed = std::numeric_limits<double>::infinity();
    std::optional<double> frac_over_eps_n;  ///< share of items with error > eps N, for sketches that promise an eps
};
/// Errors of the estimates over every distinct item of a stream of n_total events.
template <class Sketch>
ErrorSummary error_summary(const Sketch& sketch, const Counts& counts, i64 n_total) {
    ErrorSummary s;
    double limit = std::numeric_limits<double>::infinity();
    if constexpr (requires { sketch.eps(); }) limit = sketch.eps() * static_cast<double>(n_total);
    const double items = static_cast<double>(counts.size());
    i64 over = 0;
    for (const auto& [x, count] : counts) {
        const double error = static_cast<double>(sketch.estimate(x)) - static_cast<double>(count);
        s.mean_abs += std::abs(error) / items;
        s.max_abs = std::max(s.max_abs, std::abs(error));
        s.min_signed = std::min(s.min_signed, error);
        over += error > limit;
    }
    if (std::isfinite(limit)) s.frac_over_eps_n = static_cast<double>(over) / items;
    return s;
}

}  // namespace probabilistic
