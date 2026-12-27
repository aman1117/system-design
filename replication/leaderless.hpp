#pragma once
/// @file
/// Leaderless replication, Dynamo style: N/R/W quorums, vector-clock siblings, sloppy quorums with
/// hinted handoff, read repair, Merkle anti-entropy, and PBS staleness, over a simulated network.
///
/// There is no leader. A key lives on the first N distinct nodes clockwise from hash(key) on a ring
/// (its "home" or preference list). A put is sent to all N and succeeds when W of them ack; a get is
/// sent to all N and returns when R of them reply. If R + W > N every read quorum overlaps every
/// write quorum, so (without failures and concurrent writes) a read sees the latest acknowledged
/// write. Messages take random latencies, nodes go down and come back, and nothing sleeps (sim.hpp).
///
///   Cluster         nodes on a ring with virtual nodes; put() and get() with per-call R, W, sloppy
///   Version         (value, vector clock); concurrent versions are kept side by side (siblings) and
///                   the client merges them on its next write (Dynamo's shopping cart)
///   sloppy quorum   if a home node is down, the write goes to the next healthy node on the ring with
///                   a hint "this belongs to X"; a background task hands it off when X is back
///   read repair     after a get, replicas that returned an older version are sent the newest
///   anti_entropy()  two replicas compare Merkle trees (merkle.hpp) and exchange only the keys that
///                   differ
///   pbs_consistency probabilistically bounded staleness (Bailis et al. 2012): the probability that
///                   a read t ms after a write commits sees it, by Monte Carlo (WARS model)
///
///     ./run replication/leaderless

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/stats.hpp"
#include "replication/clocks.hpp"
#include "replication/merkle.hpp"
#include "replication/sim.hpp"

namespace replication {

using namespace lab;

/// How long one message takes (ms).
using Latency = std::function<double(Random&)>;

inline Latency exp_latency(double mean_ms = 1.0) {
    return [=](Random& rng) { return rng.expovariate(1.0 / mean_ms); };
}
/// Heavy tail: most messages are fast, a few are very slow (GC pauses, queues).
inline Latency pareto_latency(double scale_ms = 0.5, double alpha = 1.5) {
    return [=](Random& rng) { return scale_ms * rng.paretovariate(alpha); };
}

// ---------------------------------------------------------------- versions and siblings

/// What a key holds: a shopping cart, that is, a list of items (one word or number: a list of one).
using Value = std::vector<std::string>;

struct Version {
    Value value;
    VectorClock vc;

    bool operator==(const Version&) const = default;
    bool operator<(const Version& o) const { return std::tie(value, vc) < std::tie(o.value, o.vc); }
};
/// ['book', 'pen']@{C:1,D:1}
inline std::string repr(const Version& v) {
    std::string clock;
    for (const auto& [node, n] : v.vc) clock += (clock.empty() ? "" : ",") + node + ":" + std::to_string(n);
    return repr(v.value) + "@{" + clock + "}";
}
using Versions = std::vector<Version>;

/// The sibling set of two replicas' answers (or of a replica and a client's write): every version of
/// a or b except those that happened before another one (vc_compare), each once, and sorted, so that
/// all replicas agree. Concurrent writes must both survive. The result does not depend on the order
/// of the arguments, and merging the same versions again changes nothing.
/// README section 10; graded by check sections 6-7 (siblings, read repair, version vectors).
inline Versions merge_versions(const Versions& a, const Versions& b) {
    Versions all = a;
    all.insert(all.end(), b.begin(), b.end());
    std::set<Version> keep;
    for (const Version& v : all) {
        const auto replaces_v = [&](const Version& o) { return vc_compare(v.vc, o.vc) == Order::Before; };
        if (std::none_of(all.begin(), all.end(), replaces_v)) keep.insert(v);
    }
    return {keep.begin(), keep.end()};
}
/// Is every one of `versions` equal to, or older than, one in `have`?
inline bool covers(const Versions& have, const Versions& versions) {
    return std::all_of(versions.begin(), versions.end(), [&](const Version& v) {
        return std::any_of(have.begin(), have.end(), [&](const Version& h) {
            const Order o = vc_compare(v.vc, h.vc);
            return o == Order::Before || o == Order::Equal;
        });
    });
}
/// Everything a client has seen: pass it to put(), and the write replaces all these versions.
inline VectorClock context_of(const Versions& versions) {
    VectorClock seen;
    for (const Version& v : versions) seen = vc_merge(seen, v.vc);
    return seen;
}
inline bool holds(const Versions& versions, const Value& value) {
    return std::any_of(versions.begin(), versions.end(), [&](const Version& v) { return v.value == value; });
}
/// How a cart client resolves siblings: all items of all of them, sorted, each once.
inline Value union_of(const Versions& versions) {
    std::set<std::string> items;
    for (const Version& v : versions) items.insert(v.value.begin(), v.value.end());
    return {items.begin(), items.end()};
}

// ---------------------------------------------------------------- the cluster

struct Node {
    struct Hint {
        Node* belongs_to;
        std::string key;
        bool operator==(const Hint&) const = default;
    };

