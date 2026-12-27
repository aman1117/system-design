/// Z-order and Hilbert side by side: the position of every cell of a small grid, how often each curve
/// jumps, and how many key ranges a random square query needs.
///
///     ./run search_geo/space_curves
#include "search_geo/space_curves.hpp"

using namespace search_geo;

void show_grid(const std::string& name, CellToKey key_of, int order) {
    print("   {}:", name);
    for (int y = (1 << order) - 1; y >= 0; --y) {
        std::string row;
        for (int x = 0; x < 1 << order; ++x) row += f(" {:>2}", key_of(x, y, order));
        print("    {}", row);
    }
}
void show_jumps(const std::string& name, KeyToCell cell_of) {
    const Jumps j = max_jump(6, cell_of);
    print("   {} on 64 x 64: {} of 4,095 steps jump to a non-adjacent cell, longest jump {} cells", name, j.count,
          j.longest);
}

int main() {
    const int order = 3;
    print("1. The two curves on an {0} x {0} grid (cell -> position)", 1 << order);
    show_grid("Z-order", z_index, order);
    show_grid("Hilbert", hilbert_index, order);
    show_jumps("Z-order", z_xy);
    show_jumps("Hilbert", hilbert_xy);

    print("\n2. Key ranges needed to cover a random square query on a 64 x 64 grid");
    print("   side   Z-order   Hilbert");
    for (const int side : {2, 4, 8, 16})
        print("   {:>4} {:>9.1f} {:>9.1f}", side, mean_ranges(z_index, 6, side), mean_ranges(hilbert_index, 6, side));
}
