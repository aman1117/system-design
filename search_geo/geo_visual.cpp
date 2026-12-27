/// Step-by-step terminal walkthrough of geohash: how one (lat, lng) becomes a string, bit by bit, and
/// how a "what is within 500 m of me?" query uses the 3x3 cell neighbourhood.
///
///   Step 1  binary search on longitude and latitude, alternating, one bit per halving
///   Step 2  group the bits by 5 and map them to base-32 characters
///   Step 3  the cell and its error bound at each precision
///   Step 4  the 3x3 neighbourhood drawn as a grid, with places dropped into their cells
///   Step 5  the query: scan 9 key ranges, filter by exact distance; and what a single-cell search
///           would have missed
///
///     ./run search_geo/geo_visual              (press Enter between steps)
///     ./run search_geo/geo_visual --no-pause
#include "common/args.hpp"
#include "common/term.hpp"
#include "common/text.hpp"
#include "search_geo/geohash.hpp"

using namespace search_geo;

const double LAT = 48.8584, LNG = 2.2945;  // the Eiffel Tower
const std::string PROMPT = "  [Enter] ";

struct Place {
    std::string name;
    double north_m, east_m;  // from the query point

    LatLng at() const { return {LAT + north_m / M_PER_DEG, LNG + east_m / (M_PER_DEG * std::cos(radians(LAT)))}; }
};
// Synthetic places around the query point.
const std::vector<Place> PLACES = {
    {"cafe", 120, -80}, {"bakery", -260, 310}, {"museum", 390, 150},   {"pharmacy", -90, -430}, {"bookshop", 480, -150},
    {"gym", -610, 40},  {"cinema", 700, 650},  {"market", -350, -800}, {"station", 950, -200},  {"park", 60, 1500}};

std::string cell_of(const Place& p, int precision) { return encode(p.at().lat, p.at().lng, precision); }

void step1_halving() {
    print("\nStep 1. Encode (48.8584, 2.2945) - each bit halves one interval");
    print("        even bits split LONGITUDE, odd bits split LATITUDE\n");
    print("   bit  axis   interval                    mid        value >= mid?  bit");
    const std::vector<Halving> steps = encode_trace(LAT, LNG, 6);
    for (int i = 0; i < 15; ++i) {
        const Halving& s = steps[i];
        print("   {:>3}  {}    [{:>10.5f}, {:>10.5f})   {:>10.5f}   {:.4f} -> {}       {}", i, s.is_lng ? "lng" : "lat",
              s.lo, s.hi, s.mid, s.is_lng ? LNG : LAT, s.bit ? "yes" : "no ", s.bit);
    }
    print("   ... (30 bits for 6 characters)");
    pause(PROMPT);
}

void step2_characters() {
    print("\nStep 2. Group the bits by 5 and look each group up in the base-32 alphabet");
    print("        alphabet: {}  (no a, i, l, o)\n", BASE32);
    const std::vector<Halving> steps = encode_trace(LAT, LNG, 6);
    for (std::size_t i = 0; i < steps.size(); i += 5) {
        std::size_t value = 0;
        for (std::size_t b = i; b < i + 5; ++b) value = 2 * value + static_cast<std::size_t>(steps[b].bit);
        print("   bits {:05b} = {:>2} -> '{}'", value, value, BASE32[value]);
    }
    print("\n   geohash = {}", encode(LAT, LNG, 6));
    pause(PROMPT);
}

void step3_precision() {
    print("\nStep 3. Longer hash = smaller cell. The centre is within +- half a cell");
    for (int p = 1; p <= 8; ++p) {
        const std::string hash = encode(LAT, LNG, p);
        const Decoded c = decode(hash);
        const CellSize cell = cell_size_m(p, LAT);
        const std::string size = cell.width > 2000 ? f("{:.1f} km x {:.1f} km", cell.width / 1000, cell.height / 1000)
                                                   : f("{:.0f} m x {:.0f} m", cell.width, cell.height);
        print("   {:<8} cell {:<22} centre off by {:>9,.0f} m", hash, size, haversine_m(LAT, LNG, c.lat, c.lng));
    }
    pause(PROMPT);
}