    std::string name;
    bool up = true;
    std::map<std::string, Versions> data = {};  ///< key -> siblings
    std::vector<Hint> hints = {};               ///< keys held on behalf of a node that was down

    Versions read(const std::string& key) const {
        const auto it = data.find(key);
        return it == data.end() ? Versions{} : it->second;
    }
    void store(const std::string& key, const Versions& versions) { data[key] = merge_versions(read(key), versions); }
    void add_hint(const Hint& hint) {
        if (std::find(hints.begin(), hints.end(), hint) == hints.end()) hints.push_back(hint);
    }
    bool has_hint_for(const std::string& key) const {
        return std::any_of(hints.begin(), hints.end(), [&](const Hint& h) { return h.key == key; });
    }
};
inline std::string repr(const Node* n) { return n->name; }

struct ClusterOptions {
    int n_nodes = 5;
    int N = 3, R = 2, W = 2;
    int seed = 0;
    Latency latency = exp_latency(1.0);
    int vnodes = 16;
    bool sloppy = true, read_repair = true;
    double handoff_every_ms = 50;
    std::function<void(double now, const std::string& message)> trace = {};
};
struct PutOptions {
    VectorClock context = {};   ///< what the client has read; empty = a blind write
    std::optional<int> W = {};  ///< default: the cluster's
    std::optional<bool> sloppy = {};
    double timeout_ms = 100;
};
struct GetOptions {
    std::optional<int> R = {};
    std::optional<bool> sloppy = {};
    double timeout_ms = 100;
};
struct PutResult {
    bool ok;
    Version version;
};
struct GetResult {
    bool ok;
    Versions versions;  ///< more than one: concurrent siblings
};

/// A Dynamo-style store. The client talks to a stateless front end (the "coordinator") that fans
/// requests out to the replicas; every message to and from a replica takes latency(rng) ms. The
/// coordinator's failure detector is perfect here: it knows which nodes are up.
class Cluster {
  public:
    std::vector<Node> nodes;
    Sim sim;
    int messages = 0;

    explicit Cluster(ClusterOptions options = {}) : options_(std::move(options)), rng_(options_.seed) {
        for (int i = 0; i < options_.n_nodes; ++i) {
            const bool letters = options_.n_nodes <= 26;
            nodes.push_back({letters ? std::string(1, static_cast<char>('A' + i)) : "n" + std::to_string(i)});
        }
        for (Node& n : nodes)
            for (int v = 0; v < options_.vnodes; ++v) ring_[h64(n.name + "#" + std::to_string(v))] = &n;
        sim.after(options_.handoff_every_ms, [this] { hand_off(); });
    }
    Cluster(const Cluster&) = delete;  // the ring points into `nodes`
    Cluster& operator=(const Cluster&) = delete;

    // ---- placement

