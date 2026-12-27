#pragma once
/// @file
/// Geohash from scratch: turn (latitude, longitude) into a short string whose shared prefix means
/// "nearby", so a plain sorted key-value store (B-tree, LSM, Redis sorted set) can answer "what is
/// near me?".
///
/// Builds:
///   - encode() / encode_trace(): binary search on longitude and latitude alternately, one bit per
///     halving, bits interleaved (longitude first), 5 bits per base-32 character
///   - decode() / bbox(): the cell a geohash names, and the error bound of its centre
///   - cell_size_m(): the precision table (length 5 ~ 4.9 x 4.9 km, length 6 ~ 1.2 x 0.61 km)
///   - neighbor() / neighbors(): the 8 surrounding cells, with longitude wrap-around (+-180)
///   - cover_circle(): every cell at a precision that intersects a circle (exact superset)
///   - nearby_3x3(): pick the finest precision where a circle fits in 3x3 cells, return them
///   - GeohashIndex: points stored under 12-character geohash keys in a SORTED list; a prefix
///     becomes a key range found by binary search, exactly how a geohash column in a database works
///
/// Key idea: interleaving the bits of latitude and longitude is a Z-order curve. Points with a long
/// common prefix are close, but close points can have NO common prefix (they straddle a cell edge),
/// which is why every geohash query must also look at the neighbours.
///
///     ./run search_geo/geohash

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"

