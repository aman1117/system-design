/// Correctness checks for everything in networking/: every algorithm is compared with a brute-force
/// reference, a closed-form formula or an invariant, over seeded random trials, and deliberately
/// bad designs must FAIL the same tests they are compared with (negative controls).
///
///   1. smooth weighted round robin: exact shares in every window; least-outstanding picks a minimum
///   2. balls into bins: P2C max load ~ ln ln n / ln 2, far below random's ~ ln n / ln ln n
///   3. consistent hashing: removal moves only the removed backend's keys; bounded loads never
///      exceed ceil((1 + eps) * average) (plain ring hashing does: control)
///   4. Maglev: entries per backend differ by at most 1; removing a backend disturbs few others
///   5. load-balancer simulation: Little's law holds exactly; load-aware algorithms keep p99 near
///      the healthy fleet's; NEGATIVE CONTROL: round robin with one slow backend blows up p99
///      and the slow backend's queue grows without bound; stale "least loaded" herds (control)
///   6. request timeline: RTT counts per protocol == the hand-derived values; slow-start rounds ==
///      a brute-force congestion-window simulation
///   7. head-of-line blocking: QUIC per-stream delivery is never later than TCP's, equal with no loss
///   8. CDN: TTL-cache hit ratio == lam*T/(1+lam*T); the origin shield caps origin fetches at one per
///      object per TTL
///   9. WebSocket fan-out: every online member gets every message exactly once; pub/sub copies ==
///      distinct servers == S(1-(1-p/S)^g); jittered reconnects cut the peak and the total attempts
///  10. real-time media: mesh/SFU/MCU and cascaded-SFU bandwidth == flow enumeration; simulcast
///      picks the best fitting layer (forwarding 720p to all overloads: control); jitter-buffer late
///      fraction == exp(-D/mean), adaptive beats fixed; delay-based congestion control keeps the
///      queue short (loss-based fills the buffer: control); TURN extra billed egress == a flow
///      enumeration with a relay inserted: (1 + (n - 1)) streams per relayed participant through a
///      third-party TURN, 0 when co-located with the SFU, 2 for P2P 1:1 (billing the internal
///      SFU<->relay legs: control)
///
///     ./run networking/networking_check
#include <cstdlib>

#include "common/check.hpp"
#include "common/text.hpp"
#include "networking/cdn.hpp"
#include "networking/lb_sim.hpp"
#include "networking/request_timeline.hpp"
#include "networking/rtc.hpp"
#include "networking/ws_fanout.hpp"

using namespace networking;

template <class C>
auto largest(const C& values) {
    return *std::max_element(values.begin(), values.end());
}
template <class C>
auto smallest(const C& values) {
    return *std::min_element(values.begin(), values.end());
}

void check_simple_balancers(Checks& checks) {
    checks.section("1. Weighted round robin and least outstanding");
    Random rng(1);
    int worst = 0;
    for (int trial = 0; trial < 50; ++trial) {
        std::vector<int> weights(rng.randint(2, 8));
        for (int& w : weights) w = static_cast<int>(rng.randint(1, 9));
        WeightedRoundRobin wrr(weights);
        for (int window = 0; window < 5; ++window) {
            std::vector<int> missing = weights;
            for (int k = std::accumulate(weights.begin(), weights.end(), 0); k > 0; --k) --missing[wrr.pick()];
            for (const int m : missing) worst = std::max(worst, std::abs(m));
        }
    }
    checks.report("smooth WRR: every window of sum(weights) picks has exactly the weights", worst == 0,
                  f("50 random weight vectors x 5 windows, max deviation {}", worst));
    int bad = 0;
    for (int trial = 0; trial < 2000; ++trial) {
        const int n = static_cast<int>(rng.randint(2, 12));
        LeastOutstanding lb(n, static_cast<int>(rng.below(1000000)));
        for (int& load : lb.outstanding) load = static_cast<int>(rng.randint(0, 6));
        bad += lb.outstanding[lb.pick()] != smallest(lb.outstanding);
    }
    checks.report("least outstanding always picks a least-loaded backend", bad == 0,
                  f("2,000 random load vectors, {} wrong picks", bad));
}

