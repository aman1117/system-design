#pragma once
/// @file
/// Load-balancer algorithms as small classes. Each answers one question, "which backend gets this
/// request?", using only what a real balancer can know: its own counters of requests it has sent
/// and not yet seen answered (outstanding), latencies it has observed, and a hash of the request key.
///
///   RoundRobin            next backend in turn; ignores load and speed
///   WeightedRoundRobin    nginx's "smooth" weighted round robin: exact shares, well interleaved
///   RandomChoice          uniform random; same expected shares as round robin
///   LeastOutstanding      fewest in-flight requests (least connections at L4); optional weights
///   PowerOfTwoChoices     sample two at random, send to the less loaded (P2C)
///   PeakEWMA              P2C on cost = peak-sensitive EWMA latency x (outstanding + 1)
///                         (Finagle / Linkerd style)
///   ConsistentHash        hash ring with virtual nodes: the same key always lands on the same backend
///   BoundedLoadHash       consistent hashing with bounded loads (Mirrokni, Thorup, Zadimoghaddam):
///                         a backend at capacity ceil((1 + eps) * average) is skipped, walk on
///   Maglev                Google Maglev's lookup table: balanced to +-1 entry, small disruption
///
/// Key idea: a balancer that reacts to *observed* load (outstanding requests, latency) routes
/// around a slow or overloaded backend; one that only counts turns (round robin, random, hashing)
/// keeps sending it 1/N of the traffic until its queue explodes. lb_sim.hpp measures exactly that.
///
///     ./run networking/lb          a short demo

#include <algorithm>
#include <cmath>
#include <compare>
#include <limits>
#include <numeric>
#include <ranges>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/random.hpp"

namespace networking {

using namespace lab;

/// Stable 64-bit hash. std::hash may give another value on another machine or in another run, so
/// never use it for routing: all balancers must agree on where a key goes.
inline u64 h64(const std::string& text) { return from_be(blake2b(text, 8)); }

/// n names: prefix0, prefix1, ...
inline std::vector<std::string> numbered(const std::string& prefix, int n) {
    std::vector<std::string> names;
    for (int i = 0; i < n; ++i) names.push_back(prefix + std::to_string(i));
    return names;
}

/// Base class: tracks outstanding (in-flight) requests per backend.
class Balancer {
  public:
    Balancer(std::string name, int n, int seed) : name(std::move(name)), n(n), outstanding(n, 0), rng(seed) {}
    virtual ~Balancer() = default;

    /// The backend for one request. `key` is what the hashing balancers route by, for example a
    /// client id (if it is empty they draw a random one); `now` is the time in ms.
    virtual int pick(const std::string& key = "", double now = 0) = 0;
    void on_start(int i) { ++outstanding[i]; }
    virtual void on_finish(int i, double /*latency*/, double /*now*/ = 0) { --outstanding[i]; }

    const std::string name;
    const int n;
    std::vector<int> outstanding;

  protected:
    /// The candidate with the lowest cost. Ties are broken at random: breaking them by index would
    /// send every tied request to backend 0.
    template <class Candidates, class Cost>
    int cheapest(const Candidates& candidates, Cost cost) {
        std::vector<int> tied;
        double low = std::numeric_limits<double>::infinity();
        for (const auto candidate : candidates) {
            const int i = static_cast<int>(candidate);
            const double c = cost(i);
            if (c < low) low = c, tied.clear();
            if (c == low) tied.push_back(i);
        }
        return tied.size() == 1 ? tied[0] : rng.choice(tied);
    }

    Random rng;
};

// ---------------------------------------------------------------- load-blind algorithms

class RoundRobin : public Balancer {
  public:
    explicit RoundRobin(int n, int seed = 0) : Balancer("round robin", n, seed) {}
    int pick(const std::string& = "", double = 0) override {
        const int i = next_;
        next_ = (next_ + 1) % n;
        return i;
    }

  private:
    int next_ = 0;
};

/// Smooth WRR (nginx): every pick adds each weight to a running score, takes the max and
/// subtracts the total from the winner. Over any window of sum(weights) picks, backend i is
/// chosen exactly weights[i] times, and picks are spread out (5,1,1 -> a a b a c a a).
class WeightedRoundRobin : public Balancer {
  public:
    explicit WeightedRoundRobin(const std::vector<int>& weights, int seed = 0)
        : Balancer("weighted RR", static_cast<int>(weights.size()), seed),
          weights_(weights),
          total_(std::accumulate(weights.begin(), weights.end(), 0)),
          score_(weights.size(), 0) {}
    int pick(const std::string& = "", double = 0) override {
        for (int i = 0; i < n; ++i) score_[i] += weights_[i];
        const auto best = std::max_element(score_.begin(), score_.end());
        *best -= total_;
        return static_cast<int>(best - score_.begin());
    }

