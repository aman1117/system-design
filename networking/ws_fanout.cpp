/// Size a WebSocket tier, count pub/sub copies per message, and let 50,000 clients reconnect at
/// once (ws_fanout.hpp).
///
///     ./run networking/ws_fanout
#include "networking/ws_fanout.hpp"

using namespace networking;

int main() {
    print("Connection-server capacity (assumptions: 64 GB box, half for connections,");
    print("32 KB per connection, 200k outbound frames/s, 70% target utilization, N+2):");
    const std::vector<std::pair<double, double>> loads = {{1e6, 0.1}, {10e6, 0.1}, {10e6, 1.0}, {100e6, 0.5}};
    for (const auto& [users, rate] : loads) {
        const Sizing s = servers_needed(users, rate);
        print(
            "  {:5.0f} M users x {:3.1f} msg/s each: {:6.1f} boxes by connections, {:6.1f} by fan-out -> {:4d} servers "
            "({} binds)",
            users / 1e6, rate, s.by_conns, s.by_msgs, s.servers, s.binding);
    }

    print("\nPub/sub copies per message, 200 connection servers, 60% of members online:");
    print("  {:>10} {:>12} {:>8} {:>10}", "group size", "topic (sim)", "formula", "broadcast");
    for (const int size : {2, 10, 100, 1000}) {
        const Fanout r = fanout_experiment(200, size, std::max(20, 3000 / size));
        print("  {:10d} {:12.1f} {:8.1f} {:10.0f}", size, r.topic, r.expected, r.broadcast);
    }

    print("\nReconnect storm: 50,000 clients lose their server; the fleet accepts 5,000 handshakes/s");
    const std::vector<std::pair<std::string, Retry>> policies = {{"fixed 1 s", Retry::fixed},
                                                                 {"full jitter", Retry::jitter}};
    for (const auto& [label, policy] : policies) {
        const Storm r = reconnect_storm(50000, 5000, policy);
        print(
            "  {:12} peak {:9,.0f} attempts/s, {:9,} attempts in total, everyone back after {:5.1f} s, median {:4.1f} "
            "s",
            label, r.peak_per_s, r.attempts, r.recovered_s, r.p50_reconnect_s);
    }
}
