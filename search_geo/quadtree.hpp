#pragma once
/// @file
/// Point quadtree from scratch: a spatial index that adapts to density. Cells split only where there
/// are many points, so Manhattan gets tiny cells and the desert one big one.
///
/// Builds:
///   - QuadTree(bounds, capacity, max_depth): insert(), remove(), split on overflow
///   - range_rect() and range_circle(): descend only into children that intersect the query
///   - knn(): best-first search with a priority queue keyed by the minimum possible distance from
///     the query to each node's rectangle (an exact k-nearest-neighbour search)
///   - stats(): node count, depth and leaf occupancy, to compare with a fixed grid/geohash
///
/// Coordinates are planar (x, y) in km, e.g. a city projected onto a local tangent plane: for radii
/// of a few km the curvature error is negligible, and it keeps the geometry readable.
///
/// Key idea: a geohash is a quadtree of FIXED depth (every cell splits whether or not it holds
/// points); a quadtree splits on demand, so every leaf holds at most `capacity` points.
///
///     ./run search_geo/quadtree

#include <algorithm>
#include <cmath>
#include <functional>
#include <queue>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/random.hpp"

namespace search_geo {

using namespace lab;

struct XY {
    double x = 0, y = 0;
};
struct Rect {
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;

    bool contains(const XY& p) const { return x0 <= p.x && p.x <= x1 && y0 <= p.y && p.y <= y1; }
    bool intersects(const Rect& r) const { return x0 <= r.x1 && r.x0 <= x1 && y0 <= r.y1 && r.y0 <= y1; }
};

/// The closest any point of the rectangle can be. Along each axis the gap is 0 if the point lies
/// between the two sides, else the way to the nearer side; Pythagoras joins the two gaps.
inline double min_dist_to_rect(const XY& p, const Rect& r) {
    const double dx = std::max({r.x0 - p.x, 0.0, p.x - r.x1});
    const double dy = std::max({r.y0 - p.y, 0.0, p.y - r.y1});
    return std::hypot(dx, dy);
}

class QuadTree {
  public:
    struct Point {
        int id = 0;
        XY at;
    };
    struct Node {
        Rect rect;
        int depth = 0;
        std::vector<Point> points;   ///< leaves only
        std::vector<Node> children;  ///< none (a leaf) or four: south-west, south-east, north-west, north-east

        bool is_leaf() const { return children.empty(); }
        /// Which quadrant a point falls into; points on the middle lines go east and north.
        std::size_t quadrant(const XY& p) const {
            const double mid_x = (rect.x0 + rect.x1) / 2, mid_y = (rect.y0 + rect.y1) / 2;
            return (p.x >= mid_x ? 1 : 0) + (p.y >= mid_y ? 2 : 0);
        }
    };

    explicit QuadTree(const Rect& bounds, int capacity = 8, int max_depth = 16)
        : root_{bounds, 0, {}, {}}, capacity_(static_cast<std::size_t>(capacity)), max_depth_(max_depth) {}

    /// Add a point, or move it if the id is already there.
    void insert(int id, const XY& at) {
        if (where_.contains(id)) remove(id);
        where_[id] = at;
        Node& leaf = leaf_for(at);
        leaf.points.push_back({id, at});
        if (overflows(leaf)) split(leaf);
    }

    /// Delete a point. (Real implementations also merge 4 near-empty siblings back; we leave the
    /// leaves split, which keeps queries correct.)
    void remove(int id) {
        std::erase_if(leaf_for(where_.at(id)).points, [&](const Point& p) { return p.id == id; });
        where_.erase(id);
    }

    struct Found {
        std::vector<int> ids;  ///< sorted
        int visited = 0;       ///< nodes looked at
    };
    /// The points inside a rectangle, borders included.
    Found range_rect(const Rect& q) const {
        return search([&](const Rect& cell) { return cell.intersects(q); }, [&](const XY& p) { return q.contains(p); });
    }
    /// The points within r of a centre.
    Found range_circle(const XY& c, double r) const {
        return search([&](const Rect& cell) { return min_dist_to_rect(c, cell) <= r; },
                      [&](const XY& p) { return std::hypot(p.x - c.x, p.y - c.y) <= r; });
    }