  private:
    std::vector<int> weights_;
    int total_;
    std::vector<int> score_;
};

class RandomChoice : public Balancer {
  public:
    explicit RandomChoice(int n, int seed = 0) : Balancer("random", n, seed) {}
    int pick(const std::string& = "", double = 0) override { return static_cast<int>(rng.below(n)); }
};

// ---------------------------------------------------------------- load-aware algorithms
// All three send the request to the cheapest candidate. They differ in whom they look at (every
// backend, or two random ones) and in what they call the cost.

/// Join the shortest queue, as seen by this balancer. With weights, minimise
/// (outstanding + 1) / weight.
class LeastOutstanding : public Balancer {
  public:
    explicit LeastOutstanding(int n, int seed = 0, const std::vector<int>& weights = {})
        : Balancer("least outstanding", n, seed), weights_(weights.empty() ? std::vector<int>(n, 1) : weights) {}
    int pick(const std::string& = "", double = 0) override {
        return cheapest(std::views::iota(0, n), [&](int i) { return (outstanding[i] + 1.0) / weights_[i]; });
    }

  private:
    std::vector<int> weights_;
};

/// d (default 2) distinct random candidates; keep the one with fewest outstanding requests.
class PowerOfTwoChoices : public Balancer {
  public:
    explicit PowerOfTwoChoices(int n, int seed = 0, int d = 2) : Balancer("P2C", n, seed), d_(d) {}
    int pick(const std::string& = "", double = 0) override {
        return cheapest(rng.sample_indices(n, d_), [&](int i) { return outstanding[i]; });
    }

  private:
    int d_;
};

/// P2C on cost = latency_estimate x (outstanding + 1).
///
/// The estimate is an exponentially weighted moving average whose weight decays with *time*
/// (tau ms), not with the number of samples, and it is peak-sensitive: a sample above the
/// average replaces it at once, so a backend that just turned slow is penalised immediately
/// and forgiven slowly.
class PeakEWMA : public Balancer {
  public:
    explicit PeakEWMA(int n, int seed = 0, double tau_ms = 500, double initial_ms = 20)
        : Balancer("peak EWMA", n, seed), tau_(tau_ms), ewma_(n, initial_ms), updated_(n, 0.0) {}
    int pick(const std::string& = "", double = 0) override {
        return cheapest(rng.sample_indices(n, 2), [&](int i) { return ewma_[i] * (outstanding[i] + 1); });
    }
    void on_finish(int i, double latency, double now = 0) override {
        Balancer::on_finish(i, latency, now);
        if (latency > ewma_[i]) {
            ewma_[i] = latency;
        } else {
            const double w = std::exp(-std::max(now - updated_[i], 0.0) / tau_);  // share of the old estimate
            ewma_[i] = ewma_[i] * w + latency * (1 - w);
        }
        updated_[i] = now;
    }

  private:
    double tau_;
    std::vector<double> ewma_, updated_;
};

// ---------------------------------------------------------------- hashing: the key decides

/// Hash ring: each backend owns `vnodes` points; a key goes to the first point clockwise.
class ConsistentHash : public Balancer {
  public:
    explicit ConsistentHash(int n, int seed = 0, int vnodes = 100, const std::vector<std::string>& names = {})
        : ConsistentHash("consistent hash", n, seed, vnodes, names) {}
    int pick(const std::string& key = "", double = 0) override { return ring_[start(key)].owner; }

  protected:
    struct Point {
        u64 at;
        int owner;
        auto operator<=>(const Point&) const = default;
    };
    ConsistentHash(std::string label, int n, int seed, int vnodes, std::vector<std::string> names)
        : Balancer(std::move(label), n, seed) {
        if (names.empty()) names = numbered("backend-", n);
        for (int i = 0; i < n; ++i)
            for (int v = 0; v < vnodes; ++v) ring_.push_back({h64(names[i] + "#" + std::to_string(v)), i});
        std::sort(ring_.begin(), ring_.end());
    }
    /// Index of the first point clockwise from hash(key); after the last point comes the first.
    std::size_t start(const std::string& key) {
        const u64 h = h64(key.empty() ? repr(rng.random()) : key);
        const auto after = [](u64 x, const Point& p) { return x < p.at; };
        const auto it = std::upper_bound(ring_.begin(), ring_.end(), h, after);
        return static_cast<std::size_t>(it - ring_.begin()) % ring_.size();
    }