void check_balls_into_bins(Checks& checks) {
    checks.section("2. Balls into bins: the power of two choices");
    Random rng(2);
    const int n = 10000;
    const double one = mean_max_load(n, 1, 10, rng), two = mean_max_load(n, 2, 10, rng);
    checks.report("P2C max load <= ln ln n / ln 2 + 1", two <= theory_d_choice(n) + 1,
                  f("n = m = 10,000: P2C {:.1f}, bound {:.2f}", two, theory_d_choice(n) + 1));
    checks.report("random max load >= ln n / ln ln n and > 1.8x P2C", one >= theory_random(n) && one > 1.8 * two,
                  f("random {:.1f} vs ln n/ln ln n = {:.2f}, ratio {:.2f}x", one, theory_random(n), one / two));
}

void check_consistent_hashing(Checks& checks) {
    checks.section("3. Consistent hashing and bounded loads");
    const std::vector<std::string> names = numbered("backend-", 10);
    ConsistentHash full(10, 0, 100, names), less(9, 0, 100, {names.begin(), names.end() - 1});
    int owned = 0, moved_other = 0;
    for (const std::string& key : numbered("user-", 20000)) {
        const int home = full.pick(key);
        owned += home == 9;
        moved_other += home != 9 && less.pick(key) != home;
    }
    checks.report("ring: removing a backend moves only that backend's keys", moved_other == 0,
                  f("{:,} of 20,000 keys moved (all owned by the removed one), {} others", owned, moved_other));

    Random rng(3);
    const double eps = 0.25;
    BoundedLoadHash bounded(10, 3, eps);
    ConsistentHash plain(10, 3);
    for (Balancer* lb : {static_cast<Balancer*>(&bounded), static_cast<Balancer*>(&plain)}) {
        std::vector<int> live;  // the backend of each request in flight
        double worst_ratio = 0;
        int violations = 0;
        for (int step = 0; step < 20000; ++step) {
            if (!live.empty() && (live.size() > 400 || rng.random() < 0.45)) {
                const auto leaving = live.begin() + rng.below(static_cast<i64>(live.size()));
                lb->on_finish(*leaving, 0);
                live.erase(leaving);
                continue;
            }
            const int i = lb->pick("client-" + std::to_string(rng.below(300)));
            lb->on_start(i);
            live.push_back(i);
            const auto total = static_cast<double>(live.size());
            violations += lb->outstanding[i] > std::ceil((1 + eps) * total / lb->n);
            if (total >= 100) worst_ratio = std::max(worst_ratio, largest(lb->outstanding) / (total / lb->n));
        }
        const bool control = lb == &plain;
        checks.report(f("{}: load <= ceil(1.25 x average) after every placement{}",
                        control ? "plain ring (control)" : "bounded loads", control ? " is VIOLATED" : ""),
                      control ? violations > 0 : violations == 0,
                      f("{} violations in 20,000 ops, worst max/avg {:.2f}", violations, worst_ratio));
    }
}

void check_maglev(Checks& checks) {
    checks.section("4. Maglev lookup table");
    bool even = true;
    double worst_disruption = 0;
    const std::vector<std::pair<int, int>> shapes = {{5, 251}, {10, 4099}, {37, 4099}, {100, 65537}};
    for (const auto& [n, m] : shapes) {
        std::vector<std::string> names = numbered("b", n);
        const std::vector<int> table = maglev_table(names, m);
        std::vector<int> entries(n, 0);
        for (const int owner : table) ++entries[owner];
        even &= largest(entries) - smallest(entries) <= 1;
        if (n < 10) continue;
        names.pop_back();
        const std::vector<int> smaller = maglev_table(names, m);
        int moved = 0;
        for (int slot = 0; slot < m; ++slot) moved += table[slot] != n - 1 && table[slot] != smaller[slot];
        worst_disruption = std::max(worst_disruption, static_cast<double>(moved) / (m - entries.back()));
    }
    checks.report("entries per backend differ by at most 1", even, "N = 5, 10, 37, 100 backends; M = 251 .. 65,537");
    checks.report("removing one backend changes < 3% of the other backends' entries", worst_disruption < 0.03,
                  f("worst {:.2f}% (mod-N would move ~90%)", 100 * worst_disruption));
}