namespace search_geo {

using namespace lab;

constexpr std::string_view BASE32 = "0123456789bcdefghjkmnpqrstuvwxyz";  // no a, i, l, o
constexpr double EARTH_RADIUS_M = 6'371'008.8;                           // mean radius (IUGG)
constexpr double M_PER_DEG = 111'320.0;  // metres per degree at the equator (40,075 km / 360)

constexpr double radians(double degrees) { return degrees * (std::numbers::pi / 180.0); }
constexpr double degrees(double radians) { return radians * (180.0 / std::numbers::pi); }

struct LatLng {
    double lat = 0, lng = 0;  ///< degrees
};

/// Great-circle distance on a sphere (the haversine formula):
///     a = sin^2(dlat / 2) + cos(lat1) cos(lat2) sin^2(dlng / 2),   distance = 2 R asin(sqrt(a))
/// Within 0.5% of the distance on the real, slightly flattened Earth.
inline double haversine_m(double lat1, double lng1, double lat2, double lng2) {
    const double p1 = radians(lat1), p2 = radians(lat2);
    const double s = std::sin((p2 - p1) / 2), t = std::sin(radians(lng2 - lng1) / 2);
    const double a = s * s + std::cos(p1) * std::cos(p2) * t * t;
    return 2 * EARTH_RADIUS_M * std::asin(std::min(1.0, std::sqrt(a)));
}

struct Bits {
    int lat = 0, lng = 0;
};
/// 5 bits per character, shared between the two axes; longitude goes first, so it gets the odd bit.
constexpr Bits bits_split(int precision) { return {5 * precision / 2, (5 * precision + 1) / 2}; }

struct CellSize {
    double height = 0, width = 0;  ///< north-south, east-west
};
inline CellSize cell_size_deg(int precision) {
    const Bits b = bits_split(precision);
    return {180.0 / std::pow(2.0, b.lat), 360.0 / std::pow(2.0, b.lng)};
}
/// In metres, at a given latitude: the circle of latitude phi is cos(phi) times as long as the
/// equator, so cells get narrower towards the poles.
inline CellSize cell_size_m(int precision, double lat = 0.0) {
    const CellSize deg = cell_size_deg(precision);
    return {deg.height * M_PER_DEG, deg.width * M_PER_DEG * std::cos(radians(lat))};
}

/// The area a geohash names. A new Box is the whole Earth.
struct Box {
    double lat_lo = -90, lat_hi = 90, lng_lo = -180, lng_hi = 180;
};

/// One step of the binary search: was the coordinate in the upper half of [lo, hi)?
struct Halving {
    bool is_lng = false;
    double lo = 0, hi = 0, mid = 0;
    int bit = 0;
};
/// Every halving step of encode(), for the walkthrough in geo_visual.cpp.
inline std::vector<Halving> encode_trace(double lat, double lng, int precision = 9) {
    Box box;
    std::vector<Halving> steps;
    for (int i = 0; i < 5 * precision; ++i) {
        const bool is_lng = i % 2 == 0;
        double &lo = is_lng ? box.lng_lo : box.lat_lo, &hi = is_lng ? box.lng_hi : box.lat_hi;
        const double mid = (lo + hi) / 2;
        const int bit = (is_lng ? lng : lat) >= mid;
        steps.push_back({is_lng, lo, hi, mid, bit});
        (bit ? lo : hi) = mid;
    }
    return steps;
}

/// (lat, lng) in degrees -> a geohash of `precision` base-32 characters; throws
/// std::invalid_argument if out of range. Interleave 5 * precision bisection bits, longitude first
/// (bit 1 = upper half, ties go up), then map each 5 bits to BASE32: a prefix of the hash is the
/// enclosing coarser cell. Standard geohash (test vectors u4pruydqqvj, ezs42). README section 11;
/// graded by search_check.cpp section 4: "geohash test vectors", "decode within the cell error bound".
inline std::string encode(double lat, double lng, int precision = 9) {
    if (!(-90.0 <= lat && lat <= 90.0 && -180.0 <= lng && lng <= 180.0))
        throw std::invalid_argument("lat must be in [-90, 90] and lng in [-180, 180]");
    Box box;
    std::string hash;
    std::size_t value = 0;  // the bits of the current character
    for (int i = 0; i < 5 * precision; ++i) {
        const bool is_lng = i % 2 == 0;  // even bits halve the longitudes, odd bits the latitudes
        double &lo = is_lng ? box.lng_lo : box.lat_lo, &hi = is_lng ? box.lng_hi : box.lat_hi;
        const double mid = (lo + hi) / 2;
        if ((is_lng ? lng : lat) >= mid) {
            value = value << 1 | 1;
            lo = mid;
        } else {
            value = value << 1;
            hi = mid;
        }
        if (i % 5 == 4) {
            hash += BASE32[value];
            value = 0;
        }
    }
    return hash;
}

/// The cell a geohash names: replay its bits.
inline Box bbox(std::string_view hash) {
    Box box;
    bool is_lng = true;
    for (const char c : hash) {
        const std::size_t value = BASE32.find(c);
        if (value == std::string_view::npos) throw std::invalid_argument("not a geohash: " + std::string(hash));
        for (int shift = 4; shift >= 0; --shift) {
            double &lo = is_lng ? box.lng_lo : box.lat_lo, &hi = is_lng ? box.lng_hi : box.lat_hi;
            const double mid = (lo + hi) / 2;
            (value >> shift & 1 ? lo : hi) = mid;
            is_lng = !is_lng;
        }
    }
    return box;
}

struct Decoded {
    double lat = 0, lng = 0;          ///< centre of the cell
    double lat_err = 0, lng_err = 0;  ///< half its size: the point is at most this far away
};
inline Decoded decode(std::string_view hash) {
    const Box b = bbox(hash);
    return {(b.lat_lo + b.lat_hi) / 2, (b.lng_lo + b.lng_hi) / 2, (b.lat_hi - b.lat_lo) / 2, (b.lng_hi - b.lng_lo) / 2};
}

/// Bring a longitude back into [-180, 180): 181 degrees east is 179 degrees west.
inline double wrap_lng(double lng) { return floormod(lng + 180.0, 360.0) - 180.0; }

/// The cell `north` rows up and `east` columns right. Longitude wraps around the antimeridian; there
/// is nothing north of the north pole.
inline std::optional<std::string> neighbor(const std::string& hash, int north, int east) {
    const Decoded c = decode(hash);
    const double lat = c.lat + north * 2 * c.lat_err;
    if (lat > 90.0 || lat < -90.0) return std::nullopt;
    return encode(lat, wrap_lng(c.lng + east * 2 * c.lng_err), static_cast<int>(hash.size()));
}

struct Direction {
    std::string name;
    int north = 0, east = 0;
};
inline const std::vector<Direction> DIRECTIONS = {{"n", 1, 0},  {"ne", 1, 1},   {"e", 0, 1},  {"se", -1, 1},
                                                  {"s", -1, 0}, {"sw", -1, -1}, {"w", 0, -1}, {"nw", 1, -1}};
using Neighbors = Dict<std::string, std::optional<std::string>>;
inline Neighbors neighbors(const std::string& hash) {
    Neighbors out;
    for (const Direction& d : DIRECTIONS) out[d.name] = neighbor(hash, d.north, d.east);
    return out;
}

/// The cell in a given row (from the south pole) and column (from longitude -180).
inline std::string cell_at(i64 row, i64 col, int precision) {
    const CellSize size = cell_size_deg(precision);
    return encode(-90.0 + (row + 0.5) * size.height, -180.0 + (col + 0.5) * size.width, precision);
}

/// Distance from a point to the nearest point of a cell: move the point into the cell's range of
/// latitudes and of longitudes (the shorter way around the globe), then measure.
inline double min_dist_to_cell_m(double lat, double lng, std::string_view hash) {
    const Box b = bbox(hash);
    double near_lng = lng;
    if (lng < b.lng_lo || lng > b.lng_hi)
        near_lng = std::abs(wrap_lng(lng - b.lng_lo)) < std::abs(wrap_lng(lng - b.lng_hi)) ? b.lng_lo : b.lng_hi;
    return haversine_m(lat, lng, std::clamp(lat, b.lat_lo, b.lat_hi), near_lng);
}

/// How far a circle reaches from its centre, in degrees.
struct Reach {
    double dlat = 0, dlng = 0;
    bool over_pole = false;  ///< then it touches every longitude
};
/// Seen from the Earth's centre the radius is an angle, and that angle is dlat. Meridians get closer
/// towards the poles, so the same distance spans more longitude: sin(dlng) = sin(angle) / cos(lat).
inline Reach circle_reach(double lat, double radius_m) {
    const double angle = radius_m / EARTH_RADIUS_M;
    Reach r{degrees(angle), 180.0, std::abs(lat) + degrees(angle) >= 90.0};
    if (!r.over_pole) r.dlng = degrees(std::asin(std::min(1.0, std::sin(angle) / std::cos(radians(lat)))));
    return r;
}

/// All cells at `precision` that intersect the circle, row by row from the south-west: scanning them
/// finds every point within radius_m of (lat, lng), also across +-180 degrees and around the poles.
/// First list every cell in the exact lat/lng bounding box of the circle, then (if `prune`) drop the
/// cells whose nearest point is farther than the radius, with a small safety margin. README section 11;
/// graded by search_check.cpp section 4: "radius search via exact cover one level finer == brute force".
inline std::vector<std::string> cover_circle(double lat, double lng, double radius_m, int precision,
                                             bool prune = true) {
    const CellSize size = cell_size_deg(precision);
    const i64 n_rows = i64{1} << bits_split(precision).lat, n_cols = i64{1} << bits_split(precision).lng;
    const Reach reach = circle_reach(lat, radius_m);

    std::vector<i64> cols;
    if (reach.over_pole) {
        cols.resize(static_cast<std::size_t>(n_cols));
        std::iota(cols.begin(), cols.end(), 0);
    } else {
        const auto column = [&](double x) { return static_cast<i64>(std::floor((x + 180.0) / size.width)); };
        const i64 last = column(lng + reach.dlng);
        for (i64 c = column(lng - reach.dlng); c <= last; ++c) cols.push_back(floormod(c, n_cols));  // around +-180
        std::sort(cols.begin(), cols.end());
        cols.erase(std::unique(cols.begin(), cols.end()), cols.end());
    }
    const auto row = [&](double y) {
        return static_cast<i64>(std::floor((std::clamp(y, -90.0, 90.0) + 90.0) / size.height));
    };
    const i64 first_row = row(lat - reach.dlat), last_row = std::min(n_rows - 1, row(lat + reach.dlat));

    const double margin = 1.0 + 1e-3 * radius_m;
    std::vector<std::string> cells;
    for (i64 r = first_row; r <= last_row; ++r)
        for (const i64 c : cols) {
            const std::string cell = cell_at(r, c, precision);
            if (!prune || min_dist_to_cell_m(lat, lng, cell) <= radius_m + margin) cells.push_back(cell);
        }
    return cells;
}

/// The finest precision whose cells are at least as tall and as wide (in degrees, at this latitude)
/// as the circle reaches: then the circle fits in the 3x3 block around the centre cell. Returns 0 if
/// not even precision 1 works (a huge radius, or near a pole).
inline int choose_precision(double lat, double radius_m, int max_precision = 12) {
    const Reach reach = circle_reach(lat, radius_m);
    if (reach.over_pole) return 0;
    int best = 0;
    for (int p = 1; p <= max_precision; ++p) {
        const CellSize cell = cell_size_deg(p);
        if (cell.height >= reach.dlat && cell.width >= reach.dlng) best = p;
    }
    return best;
}

/// The textbook geohash query: the cell containing the point plus its 8 neighbours, at the finest
/// precision where the circle cannot reach beyond them. Sorted.
inline std::vector<std::string> nearby_3x3(double lat, double lng, double radius_m) {
    const int p = choose_precision(lat, radius_m);
    if (p == 0) return cover_circle(lat, lng, radius_m, 1);
    const std::string center = encode(lat, lng, p);
    std::vector<std::string> cells = {center};
    for (const auto& [name, cell] : neighbors(center))
        if (cell) cells.push_back(*cell);
    std::sort(cells.begin(), cells.end());
    cells.erase(std::unique(cells.begin(), cells.end()), cells.end());
    return cells;
}

/// Points keyed by a 12-character geohash in a sorted array (a stand-in for a B-tree index, an LSM
/// table or a Redis sorted set). A cell query = one contiguous key range. A point's id is its
/// position in `points`.
class GeohashIndex {
  public:
    explicit GeohashIndex(std::vector<LatLng> points, int key_len = 12) : points_(std::move(points)) {
        for (int id = 0; id < std::ssize(points_); ++id)
            keys_.push_back({encode(points_[id].lat, points_[id].lng, key_len), id});
        std::sort(keys_.begin(), keys_.end());
    }