void step4_neighbourhood(double radius, int p) {
    const std::string center = encode(LAT, LNG, p);
    const CellSize cell = cell_size_m(p, LAT);
    print(
        "\nStep 4. Radius {0:.0f} m -> precision {1} (cells {2:.0f} m x {3:.0f} m): a {0:.0f} m circle around ANY "
        "point of the centre cell stays inside 3x3",
        radius, p, cell.width, cell.height);
    const std::string rule = "   " + repeat("+" + repeat("-", 20), 3) + "+";
    print("{}", rule);
    std::vector<std::string> nine;
    for (const int north : {1, 0, -1}) {
        std::string names = "   |";
        std::vector<std::vector<std::string>> inside;
        std::size_t tallest = 1;
        for (const int east : {-1, 0, 1}) {
            nine.push_back(*neighbor(center, north, east));
            names += f(" {:<18} |", nine.back());
            inside.emplace_back();
            for (const Place& place : PLACES)
                if (cell_of(place, p) == nine.back()) inside.back().push_back(place.name);
            tallest = std::max(tallest, inside.back().size());
        }
        print("{}", names);
        for (std::size_t line = 0; line < tallest; ++line) {
            std::string row = "   |";
            for (const auto& places : inside) row += f("  {:<18}|", line < places.size() ? places[line] : "");
            print("{}", row);
        }
        print("{}", rule);
    }
    std::vector<std::string> outside;
    for (const Place& place : PLACES)
        if (std::find(nine.begin(), nine.end(), cell_of(place, p)) == nine.end()) outside.push_back(place.name);
    print("   you are in the middle cell {}; outside all nine cells: {}", center, outside);
    pause(PROMPT);
}

void step5_query(double radius) {
    print("\nStep 5. The query: 9 prefix range scans in a sorted index, then exact distance");
    std::vector<LatLng> points;
    for (const Place& place : PLACES) points.push_back(place.at());
    const GeohashIndex index(points);
    const GeohashIndex::Result all = index.radius(LAT, LNG, radius);
    const std::string center = encode(LAT, LNG, choose_precision(LAT, radius));
    const GeohashIndex::Result single = index.query_cells(LAT, LNG, radius, {center});

    const auto has = [](const std::vector<int>& ids, int id) {
        return std::find(ids.begin(), ids.end(), id) != ids.end();
    };
    std::vector<int> scanned;
    for (const std::string& cell : nearby_3x3(LAT, LNG, radius))
        for (const int id : index.prefix_scan(cell)) scanned.push_back(id);
    std::vector<std::string> hits, single_hits, missed;
    for (int id = 0; id < std::ssize(PLACES); ++id) {
        const std::string& name = PLACES[id].name;
        print("   {:<9} key {}  {:>6.0f} m  {}", name, cell_of(PLACES[id], 12),
              haversine_m(LAT, LNG, points[id].lat, points[id].lng),
              has(all.ids, id)   ? "HIT"
              : has(scanned, id) ? "candidate, too far"
                                 : "not scanned");
        if (has(all.ids, id)) hits.push_back(name);
        if (has(single.ids, id)) single_hits.push_back(name);
        if (has(all.ids, id) && !has(single.ids, id)) missed.push_back(name);
    }
    print("\n   3x3 search: scanned {} cells, {} candidates, {} within {:.0f} m: {}", all.cells, all.candidates,
          hits.size(), radius, hits);
    print("   single-cell search ({} only): {} hits: {}", center, single_hits.size(), single_hits);
    std::sort(missed.begin(), missed.end());
    print("   -> it MISSES {}: close to you, but across a cell edge", missed);
}

int main(int argc, char** argv) {
    Args args(argc, argv, "How a geohash is built, and how a radius query uses it.");
    if (args.flag("--no-pause", "do not wait for Enter between the steps")) no_pause();
    args.done();
    print("Geohash walkthrough: where is the Eiffel Tower, and what is within 500 m?");
    pause(PROMPT);
    step1_halving();
    step2_characters();
    step3_precision();
    step4_neighbourhood(500, choose_precision(LAT, 500));
    step5_query(500);
}
