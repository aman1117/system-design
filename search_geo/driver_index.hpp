#pragma once
/// @file
/// Moving objects from scratch: an in-memory grid index of driver locations that absorbs a location
/// update every few seconds per driver and still answers "nearest drivers" fast.
///
/// Builds:
///   - GridIndex(cell_km): cell -> set of driver ids, plus driver -> (x, y, cell). update() moves a
///     driver between cell sets only when it crosses a cell edge; most updates just overwrite a
///     position in place.
///   - radius(): scan only the cells that intersect the circle, then filter by exact distance
///   - knn(): ring search: look at the driver's own cell, then the ring of cells around it, then the
///     next ring..., and stop as soon as the k-th best distance found is no larger than the closest
///     any unvisited ring could be
///   - simulate(): drivers moving at speed v with an update every dt seconds on a wrap-around (torus)
///     city; counts how many updates change cell vs the closed form
///         P(cross) = 4s / (pi c) - s^2 / (pi c^2),   s = v * dt = step length, c = cell size
///
/// Key idea: for points that move constantly, index structure churn is the cost. A fixed grid (or
/// geohash/H3 cells) makes an update O(1) and a cell change a remove + add of one id; a tree that
/// rebalances on every move would be far more expensive.
///
///     ./run search_geo/driver_index

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <numbers>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/random.hpp"

namespace search_geo {

using namespace lab;

class GridIndex {
  public:
    using Cell = std::pair<int, int>;  ///< column, row
    struct Position {
        double x = 0, y = 0;
        Cell cell;
    };

    explicit GridIndex(double cell_km) : cell_km(cell_km) {}

    double cell_km;
    std::unordered_map<Cell, std::unordered_set<int>, KeyHash> cells;  ///< the drivers in each non-empty cell
    std::unordered_map<int, Position> drivers;                         ///< the latest position of each driver
    i64 updates = 0, cell_changes = 0;

    Cell cell_of(double x, double y) const {
        return {static_cast<int>(std::floor(x / cell_km)), static_cast<int>(std::floor(y / cell_km))};
    }

    /// A location report. Only a driver that is new or has crossed a cell edge touches the sets.
    void update(int id, double x, double y) {
        ++updates;
        const Cell cell = cell_of(x, y);
        const auto known = drivers.find(id);
        if (known == drivers.end()) {
            cells[cell].insert(id);
            drivers[id] = {x, y, cell};
            return;
        }
        if (known->second.cell != cell) {
            ++cell_changes;
            leave(id, known->second.cell);
            cells[cell].insert(id);
        }
        known->second = {x, y, cell};
    }
    void remove(int id) {
        leave(id, drivers.at(id).cell);
        drivers.erase(id);
    }

    struct Found {
        std::vector<int> ids;  ///< sorted
        int examined = 0;      ///< drivers whose distance was computed
    };
    /// The drivers within r of a point.
    Found radius(double x, double y, double r) const {
        const auto [col0, row0] = cell_of(x - r, y - r);
        const auto [col1, row1] = cell_of(x + r, y + r);
        Found out;
        for (int col = col0; col <= col1; ++col)
            for (int row = row0; row <= row1; ++row) {
                if (min_dist_to_cell(x, y, {col, row}) > r) continue;
                for (const auto& [distance, id] : drivers_in({col, row}, x, y)) {
                    ++out.examined;
                    if (distance <= r) out.ids.push_back(id);
                }
            }
        std::sort(out.ids.begin(), out.ids.end());
        return out;
    }

