#pragma once
/// @file
/// Space-filling curves from scratch: Z-order (what geohash is) vs Hilbert (what S2 uses).
///
/// Both map a 2^n x 2^n grid of cells to the numbers 0 .. 4^n - 1 so that a 2-D index becomes a 1-D
/// key a B-tree or LSM can sort. The difference is locality:
///   - z_index(): interleave the bits of x and y. Simple, but the curve makes long jumps (from the
///     end of one quadrant to the start of the next), so a small query box can be split into many
///     separate key ranges.
///   - hilbert_index() / hilbert_xy(): the Hilbert curve; consecutive numbers are ALWAYS adjacent
///     cells, so query boxes break into fewer, longer key ranges.
///   - ranges_for_rect(): how many contiguous 1-D key ranges a rectangle query needs on each curve
///     (each range = one index seek).
///
/// Key idea: a spatial index on a 1-D store pays one seek per key range, so the curve with better
/// locality needs fewer seeks for the same area.
///
///     ./run search_geo/space_curves

#include <algorithm>
#include <cstdlib>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace search_geo {

using namespace lab;

using GridCell = std::pair<int, int>;                ///< (x, y)
using CellToKey = i64 (*)(int x, int y, int order);  ///< order n = a grid of 2^n x 2^n cells
using KeyToCell = GridCell (*)(i64 key, int order);

/// Morton code: bit i of x goes to bit 2i, bit i of y to bit 2i + 1.
inline i64 z_index(int x, int y, int order) {
    i64 key = 0;
    for (int i = 0; i < order; ++i) {
        key |= static_cast<i64>(x >> i & 1) << (2 * i);
        key |= static_cast<i64>(y >> i & 1) << (2 * i + 1);
    }
    return key;
}
inline GridCell z_xy(i64 key, int order) {
    int x = 0, y = 0;
    for (int i = 0; i < order; ++i) {
        x |= static_cast<int>(key >> (2 * i) & 1) << i;
        y |= static_cast<int>(key >> (2 * i + 1) & 1) << i;
    }
    return {x, y};
}

/// The classic iterative way: at each level pick the quadrant, add its offset (s x s cells per
/// quadrant), and turn the coordinates so that the smaller curve inside it has the standard
/// orientation again.
inline i64 hilbert_index(int x, int y, int order) {
    const int n = 1 << order;
    i64 key = 0;
    for (int s = n / 2; s > 0; s /= 2) {
        const int right = (x & s) != 0, top = (y & s) != 0;
        key += static_cast<i64>(s) * s * ((3 * right) ^ top);  // the curve visits the quadrants as a U
        if (!top) {
            if (right) x = n - 1 - x, y = n - 1 - y;
            std::swap(x, y);
        }
    }
    return key;
}
/// The inverse of hilbert_index: rebuild (x, y) from the smallest square to the largest.
inline GridCell hilbert_xy(i64 key, int order) {
    int x = 0, y = 0;
    for (int s = 1; s < 1 << order; s *= 2) {
        const int right = key / 2 & 1, top = (key ^ right) & 1;
        if (!top) {
            if (right) x = s - 1 - x, y = s - 1 - y;
            std::swap(x, y);
        }
        x += s * right;
        y += s * top;
        key /= 4;
    }
    return {x, y};
}

/// The cells x0..x1 by y0..y1, both ends included: how many runs of consecutive keys cover them?
inline int ranges_for_rect(CellToKey key_of, int x0, int y0, int x1, int y1, int order) {
    std::vector<i64> keys;
    for (int x = x0; x <= x1; ++x)
        for (int y = y0; y <= y1; ++y) keys.push_back(key_of(x, y, order));
    std::sort(keys.begin(), keys.end());
    int runs = 1;
    for (std::size_t i = 1; i < keys.size(); ++i) runs += keys[i] != keys[i - 1] + 1;
    return runs;
}

/// The average over random side x side squares.
inline double mean_ranges(CellToKey key_of, int order, int side, int trials = 200, int seed = 0) {
    Random rng(seed);
    const int positions = (1 << order) - side + 1;
    int total = 0;
    for (int t = 0; t < trials; ++t) {
        const int x0 = static_cast<int>(rng.randrange(positions)), y0 = static_cast<int>(rng.randrange(positions));
        total += ranges_for_rect(key_of, x0, y0, x0 + side - 1, y0 + side - 1, order);
    }
    return static_cast<double>(total) / trials;
}

/// Every cell of the grid, in the order in which the curve visits them.
inline std::vector<GridCell> path(KeyToCell cell_of, int order) {
    std::vector<GridCell> out;
    for (i64 key = 0; key < i64{1} << (2 * order); ++key) out.push_back(cell_of(key, order));
    return out;
}

struct Jumps {
    int count = 0;    ///< steps of the curve that land on a cell which is not adjacent
    int longest = 0;  ///< the longest step, counted in cells along the two axes
};
inline Jumps max_jump(int order, KeyToCell cell_of) {
    const std::vector<GridCell> cells = path(cell_of, order);
    Jumps j;
    for (std::size_t i = 1; i < cells.size(); ++i) {
        const int step =
            std::abs(cells[i].first - cells[i - 1].first) + std::abs(cells[i].second - cells[i - 1].second);
        j.count += step != 1;
        j.longest = std::max(j.longest, step);
    }
    return j;
}

}  // namespace search_geo
