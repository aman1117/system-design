/// Leases and fencing tokens (lock.hpp): the GC-pause story told four times, then a simulation that
/// counts the updates lost without fencing, with fenced writes, and with every access fenced.
///
///     ./run consensus/lock
#include "consensus/lock.hpp"

using namespace consensus;

int main() {
    const std::vector<std::pair<Fencing, bool>> stories = {
        {Fencing::None, false}, {Fencing::All, false}, {Fencing::Writes, true}, {Fencing::All, true}};
    for (const auto& [fencing, both_pause] : stories) {
        print("GC-pause story, fencing={}{}:", name(fencing), both_pause ? " (client2 also pauses)" : "");
        for (const std::string& line : gc_pause_story(fencing, both_pause)) print("  {}", line);
        print();
    }
    print("4 workers, 60 s, lease 1,000 ms, 10% of steps followed by a pause of U(0, max) ms:");
    print("  {:>10s} {:>8s} {:>6s} {:>6s} {:>5s} {:>7s}", "max pause", "fencing", "acked", "final", "lost", "fenced");
    for (const double max_pause : {500.0, 1500.0, 3000.0})
        for (const Fencing fencing : {Fencing::None, Fencing::Writes, Fencing::All}) {
            const LockStats s = simulate(fencing, max_pause, {.pause_prob = 0.1});
            print("  {:10.0f} {:>8s} {:6d} {:6d} {:5d} {:7d}", max_pause, name(fencing), s.acked, s.final_value, s.lost,
                  s.fenced);
        }
}