void check_lb_sim(Checks& checks) {
    checks.section("5. Load-balancer simulation: 10 backends, one 5x slow, bursts, 60% load");
    const Race race = run_all(12000);
    const auto by = [&](const std::string& name) -> const SimResult& {
        return *std::find_if(race.results.begin(), race.results.end(),
                             [&](const SimResult& r) { return r.name == name; });
    };
    double little = 0;
    for (const SimResult& r : race.results) little = std::max(little, std::fabs(r.area - r.mean * r.count) / r.area);
    checks.report("Little's law: time-integral of requests in system == sum of latencies", little < 1e-9,
                  f("max relative error {:.1e} over 9 runs", little));
    const double base = race.healthy.p99;
    for (const char* name : {"least outstanding", "P2C", "peak EWMA", "CH bounded loads"}) {
        const SimResult& r = by(name);
        checks.report(f("{}: p99 within 3x of the healthy fleet", name), r.p99 < 3 * base,
                      f("p99 {:.0f} ms vs healthy {:.0f} ms, {:.1f}% to slow", r.p99, base, 100 * r.share.back()));
    }
    const SimResult& rr = by("round robin");
    int half = 0, end = 0;  // the most requests held by the slow backend up to half time, and up to the last arrival
    for (const Sample& s : rr.samples) {
        if (s.at <= rr.last_arrival / 2) half = std::max(half, s.held);
        if (s.at <= rr.last_arrival) end = std::max(end, s.held);
    }
    checks.report("NEGATIVE CONTROL round robin: p99 > 20x healthy, slow queue keeps growing",
                  rr.p99 > 20 * base && end > 1.8 * half,
                  f("p99 {:,.0f} ms = {:.0f}x healthy; slow backend holds {:,} requests at half time, {:,} at the end",
                    rr.p99, rr.p99 / base, half, end));
    double best_blind = std::numeric_limits<double>::infinity();
    for (const char* name : {"random", "weighted RR", "consistent hash", "Maglev"})
        best_blind = std::min(best_blind, by(name).p99);
    checks.report("every load-blind algorithm (random, WRR, ring, Maglev) also blows up", best_blind > 20 * base,
                  f("best of them p99 {:,.0f} ms", best_blind));
    const auto herd = [](Placement policy) {
        Random rng(5);
        return stale_herding(50, 10000, 50, policy, rng);
    };
    const int least = herd(Placement::least_loaded), two = herd(Placement::two_choices);
    checks.report("NEGATIVE CONTROL stale info: 'least loaded' herds, P2C does not", least > 1.5 * two,
                  f("worst backend {} vs {} requests (mean 25), snapshot every 50 picks", least, two));
}

/// Grow the window round by round and count, instead of using the closed form.
int brute_rounds(i64 nbytes) {
    i64 cwnd = 10, sent = 0;
    int rounds = 0;
    for (; sent < nbytes; cwnd *= 2, ++rounds) sent += cwnd * 1460;
    return std::max(rounds, 1);
}

