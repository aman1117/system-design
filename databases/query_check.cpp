/// Correctness checks for query execution and connection pooling in databases/.
///
///   1. every index access path (index scan, bitmap scan, index-only scan, both column orders of a
///      composite index) returns exactly the rows of a brute-force full scan
///   2. measured page I/O == the planner's cost formulas (Cardenas for bitmap heap pages); a point
///      lookup reads `height` index pages + 1 heap page
///   3. the planner's choice is the measured-cheapest plan; the index/scan crossover sits where the
///      formula says (seq_pages / random_page_cost rows)
///   4. composite indexes: equality-then-range examines only matching entries; the reverse order
///      examines the whole range; a non-leading column cannot be seeked at all
///   5. joins: nested loop, hash, sort-merge and index nested loop == brute force; work counters match
///      |L|*|R| and |L|+|R|
///   6. pooling: Little's law, the simulated wait probability == Erlang C, transaction pooling needs a
///      tiny fraction of the connections session pooling needs
///   7. negative control: a rule-based planner ("use an index whenever one exists") is an order of
///      magnitude slower than a seq scan at 20% selectivity
///
///     ./run databases/query_check
#include "common/check.hpp"
#include "common/stats.hpp"
#include "databases/pooling.hpp"
#include "databases/query_plan.hpp"

using namespace databases;

