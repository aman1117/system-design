/// Count the round trips of one HTTPS request: per protocol, step by step for a cold request, by
/// response size (slow start), and per stream when packets get lost (request_timeline.hpp).
///
///     ./run networking/request_timeline
#include "networking/request_timeline.hpp"

using namespace networking;

int main() {
    print("Time to the last byte of a 14.6 KB response (10 segments: one slow-start round),");
    print("DNS answer cached, no server time. Totals in RTTs and ms:\n");
    const std::vector<int> rtts = {10, 50, 100, 200};
    out("  {:32} {:>5}", "protocol", "RTTs");
    for (const int rtt : rtts) out("{:>8d} ms", rtt);
    print();
    for (const auto& [key, protocol] : PROTOCOLS) {
        out("  {:32} {:5d}", protocol.label, total_rtts(timeline(key, 50)));
        for (const int rtt : rtts) out("{:11.0f}", total_ms(timeline(key, rtt)));
        print();
    }

    print("\nOne cold request at RTT 100 ms, recursive DNS, 100 KB response, 30 ms server time:");
    double clock = 0;
    for (const Step& s :
         timeline("h2-tls13", 100, {.dns = Dns::recursive, .response_bytes = 100000, .server_ms = 30})) {
        clock += s.ms;
        print("  {:48} +{:6.0f} ms   t = {:6.0f} ms", s.name, s.ms, clock);
    }

    print("\nSlow-start rounds by response size (initcwnd 10, MSS 1460):");
    for (const i64 size : {1000, 14600, 14601, 50000, 100000, 1000000})
        print("  {:>9,} B -> {} RTT(s)", size, slow_start_rounds(size));

    print("\nHOL blocking: 10 streams x 10 packets, RTT 50 ms, 300 page loads per loss rate");
    print("  {:>5} {:>9} {:>9} {:>8} {:>8} {:>7}  (ms)", "loss", "h2 mean", "h3 mean", "h2 p95", "h3 p95", "page");
    for (const double loss : {0.0, 0.005, 0.01, 0.02, 0.05}) {
        const HolResult r = hol_experiment(loss);
        print("  {:4.1f}% {:9.1f} {:9.1f} {:8.1f} {:8.1f} {:7.1f}", 100 * loss, r.h2_mean, r.h3_mean, r.h2_p95,
              r.h3_p95, r.page);
    }
}
