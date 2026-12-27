/// Measure every way to read the orders table: the cost of each scan as the query returns more rows,
/// the column order of a composite index, a covering index, and four join algorithms.
///
///     ./run databases/query_plan
#include "databases/query_plan.hpp"

using namespace databases;

namespace {

void scans(const Table& t) {
    const Index by_amount(t, {amount}), by_day(t, {created_day});
    print("B-tree height for {:,} entries (leaf {}, fan-out {}): {}; for 1 billion entries: {}", t.size(),
          ENTRIES_PER_LEAF, FANOUT, by_amount.height, btree_height(1'000'000'000));
    print("\n{:>11} {:>7} {:>6} {:>12} {:>7} {:>12}  planner (uncorrelated column)", "selectivity", "rows", "seq",
          "index(rand)", "bitmap", "index(corr)");
    for (const double share : {0.0001, 0.001, 0.005, 0.01, 0.05, 0.2, 1.0}) {
        const auto limit = static_cast<i64>(100'000 * share);
        const ScanResult all = seq_scan(t, [&](const Row& r) { return r[amount] < limit; });
        const IO index = index_scan(t, by_amount, {{amount, between(0, limit)}}).io;
        const IO bitmap = index_scan(t, by_amount, {{amount, between(0, limit)}}, Access::BitmapScan).io;
        const IO correlated = index_scan(t, by_day, {{created_day, between(0, static_cast<i64>(1000 * share))}}).io;
        const Choice plan = choose_plan(t, by_amount, static_cast<i64>(all.rows.size()));
        print("{:11.2%} {:7} {:6.0f} {:12.0f} {:7.0f} {:12.0f}  {}", share, all.rows.size(), all.io.cost(),
              index.cost(), bitmap.cost(), correlated.cost(), access_name(plan.best));
    }
}

void column_order(const Table& t) {
    const Index cust_day(t, {customer_id, created_day}), day_cust(t, {created_day, customer_id});
    const Where query = {{customer_id, equal_to(4242)}, {created_day, between(100, 400)}};
    const ScanResult good = index_scan(t, cust_day, query), bad = index_scan(t, day_cust, query);
    print("\ncustomer_id = 4242 AND created_day in [100, 400): {} rows", good.rows.size());
    print("  index (customer_id, created_day): {:6} index entries examined, cost {:.0f}", good.io.entries,
          good.io.cost());
    print("  index (created_day, customer_id): {:6} index entries examined, cost {:.0f}", bad.io.entries,
          bad.io.cost());

    const Where one_customer = {{customer_id, equal_to(4242)}};
    const Index plain(t, {customer_id}), covering(t, {customer_id}, {amount});
    print(
        "  SELECT amount WHERE customer_id = 4242: index scan cost {:.0f}, "
        "index-only scan (INCLUDE amount) cost {:.0f}",
        index_scan(t, plain, one_customer).io.cost(),
        index_scan(t, covering, one_customer, Access::IndexOnlyScan, {amount}).io.cost());
}

void joins() {
    Random rng(3);
    std::vector<Pair> orders, customers;  // (order id, customer id) and (customer id, anything)
    for (i64 i = 0; i < 2000; ++i) orders.push_back({i, rng.randrange(500)});
    for (i64 k = 0; k < 500; ++k) customers.push_back({k, k});
    print("\njoin 2,000 orders with 500 customers on customer id:");
    const auto show = [&](const std::string& name, const auto& join) {
        const JoinResult r = join(orders, customers, 1, 0);
        print("  {:18} {:5} rows, work {:9,}", name, r.rows.size(), r.work);
    };
    show("nested loop", nested_loop_join);
    show("hash", hash_join);
    show("sort-merge", sort_merge_join);
    show("index nested loop", index_nested_loop_join);
}

}  // namespace

int main() {
    const Table t = make_orders();
    print("orders: {:,} rows, {:,} heap pages of {} rows", t.size(), t.pages(), ROWS_PER_PAGE);
    scans(t);
    column_order(t);
    joins();
}