namespace {

Checks checks("Query");

const i64 N = 20'000;
const Table TABLE = make_orders(N, 2'000, 5);
const Index BY_AMOUNT(TABLE, {amount});
const Index BY_DAY(TABLE, {created_day});
const Index CUST_DAY(TABLE, {customer_id, created_day});
const Index DAY_CUST(TABLE, {created_day, customer_id});
const Index CUST_COVERING(TABLE, {customer_id}, {amount});

using Ids = std::vector<i64>;  // sorted row ids: the answer of a query

/// The reference answer: a full scan with the conditions evaluated row by row.
Ids brute_force(const Where& where) {
    Ids ids;
    for (const Row& row : TABLE.rows)
        if (std::all_of(where.begin(), where.end(), [&](const auto& c) { return c.second.matches(row[c.first]); }))
            ids.push_back(row[id]);
    return ids;
}
Ids answer(const Index& index, const ScanResult& r) {
    Ids ids;
    for (const Row& row : r.rows) ids.push_back(row[id]);
    for (const Index::Entry& e : r.entries) ids.push_back(index.row_id(e));
    std::sort(ids.begin(), ids.end());
    return ids;
}
i64 count(const ScanResult& r) { return static_cast<i64>(r.rows.size()); }
ScanResult scan_amount_below(i64 limit) {
    return seq_scan(TABLE, [&](const Row& r) { return r[amount] < limit; });
}

Where random_query(Random& rng) {
    const i64 kind = rng.randrange(4);
    if (kind == 0) {
        const i64 lo = rng.randrange(100'000);
        return {{amount, between(lo, lo + rng.choice(std::vector<i64>{10, 500, 5'000}))}};
    }
    if (kind == 1) return {{customer_id, equal_to(rng.randrange(2'000))}};
    const i64 day = rng.randrange(900);
    if (kind == 2) {
        const i64 customer = rng.randrange(2'000);
        return {{customer_id, equal_to(customer)}, {created_day, between(day, day + rng.randrange(1, 100))}};
    }
    return {{created_day, between(day, day + rng.randrange(1, 50))}};
}

void check_correctness() {
    checks.section("1. Every access path returns the brute-force answer");
    Random rng(1);
    int bad = 0, plans = 0;
    for (int q = 0; q < 150; ++q) {
        const Where where = random_query(rng);
        const Ids want = brute_force(where);
        std::vector<Column> asked;
        for (const auto& [column, condition] : where) asked.push_back(column);
        for (const Index* index : {&BY_AMOUNT, &BY_DAY, &CUST_DAY, &DAY_CUST, &CUST_COVERING}) {
            if (!where.count(index->columns[0])) continue;
            std::vector<Access> ways = {Access::IndexScan, Access::BitmapScan};
            if (index->covers(asked)) ways.push_back(Access::IndexOnlyScan);
            for (const Access how : ways) {
                ++plans;
                bad += answer(*index, index_scan(TABLE, *index, where, how, asked)) != want;
            }
        }
    }
    checks.report("index / bitmap / index-only scans == full scan", bad == 0,
                  f("150 random queries, {} plans, {} mismatches", plans, bad));
}

void check_costs() {
    checks.section("2. Measured page I/O == the planner's formulas");
    const i64 h = BY_AMOUNT.height;
    checks.report("B-tree height: 3 levels for 100k entries, 4 for 1 billion (fan-out 200)",
                  btree_height(100'000) == 3 && btree_height(1'000'000'000) == 4,
                  f("this {:,}-row index: height {}", N, h));
    const i64 value = TABLE.rows[1234][amount];
    const ScanResult point = index_scan(TABLE, BY_AMOUNT, {{amount, equal_to(value)}});
    std::set<i64> heap_pages;
    for (const Row& row : point.rows) heap_pages.insert(Table::page_of(row[id]));
    checks.report("point lookup = height index pages + 1 heap page, all random",
                  point.io.random_pages == h + static_cast<i64>(heap_pages.size()) && point.io.seq_pages == 0,
                  f("{} row(s), {} random pages, cost {:.0f}", count(point), point.io.random_pages, point.io.cost()));

    Random rng(2);
    std::vector<double> random_error, correlated_error, bitmap_ratio;
    for (int i = 0; i < 60; ++i) {
        const i64 lo = rng.randrange(90'000);
        const i64 hi = lo + rng.choice(std::vector<i64>{50, 500, 5'000});
        const Where where = {{amount, between(lo, hi)}};
        ScanResult r = index_scan(TABLE, BY_AMOUNT, where);
        double formula = estimate(TABLE, BY_AMOUNT, Access::IndexScan, count(r), {.entries = r.io.entries});
        random_error.push_back(std::abs(r.io.cost() - formula) / formula);
        r = index_scan(TABLE, BY_AMOUNT, where, Access::BitmapScan);
        formula = estimate(TABLE, BY_AMOUNT, Access::BitmapScan, count(r), {.entries = r.io.entries});
        bitmap_ratio.push_back(r.io.cost() / formula);
        const i64 day = rng.randrange(900);
        r = index_scan(TABLE, BY_DAY, {{created_day, between(day, day + rng.randrange(1, 100))}});
        formula = estimate(TABLE, BY_DAY, Access::IndexScan, count(r), {.correlated = true, .entries = r.io.entries});
        correlated_error.push_back(std::abs(r.io.cost() - formula) / formula);
    }
    const auto worst = [](const std::vector<double>& v) { return *std::max_element(v.begin(), v.end()); };
    checks.report("index scan on a random column: 1 random heap page per row", average(random_error) < 0.03,
                  f("mean error vs formula {:.1%}, worst {:.1%} (pages shared by chance)", average(random_error),
                    worst(random_error)));
    checks.report("index scan on a correlated column: heap pages read in order", average(correlated_error) < 0.05,
                  f("mean error vs formula {:.1%}, worst {:.1%}", average(correlated_error), worst(correlated_error)));
    checks.report("bitmap heap pages == Cardenas' formula P(1 - (1 - 1/P)^m)",
                  std::abs(average(bitmap_ratio) - 1) < 0.03,
                  f("measured/formula mean {:.3f}, e.g. m=200 rows on P=200 pages -> {:.0f} pages",
                    average(bitmap_ratio), cardenas(200, 200)));
}

void check_planner() {
    checks.section("3. The planner picks the cheapest plan; the crossover is where the formula says");
    Random rng(3);
    double worst_regret = 0;
    for (int i = 0; i < 60; ++i) {
        const auto limit = static_cast<i64>(100'000 * std::pow(10, rng.uniform(-4, -0.5)));
        const Where where = {{amount, between(0, limit)}};
        const ScanResult all = scan_amount_below(limit);
        const std::map<Access, double> measured = {
            {Access::SeqScan, all.io.cost()},
            {Access::IndexScan, index_scan(TABLE, BY_AMOUNT, where).io.cost()},
            {Access::BitmapScan, index_scan(TABLE, BY_AMOUNT, where, Access::BitmapScan).io.cost()}};
        double cheapest = all.io.cost();
        for (const auto& [how, cost] : measured) cheapest = std::min(cheapest, cost);
        const Access pick = choose_plan(TABLE, BY_AMOUNT, count(all)).best;
        worst_regret = std::max(worst_regret, measured.at(pick) / cheapest - 1);
    }
    checks.report("planner's pick is within 10% of the measured-cheapest plan", worst_regret < 0.10,
                  f("60 random selectivities, worst regret {:.1%}", worst_regret));

    std::optional<i64> crossover;
    for (i64 limit = 0; limit < 2000 && !crossover; limit += 5) {
        const ScanResult all = scan_amount_below(limit);
        if (index_scan(TABLE, BY_AMOUNT, {{amount, between(0, limit)}}).io.cost() > all.io.cost())
            crossover = count(all);
    }
    const double formula = static_cast<double>(TABLE.pages()) * SEQ_COST / RANDOM_COST;
    const auto measured = static_cast<double>(crossover.value_or(0));
    checks.report(
        "index scan loses to a seq scan past seq_pages/random_page_cost rows",
        crossover && std::abs(measured - formula) / formula < 0.25,
        f("measured crossover {} rows ({:.2%}), formula {:.0f}", crossover.value_or(0), measured / N, formula));
}

void check_composite() {
    checks.section("4. Composite index column order");
    Random rng(4);
    bool good_order = true, wrong_order = true;
    std::string first_good, first_wrong;
    for (int i = 0; i < 30; ++i) {
        const i64 customer = rng.randrange(2'000), day = rng.randrange(800), width = rng.randrange(10, 200);
        const Where where = {{customer_id, equal_to(customer)}, {created_day, between(day, day + width)}};
        const auto matching = static_cast<i64>(brute_force(where).size());
        const auto in_range = static_cast<i64>(brute_force({{created_day, between(day, day + width)}}).size());
        const i64 good = index_scan(TABLE, CUST_DAY, where).io.entries,
                  wrong = index_scan(TABLE, DAY_CUST, where).io.entries;
        good_order &= good == matching;
        wrong_order &= wrong == in_range;
        if (i == 0) {
            first_good = f("first query: {} examined, {} matching", good, matching);
            first_wrong = f("{:,} entries examined for the same query", wrong);
        }
    }
    checks.report("(customer_id, created_day): examines only the matching entries", good_order, first_good);
    checks.report("(created_day, customer_id): examines every entry in the date range", wrong_order, first_wrong);
    const IO no_seek = index_scan(TABLE, CUST_DAY, {{created_day, between(10, 20)}}).io;
    checks.report("leftmost-prefix rule: created_day alone cannot seek (customer_id, created_day)",
                  no_seek.entries == N, f("examined all {:,} entries", no_seek.entries));
    const Where one_customer = {{customer_id, equal_to(42)}};
    const IO covered = index_scan(TABLE, CUST_COVERING, one_customer, Access::IndexOnlyScan, {amount}).io;
    const IO with_heap = index_scan(TABLE, CUST_COVERING, one_customer).io;
    checks.report("covering index (INCLUDE amount): index-only scan touches no heap page",
                  covered.cost() < with_heap.cost() && covered.random_pages == CUST_COVERING.height,
                  f("cost {:.0f} vs {:.0f}", covered.cost(), with_heap.cost()));
}

void check_joins() {
    checks.section("5. Join algorithms");
    Random rng(5);
    bool same_rows = true, same_work = true;
    for (int trial = 0; trial < 25; ++trial) {
        const i64 n_left = rng.randrange(1, 120), n_right = rng.randrange(1, 80), keys = rng.randrange(1, 40);
        std::vector<Pair> left, right;
        for (i64 i = 0; i < n_left; ++i) left.push_back({i, rng.randrange(keys)});
        for (i64 j = 0; j < n_right; ++j) right.push_back({rng.randrange(keys), j});
        std::vector<std::pair<Pair, Pair>> want;
        for (const Pair& a : left)
            for (const Pair& b : right)
                if (a[1] == b[0]) want.emplace_back(a, b);
        std::sort(want.begin(), want.end());
        for (const auto join : {nested_loop_join, hash_join, sort_merge_join, index_nested_loop_join}) {
            JoinResult r = join(left, right, 1, 0);
            std::sort(r.rows.begin(), r.rows.end());
            same_rows &= r.rows == want;
        }
        same_work &= nested_loop_join(left, right, 1, 0).work == n_left * n_right &&
                     hash_join(left, right, 1, 0).work == n_left + n_right;
    }
    checks.report("nested loop / hash / sort-merge / index NL == brute force (duplicate keys)", same_rows,
                  "25 random joins");
    checks.report("work: nested loop = |L|*|R|, hash = |L| + |R|", same_work,
                  "e.g. 10,000 x 10,000: 100,000,000 vs 20,000");
}

void check_pooling() {
    checks.section("6. Connection pooling");
    struct Setup {
        int rate;
        double tx_ms;
        int pool;
    };
    const std::vector<Setup> setups = {{1000, 5, 8}, {2000, 5, 14}, {500, 20, 14}, {3000, 2, 9}};
    double worst_little = 0, worst_erlang = 0;
    for (const auto& [rate, tx_ms, pool] : setups) {
        const PoolStats m = simulate_pool(rate, tx_ms, pool, 30'000, rate);
        const double load = rate * tx_ms / 1000;
        worst_little = std::max(worst_little, std::abs(m.mean_busy - load) / load);
        worst_erlang = std::max(worst_erlang, std::abs(m.p_wait - erlang_c(pool, load)));
    }
    checks.report("Little's law: mean busy connections = arrival rate x hold time", worst_little < 0.03,
                  f("worst error {:.1%} over 4 loads", worst_little));
    checks.report("simulated P(wait for a connection) == Erlang C", worst_erlang < 0.03,
                  f("worst absolute error {:.3f}", worst_erlang));
    const PoolingModes s = session_vs_transaction();
    checks.report("transaction pooling needs ~1% of the connections of session pooling", s.transaction * 50 < s.session,
                  f("{} vs {:,} for {:,} client threads", s.transaction, s.session, s.clients));
}

void check_negative_control() {
    checks.section("7. Negative control");
    const ScanResult all = scan_amount_below(20'000);
    const double with_index = index_scan(TABLE, BY_AMOUNT, {{amount, between(0, 20'000)}}).io.cost();
    const double ratio = with_index / all.io.cost();
    checks.report("rule-based 'always use the index' at 20% selectivity is >10x slower than a scan", ratio > 10,
                  f("{:,} rows: index scan cost {:,.0f} vs seq scan {:,.0f} ({:.0f}x)", count(all), with_index,
                    all.io.cost(), ratio));
}

}  // namespace

int main() {
    check_correctness();
    check_costs();
    check_planner();
    check_composite();
    check_joins();
    check_pooling();
    check_negative_control();
    return checks.finish();
}
