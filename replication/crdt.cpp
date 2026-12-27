/// Replicas that edit offline and then merge: a set, a counter, a register and a text (crdt.hpp), and
/// how fast gossip spreads such a state to 1,000 replicas.
///
///     ./run replication/crdt
#include "replication/crdt.hpp"

using namespace replication;

int main() {
    print("Two replicas edit offline, then merge.\n");
    ORSet a = ORSet().add("milk", {"A", 1}).add("eggs", {"A", 2});
    ORSet b = a;
    a = a.remove("eggs");         // A removes the eggs it has seen
    b = b.add("eggs", {"B", 1});  // B concurrently adds eggs again
    print("  OR-Set   A: {}  B: {}  merged: {} (add wins)", a.values(), b.values(), a.merge(b).values());

    const PNCounter ca = PNCounter().increment("A", 5), cb = PNCounter().increment("B", 3).decrement("B", 1);
    print("  PNCounter A: {}  B: {}  merged: {}", ca.value(), cb.value(), ca.merge(cb).value());

    const MVRegister both = MVRegister().assign("A", "blue").merge(MVRegister().assign("B", "green"));
    print("  MVRegister merged siblings: {}  after a write that saw both: {}", both.values(),
          both.assign("A", "teal").values());

    print("\nCollaborative text with RGA: three replicas type concurrently into 'cat'.");
    const std::vector<std::string> names = {"A", "B", "C"};
    std::map<std::string, RGA> replicas;
    for (const std::string& r : names) replicas.emplace(r, RGA(r));
    const auto texts = [&] {
        std::map<std::string, std::string> out;
        for (const auto& [name, r] : replicas) out[name] = r.text();
        return out;
    };
    for (const char ch : std::string("cat")) {
        const RGA::Op op = replicas.at("A").insert(static_cast<i64>(replicas.at("A").text().size()), ch);
        replicas.at("B").apply(op);
        replicas.at("C").apply(op);
    }
    const std::vector<RGA::Op> edits = {replicas.at("A").insert(0, '!'), replicas.at("B").insert(3, 's'),
                                        replicas.at("C").remove(0), replicas.at("C").insert(0, 'b')};
    print("  before sync: {}", texts());
    Random rng(3);
    for (const std::string& r : names) {
        std::vector<RGA::Op> arriving = edits;
        arriving.insert(arriving.end(), edits.begin(), edits.end());  // duplicates on purpose
        rng.shuffle(arriving);
        for (const RGA::Op& op : arriving) replicas.at(r).apply(op);
    }
    print("  after sync (random order, duplicates): {}", texts());

    print("\nPush gossip of a grow-only set over 1,000 replicas:");
    for (const int fanout : {1, 2, 3, 5})
        print("  fanout {}: all replicas converged after {} rounds", fanout, gossip_rounds(1000, fanout, 1));
}
