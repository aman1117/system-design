/// How big should a connection pool be? The table of section 11 of the README, from the simulator in
/// pooling.hpp.
///
///     ./run databases/pooling
#include "databases/pooling.hpp"

#include "common/fmt.hpp"

using namespace databases;

int main() {
    const int rate = 2000;
    const double tx_ms = 5, load = rate * tx_ms / 1000;
    print("{} transactions/s, each holding a connection for {} ms on average (Little's law: {:.0f} busy)", rate, tx_ms,
          load);
    print("{:>5} {:>10} {:>6} {:>12} {:>9} {:>13} {:>12}", "pool", "mean busy", "util", "P(wait) sim", "Erlang C",
          "mean wait ms", "p99 wait ms");
    for (const int c : {11, 12, 14, 16, 20, 30, 50}) {
        const PoolStats m = simulate_pool(rate, tx_ms, c);
        print("{:5} {:10.2f} {:6.1%} {:12.3f} {:9.3f} {:13.3f} {:12.2f}", c, m.mean_busy, m.utilization, m.p_wait,
              erlang_c(c, load), m.mean_wait_ms, m.p99_wait_ms);
    }
    const PoolingModes s = session_vs_transaction();
    print(
        "\n{:,} application threads (50 servers x 100): session pooling needs {:,} "
        "server connections; transaction pooling needs {} (P(wait) < 1%) for {:.0f} busy on average.",
        s.clients, s.session, s.transaction, s.busy);
}
