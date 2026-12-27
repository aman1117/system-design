/// HyperLogLog, step by step: watch items become register updates and the estimate move.
///
/// Walks through a tiny HLL with p = 4 (16 registers) so every register fits on one line:
///
///   1. the empty sketch
///   2. eight items, one at a time: the 64-bit hash, the 4 index bits, the position of the first
///      1-bit (rho) in the rest, the register update, and the estimate after each item
///   3. a duplicate: the sketch does not change (HLL counts DISTINCT items for free)
///   4. 1,000 and 100,000 items: the register histogram and why max rho ~ log2(n / m)
///   5. merging two sketches by register-wise max = the sketch of the union
///
/// Key idea: you never store the items, only the longest run of leading zeros seen per register. A
/// run of r zeros is a 1-in-2^(r+1) event, so it is evidence of ~2^r distinct items.
///
///     ./run probabilistic/hll_visual               press Enter between steps
///     ./run probabilistic/hll_visual --no-pause    print everything at once
#include "common/args.hpp"
#include "common/stats.hpp"
#include "common/term.hpp"
#include "common/text.hpp"
#include "probabilistic/hll.hpp"

using namespace probabilistic;

const int P = 4;
const u64 SEED = 7;

void wait() { pause("  [Enter] "); }

/// The registers on two lines; the one just updated stands between > and <.
std::string draw_registers(const HyperLogLog& h, int highlight = -1) {
    std::string indexes, cells;
    for (int i = 0; i < h.m; ++i) {
        indexes += f(" {:>2} ", i);
        cells += f(i == highlight ? ">{:>2}<" : "[{:>2}]", h.registers[i]);
    }
    return "  index " + indexes + "\n  reg   " + cells;
}

void explain_item(HyperLogLog& h, const std::string& item, int true_n) {
    const std::string bits = f("{:064b}", hash64(item, h.seed));
    const std::string rest = bits.substr(P);
    const int idx = std::stoi(bits.substr(0, P), nullptr, 2);
    const int zeros = static_cast<int>(rest.find('1')), rho = zeros + 1;
    const int old = h.registers[idx];
    h.add(item);
    const std::string change =
        h.registers[idx] != old ? f("{} -> {}", old, h.registers[idx]) : f("stays {} (rho {} <= {})", old, rho, old);
    print("\n  add {!r}", item);
    print("    hash  = {} | {}...   (first {} bits = register {})", bits.substr(0, P), rest.substr(0, 24), P, idx);
    print("    rest starts with {} zero(s) -> rho = {}; register {}: {}", zeros, rho, idx, change);
    print("{}", draw_registers(h, idx));
    print("    estimate {:6.2f}   (true distinct count {})", h.estimate(), true_n);
}

/// "0:3  1:9  2:4": how many registers hold each value, up to the largest.
std::string histogram_line(const HyperLogLog& h) {
    std::vector<int> c = h.histogram();
    while (c.back() == 0) c.pop_back();
    std::vector<std::string> parts;
    for (std::size_t k = 0; k < c.size(); ++k) parts.push_back(f("{}:{}", k, c[k]));
    return join(parts, "  ");
}

int main(int argc, char** argv) {
    Args args(argc, argv, "Watch eight items land in a 16-register HyperLogLog.");
    if (args.flag("--no-pause", "print everything at once")) no_pause();
    args.done();

    const std::string rule(78, '=');
    print("{}", rule);
    print(
        "HyperLogLog with p = {}: m = {} registers, standard error 1.04/sqrt(16) = 26% (a real one uses p = 14: 0.81%)",
        P, 1 << P);
    print("{}", rule);
    HyperLogLog h(P, SEED);
    print("\nStep 1. The empty sketch: every register is 0.");
    print("{}", draw_registers(h));
    print("  estimate {:.2f}", h.estimate());
    wait();

    print("\nStep 2. Add items one by one.");
    int n = 0;
    for (const int user : {17, 42, 99, 7, 314, 2718, 1, 1618}) {
        explain_item(h, "user-" + std::to_string(user), ++n);
        wait();
    }

    print("\nStep 3. Add a duplicate: the same hash, the same register, the same rho.");
    const std::vector<u8> before = h.registers;
    explain_item(h, "user-42", n);
    print("  registers unchanged: {}", h.registers == before);
    wait();

    print("\nStep 4. Many items. Histogram of register values (value:count):");
    for (const int items : {1'000, 100'000}) {
        HyperLogLog big(P, SEED);
        big.add_ints(0, static_cast<u64>(items));
        const double estimate = big.estimate();
        print("  n = {:>7,}: {}", items, histogram_line(big));
        print("             median register {:.0f} vs log2(n/m) = {:.1f};  estimate {:,.0f} ({:+.1%})",
              median(big.registers), std::log2(static_cast<double>(items) / big.m), estimate, estimate / items - 1);
    }
    wait();

    print("\nStep 5. Merge: register-wise max of two sketches = sketch of the union.");
    HyperLogLog a(P, SEED), b(P, SEED), both(P, SEED);
    a.add_ints(0, 600);
    b.add_ints(400, 1000);
    both.add_ints(0, 1000);
    const HyperLogLog merged = a.merge(b);
    print("  A = items 0..599\n{}", draw_registers(a));
    print("  B = items 400..999\n{}", draw_registers(b));
    print("  max(A, B)\n{}", draw_registers(merged));
    print("  identical to the sketch of items 0..999: {}; estimate {:,.0f} (true 1,000)",
          merged.registers == both.registers, merged.estimate());
    print("\nDone. 16 registers x 6 bits = 12 bytes held the whole story.");
}