void check_timeline(Checks& checks) {
    checks.section("6. Request timeline (RTT = 50 ms, 14.6 KB response, DNS cached)");
    const Dict<std::string, int> by_hand = {
        {"h1-tls12", 4}, {"h1-tls12-resume", 3}, {"h2-tls13", 3}, {"h2-tls13-0rtt", 2},
        {"h3", 2},       {"h3-0rtt", 1},         {"warm", 1}};
    bool ok = PROTOCOLS.size() == by_hand.size();
    std::vector<std::string> shown;
    for (const auto& [key, rtts] : by_hand) {
        const std::vector<Step> steps = timeline(key, 50);
        ok &= total_rtts(steps) == rtts && total_ms(steps) == 50.0 * rtts;
        shown.push_back(f("{} {}", key, total_rtts(steps)));
    }
    checks.report("RTTs to last byte match the hand derivation", ok, join(shown, ", "));

    Random rng(6);
    std::vector<i64> sizes;
    for (int k = 0; k < 2000; ++k) sizes.push_back(rng.randint(1, 5000000));
    for (const i64 edge : {14600, 14601, 43800, 43801})
        sizes.push_back(edge);  // the last byte of a round, and the next one
    const auto bad =
        std::count_if(sizes.begin(), sizes.end(), [](i64 s) { return slow_start_rounds(s) != brute_rounds(s); });
    checks.report("slow-start rounds == brute-force cwnd doubling", bad == 0,
                  f("2,004 sizes, 14,600 B -> {}, 14,601 B -> {}, 1 MB -> {} rounds", slow_start_rounds(14600),
                    slow_start_rounds(14601), slow_start_rounds(1000000)));

    const double cold =
        total_ms(timeline("h2-tls13", 100, {.dns = Dns::recursive, .response_bytes = 100000, .server_ms = 30}));
    const double expected = dns_ms(Dns::recursive) + 3 * 100 + 30 + 2 * 100;
    checks.report("cold request = DNS + 3 RTT + server + 2 extra slow-start RTTs", cold == expected,
                  f("RTT 100 ms, 100 KB: {:.0f} ms (hand: {:.0f} ms)", cold, expected));
}

void check_hol(Checks& checks) {
    checks.section("7. Head-of-line blocking: HTTP/2 over TCP vs HTTP/3 over QUIC");
    Random rng(7);
    const StreamTimes calm = hol_trial(10, 10, 0, 50, 1, rng);
    checks.report("no loss: identical stream completion times", calm.h2 == calm.h3,
                  f("last stream done at {:.0f} ms", largest(calm.h2)));
    int later = 0;
    double h2_sum = 0, h3_sum = 0, page_diff = 0;
    for (int trial = 0; trial < 400; ++trial) {
        const StreamTimes t = hol_trial(10, 10, 0.02, 50, 1, rng);
        for (std::size_t s = 0; s < t.h2.size(); ++s) {
            later += t.h3[s] > t.h2[s] + 1e-9;
            h2_sum += t.h2[s], h3_sum += t.h3[s];
        }
        page_diff = std::max(page_diff, std::fabs(largest(t.h2) - largest(t.h3)));
    }
    checks.report("2% loss: no QUIC stream ever completes after its TCP twin", later == 0,
                  f("4,000 streams, mean {:.1f} ms (h2) vs {:.1f} ms (h3)", h2_sum / 4000, h3_sum / 4000));
    checks.report("...but the whole page finishes at the same time", page_diff < 1e-9,
                  "HOL blocking delays streams, not the last byte");
}

void check_cdn(Checks& checks) {
    checks.section("8. CDN: TTL caches and the origin shield");
    Random rng(8);
    double worst = 0;
    const std::vector<std::pair<double, double>> cases = {{0.2, 10}, {1, 5}, {5, 2}};
    for (const auto& [rate, ttl] : cases) {
        const double measured = simulated_hit_ratio(rate, ttl, 40000 / rate, rng);
        worst = std::max(worst, std::fabs(measured - ttl_hit_ratio(rate, ttl)));
    }
    checks.report("TTL cache hit ratio == lam*T / (1 + lam*T)", worst < 0.01,
                  f("3 (rate, TTL) pairs, 40k requests each, max |error| {:.4f}", worst));
    const std::vector<double> weights = zipf_weights(2000, 0.9);
    const CdnRun run{.duration = 300, .seed = 8};
    const int without = largest(simulate_cdn(100, weights, {20, 30, false}, run).origin_per_object);
    const int with = largest(simulate_cdn(100, weights, {20, 30, true}, run).origin_per_object);
    const int cap = 300 / 30 + 1;
    checks.report(
        "shield: <= one origin fetch per object per TTL, whatever the PoP count", with <= cap && cap < without,
        f("20 PoPs, 300 s, TTL 30 s: max {} fetches/object with shield (cap {}), {} without", with, cap, without));
}

