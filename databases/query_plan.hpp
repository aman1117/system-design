#pragma once
/// @file
/// Query execution from scratch: heap pages, B-tree-like indexes, a cost-based choice between a
/// sequential scan, an index scan, a bitmap scan and an index-only scan, composite-index column
/// order, and four join algorithms.
///
/// What it builds:
///   - `Table`: rows stored in heap pages of ROWS_PER_PAGE rows, in insertion order.
///   - `Index`: a sorted list of (key columns..., row id) entries with a B+tree's page geometry:
///     ENTRIES_PER_LEAF entries per leaf page, FANOUT children per internal page, so a lookup costs
///     `height - 1` internal pages plus the leaf pages it walks.
///   - Scans that *count the pages they touch*: `seq_scan`, and `index_scan` in three variants (index,
///     bitmap, index-only). A page read in order costs SEQ_COST = 1, a random page read RANDOM_COST = 4
///     (PostgreSQL's default seq_page_cost and random_page_cost).
///   - `estimate()` / `choose_plan()`: the planner's formulas (incl. Cardenas' formula for the number of
///     distinct heap pages hit by m random rows), compared with the measured counts.
///   - Joins: nested loop, hash, sort-merge and index nested loop, each counting its work.
///
/// Key idea: an index turns "read every page" into "read the few pages that matter", but every match
/// it finds costs a *random* page read in the table. Past a fraction of a percent of the rows (0.25%
/// here), reading the whole table sequentially is cheaper, and a composite index only helps if the
/// query constrains its leading columns: equality columns first, then at most one range column.
///
///     ./run databases/query_plan

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace databases {

using namespace lab;

inline constexpr i64 ROWS_PER_PAGE = 100;
inline constexpr i64 ENTRIES_PER_LEAF = 200;
inline constexpr i64 FANOUT = 200;
inline constexpr double SEQ_COST = 1.0;
inline constexpr double RANDOM_COST = 4.0;

// ---------------------------------------------------------------- the table

/// The columns of the `orders` table. A row holds one number per column: row[amount].
enum Column { id, customer_id, created_day, status, amount };
using Row = std::array<i64, 5>;

constexpr i64 ceil_div(i64 a, i64 b) { return (a + b - 1) / b; }

struct Table {
    std::vector<Row> rows;  ///< the row id is the position
    i64 size() const { return static_cast<i64>(rows.size()); }
    i64 pages() const { return ceil_div(size(), ROWS_PER_PAGE); }
    static i64 page_of(i64 row_id) { return row_id / ROWS_PER_PAGE; }
};

/// orders(id, customer_id, created_day, status, amount). created_day follows insertion order (it is
/// correlated with the physical layout); customer_id, status and amount are random.
inline Table make_orders(i64 n = 100'000, i64 customers = 10'000, i64 seed = 1) {
    Random rng(seed);
    Table t;
    for (i64 i = 0; i < n; ++i)
        t.rows.push_back({i, rng.randrange(customers), i * 1000 / n, rng.randrange(5), rng.randrange(100'000)});
    return t;
}

/// What a scan did: pages read in order, pages read at random places, index entries and rows examined.
struct IO {
    i64 seq_pages = 0, random_pages = 0, entries = 0, rows = 0;
    double cost() const {
        return static_cast<double>(seq_pages) * SEQ_COST + static_cast<double>(random_pages) * RANDOM_COST;
    }
};

/// A condition on one column: equal to a value, or in the half-open range lo <= v < hi.
struct Condition {
    i64 lo, hi;
    bool is_range;
    bool matches(i64 v) const { return lo <= v && v < hi; }
};
constexpr Condition equal_to(i64 v) { return {v, v + 1, false}; }
constexpr Condition between(i64 lo, i64 hi) { return {lo, hi, true}; }
using Where = std::map<Column, Condition>;  ///< conditions joined by AND

// ---------------------------------------------------------------- the index

/// Pages on the path from the root to a leaf.
inline i64 btree_height(i64 n_entries) {
    i64 pages = std::max<i64>(1, ceil_div(n_entries, ENTRIES_PER_LEAF));
    i64 height = 1;
    for (; pages > 1; ++height) pages = ceil_div(pages, FANOUT);
    return height;
}

/// A B-tree on `columns`: a sorted copy of them, with the row id of each row.
class Index {
  public:
    /// One leaf entry: the key columns, the row id, then the INCLUDE columns.
    using Entry = std::vector<i64>;

    Index(const Table& table, std::vector<Column> key, std::vector<Column> extra = {})
        : columns(std::move(key)), include(std::move(extra)) {
        for (const Row& row : table.rows) {
            Entry e;
            for (const Column c : columns) e.push_back(row[c]);
            e.push_back(row[id]);
            for (const Column c : include) e.push_back(row[c]);
            entries.push_back(std::move(e));
        }
        std::sort(entries.begin(), entries.end());
        height = btree_height(static_cast<i64>(entries.size()));
    }

    bool has_key(Column c) const { return std::count(columns.begin(), columns.end(), c) > 0; }
    /// Where `c` is stored inside an entry, or nothing if the index does not hold it.
    std::optional<std::size_t> position(Column c) const {
        std::vector<Column> stored = columns;
        stored.push_back(id);
        stored.insert(stored.end(), include.begin(), include.end());
        const auto it = std::find(stored.begin(), stored.end(), c);
        if (it == stored.end()) return std::nullopt;
        return static_cast<std::size_t>(it - stored.begin());
    }
    bool covers(const std::vector<Column>& needed) const {
        return std::all_of(needed.begin(), needed.end(), [&](Column c) { return position(c).has_value(); });
    }
    i64 row_id(const Entry& e) const { return e[columns.size()]; }

    /// The entries [start, end) whose first columns equal `prefix` and, if a range is given, whose
    /// next column lies in it. Two binary searches: the reason why column order matters.
    std::pair<i64, i64> bounds(const std::vector<i64>& prefix, const std::optional<Condition>& range = {}) const {
        if (prefix.empty() && !range) return {0, static_cast<i64>(entries.size())};
        std::vector<i64> from = prefix, to = prefix;
        if (range) {
            from.push_back(range->lo);
            to.push_back(range->hi);
        } else {
            ++to.back();  // the entries that begin with (a, b) end where (a, b + 1) would begin
        }
        return {first_from(from), first_from(to)};
    }

    std::vector<Column> columns, include;
    std::vector<Entry> entries;
    i64 height = 1;

  private:
    /// Position of the first entry that is not smaller than `prefix`, comparing only the columns that
    /// `prefix` has.
    i64 first_from(const std::vector<i64>& prefix) const {
        const auto smaller = [](const Entry& e, const std::vector<i64>& p) {
            return std::lexicographical_compare(e.begin(), e.begin() + std::ssize(p), p.begin(), p.end());
        };
        return std::lower_bound(entries.begin(), entries.end(), prefix, smaller) - entries.begin();
    }
};

// ---------------------------------------------------------------- scans

enum class Access { SeqScan, IndexScan, BitmapScan, IndexOnlyScan };
inline std::string access_name(Access a) {
    static const std::vector<std::string> names = {"seq scan", "index scan", "bitmap scan", "index-only scan"};
    return names[static_cast<std::size_t>(a)];
}

struct ScanResult {
    std::vector<Row> rows;
    std::vector<Index::Entry> entries;  ///< index-only scan: the answer, straight from the index
    IO io;
};

/// Read the whole table; `keep(row)` decides which rows are returned.
template <class Keep>
ScanResult seq_scan(const Table& table, Keep keep) {
    ScanResult out;
    out.io.seq_pages = table.pages();
    out.io.rows = table.size();
    for (const Row& row : table.rows)
        if (keep(row)) out.rows.push_back(row);
    return out;
}

/// The part of a query that an index can jump to.
struct Seek {
    std::vector<i64> prefix;         ///< values of the leading columns that must be equal
    std::optional<Condition> range;  ///< a range on the column after them
    std::set<Column> used;           ///< the columns above; other conditions are tested entry by entry
};
/// The leftmost-prefix rule: go through the index columns from the left. Equality conditions make the
/// prefix longer; the first range is the last thing that can be used; a column without a condition
/// stops the walk.
inline Seek seek_plan(const Index& index, const Where& where) {
    Seek seek;
    for (const Column c : index.columns) {
        const auto it = where.find(c);
        if (it == where.end()) break;
        seek.used.insert(c);
        if (it->second.is_range) {
            seek.range = it->second;
            break;
        }
        seek.prefix.push_back(it->second.lo);
    }
    return seek;
}

/// Execute `where` through `index`. An index scan fetches each row from the heap in index order; a
/// bitmap scan collects the row ids first and reads each heap page once, in page order; an index-only
/// scan never reads the heap, so the index must hold the conditions and the `needed` columns.
inline ScanResult index_scan(const Table& table, const Index& index, const Where& where, Access how = Access::IndexScan,
                             const std::vector<Column>& needed = {id, customer_id, created_day, status, amount}) {
    const bool index_only = how == Access::IndexOnlyScan;
    ScanResult out;
    IO& io = out.io;
    const Seek seek = seek_plan(index, where);
    const auto [start, end] = index.bounds(seek.prefix, seek.range);
    io.random_pages += index.height;  // from the root down to the first leaf, then along the leaves:
    io.seq_pages += std::max(start, end - 1) / ENTRIES_PER_LEAF - start / ENTRIES_PER_LEAF;
    io.entries = end - start;

    std::vector<std::pair<std::size_t, Condition>> in_index;  // tested on each entry
    Where in_heap;                                            // tested on each row
    for (const auto& [column, condition] : where) {
        if (seek.used.count(column)) continue;
        const auto at = index.position(column);
        if (at && (index_only || index.has_key(column))) in_index.emplace_back(*at, condition);
        else in_heap.emplace(column, condition);
    }
    if (index_only && !(in_heap.empty() && index.covers(needed)))
        throw std::invalid_argument("the index does not cover the query");

    std::vector<i64> row_ids;
    for (i64 i = start; i < end; ++i) {
        const Index::Entry& e = index.entries[static_cast<std::size_t>(i)];
        if (!std::all_of(in_index.begin(), in_index.end(), [&](const auto& t) { return t.second.matches(e[t.first]); }))
            continue;
        if (index_only) out.entries.push_back(e);
        else row_ids.push_back(index.row_id(e));
    }
    if (index_only) return out;

    if (how == Access::BitmapScan) {
        std::sort(row_ids.begin(), row_ids.end());
        std::set<i64> pages;
        for (const i64 r : row_ids) pages.insert(Table::page_of(r));
        io.random_pages += static_cast<i64>(pages.size());
    } else {
        i64 last = -2;  // no page yet
        for (const i64 r : row_ids) {
            const i64 page = Table::page_of(r);
            if (page == last) continue;
            if (page == last + 1) ++io.seq_pages;  // the next page on disk: a sequential read
            else ++io.random_pages;
            last = page;
        }
    }
    io.rows = static_cast<i64>(row_ids.size());
    for (const i64 r : row_ids) {
        const Row& row = table.rows[static_cast<std::size_t>(r)];
        if (std::all_of(in_heap.begin(), in_heap.end(), [&](const auto& c) { return c.second.matches(row[c.first]); }))
            out.rows.push_back(row);
    }
    return out;
}

// ---------------------------------------------------------------- the planner

/// Cardenas' formula: the expected number of distinct pages touched by m rows placed at random on
/// `pages` pages. One row misses a given page with probability 1 - 1/pages, and all m of them miss it
/// with probability (1 - 1/pages)^m.
inline double cardenas(double m, double pages) { return pages * (1 - std::pow(1 - 1 / pages, m)); }

struct EstimateOptions {
    bool correlated = false;       ///< the index order follows the order of the rows on disk
    std::optional<i64> entries{};  ///< index entries examined, if more than the rows returned
};
/// The planner's cost formula for a plan that returns `matches` rows.
inline double estimate(const Table& table, const Index& index, Access how, i64 matches, const EstimateOptions& o = {}) {
    const auto pages = static_cast<double>(table.pages()), m = static_cast<double>(matches);
    if (how == Access::SeqScan) return pages * SEQ_COST;
    const i64 leaves = std::max<i64>(1, ceil_div(o.entries.value_or(matches), ENTRIES_PER_LEAF));
    const double in_index =
        static_cast<double>(index.height) * RANDOM_COST + static_cast<double>(leaves - 1) * SEQ_COST;
    if (how == Access::IndexOnlyScan) return in_index;
    if (how == Access::BitmapScan) return in_index + cardenas(m, pages) * RANDOM_COST;
    // An index scan jumps to the heap once per row. If the rows lie in index order it jumps only once
    // and then reads page after page.
    if (!o.correlated) return in_index + m * RANDOM_COST;
    return in_index + RANDOM_COST + std::max(0.0, (m - 1) / ROWS_PER_PAGE) * SEQ_COST;
}

struct Choice {
    Access best;
    std::map<Access, double> cost;
};
/// The cheapest of seq scan, index scan and bitmap scan for a query returning `matches` rows.
inline Choice choose_plan(const Table& table, const Index& index, i64 matches, bool correlated = false) {
    Choice c;
    for (const Access how : {Access::SeqScan, Access::IndexScan, Access::BitmapScan})
        c.cost[how] = estimate(table, index, how, matches, {.correlated = correlated});
    const auto cheaper = [](const auto& a, const auto& b) { return a.second < b.second; };
    c.best = std::min_element(c.cost.begin(), c.cost.end(), cheaper)->first;
    return c;
}

// ---------------------------------------------------------------- joins

using Pair = std::array<i64, 2>;  ///< a row of a join input: two columns, one of them the join key

struct JoinResult {
    std::vector<std::pair<Pair, Pair>> rows;
    i64 work = 0;  ///< comparisons, hash operations or page reads
};

/// Compare every left row with every right row, on columns lk and rk.
inline JoinResult nested_loop_join(const std::vector<Pair>& left, const std::vector<Pair>& right, int lk, int rk) {
    JoinResult out;
    for (const Pair& a : left)
        for (const Pair& b : right) {
            ++out.work;
            if (a[lk] == b[rk]) out.rows.emplace_back(a, b);
        }
    return out;
}

/// Build a hash table on `right` (the smaller input), probe it with `left`.
inline JoinResult hash_join(const std::vector<Pair>& left, const std::vector<Pair>& right, int lk, int rk) {
    JoinResult out;
    std::unordered_map<i64, std::vector<Pair>> table;
    for (const Pair& b : right) {
        table[b[rk]].push_back(b);
        ++out.work;
    }
    for (const Pair& a : left) {
        ++out.work;
        if (const auto it = table.find(a[lk]); it != table.end())
            for (const Pair& b : it->second) out.rows.emplace_back(a, b);
    }
    return out;
}

/// Sort by column `key`, counting comparisons: about n log2 n of them.
inline std::vector<Pair> merge_sort(const std::vector<Pair>& rows, int key, i64& comparisons) {
    if (rows.size() <= 1) return rows;
    const auto middle = rows.begin() + static_cast<std::ptrdiff_t>(rows.size() / 2);
    const std::vector<Pair> a = merge_sort({rows.begin(), middle}, key, comparisons),
                            b = merge_sort({middle, rows.end()}, key, comparisons);
    std::vector<Pair> out;
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        ++comparisons;
        out.push_back(a[i][key] <= b[j][key] ? a[i++] : b[j++]);
    }
    out.insert(out.end(), a.begin() + static_cast<std::ptrdiff_t>(i), a.end());
    out.insert(out.end(), b.begin() + static_cast<std::ptrdiff_t>(j), b.end());
    return out;
}

/// Sort both inputs by the join key, then walk through them side by side.
inline JoinResult sort_merge_join(const std::vector<Pair>& left, const std::vector<Pair>& right, int lk, int rk) {
    JoinResult out;
    const std::vector<Pair> a = merge_sort(left, lk, out.work), b = merge_sort(right, rk, out.work);
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        ++out.work;
        if (a[i][lk] < b[j][rk]) {
            ++i;
        } else if (a[i][lk] > b[j][rk]) {
            ++j;
        } else {  // every left row with this key meets every right row with this key
            const i64 key = a[i][lk];
            const std::size_t first = j;
            for (; i < a.size() && a[i][lk] == key; ++i)
                for (j = first; j < b.size() && b[j][rk] == key; ++j) out.rows.emplace_back(a[i], b[j]);
        }
    }
    return out;
}

/// For each left row, seek the matching right rows in a B-tree on column rk of `right`. The work is
/// page reads: one root-to-leaf descent per left row.
inline JoinResult index_nested_loop_join(const std::vector<Pair>& left, const std::vector<Pair>& right, int lk,
                                         int rk) {
    JoinResult out;
    std::vector<std::pair<i64, std::size_t>> index;  // key, position in `right`
    for (std::size_t n = 0; n < right.size(); ++n) index.emplace_back(right[n][rk], n);
    std::sort(index.begin(), index.end());
    const i64 height = btree_height(static_cast<i64>(right.size()));
    for (const Pair& a : left) {
        out.work += height;
        for (auto it = std::lower_bound(index.begin(), index.end(), std::pair<i64, std::size_t>(a[lk], 0));
             it != index.end() && it->first == a[lk]; ++it)
            out.rows.emplace_back(a, right[it->second]);
    }
    return out;
}

}  // namespace databases
