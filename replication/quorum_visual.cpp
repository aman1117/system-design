/// Step-by-step walkthrough of a Dynamo-style quorum, message by message: a write with W=2 while a
/// home node is down (sloppy quorum + hint), the hinted handoff when it comes back, a replica that
/// misses a write, and a read with R=2 that repairs it.
///
/// Every line is a real message in the simulated network of leaderless.hpp (times in ms), so what you
/// see is exactly what replication_check tests.
///
///     ./run replication/quorum_visual               press Enter between steps
///     ./run replication/quorum_visual --no-pause    print everything at once
#include "common/args.hpp"
#include "common/term.hpp"
#include "common/text.hpp"
#include "replication/leaderless.hpp"

using namespace replication;

const std::string KEY = "cart:alice";

void step(int n, const std::string& title) {
    const std::string rule = repeat("━", 78);
    print("\n{}\n Step {}. {}\n{}", rule, n, title, rule);
}

void table(Cluster& c) {
    const std::vector<Node*> home = c.home(KEY);
    print("  ┌──────┬──────┬──────────┬──────────────────────────────┬─────────────────┐");
    print("  │ node │ up?  │ role     │ data for cart:alice          │ hints held      │");
    print("  ├──────┼──────┼──────────┼──────────────────────────────┼─────────────────┤");
    for (const Node& n : c.nodes) {
        const auto rank = std::find(home.begin(), home.end(), &n) - home.begin();
        const std::string role = c.is_home(n, KEY) ? f("home #{}", rank + 1) : "-";
        std::vector<std::string> data, hints;
        for (const Version& v : n.read(KEY)) data.push_back(repr(v));
        for (const Node::Hint& h : n.hints) hints.push_back("for " + h.belongs_to->name);
        print("  │  {:<3} │ {:<4} │ {:<8} │ {:<28} │ {:<15} │", n.name, n.up ? "yes" : "DOWN", role,
              data.empty() ? "-" : join(data, ", "), hints.empty() ? "-" : join(hints, ", "));
    }
    print("  └──────┴──────┴──────────┴──────────────────────────────┴─────────────────┘");
}
void next() { pause("  [Enter] "); }

int main(int argc, char** argv) {
    Args args(argc, argv, "Walk through a Dynamo-style quorum, message by message.");
    if (args.flag("--no-pause", "print everything at once")) no_pause();
    args.done();

    Cluster c({.n_nodes = 5, .N = 3, .R = 2, .W = 2, .seed = 2, .trace = [](double now, const std::string& message) {
                   print("  t={:7.2f} ms  {}", now, message);
               }});
    const std::vector<Node*> home = c.home(KEY);
    Node &a = *home[0], &b = *home[1], &x = *home[2];

    step(1, "The ring: where does cart:alice live?");
    print("  5 nodes, 16 virtual nodes each. hash('{}') lands on the ring; walking", KEY);
    print("  clockwise, the first N=3 distinct nodes are its home: {}.", home);
    print("  Quorums: W=2 acks for a write, R=2 replies for a read, R + W = 4 > N = 3,");
    print("  so every read quorum overlaps every write quorum in at least one node.");
    print("  Full clockwise order: {}  (the nodes after the home set are the fallbacks)", c.ring_walk(KEY));
    table(c);
    next();

    step(2, f("Node {} crashes; a client writes ['book'] with W=2 (sloppy quorum)", x.name));
    x.up = false;
    print("  The coordinator knows {0} is down, so it sends {0}'s copy to the next", x.name);
    print("  healthy node clockwise, tagged with a hint. The write returns after 2 acks;");
    print("  the third message is still in flight when the client hears OK.\n");
    const Version v1 = c.put(KEY, {"book"}).version;
    c.sim.run_for(10.0);
    table(c);
    next();

    step(3, f("{} recovers: hinted handoff", x.name));
    x.up = true;
    print("  Every 50 ms each node checks its hints. The holder sends the data to {},", x.name);
    print("  waits for the ack, then deletes its own temporary copy.\n");
    c.sim.run_for(60.0);
    table(c);
    next();

    step(4, f("{} is down while the client adds a pen (strict quorum this time)", b.name));
    b.up = false;
    print("  W=2 is still reachable ({} and {}), so the write succeeds. No hint is", a.name, x.name);
    print("  kept (sloppy = false), so when {} comes back it is silently stale.\n", b.name);
    c.put(KEY, {"book", "pen"}, {.context = v1.vc, .sloppy = false});
    c.sim.run_for(10.0);
    b.up = true;
    table(c);
    next();

    step(5, "A read with R=2 and read repair");
    print("  The coordinator asks all 3 home nodes and answers after the first 2 replies.");
    print("  It merges what it got (newer vector clocks dominate older ones) and sends the");
    print("  newest version to any replica that replied with something older, even late.\n");
    const Versions got = c.get(KEY).versions;
    c.sim.run_for(10.0);
    print("\n  The client sees: {}", got);
    table(c);
    print("\n  {} messages in total. Every replica converged without a leader:", c.messages);
    print("  hinted handoff fixed the short outage, read repair fixed the missed write, and");
    print("  Merkle anti-entropy (merkle.hpp) would catch keys that nobody reads.");
}
