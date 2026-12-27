/// Geohash at work: the precision table, one point encoded at several precisions, two points 1.4 m
/// apart that share no prefix, and the cells to scan for "within 1 km of the Eiffel Tower".
///
///     ./run search_geo/geohash
#include "search_geo/geohash.hpp"

using namespace search_geo;

std::string readable(double metres) {
    if (metres >= 1000) return f("{:,.1f} km", metres / 1000);
    return metres >= 1 ? f("{:,.1f} m", metres) : f("{:.1f} cm", metres * 100);
}

int main() {
    print("1. Precision table (cell width x height at the equator)");
    print("   len  bits(lat,lng)        width          height    cells on Earth");
    for (int p = 1; p <= 12; ++p) {
        const Bits b = bits_split(p);
        const CellSize cell = cell_size_m(p);
        print("   {:>3}  ({:>2},{:>2})  {:>14} {:>14}    {:.2e}", p, b.lat, b.lng, readable(cell.width),
              readable(cell.height), std::pow(32.0, p));
    }

    print("\n2. Encode / decode");
    const double lat = 48.8584, lng = 2.2945;  // the Eiffel Tower
    for (const int p : {1, 3, 5, 7, 9}) {
        const std::string hash = encode(lat, lng, p);
        const Decoded c = decode(hash);
        print("   precision {}: {:<10} centre ({:.5f}, {:.5f}) +- ({:.5f}, {:.5f}) deg", p, hash, c.lat, c.lng,
              c.lat_err, c.lng_err);
    }
    print("   neighbours of {}: {}", encode(lat, lng, 6), neighbors(encode(lat, lng, 6)));

    print("\n3. The edge problem: two points either side of the prime meridian (Greenwich)");
    const std::string west = encode(51.4779, -0.00001, 8), east = encode(51.4779, 0.00001, 8);
    const auto common = std::mismatch(west.begin(), west.end(), east.begin()).first - west.begin();
    print("   {} vs {}: {:.1f} m apart, common prefix length {}", west, east,
          haversine_m(51.4779, -0.00001, 51.4779, 0.00001), common);

    print("\n4. Radius 1 km around the Eiffel Tower");
    const int p = choose_precision(lat, 1000);
    const CellSize cell = cell_size_m(p, lat);
    print("   choose_precision -> {} (cell {:.0f} m x {:.0f} m at this latitude)", p, cell.width, cell.height);
    print("   3x3 cells: {}", nearby_3x3(lat, lng, 1000));
    print("   exact cover at precision 6: {} cells, at 7: {} cells", cover_circle(lat, lng, 1000, 6).size(),
          cover_circle(lat, lng, 1000, 7).size());
}
