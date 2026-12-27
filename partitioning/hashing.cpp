/// Compare the five placement functions of hashing.hpp on the same keys: how many move when 10 nodes
/// become 11, how even the load is, and how virtual nodes even out the ring.
///
///     ./run partitioning/hashing
#include "partitioning/hashing.hpp"

using namespace partitioning;

int main() {
    const Names keys = numbered("user:", 20000);
    const int n = 10;
    print("{:,} keys, growing the cluster from {} to {} nodes", keys.size(), n, n + 1);
    print("  ideal fraction moved = 1/(N+1) = {:.3f}; mod-N theory N/(N+1) = {:.3f}\n", 1.0 / (n + 1), n / (n + 1.0));
    print("  {:<12}{:>8}{:>16}", "scheme", "moved", "max/mean load");
    for (const std::string& kind : SCHEMES) {
        const double balance = imbalance(loads(*make_scheme(kind, numbered("node", n)), keys).values());
        print("  {:<12}{:>8.3f}{:>16.3f}", kind, fraction_moved(kind, n, keys), balance);
    }

    print("\nRing balance vs virtual nodes (N = 10, exact arc ownership)");
    for (const int v : {1, 10, 100, 1000}) {
        const std::vector<double> share = HashRing(numbered("node", n), v).ownership().values();
        print("  vnodes={:<5} max/mean={:.2f}  std/mean={:.3f}  theory sqrt((N-1)/(Nv+1))={:.3f}", v, imbalance(share),
              std_dev(share) * n, ring_share_cv_theory(n, v));
    }
}
