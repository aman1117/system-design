/// The driver grid at work: how often an update changes cell (simulated against the formula), what
/// that means for a million drivers, and what a radius and a 5-nearest query examine.
///
///     ./run search_geo/driver_index
#include "search_geo/driver_index.hpp"

using namespace search_geo;

int main() {
    print("1. Update churn: 5,000 drivers, 10 m/s, one update every 4 s (step 40 m)");
    print("   cell size   cell changes / update   formula");
    for (const double cell : {0.1, 0.25, 0.5, 1.0, 2.0}) {
        const GridIndex g = simulate(cell, {.drivers = 5000, .ticks = 10, .seed = 1});
        print("   {:>6.0f} m   {:>16.3f}   {:>12.3f}", cell * 1000, static_cast<double>(g.cell_changes) / g.updates,
              p_cross_formula(0.04, cell));
    }

    print("\n2. Fleet-scale arithmetic");
    const int drivers = 1'000'000;
    const double dt = 4.0, writes = drivers / dt, p = p_cross_formula(0.04, 0.5);
    print(
        "   {:,} active drivers / {:.0f} s = {:,.0f} location writes/s; with 500 m cells only {:.1%} move between "
        "cells = {:,.0f} set moves/s",
        drivers, dt, writes, p, writes * p);
    print(
        "   memory: {:,} x ~64 B (id, x, y, cell, timestamp) = {:.0f} MB: one machine holds a whole country's drivers",
        drivers, drivers * 64 / 1e6);

    print("\n3. Queries on 20,000 drivers in a 50 x 50 km city, 500 m cells");
    const GridIndex g = simulate(0.5, {.drivers = 20000, .ticks = 3, .seed = 2});
    const GridIndex::Found near = g.radius(25.0, 25.0, 1.0);
    print("   radius 1 km: {} drivers, examined {} (all drivers: 20,000)", near.ids.size(), near.examined);
    GridIndex::Nearest nearest = g.knn(25.0, 25.0, 5);
    for (auto& [id, distance] : nearest.hits) distance = round_to(distance, 3);
    print("   5 nearest: {} after {} ring(s)", nearest.hits, nearest.rings);
}