    /// The ids whose key starts with `prefix`: everything from the prefix itself up to the prefix
    /// followed by '~', which sorts after every base-32 character.
    std::vector<int> prefix_scan(const std::string& prefix) const {
        const auto first = [&](const std::string& key) {
            return std::lower_bound(keys_.begin(), keys_.end(), std::pair(key, -1));
        };
        std::vector<int> ids;
        for (auto k = first(prefix), end = first(prefix + "~"); k != end; ++k) ids.push_back(k->second);
        return ids;
    }

    struct Result {
        std::vector<int> ids;                   ///< within the radius, sorted
        std::size_t cells = 0, candidates = 0;  ///< key ranges scanned, points read and distance-tested
    };
    /// Scan each cell's key range, then filter by exact distance.
    Result query_cells(double lat, double lng, double radius_m, const std::vector<std::string>& cells) const {
        Result r;
        r.cells = cells.size();
        for (const std::string& cell : cells)
            for (const int id : prefix_scan(cell)) {
                ++r.candidates;
                if (haversine_m(lat, lng, points_[id].lat, points_[id].lng) <= radius_m) r.ids.push_back(id);
            }
        std::sort(r.ids.begin(), r.ids.end());
        return r;
    }
    /// Radius search over the 3x3 neighbourhood, or over an exact cover at a precision of your choice.
    Result radius(double lat, double lng, double radius_m, std::optional<int> precision = {}) const {
        return query_cells(lat, lng, radius_m,
                           precision ? cover_circle(lat, lng, radius_m, *precision) : nearby_3x3(lat, lng, radius_m));
    }

  private:
    std::vector<LatLng> points_;
    std::vector<std::pair<std::string, int>> keys_;  // sorted by key
};

}  // namespace search_geo