void check_ws(Checks& checks) {
    checks.section("9. WebSocket connection servers and pub/sub fan-out");
    Random rng(9);
    Cluster cluster(12, 9);
    const std::vector<std::string> users = numbered("u", 400), channels = numbered("c", 60);
    for (int k = 0; k < 1500; ++k) {
        const std::string& user = rng.choice(users);
        cluster.join(user, rng.choice(channels));
    }
    std::set<std::string> online;
    int bad = 0, copies_bad = 0;
    for (int step = 0; step < 3000; ++step) {
        const std::string& user = rng.choice(users);
        if (online.count(user) == 0) {
            cluster.connect(user);
            online.insert(user);
        } else if (rng.random() < 0.5) {
            cluster.disconnect(user);
            online.erase(user);
        }
        const std::string& channel = rng.choice(channels);
        const i64 before = cluster.broker_msgs;
        std::vector<std::string> got = cluster.publish(channel), want;
        std::set<int> servers;
        for (const std::string& member : cluster.members[channel])
            if (online.count(member)) want.push_back(member), servers.insert(cluster.server_of.at(member));
        std::sort(got.begin(), got.end());
        bad += got != want;  // `want` is sorted and has no duplicates, so this also finds double deliveries
        copies_bad += cluster.broker_msgs - before != static_cast<i64>(servers.size());
    }
    checks.report("every online member receives each message exactly once (brute force)", bad == 0,
                  f("3,000 publishes with random connects/disconnects, {} mismatches", bad));
    checks.report("pub/sub copies == distinct servers hosting online members", copies_bad == 0,
                  f("{} mismatches", copies_bad));
    double worst = 0;
    for (const int size : {3, 20, 150}) {
        const Fanout r = fanout_experiment(100, size, std::max(40, 2000 / size), 0.6, size);
        worst = std::max(worst, std::fabs(r.topic - r.expected) / r.expected);
    }
    checks.report("mean copies per message == S(1 - (1 - p/S)^g)", worst < 0.05,
                  f("S = 100, g = 3/20/150, worst relative error {:.1f}%", 100 * worst));
    const Sizing sizing = servers_needed(10e6, 1);
    const double by_conns = 10e6 / (std::min(64 * std::pow(2, 20) * 0.5 / 32, 1e6) * 0.7);
    const double by_cpu = 10e6 * 1.0 / (200000 * 0.7);
    checks.report(
        "servers_needed == hand arithmetic (max of constraints + 2 spare)",
        sizing.servers == static_cast<int>(std::ceil(std::max(by_conns, by_cpu))) + 2,
        f("10 M users x 1 msg/s: {:.1f} by connections, {:.1f} by fan-out -> {}", by_conns, by_cpu, sizing.servers));
    const Storm fixed = reconnect_storm(20000, 2000, Retry::fixed);
    const Storm jitter = reconnect_storm(20000, 2000, Retry::jitter);
    checks.report(
        "NEGATIVE CONTROL lockstep retries: jitter cuts peak and total attempts",
        jitter.peak_per_s < fixed.peak_per_s / 3 && jitter.attempts < fixed.attempts / 3,
        f("peak {:,.0f}/s -> {:,.0f}/s, attempts {:,} -> {:,}, median reconnect {:.1f} s -> {:.1f} s", fixed.peak_per_s,
          jitter.peak_per_s, fixed.attempts, jitter.attempts, fixed.p50_reconnect_s, jitter.p50_reconnect_s));
}

bool same(double a, double b) { return std::fabs(a - b) <= 1e-6; }
bool same(const CallLoad& a, const CallLoad& b) {
    return same(a.client_up, b.client_up) && same(a.client_down, b.client_down) && same(a.server_in, b.server_in) &&
           same(a.server_out, b.server_out);
}