    /// All distinct nodes, clockwise from hash(key).
    std::vector<Node*> ring_walk(const std::string& key) const {
        std::vector<Node*> order;
        auto at = ring_.lower_bound(h64(key));
        for (std::size_t i = 0; i < ring_.size(); ++i, ++at) {
            if (at == ring_.end()) at = ring_.begin();
            if (std::find(order.begin(), order.end(), at->second) == order.end()) order.push_back(at->second);
        }
        return order;
    }
    /// The first N of them.
    std::vector<Node*> home(const std::string& key) const {
        std::vector<Node*> order = ring_walk(key);
        order.resize(std::min(order.size(), static_cast<std::size_t>(options_.N)));
        return order;
    }
    bool is_home(const Node& n, const std::string& key) const {
        const std::vector<Node*> h = home(key);
        return std::find(h.begin(), h.end(), &n) != h.end();
    }
    struct Target {
        Node* node;
        Node* hint_for;  ///< the home node it stands in for; null for a home node itself
    };
    /// Where to send a request: the home nodes. With a sloppy quorum, a home node that is down is
    /// replaced by the next healthy node beyond the home set.
    std::vector<Target> targets(const std::string& key, bool sloppy) const {
        const std::vector<Node*> order = ring_walk(key);
        std::vector<Target> out;
        std::size_t spare = static_cast<std::size_t>(options_.N);
        for (std::size_t i = 0; i < std::min(order.size(), static_cast<std::size_t>(options_.N)); ++i) {
            if (order[i]->up || !sloppy) {
                out.push_back({order[i], nullptr});
                continue;
            }
            while (spare < order.size() && !order[spare]->up) ++spare;
            if (spare < order.size()) out.push_back({order[spare++], order[i]});
        }
        return out;
    }
    Node& node(const std::string& name) {
        for (Node& n : nodes)
            if (n.name == name) return n;
        throw std::out_of_range("no node " + name);
    }

    // ---- put

    /// Send the write to every target and wait for W acks; the other messages stay in flight and land
    /// later. The coordinating node increments its own entry in the context's vector clock.
    PutResult put(const std::string& key, const Value& value, const PutOptions& o = {}) {
        const int W = o.W.value_or(options_.W);
        const std::vector<Node*> homes = home(key);
        const auto healthy = std::find_if(homes.begin(), homes.end(), [](const Node* n) { return n->up; });
        const std::string& actor = (healthy == homes.end() ? homes.front() : *healthy)->name;
        Version version{value, o.context};
        i64& counter = counters_[actor];
        counter = std::max(counter, version.vc[actor]) + 1;
        version.vc[actor] = counter;

        const auto acks = std::make_shared<int>(0);  // shared with messages that arrive after we return
        for (const Target& t : targets(key, o.sloppy.value_or(options_.sloppy))) {
            const std::string note = t.hint_for ? " (hint: for " + t.hint_for->name + ")" : "";
            log("coordinator -> {}: store {}={}{}", t.node->name, key, version, note);
            send(t.node, "store " + key, [=, this] {
                t.node->store(key, {version});
                if (t.hint_for) t.node->add_hint({t.hint_for, key});
                send(nullptr, "ack", [=, this] {
                    ++*acks;
                    log("{} -> coordinator: ack {} ({} so far, W={})", t.node->name, key, *acks, W);
                });
            });
        }
        const bool ok = sim.run_until([&] { return *acks >= W; }, o.timeout_ms);
        log("put {}={}: {} with {} ack(s), W={}", key, value, ok ? "OK" : "FAILED", *acks, W);
        return {ok, version};
    }

    // ---- get

    /// Ask every target and return the merged versions of the first R replies.
    GetResult get(const std::string& key, const GetOptions& o = {}) {
        const auto read = std::make_shared<Read>();
        read->key = key;
        read->need = static_cast<std::size_t>(o.R.value_or(options_.R));
        for (const Target& t : targets(key, o.sloppy.value_or(options_.sloppy))) {
            log("coordinator -> {}: read {}", t.node->name, key);
            send(t.node, "read " + key, [=, this] {
                const Versions found = t.node->read(key);
                send(nullptr, "reply", [=, this] { on_read_reply(*read, t.node, found); });
            });
        }
        const bool ok = sim.run_until([&] { return read->done; }, o.timeout_ms);
        log("get {}: {} -> {}", key, ok ? "OK" : "FAILED", read->result);
        return {ok, read->result};
    }

    // ---- anti-entropy

