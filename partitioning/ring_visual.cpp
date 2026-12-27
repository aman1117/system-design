/// A consistent-hash ring, step by step in the terminal: nodes become points (tokens) on a circle,
/// keys walk clockwise to the next token, a node joins and steals only the keys just before its
/// tokens, a node leaves and hands its keys to its successors. Then the same events under mod-N,
/// where almost every key moves.
///
/// What to watch: the set of keys that changes owner. On the ring it is exactly the keys that sit on
/// the arcs the new node took over; with mod-N it is nearly everything.
///
///     ./run partitioning/ring_visual               (press Enter between steps)
///     ./run partitioning/ring_visual --no-pause
#include <numbers>
#include <set>

#include "common/args.hpp"
#include "common/term.hpp"
#include "common/text.hpp"
#include "partitioning/hashing.hpp"

using namespace partitioning;

namespace {

const Names KEYS = {"alice", "bob",  "carol", "dave",    "erin", "frank",  "grace",
                    "heidi", "ivan", "judy",  "mallory", "niaj", "olivia", "peggy"};
const int VNODES = 2;

using Owners = Dict<std::string, std::string>;  // key -> node

void wait_for_enter() { lab::pause("  [Enter] "); }

double angle(u64 hash) { return static_cast<double>(hash) / 0x1p64 * 360.0; }
char letter(std::size_t i) { return static_cast<char>('a' + i); }

/// Tokens (A1, B2, ...) on the outer circle, keys (a, b, ...) on the inner circle; 0 degrees is at
/// the top and positions increase clockwise.
void draw_ring(const HashRing& ring, const Names& keys) {
    const int rows = 21, cols = 61;
    const double r_out = 9.0, r_in = 5.5;
    std::vector<std::string> grid(rows, std::string(cols, ' '));
    const auto put = [&](double degrees, double radius, const std::string& text) {
        const double rad = degrees * std::numbers::pi / 180.0;
        const i64 y = round_even(rows / 2 - radius * std::cos(rad));
        const i64 x = round_even(cols / 2 + 2.0 * radius * std::sin(rad));  // a character is twice as tall as wide
        for (int i = 0; i < std::ssize(text); ++i)
            if (x + i >= 0 && x + i < cols) grid[y][x + i] = text[i];
    };
    for (int d = 0; d < 360; d += 4) put(d, r_out, ".");
    std::map<std::string, int> seen;  // tokens of each node so far, clockwise
    for (const HashRing::Token& t : ring.tokens) put(angle(t.at), r_out, t.owner + std::to_string(++seen[t.owner]));
    for (std::size_t i = 0; i < keys.size(); ++i) put(angle(h64(keys[i])), r_in, std::string(1, letter(i)));
    put(0, 0, "+");
    for (const std::string& line : grid) print("    {}", rstrip(line));
}

Owners owner_table(const Placement& scheme) {
    Owners out;
    for (const std::string& k : KEYS) out[k] = scheme.lookup(k);
    return out;
}

void print_tokens(const HashRing& ring) {
    std::vector<std::string> parts;
    for (const HashRing::Token& t : ring.tokens) parts.push_back(f("{}@{:5.1f}", t.owner, angle(t.at)));
    print("  tokens clockwise: {}", join(parts, "  "));
}

/// One line per key; keys whose owner differs from `before` are marked.
void print_keys(const Owners& owners, const Owners& before) {
    std::size_t i = 0;
    for (const auto& [key, owner] : owners) {
        const std::string mark = before.at(key) != owner ? "   <- moved from " + before.at(key) : "";
        print("    ({}) {:<8} at {:5.1f} deg -> node {}{}", letter(i++), key, angle(h64(key)), owner, mark);
    }
}

void step(int n, const std::string& title) {
    const std::string line = repeat("=", 78);
    print("\n{}\nStep {}. {}\n{}", line, n, title, line);
}

/// The new owner of every key that moved.
Names moved_to(const Owners& before, const Owners& after) {
    Names out;
    for (const auto& [key, owner] : after)
        if (before.at(key) != owner) out.push_back(owner);
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    Args args(argc, argv, "Walk through a consistent-hash ring: tokens, keys, a join, a leave.");
    if (args.flag("--no-pause", "do not wait for Enter between steps")) no_pause();
    args.done();

    HashRing ring({"A", "B", "C"}, VNODES);
    step(1, f("Three nodes, {} virtual nodes (tokens) each, hashed onto a 0-360 deg circle", VNODES));
    print("  token position = blake2b(node + '#vn' + i) scaled to degrees");
    print_tokens(ring);
    draw_ring(ring, {});
    wait_for_enter();

    step(2, "Place the keys: hash each key, walk clockwise to the next token");
    Owners before = owner_table(ring);
    draw_ring(ring, KEYS);
    print_keys(before, before);
    Dict<std::string, i64> counts = {{"A", 0}, {"B", 0}, {"C", 0}};
    for (const auto& [key, owner] : before) ++counts[owner];
    print("  keys per node: {}  (only {} tokens each: lumpy; more vnodes -> even)", counts, VNODES);
    wait_for_enter();

    step(3, "Node D joins: it inserts its tokens and takes the arcs just before them");
    ring.add("D");
    print_tokens(ring);
    Owners after = owner_table(ring);
    draw_ring(ring, KEYS);
    print_keys(after, before);
    print("  {} of {} keys moved, every one of them TO D (ideal share 1/4 = {:.1f} keys)",
          moved_to(before, after).size(), KEYS.size(), KEYS.size() / 4.0);
    wait_for_enter();

    step(4, "The same join under mod-N: owner = hash(key) mod N, N goes 3 -> 4");
    const ModN three({"A", "B", "C"}), four({"A", "B", "C", "D"});
    for (const std::string& k : KEYS)
        print("    {:<8} h mod 3 = {} -> {}   h mod 4 = {} -> {}{}", k, h64(k) % 3, three.lookup(k), h64(k) % 4,
              four.lookup(k), three.lookup(k) != four.lookup(k) ? "   <- moved" : "");
    const Names users = numbered("user:", 10000);
    const auto moved =
        std::ranges::count_if(users, [&](const std::string& k) { return three.lookup(k) != four.lookup(k); });
    print(
        "  {} of {} moved here; over 10,000 keys {:.1%} moved (theory 3/4 = 75%), "
        "and most moves are between OLD nodes: pure waste",
        moved_to(owner_table(three), owner_table(four)).size(), KEYS.size(), static_cast<double>(moved) / 10000);
    wait_for_enter();

    step(5, "Node B leaves: its tokens disappear, each of its keys goes to the next token");
    before = owner_table(ring);
    ring.remove("B");
    print_tokens(ring);
    after = owner_table(ring);
    draw_ring(ring, KEYS);
    print_keys(after, before);
    const Names receivers = moved_to(before, after);
    const std::set<std::string> distinct(receivers.begin(), receivers.end());
    print(
        "  {} keys moved, all of them B's, to {}. "
        "With only {} tokens per node a leaving node can dump ALL its load on one neighbour.",
        receivers.size(), Names(distinct.begin(), distinct.end()), VNODES);
    for (const int v : {2, 100}) {
        HashRing big(numbered("n", 10), v);
        Names orphans;  // the keys that n3 owned
        for (const std::string& k : users)
            if (big.lookup(k) == "n3") orphans.push_back(k);
        big.remove("n3");
        const std::vector<i64> got = loads(big, orphans).values();
        print("    10 nodes, vnodes={:<3}: n3's {:,} keys go to {} nodes; the biggest receiver gets {:.0%} of them", v,
              orphans.size(), got.size(), std::ranges::max(got) / static_cast<double>(orphans.size()));
    }
    wait_for_enter();

    step(6, "Why virtual nodes: share of the circle per node (4 nodes, averaged over 50 rings)");
    for (const int v : {1, 8, 64, 512}) {
        double squares = 0, worst = 0;
        const int rings = 50;
        for (int s = 0; s < rings; ++s) {
            Names nodes;
            for (const char* x : {"A", "C", "D", "E"}) nodes.push_back(f("r{}-{}", s, x));
            const std::vector<double> share = HashRing(nodes, v).ownership().values();
            for (const double x : share) squares += (x - 0.25) * (x - 0.25);
            worst += imbalance(share);
        }
        print("    vnodes={:<4} std/mean = {:.3f} (theory sqrt(3/(4v+1)) = {:.3f}), average max/mean = {:.2f}", v,
              std::sqrt(squares / (4 * rings)) / 0.25, ring_share_cv_theory(4, v), worst / rings);
    }
    print("  8x more tokens per step cuts the spread by sqrt(8) = 2.8x per step");
}