void check_topologies(Checks& checks, Random& rng) {
    int bad = 0;
    for (int trial = 0; trial < 200; ++trial) {
        const int n = static_cast<int>(rng.randint(2, 60));
        const Topology kind = rng.choice(std::vector{Topology::mesh, Topology::sfu, Topology::mcu});
        const double send = rng.uniform(50, 3000), recv = rng.uniform(50, 1500), mix = rng.uniform(300, 3000);
        bad += !same(topology_load(n, kind, send, recv, mix), load_from_flows(flows(n, kind, send, recv, mix)));
    }
    checks.report("mesh / SFU / MCU bandwidth formulas == enumeration of every flow", bad == 0,
                  f("200 random calls, {} mismatches; 50 people at 1.5 Mb/s: SFU egress {:,.0f} Mb/s = n(n-1)b", bad,
                    topology_load(50, Topology::sfu, 1.5).server_out));
    bad = 0;
    double worst = 0;
    for (int trial = 0; trial < 200; ++trial) {
        std::vector<int> sizes(rng.randint(1, 5));
        for (int& s : sizes) s = static_cast<int>(rng.randint(0, 12));
        sizes[0] = std::max(1, sizes[0]);
        for (const bool cascaded : {false, true})
            bad += !same(cascade_cross_region(sizes, 1000, cascaded), cascade_brute_force(sizes, 1000, cascaded));
        worst = std::max(worst, cascade_cross_region(sizes, 1, true) - cascade_cross_region(sizes, 1, false));
    }
    checks.report("cascaded SFUs: cross-region formula == per-stream brute force, never above one central SFU",
                  bad == 0 && worst <= 0,
                  f("200 random region splits; 20/5/5 at 1.5 Mb/s: {:.0f} -> {:.0f} Mb/s",
                    cascade_cross_region({20, 5, 5}, 1.5, false), cascade_cross_region({20, 5, 5}, 1.5, true)));
}

void check_simulcast(Checks& checks) {
    const SimulcastResult r = simulcast_experiment(2000, 1);
    bool best = true;
    int below_lowest = 0;
    for (const double downlink : r.downlinks) {
        std::optional<Layer> want;
        for (const Layer& layer : LAYERS)
            if (layer.kbps <= downlink && (!want || layer.kbps > want->kbps)) want = layer;
        best &= best_layer(downlink) == want;
        below_lowest += downlink < LAYERS[0].kbps;
    }
    checks.report(
        "simulcast: each receiver gets the best layer that fits; only receivers below the lowest layer are overloaded",
        best && std::fabs(r.simulcast.overloaded - below_lowest / 2000.0) < 1e-12,
        f("2,000 receivers: {:.0f} kb/s smooth video each, {:.1%} overloaded", r.simulcast.smooth_kbps,
          r.simulcast.overloaded));
    checks.report(
        "negative control: no simulcast (forward 720p to all) overloads the slow half", r.forward_top.overloaded > 0.3,
        f("{:.1%} overloaded, {:.0f} kb/s smooth video each", r.forward_top.overloaded, r.forward_top.smooth_kbps));
}

void check_jitter_and_congestion(Checks& checks) {
    const std::vector<double> steady = jitter_trace(3, {{120, 10}});
    double worst = 0;
    for (const int d : {10, 20, 30})
        worst = std::max(worst, std::fabs(fixed_buffer(steady, d) / std::exp(-d / 10.0) - 1));
    checks.report("fixed jitter buffer: late fraction == P(jitter > D) = exp(-D / mean)", worst < 0.1,
                  f("6,000 packets, exponential jitter mean 10 ms, D = 10/20/30 ms, worst rel. err {:.1%}", worst));
    const std::vector<double> changing = jitter_trace(2);
    const AdaptiveBuffer adaptive = adaptive_buffer(changing);
    int fixed_ms = 1;
    while (fixed_buffer(changing, fixed_ms) > adaptive.late) ++fixed_ms;
    checks.report(
        "adaptive jitter buffer: same late fraction as the best fixed buffer at lower delay",
        adaptive.mean_delay_ms < fixed_ms,
        f("jitter mean 5 -> 25 -> 5 ms: adaptive {:.1%} late at {:.0f} ms mean delay; fixed needs {} ms for the same",
          adaptive.late, adaptive.mean_delay_ms, fixed_ms));

    const CcSummary delay = cc_summary(cc_sim(Controller::delay)), loss = cc_summary(cc_sim(Controller::loss));
    checks.report("delay-based congestion control keeps the bottleneck queue short",
                  delay.p95_ms < 100 && delay.util > 0.75,
                  f("utilization {:.0%}, queueing delay p95 {:.0f} ms, worst {:.0f} ms (capacity drop)", delay.util,
                    delay.p95_ms, delay.max_ms));
    checks.report(
        "negative control: loss-based AIMD fills a deep buffer (bufferbloat)", loss.p95_ms > 500,
        f("utilization {:.0%}, queueing delay p50 {:.0f} ms, p95 {:,.0f} ms", loss.util, loss.p50_ms, loss.p95_ms));
}

