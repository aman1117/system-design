/// Compress five kinds of series with gorilla.hpp and show where the bits go: timestamps cost
/// almost nothing, and how well values compress depends on how often they repeat.
///
///     ./run observability/gorilla
#include "observability/gorilla.hpp"

using namespace observability;

int main() {
    print("Gorilla compression, 720 points (12 h at 60 s) per series; raw = 128 bits/point");
    print("  {:30} {:>8} {:>6} {:>8} {:>11}  value codes (same / reuse / new)", "series", "bits/pt", "ratio", "ts bits",
          "value bits");
    const auto all = realistic_series();
    for (const auto& [name, points] : all) {
        const auto [bpp, st] = bits_per_point(points);
        const auto n = static_cast<double>(points.size() - 1);
        print("  {:30} {:8.2f} {:5.1f}x {:8.2f} {:11.2f}  {} / {} / {}", name, bpp, 128 / bpp,
              static_cast<double>(st.timestamp_bits) / n, static_cast<double>(st.value_bits) / n, st.value_same,
              st.value_reuse_window, st.value_new_window);
    }
    const CodeStats s = bits_per_point(all.at("counter (requests_total)")).stats;
    print("  timestamp codes (counter series): {} x '0', {} x 7-bit, {} x 9-bit, {} x 12-bit, {} x 32-bit", s.dod_zero,
          s.dod_7bit, s.dod_9bit, s.dod_12bit, s.dod_32bit);
}
