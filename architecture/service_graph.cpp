/// The price of a service boundary, four ways (service_graph.hpp explains the code):
///   1. availability: every required service multiplies in, optional ones do not
///   2. latency: the same work in one process and across remote hops
///   3. fan-out: the chance that at least one of k parallel calls is slow
///   4. the monthly bill of a monolith and of 12 microservices
///
///     ./run architecture/service_graph
#include "architecture/service_graph.hpp"

using namespace architecture;

int main() {
    print("1. Availability of a checkout call tree (every service 99.9%)");
    const Node root = example_tree();
    print("   closed form {:.6f}, brute force over 2^{} states {:.6f}", tree_availability(root), root.all_nodes().size(),
          brute_force_availability(root));
    print("   if the 4 optional services were required: {:.6f}", std::pow(0.999, 10));
    for (const int n : {1, 5, 10, 20, 50}) {
        const double a = serial(std::vector<double>(n, 0.999));
        print("   {:2d} required services at 99.9%: {:.4%}  -> {:7.0f} min/year down", n, a, (1 - a) * 525'600);
    }

    print("\n2. Latency of the same work: in-process vs remote hops (20,000 requests)");
    for (const int hops : {0, 2, 5, 10}) {
        const std::vector<double> mono = chain_latency(hops, false, 20000, 1), micro = chain_latency(hops, true, 20000, 1);
        print("   {:2d} hops: monolith p50 {:5.1f} ms p99 {:5.1f} ms | microservices p50 {:5.1f} ms p99 {:5.1f} ms", hops, nearest_rank(mono, 50),
              nearest_rank(mono, 99), nearest_rank(micro, 50), nearest_rank(micro, 99));
    }

    print("\n3. Fan-out: P(at least one of k leaves is slow), p = 1%");
    for (const int k : {1, 10, 50, 100})
        print("   k={:3d}: formula {:.3f}, measured {:.3f}", k, 1 - std::pow(0.99, k), fanout_slow_fraction(k, 0.01, 20000, 2));

    print("\n4. Monthly bill at 2,000 req/s (approximate list prices)");
    const Workload w;
    const double base = monthly_bill(MONOLITH, w).total();
    for (const Architecture& a : {MONOLITH, MICRO, MICRO_EQUAL_UTIL}) {
        const Bill bill = monthly_bill(a, w);
        std::string parts;
        for (const auto& [line, usd] : bill.lines()) parts += (parts.empty() ? "" : ", ") + f("{} ${:,.0f}", line, usd);
        print("   {} ({:.0%} CPU target, floor {:g} vCPU): {:.0f} vCPU; {}; TOTAL ${:,.0f} (premium ${:,.0f}, {:+.0%})", a.name,
              a.target_utilization, a.floor_vcpu(), bill.vcpus, parts, bill.total(), bill.total() - base, bill.total() / base - 1);
    }
    for (const int rps : {1, 10, 100})
        print("   orchestrating every request with 10 transitions at {:3d} req/s: ${:,.0f}/month", rps, orchestration_cost(rps, 10));
}
