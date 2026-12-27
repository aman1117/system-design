/// One analytical query on a row store and on a column store: bytes scanned, time, the size of every
/// encoded column, and what sorting and zone maps add.
///
///     ./run storage_engines/columnar
#include "storage_engines/columnar.hpp"

#include <stdexcept>
#include <tuple>

#include "common/check.hpp"

using namespace storage_engines;

/// Run a query a few times and keep the fastest (the first run also has to load the CPU caches).
template <class F>
std::pair<decltype(std::declval<F>()()), double> timed(F query) {
    double best = 1e9;
    auto answer = query();
    for (int i = 0; i < 5; ++i) {
        const double t0 = now();
        answer = query();
        best = std::min(best, now() - t0);
    }
    return {answer, best};
}

int main() {
    const int n = 200'000;
    const std::vector<Event> rows = make_events(n);
    const RowStore row_store(rows);
    const ColumnStore raw(rows, false), encoded(rows);
    const auto mb = [](i64 bytes) { return static_cast<double>(bytes) / 1e6; };

    print("{:,} events, 6 columns. Query: SELECT SUM(amount) WHERE country = 'IN'\n", n);
    const auto [a, t_row] = timed([&] { return row_store.sum_where_country("IN"); });
    const auto [b, t_col] = timed([&] { return encoded.sum_where_country("IN"); });
    if (a.total != b.total) throw std::logic_error("the two stores disagree");
    print("  row store              {:6.2f} MB scanned   {:6.2f} ms", mb(a.bytes), t_row * 1e3);
    print("  column store, raw      {:6.2f} MB scanned", mb(raw.sum_where_country("IN").bytes));
    print("  column store, encoded  {:6.2f} MB scanned   {:6.2f} ms   ({:.0f}x fewer bytes)", mb(b.bytes), t_col * 1e3,
          static_cast<double>(a.bytes) / static_cast<double>(b.bytes));

    const auto [by_row, t_loop] = timed([&] {
        return static_cast<i64>(
            std::count_if(rows.begin(), rows.end(), [](const Event& e) { return e.country == "IN"; }));
    });
    const auto [by_column, t_vec] = timed([&] { return encoded.count_where_country_vectorized("IN"); });
    if (by_row != by_column) throw std::logic_error("the two counts disagree");
    print("\nCOUNT(*) WHERE country='IN': row-at-a-time loop {:.2f} ms, SIMD loop over the codes {:.3f} ms ({:.0f}x)",
          t_loop * 1e3, t_vec * 1e3, t_loop / t_vec);

    print("\nColumn sizes (bytes)     raw    encoded   encoding");
    const Dict<std::string, std::string> how = {{"event_id", "delta + varint"},
                                                {"ts", "delta + varint"},
                                                {"user_id", "plain"},
                                                {"country", f("dictionary + {}-bit packing", encoded.country_bits)},
                                                {"device", "dictionary + 2-bit"},
                                                {"amount", "plain"}};
    for (const auto& [column, size] : encoded.sizes)
        print("  {:<10} {:>12,} {:>10,}   {}", column, encoded.raw_sizes.at(column), size, how.at(column));
    print("  {:<10} {:>12,} {:>10,}   ({:.1f}x smaller)", "total", raw.total_bytes(), encoded.total_bytes(),
          static_cast<double>(raw.total_bytes()) / static_cast<double>(encoded.total_bytes()));

    std::vector<std::string> by_time;
    for (const Event& e : rows) by_time.push_back(e.country);
    std::vector<std::string> by_country = by_time;
    std::sort(by_country.begin(), by_country.end());
    print("\nRLE of the country column: {:,} runs in time order, {} runs once the table is sorted by country",
          rle_encode(by_time).size(), rle_encode(by_country).size());

    const Answer window = encoded.sum_where_ts(rows[n / 2].ts, rows[n / 2 + 5000].ts);
    print("Zone maps: WHERE ts in a 5,000-row window reads {} of {} row groups ({:.0f} KB)", window.groups,
          encoded.zones.size(), static_cast<double>(window.bytes) / 1e3);
}