void check_turn(Checks& checks) {
    int bad = 0;
    double worst_naive = 1;
    for (int n = 2; n <= 30; ++n) {
        for (const Relay relay : {Relay::third_party, Relay::colocated}) {
            const double cost = turn_cost_per_month(1e6, n, 1000, 0.1, 0.05, relay);
            const double expected =
                1e6 * 30 * n * 0.1 * turn_extra_egress_kbps_from_flows(n, 1000, relay) * 60 / 8 / 1e6 * 0.05;
            bad += std::fabs(cost - expected) > 1e-6 * std::max(expected, 1.0);
        }
        const double relayed = turn_relayed_kbps_from_flows(n, 1000);
        bad += turn_extra_egress_kbps_from_flows(n, 1000, Relay::third_party) != relayed;
        worst_naive = std::min(worst_naive, 2 * 1000 / relayed);
    }
    const double at_5 = turn_cost_per_month(1e6, 4, 1000, 0.05, 0.05);
    const double at_20 = turn_cost_per_month(1e6, 4, 1000, 0.2, 0.05);
    const double colocated = turn_cost_per_month(1e6, 4, 1000, 0.2, 0.05, Relay::colocated);
    const double p2p = turn_cost_per_month(1e6, 2, 1000, 0.2, 0.05, Relay::colocated);
    const std::string model =
        f("n = 2..30 x 2 deployments, {} mismatches; 2-stream model is {:.2f}x the truth at n=30", bad, worst_naive);
    const std::string costs =
        f("third-party ${:,.0f} at 5% relayed, ${:,.0f} at 20%; co-located ${:,.0f}; ", at_5, at_20, colocated) +
        f("P2P 1:1 at 20% ${:,.0f}", p2p);
    checks.report(
        "TURN extra egress == flow enumeration with a relay: third-party (1 + (n-1)) streams, "
        "co-located with the SFU 0, P2P 1:1 2; 'up + down = 2 streams' undercounts third-party",
        bad == 0 && worst_naive < 0.1 && colocated == 0 && p2p > 0,
        model + "; 1 M meeting-min/day, 4 people, 1 Mb/s: " + costs);
    const double leak = turn_extra_egress_kbps_from_flows(4, 1000, Relay::colocated, true);
    checks.report(
        "negative control: billing the co-located SFU<->relay legs as internet egress "
        "double-counts the relayed participant",
        leak == 4000, f("4-person call: {:.0f} Mb/s extra (= the third-party figure) instead of 0", leak / 1000));
}

int main() {
    Checks checks("Networking");
    check_simple_balancers(checks);
    check_balls_into_bins(checks);
    check_consistent_hashing(checks);
    check_maglev(checks);
    check_lb_sim(checks);
    check_timeline(checks);
    check_hol(checks);
    check_cdn(checks);
    check_ws(checks);
    checks.section("10. Real-time media: topologies, simulcast, jitter buffers, congestion control");
    Random rng(10);
    check_topologies(checks, rng);
    check_simulcast(checks);
    check_jitter_and_congestion(checks);
    check_turn(checks);
    return checks.finish();
}
