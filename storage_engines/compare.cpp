/// The same workload on every engine of this folder: write amplification, reads per get, per absent
/// get and per 20-key scan, and space amplification (the RUM conjecture, measured).
///
///     ./run storage_engines/compare
#include "storage_engines/compare.hpp"

using namespace storage_engines;

int main() {
    const int n = 20000;
    print("Load {:,} keys, then {:,} random overwrites (11 B keys, ~40 B values)\n", n, 2 * n);
    print("{:<16} {:>9} {:>11} {:>12} {:>14} {:>9}", "engine", "write amp", "I/O per get", "I/O per miss",
          "I/O per scan20", "space amp");
    for (const Costs& c : run_all(n))
        print("{:<16} {:>9.2f} {:>11.2f} {:>12.2f} {:>14.2f} {:>9.2f}", c.engine, c.write_amp, c.get_io, c.miss_io,
              c.scan_io, c.space_amp);
    print("\nB+tree in-place: 4 KB pages written back every 1,000 ops + a redo-log record per op;");
    print("B+tree CoW: every update (one transaction) writes a new copy of each page on the");
    print("  root-to-leaf path; CoW txn1k: 1,000 updates per transaction share the copied pages.");
    print("Bitcask: a range scan has no order to use, so it reads every data file.");

    const Workload w = make_workload(n, 0);
    const auto without_filters = [&](const std::string& policy) {
        return measure_lsm(policy, w, {.bloom_bits = 0, .compaction = policy}).get_io;
    };
    print("\nBloom filters save reads for present keys too: they skip the newer files that do not hold the key.");
    print("Without filters the same get of a present key reads {:.2f} blocks (leveled) and {:.2f} (tiered).",
          without_filters("leveled"), without_filters("tiered"));
}