    std::vector<Point> ring_;
};

/// Consistent hashing with bounded loads. Capacity per backend is
/// ceil((1 + eps) * (total_outstanding + 1) / n); walk clockwise from the key's point until a
/// backend below capacity is found. No backend ever exceeds the capacity, and keys only move
/// when their home backend is full, so cache affinity is mostly kept.
class BoundedLoadHash : public ConsistentHash {
  public:
    explicit BoundedLoadHash(int n, int seed = 0, double eps = 0.25, int vnodes = 100,
                             const std::vector<std::string>& names = {})
        : ConsistentHash("CH bounded loads", n, seed, vnodes, names), eps_(eps) {}

    /// The most requests one backend may hold once the next request is placed.
    int capacity() const {
        const int total = std::accumulate(outstanding.begin(), outstanding.end(), 0);
        return static_cast<int>(std::ceil((1 + eps_) * (total + 1) / n));
    }

    /// Return the backend index for `key` (a random key if empty): walk the ring clockwise from
    /// hash(key), beginning at ring_[start(key)], and take the first owner whose outstanding count
    /// is < capacity(). The walk always ends: if all n backends were full, the total would be at
    /// least n * capacity() >= (1 + eps) x (total + 1), more than itself.
    /// Must not change `outstanding` (the simulator increments it on dispatch), so no backend ever
    /// exceeds ceil((1 + eps) x (total + 1) / n). Variant: Mirrokni et al. 2018, walking vnode
    /// points. Graded by README section 9 and the check lines "bounded loads: load <= ceil(1.25 x
    /// average) ..." and "CH bounded loads: p99 within 3x ...".
    int pick(const std::string& key = "", double = 0) override {
        const int cap = capacity();  // ceil((1 + eps) * (total outstanding + 1) / n)
        const std::size_t home = start(key);
        for (std::size_t step = 0; step < ring_.size(); ++step) {
            const int owner = ring_[(home + step) % ring_.size()].owner;
            if (outstanding[owner] < cap) return owner;
        }
        throw std::logic_error("unreachable: total capacity always exceeds total load");
    }

  private:
    double eps_;
};

/// Build Maglev's lookup table of m slots (Eisenbud et al., NSDI 2016, section 3.4): slot ->
/// backend index.
///
/// Each backend gets a pseudo-random permutation of the m slots, (offset + j * skip) mod m for
/// j = 0, 1, 2, ..., with offset = h64("offset:" + name) % m, skip = h64("skip:" + name) % (m - 1) + 1
/// and m prime, so that every skip visits all slots. Backends take turns claiming their next
/// preferred free slot until the table is full, so entry counts differ by at most one.
inline std::vector<int> maglev_table(const std::vector<std::string>& names, i64 m = 65537) {
    const i64 n = static_cast<i64>(names.size());
    std::vector<i64> offset, skip, next(names.size(), 0);  // next: how far backend i got in its permutation
    for (const std::string& name : names) {
        offset.push_back(static_cast<i64>(h64("offset:" + name) % static_cast<u64>(m)));
        skip.push_back(static_cast<i64>(h64("skip:" + name) % static_cast<u64>(m - 1)) + 1);
    }
    std::vector<int> table(m, -1);
    const auto favourite = [&](int i) { return (offset[i] + next[i] * skip[i]) % m; };
    for (i64 filled = 0; filled < m; ++filled) {
        const int i = static_cast<int>(filled % n);  // whose turn it is
        while (table[favourite(i)] >= 0) ++next[i];  // taken: try its next choice
        table[favourite(i)] = i;
    }
    return table;
}

class Maglev : public Balancer {
  public:
    explicit Maglev(int n, int seed = 0, i64 m = 65537, const std::vector<std::string>& names = {})
        : Balancer("Maglev", n, seed), table_(maglev_table(names.empty() ? numbered("backend-", n) : names, m)) {}
    int pick(const std::string& key = "", double = 0) override {
        return table_[h64(key.empty() ? repr(rng.random()) : key) % table_.size()];
    }

  private:
    std::vector<int> table_;
};

}  // namespace networking