    struct Nearest {
        std::vector<std::pair<int, double>> hits;  ///< (id, distance), nearest first, ties by id
        int rings = 0;                             ///< rings of cells scanned
    };
    /// Ring search. After rings 0..R every unvisited driver lies outside the (2R+1) x (2R+1) block of
    /// cells, so it is at least `edge` away: the distance from the query to the nearest side of the
    /// block. Stop when the k-th best found is closer than that. "Found k drivers" alone is not a
    /// reason to stop: one in the next ring can be nearer than one in a corner of this ring.
    Nearest knn(double x, double y, int k, int max_ring = 10'000) const {
        const auto [col, row] = cell_of(x, y);
        std::vector<std::pair<double, int>> found;  // (distance, id)
        Nearest out;
        for (int ring = 0; ring <= max_ring; ++ring) {
            for (int i = col - ring; i <= col + ring; ++i)
                for (int j = row - ring; j <= row + ring; ++j)
                    if (std::max(std::abs(i - col), std::abs(j - row)) == ring) {
                        const auto here = drivers_in({i, j}, x, y);
                        found.insert(found.end(), here.begin(), here.end());
                    }
            std::sort(found.begin(), found.end());
            out.rings = ring + 1;
            const double edge = std::min({x - (col - ring) * cell_km, (col + ring + 1) * cell_km - x,
                                          y - (row - ring) * cell_km, (row + ring + 1) * cell_km - y});
            const bool certain = std::ssize(found) >= k && found[static_cast<std::size_t>(k) - 1].first < edge;
            if (certain || found.size() == drivers.size()) break;
        }
        for (std::size_t i = 0; i < std::min(found.size(), static_cast<std::size_t>(k)); ++i)
            out.hits.push_back({found[i].second, found[i].first});
        return out;
    }

  private:
    void leave(int id, const Cell& cell) {
        const auto it = cells.find(cell);
        it->second.erase(id);
        if (it->second.empty()) cells.erase(it);
    }
    /// The closest any point of the cell can be: 0 inside, else Pythagoras on the two gaps.
    double min_dist_to_cell(double x, double y, const Cell& cell) const {
        const double x0 = cell.first * cell_km, y0 = cell.second * cell_km;
        return std::hypot(std::max({x0 - x, 0.0, x - (x0 + cell_km)}), std::max({y0 - y, 0.0, y - (y0 + cell_km)}));
    }
    /// (distance to the point, id) of every driver in the cell.
    std::vector<std::pair<double, int>> drivers_in(const Cell& cell, double x, double y) const {
        std::vector<std::pair<double, int>> out;
        if (const auto it = cells.find(cell); it != cells.end())
            for (const int id : it->second) {
                const Position& p = drivers.at(id);
                out.push_back({std::hypot(p.x - x, p.y - y), id});
            }
        return out;
    }
};

/// The probability that a step of length s in a uniformly random direction t, from a uniformly random
/// point of a c x c cell, ends in another cell (valid for s <= c). The step crosses a vertical edge
/// with probability s |cos t| / c and a horizontal one with s |sin t| / c; a step across a corner does
/// both, so subtract s^2 |cos t sin t| / c^2 once. The averages over t are 2/pi, 2/pi and 1/pi.
inline double p_cross_formula(double step, double cell) {
    return 4 * step / (std::numbers::pi * cell) - step * step / (std::numbers::pi * cell * cell);
}

struct Fleet {
    int drivers = 5000;
    double speed_mps = 10.0, dt_s = 4.0;  ///< metres per second, seconds between two updates
    int ticks = 20;
    double city_km = 50.0;
    int seed = 0;
};
/// Each driver keeps a heading (with a little random turning) and reports its position every dt
/// seconds; the city wraps around (a torus) so density stays uniform.
inline GridIndex simulate(double cell_km, const Fleet& fleet) {
    struct Driver {
        double x, y, heading;
    };
    Random rng(fleet.seed);
    GridIndex grid(cell_km);
    std::vector<Driver> drivers;
    for (int id = 0; id < fleet.drivers; ++id) {
        const double x = rng.uniform(0, fleet.city_km), y = rng.uniform(0, fleet.city_km);
        drivers.push_back({x, y, rng.uniform(0, 2 * std::numbers::pi)});
        grid.update(id, x, y);
    }
    grid.updates = grid.cell_changes = 0;  // count the moves only
    const double step = fleet.speed_mps * fleet.dt_s / 1000.0;
    for (int tick = 0; tick < fleet.ticks; ++tick)
        for (int id = 0; id < fleet.drivers; ++id) {
            Driver& d = drivers[id];
            d.heading += rng.gauss(0.0, 0.3);
            d.x = floormod(d.x + step * std::cos(d.heading), fleet.city_km);
            d.y = floormod(d.y + step * std::sin(d.heading), fleet.city_km);
            grid.update(id, d.x, d.y);
        }
    return grid;
}

}  // namespace search_geo