    /// Compare Merkle trees over the keys that both nodes are home replicas for, and exchange only
    /// the keys that differ.
    Diff anti_entropy(Node& a, Node& b, int depth = 8) {
        const auto shared = [&](const Node& n) {
            Table out;
            for (const auto& [key, versions] : n.data)
                if (is_home(a, key) && is_home(b, key)) out[key] = repr(versions);
            return out;
        };
        const Diff d = diff(MerkleTree(shared(a), depth), MerkleTree(shared(b), depth));
        for (const std::string& key : d.keys) a.data[key] = b.data[key] = merge_versions(a.read(key), b.read(key));
        return d;
    }

  private:
    struct Reply {
        Node* node;
        Versions versions;
    };
    struct Read {
        std::string key;
        std::size_t need = 0;
        std::vector<Reply> replies;
        bool done = false;  ///< the client has its answer
        Versions result;
    };

    template <class... A>
    void log(std::string_view spec, const A&... a) {
        if (options_.trace) options_.trace(sim.now, f(spec, a...));
    }
    /// One message to replica `to`, which loses it if it is down when the message arrives. A null `to`
    /// is the coordinator, which is always up.
    void send(Node* to, const std::string& label, Sim::Action deliver) {
        ++messages;
        sim.after(options_.latency(rng_), [=, this, deliver = std::move(deliver)] {
            if (to && !to->up) log("{} -> {}: DROPPED (node down)", label, to->name);
            else deliver();
        });
    }

    /// Merge the replies so far and send the newest version to every replica that had an older one.
    /// This also runs for replies that arrive after the client has its answer.
    void on_read_reply(Read& r, Node* node, const Versions& versions) {
        r.replies.push_back({node, versions});
        log("{} -> coordinator: {} = {}", node->name, r.key, versions.empty() ? "not found" : repr(versions));
        if (r.replies.size() < r.need) return;
        r.done = true;
        for (const Reply& reply : r.replies) r.result = merge_versions(r.result, reply.versions);
        if (!options_.read_repair) return;
        for (Reply& reply : r.replies) {
            if (covers(reply.versions, r.result)) continue;
            log("coordinator -> {}: READ REPAIR {}={}", reply.node->name, r.key, r.result);
            reply.versions = r.result;
            const Reply repair = reply;
            send(repair.node, "repair " + r.key, [repair, key = r.key] { repair.node->store(key, repair.versions); });
        }
    }

    /// Every node checks its hints: deliver those whose owner is back, and drop a hinted copy once the
    /// owner has acknowledged it.
    void hand_off() {
        for (Node& holder : nodes) {
            if (!holder.up) continue;
            for (const Node::Hint& hint : holder.hints) {
                if (!hint.belongs_to->up) continue;
                const Versions copy = holder.read(hint.key);
                log("{} -> {}: HINTED HANDOFF {}={}", holder.name, hint.belongs_to->name, hint.key, copy);
                send(hint.belongs_to, "handoff " + hint.key, [this, hint, copy, from = &holder] {
                    hint.belongs_to->store(hint.key, copy);
                    send(from, "handoff ack", [=, this] { drop_hint(*from, hint); });
                });
            }
        }
        sim.after(options_.handoff_every_ms, [this] { hand_off(); });
    }
    void drop_hint(Node& holder, const Node::Hint& hint) {
        const auto it = std::find(holder.hints.begin(), holder.hints.end(), hint);
        if (it == holder.hints.end()) return;
        holder.hints.erase(it);
        if (!is_home(holder, hint.key) && !holder.has_hint_for(hint.key)) holder.data.erase(hint.key);
        log("{0} -> {1}: handoff ack {2}; {1} drops its hinted copy", hint.belongs_to->name, holder.name, hint.key);
    }

