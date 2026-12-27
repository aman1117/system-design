/// The quadtree at work: 20,000 points in a city with downtowns and suburbs, how full its leaves are
/// compared with a fixed grid, and what a circle query and a 5-nearest query cost.
///
///     ./run search_geo/quadtree
#include <map>

#include "common/fmt.hpp"
#include "search_geo/quadtree.hpp"

using namespace search_geo;

int main() {
    const std::vector<XY> points = clustered_points(20000, 1);
    QuadTree tree({0, 0, 100, 100}, 16);
    for (int id = 0; id < std::ssize(points); ++id) tree.insert(id, points[id]);
    const QuadTree::Stats s = tree.stats();
    print("1. 20,000 clustered points in a 100 x 100 km city, capacity 16");
    print("   {:,} nodes, {:,} leaves, max depth {} (smallest cell {:.0f} m wide)", s.nodes, s.leaves, s.depth,
          100 / std::pow(2, s.depth) * 1000);
    std::size_t held = 0;
    int empty = 0;
    for (const QuadTree::Node* leaf : tree.leaves()) held += leaf->points.size(), empty += leaf->points.empty();
    print("   leaf occupancy: mean {:.1f}, empty leaves {:,}", static_cast<double>(held) / s.leaves, empty);
    const double side = 100.0 / 64;
    std::map<std::pair<int, int>, int> grid;
    for (const XY& p : points) ++grid[{static_cast<int>(p.x / side), static_cast<int>(p.y / side)}];
    int fullest = 0;
    for (const auto& [cell, count] : grid) fullest = std::max(fullest, count);
    print("   a fixed 64 x 64 grid instead: {:,} empty cells, fullest cell {} points", 64 * 64 - grid.size(), fullest);

    print("\n2. Queries");
    const QuadTree::Found near = tree.range_circle({50, 50}, 3);
    print("   circle r=3 km at (50, 50): {} points, {} nodes visited", near.ids.size(), near.visited);
    QuadTree::Nearest nearest = tree.knn(points[0], 5);
    for (auto& [id, distance] : nearest.hits) distance = round_to(distance, 3);
    print("   5 nearest to point 0 at ({:.2f}, {:.2f}): {}, {} heap pops", points[0].x, points[0].y, nearest.hits,
          nearest.pops);
}