    struct Nearest {
        std::vector<std::pair<int, double>> hits;  ///< (id, distance), nearest first
        int pops = 0;                              ///< entries taken from the queue
    };
    /// The k points nearest to q, nearest first (ties by id); all points if there are fewer than k.
    /// Best-first search. The queue holds nodes (keyed by the closest their rectangle can be) and
    /// points (keyed by their true distance). A point popped before any node with a smaller key is
    /// provably the next nearest: nothing unexplored can be closer. At equal distance nodes go before
    /// points, because they may still hide a point with a smaller id.
    /// README section 12; graded by search_check.cpp section 4: "quadtree best-first kNN".
    Nearest knn(const XY& q, int k) const {
        // (distance, 0 = node / 1 = point, id, node): the queue pops the smallest entry first.
        using Entry = std::tuple<double, int, int, const Node*>;
        std::priority_queue<Entry, std::vector<Entry>, std::greater<>> queue;
        queue.push({0.0, 0, 0, &root_});
        Nearest r;
        for (int nodes = 1; !queue.empty() && std::ssize(r.hits) < k;) {
            const auto [distance, is_point, id, node] = queue.top();
            queue.pop();
            ++r.pops;
            if (is_point) {
                r.hits.push_back({id, distance});
            } else if (!node->is_leaf()) {
                for (const Node& child : node->children)
                    queue.push({min_dist_to_rect(q, child.rect), 0, nodes++, &child});
            } else {
                for (const Point& p : node->points)
                    queue.push({std::hypot(p.at.x - q.x, p.at.y - q.y), 1, p.id, nullptr});
            }
        }
        return r;
    }

    /// Call `visit` with every node, parents before children.
    template <class Visit>
    void walk(Visit visit) const {
        std::vector<const Node*> stack = {&root_};
        while (!stack.empty()) {
            const Node* n = stack.back();
            stack.pop_back();
            visit(*n);
            for (const Node& child : n->children) stack.push_back(&child);
        }
    }
    std::vector<const Node*> leaves() const {
        std::vector<const Node*> out;
        walk([&](const Node& n) {
            if (n.is_leaf()) out.push_back(&n);
        });
        return out;
    }
    struct Stats {
        int nodes = 0, leaves = 0, depth = 0;
    };
    Stats stats() const {
        Stats s;
        walk([&](const Node& n) {
            ++s.nodes;
            s.leaves += n.is_leaf();
            s.depth = std::max(s.depth, n.depth);
        });
        return s;
    }

  private:
    Node& leaf_for(const XY& p) {
        Node* n = &root_;
        while (!n->is_leaf()) n = &n->children[n->quadrant(p)];
        return *n;
    }
    bool overflows(const Node& leaf) const { return leaf.points.size() > capacity_ && leaf.depth < max_depth_; }

    /// Turn a full leaf into a parent of four and hand its points down.
    void split(Node& n) {
        const auto [x0, y0, x1, y1] = n.rect;
        const double mx = (x0 + x1) / 2, my = (y0 + y1) / 2;
        for (const Rect& quarter :
             {Rect{x0, y0, mx, my}, Rect{mx, y0, x1, my}, Rect{x0, my, mx, y1}, Rect{mx, my, x1, y1}})
            n.children.push_back({quarter, n.depth + 1, {}, {}});
        for (const Point& p : n.points) n.children[n.quadrant(p.at)].points.push_back(p);
        n.points.clear();
        for (Node& child : n.children)
            if (overflows(child)) split(child);  // all points may have landed in one child
    }

    /// Descend into every node whose rectangle can hold a match; test the points of the leaves.
    template <class CanHold, class Matches>
    Found search(CanHold can_hold, Matches matches) const {
        Found r;
        std::vector<const Node*> stack = {&root_};
        while (!stack.empty()) {
            const Node* n = stack.back();
            stack.pop_back();
            ++r.visited;
            if (!can_hold(n->rect)) continue;
            for (const Node& child : n->children) stack.push_back(&child);
            for (const Point& p : n->points)
                if (matches(p.at)) r.ids.push_back(p.id);
        }
        std::sort(r.ids.begin(), r.ids.end());
        return r;
    }

    Node root_;
    std::size_t capacity_;
    int max_depth_;
    std::unordered_map<int, XY> where_;
};

/// A "city": 80% of the points in Gaussian clusters (downtowns), 20% uniform (suburbs). A point's id
/// is its position in the result.
inline std::vector<XY> clustered_points(int n, int seed = 0, double size = 100.0, int n_clusters = 6) {
    Random rng(seed);
    struct Downtown {
        double x, y, spread;
    };
    std::vector<Downtown> downtowns;
    for (int i = 0; i < n_clusters; ++i) {
        const double x = rng.uniform(15, size - 15), y = rng.uniform(15, size - 15);
        downtowns.push_back({x, y, rng.uniform(1.5, 6)});
    }
    std::vector<XY> points;
    for (int i = 0; i < n; ++i) {
        XY p;
        if (rng.random() < 0.8) {
            const Downtown& d = rng.choice(downtowns);
            p.x = rng.gauss(d.x, d.spread);
            p.y = rng.gauss(d.y, d.spread);
        } else {
            p.x = rng.uniform(0, size);
            p.y = rng.uniform(0, size);
        }
        points.push_back({std::clamp(p.x, 0.0, size - 1e-9), std::clamp(p.y, 0.0, size - 1e-9)});
    }
    return points;
}

}  // namespace search_geo
