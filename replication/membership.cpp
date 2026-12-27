/// The two failure detectors of membership.hpp at work: phi accrual against fixed timeouts on a quiet
/// and a busy link; one SWIM protocol period message by message; a paused member that refutes its own
/// suspicion; how SWIM scales; and what it does to live members when messages get lost.
///
///     ./run replication/membership
#include "replication/membership.hpp"

using namespace replication;

void phi_against_fixed_timeouts() {
    print("1. Phi accrual vs a fixed timeout (1 s heartbeats, 30,000 per link, ~8 h)\n");
    print("   {:6} {:28} {:>9} {:>11} {:>12}", "link", "detector", "timeout", "mistakes/h", "detect (ms)");
    double learned = 0;
    for (const std::string name : {"quiet", "busy"}) {
        const Heartbeats h = heartbeat_link(30000, 7, name == "quiet" ? QUIET : BUSY);
        const auto row = [&](const std::string& label, auto detector) {
            const DetectorScore s = detector_run(h, detector, 8.0);
            const double timeout = detector.timeout(8.0);
            print("   {:6} {:28} {:9,.0f} {:11.2f} {:12,.0f}", name, label, timeout, s.per_hour, s.detect_ms);
            return timeout;
        };
        const double phi_timeout = row("phi, threshold 8", PhiAccrual());
        row("fixed 1,100 ms", FixedTimeout(1100));
        row("fixed 3,000 ms", FixedTimeout(3000));
        if (name == "quiet") learned = phi_timeout;
    }
    print("\n   phi learned a {:,.0f} ms timeout on the quiet link; the same threshold stretches it on the busy one.",
          learned);
}

void one_period_and_one_pause() {
    print("\n2. SWIM, one protocol period of member 0: the direct ping is lost\n");
    Swim sim(8, 3, {.aligned = true});
    const int target = sim.members[0].order.members[0];
    sim.drop_once = {{Swim::Message::Ping, 0, target}};
    sim.trace.emplace();
    sim.run_until(1000.0 - 1e-3);
    const i64 probe = sim.members[0].probe->number;
    for (const Swim::TraceLine& line : *sim.trace)
        if (line.probe == probe) print(line.text);
    print("   -> member 0 got acks through the helpers, so {} is not suspected", target);

    print("\n   Member 5 stops the world for 1.5 s: suspected, then it refutes\n");
    Swim paused(8, 4);
    paused.run_until(2000.0);
    paused.trace.emplace();
    paused.pause(5, 1500.0);
    paused.run_until(9000.0);
    const auto lines_with = [&](const std::string& part) {
        std::vector<std::string> out;
        for (const Swim::TraceLine& line : *paused.trace)
            if (contains(line.text, part)) out.push_back(line.text);
        return out;
    };
    const std::vector<std::string> suspect = lines_with("marks 5 Suspect"), alive = lines_with("marks 5 Alive"),
                                   hears = lines_with("hears");
    print(paused.trace->front().text);
    for (std::size_t i = 0; i < std::min<std::size_t>(2, suspect.size()); ++i) print(suspect[i]);
    print("  ...");
    for (const std::string& line : hears) print(line);
    for (std::size_t i = alive.size() - std::min<std::size_t>(2, alive.size()); i < alive.size(); ++i) print(alive[i]);
    print("   -> {} members suspected 5, all {} took the refutation; nobody removed it (suspicion timeout {:.0f} s)",
          suspect.size(), alive.size(), paused.suspicion_ms / 1000);
}

void scaling() {
    print("\n3. SWIM scaling: crash one member (random targets, no loss, 20 runs per size)\n");
    print("   {:>4} {:>16} {:>16} {:>14} {:>6} {:>19}", "n", "first detection", "e/(e-1) formula", "spread to all",
          "ln n", "msgs/member/period");
    for (const int n : {16, 32, 64, 128}) {
        double first = 0, spread = 0;
        for (int seed = 0; seed < 20; ++seed) {
            const Detection d = detection_run(n, seed, WaitFor::Suspected);
            first += *d.first;
            spread += *d.spread;
        }
        const double load = false_positive_run(n, 1, 20, {}).msgs_per_member_period;
        print("   {:4} {:16.2f} {:16.2f} {:14.2f} {:6.2f} {:19.2f}", n, first / 20, first_detection_formula(n),
              spread / 20, std::log(n), load);
    }
    double removed = 0;
    for (int seed = 0; seed < 10; ++seed) removed += *detection_run(32, seed).removed;
    print(
        "\n   n = 32: a crash is removed by every member after {:.1f} periods on average (suspicion timeout {:.0f} "
        "periods)",
        removed / 10, 3 * std::ceil(std::log(33)));
}

void false_positives() {
    print("\n4. False positives under 10% message loss (32 members, 200 periods)\n");
    for (const bool suspicion : {false, true}) {
        const FalsePositives r = false_positive_run(32, 1, 200, {.loss = 0.1, .suspicion = suspicion});
        print(
            "   suspicion={:5s}  failed probes {}/{} ({:.2%}, formula {:.2%}), live members removed: {}, group size at "
            "the end: {}",
            suspicion, r.failed, r.probes, r.fail_rate, false_probe_formula(0.1, 3), r.removed, r.live);
    }
}

int main() {
    phi_against_fixed_timeouts();
    one_period_and_one_pause();
    scaling();
    false_positives();
}