    ClusterOptions options_;
    Random rng_;
    std::map<u64, Node*> ring_;            // position -> owner: a circle, cut open at 0
    std::map<std::string, i64> counters_;  // per node: how many writes it has coordinated
};

// ---------------------------------------------------------------- PBS: how stale, how often

/// Probability that a read issued t_ms after a write committed returns it (the WARS model of Bailis
/// et al.): the write reaches replica i after W_i and its ack returns after A_i; the write commits at
/// the W-th smallest W_i + A_i. The read reaches replica j after R_j and its reply returns after S_j;
/// the coordinator uses the first R replies. The read is consistent if any of those R replicas had
/// the write when it served the read. propagate = false: replicas outside the first W never get the
/// write (no anti-entropy).
inline double pbs_consistency(int N, int R, int W, double t_ms, int trials, int seed,
                              const Latency& latency = exp_latency(1.0), bool propagate = true) {
    Random rng(seed);
    const auto draw = [&] {
        std::vector<double> v(static_cast<std::size_t>(N));
        for (double& x : v) x = latency(rng);
        return v;
    };
    const auto by_round_trip = [](const std::vector<double>& there, const std::vector<double>& back) {
        std::vector<std::size_t> replicas(there.size());  // the fastest first
        std::iota(replicas.begin(), replicas.end(), std::size_t{0});
        const auto faster = [&](std::size_t i, std::size_t j) { return there[i] + back[i] < there[j] + back[j]; };
        std::stable_sort(replicas.begin(), replicas.end(), faster);
        return replicas;
    };
    int good = 0;
    for (int trial = 0; trial < trials; ++trial) {
        const std::vector<double> w = draw(), a = draw();
        const std::vector<std::size_t> writes = by_round_trip(w, a);
        const std::size_t last_ack = writes[W - 1];
        const double start = w[last_ack] + a[last_ack] + t_ms;
        std::vector<bool> gets_it(static_cast<std::size_t>(N), propagate);
        for (int i = 0; i < W; ++i) gets_it[writes[i]] = true;
        const std::vector<double> r = draw(), s = draw();
        const std::vector<std::size_t> reads = by_round_trip(r, s);
        const auto sees_write = [&](std::size_t j) { return gets_it[j] && start + r[j] >= w[j]; };
        good += std::any_of(reads.begin(), reads.begin() + R, sees_write);
    }
    return static_cast<double>(good) / trials;
}

/// If only the W acked replicas ever hold the write, a uniformly random read quorum misses all of
/// them with probability C(N-W, R) / C(N, R).
inline double pbs_no_propagation_closed_form(int N, int R, int W) { return 1.0 - choose(N - W, R) / choose(N, R); }

/// The same probability as pbs_consistency, measured on the real Cluster: put, wait t_ms, get, check.
inline double cluster_consistency(int N, int R, int W, double t_ms, int trials, int seed,
                                  const Latency& latency = exp_latency(1.0)) {
    Cluster c({.n_nodes = N, .N = N, .R = R, .W = W, .seed = seed, .latency = latency, .read_repair = false});
    int good = 0;
    for (int i = 0; i < trials; ++i) {
        const std::string key = "k" + std::to_string(i);
        const Value value = {std::to_string(i)};
        c.put(key, value);
        c.sim.run_for(t_ms);
        good += holds(c.get(key).versions, value);
        c.sim.run_for(50.0);
    }
    return static_cast<double>(good) / trials;
}

// ---------------------------------------------------------------- availability

/// Share of writes that can reach W replicas when each node is independently down with probability
/// p_down. Strict: W of the N home nodes must be up. Sloppy: any W healthy nodes clockwise (Dynamo's
/// "always writeable").
inline double write_availability(int n_nodes, int N, int W, double p_down, int trials, int seed, bool sloppy) {
    Cluster c({.n_nodes = n_nodes, .N = N, .seed = seed});
    Random rng(seed);
    int ok = 0;
    for (int i = 0; i < trials; ++i) {
        for (Node& n : c.nodes) n.up = rng.random() >= p_down;
        const auto targets = c.targets("key" + std::to_string(i), sloppy);
        ok += std::count_if(targets.begin(), targets.end(), [](const Cluster::Target& t) { return t.node->up; }) >= W;
    }
    return static_cast<double>(ok) / trials;
}
/// P(at least W of N independent nodes are up): the upper tail of a binomial distribution.
inline double strict_availability_closed_form(int N, int W, double p_down) {
    double p = 0;
    for (int up = W; up <= N; ++up) p += choose(N, up) * std::pow(1 - p_down, up) * std::pow(p_down, N - up);
    return p;
}

}  // namespace replication
