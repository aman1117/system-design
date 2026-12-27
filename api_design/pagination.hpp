#pragma once
/// @file
/// Pagination from scratch: offset vs keyset (cursor) pages over a table that changes under you.
///
/// The key idea: `LIMIT 20 OFFSET 40` names a page by its POSITION ("rows 41-60"), and positions
/// shift whenever a row is inserted or deleted before them, so the next page repeats or skips rows.
/// It is also slow: the database walks and discards all 40 rows first, so page k costs O(k * limit).
/// Keyset pagination names a page by the last KEY you saw ("rows after (ts=..., id=...)"), which is
/// an index seek: O(log n + limit) at any depth, and stable under concurrent inserts and deletes
/// AS LONG AS A ROW'S SORT KEY NEVER CHANGES: order by `updated_at` or a score and every edit moves a
/// row past the cursor (a skip) or back in front of it (a duplicate), exactly like offsets do.
/// The key must be unique (sort column + id tiebreaker) or rows sharing a value at a page boundary
/// are skipped. The cursor handed to clients is opaque and signed so they can't forge or parse it.
///
///     Table              a sorted index of (sort key, id) with a rows-read counter (the cost model)
///     offset_page        LIMIT/OFFSET: walks past `offset` rows
///     keyset_page        WHERE (key, id) > (after_key, after_id) LIMIT n: seek + read n
///     CursorCodec        opaque page tokens: base64url(JSON) + HMAC tag, bound to the query, expiring
///     list_items         an AIP-158-style List endpoint: page_size cap, next_page_token
///     traverse / audit   page through a table while mutations happen; count duplicates and skips
///
///     ./run api_design/pagination     (the demo, pagination.cpp)

#include <algorithm>
#include <functional>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/dict.hpp"
#include "common/hash.hpp"
#include "common/json.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace api_design {

using namespace lab;

/// One index entry. Pairs compare like words in a dictionary: by the sort key first, then, only if
/// the keys are equal, by the id. A sort key of -created_at gives newest-first.
using Entry = std::pair<i64, i64>;

/// An in-memory ordered index, like a B-tree on (sort key, id). `rows_read` is the cost.
class Table {
  public:
    explicit Table(std::vector<Entry> rows = {}) : entries(std::move(rows)) {
        std::sort(entries.begin(), entries.end());
        for (const auto& [key, id] : entries) key_of_[id] = key;
    }
    i64 size() const { return static_cast<i64>(entries.size()); }

    void insert(i64 sort_key, i64 id) {
        const Entry e{sort_key, id};
        entries.insert(std::upper_bound(entries.begin(), entries.end(), e), e);
        key_of_[id] = sort_key;
    }
    void erase(i64 id) {
        const Entry e{key_of_.at(id), id};
        entries.erase(std::lower_bound(entries.begin(), entries.end(), e));
        key_of_.erase(id);
    }
    std::vector<i64> ids() const {
        std::vector<i64> out;
        for (const auto& [key, id] : entries) out.push_back(id);
        return out;
    }

    std::vector<Entry> entries;  ///< sorted
    i64 rows_read = 0;

  private:
    std::unordered_map<i64, i64> key_of_;
};

/// Up to `limit` entries from position `start` on.
inline std::vector<Entry> slice(const std::vector<Entry>& entries, i64 start, i64 limit) {
    const i64 n = static_cast<i64>(entries.size()), from = std::min(start, n), to = std::min(from + limit, n);
    return {entries.begin() + from, entries.begin() + to};
}

/// SELECT ... ORDER BY key, id LIMIT limit OFFSET offset. The skipped rows are still read.
inline std::vector<Entry> offset_page(Table& table, i64 offset, i64 limit) {
    const std::vector<Entry> page = slice(table.entries, offset, limit);
    table.rows_read += std::min(offset, table.size()) + static_cast<i64>(page.size());
    return page;
}

/// SELECT ... WHERE (key, id) > after ORDER BY key, id LIMIT limit. No `after` means the first page.
/// Seek with a binary search, return the next `limit` entries in order and add only those to
/// table.rows_read. With tiebreak = false the cursor keeps only the sort key (`WHERE key > after's
/// key`): the classic bug that skips rows sharing the boundary key. README section 4; graded by the
/// check lines "keyset pagination: no duplicates ...", "without mutations ..." and "cost model ...".
inline std::vector<Entry> keyset_page(Table& table, const std::optional<Entry>& after, i64 limit,
                                      bool tiebreak = true) {
    auto start = table.entries.begin();
    if (after) {
        const Entry last_of_its_key{after->first, std::numeric_limits<i64>::max()};
        start = std::upper_bound(start, table.entries.end(), tiebreak ? *after : last_of_its_key);
    }
    const std::vector<Entry> page = slice(table.entries, start - table.entries.begin(), limit);
    table.rows_read += static_cast<i64>(page.size());  // plus an O(log n) index descent, ~3-4 pages in a real B-tree
    return page;
}

// ---------------------------------------------------------------- opaque cursors

/// The token is forged, corrupted, expired, or was issued for a different query (HTTP 400).
struct CursorError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Base64 for URLs, without the "=" padding.
inline std::string to_base64url(const std::string& bytes) { return rstrip(base64(bytes, true), "="); }
inline std::string from_base64url(const std::string& text) {
    return unbase64(text + std::string((4 - text.size() % 4) % 4, '='), true);
}

/// Filters and sort order the token is valid for. A token from `status=open` must not be replayed
/// against `status=closed`: its position means nothing there.
inline std::string query_fingerprint(const Json& query) { return hex(sha256(query.canonical())).substr(0, 16); }

/// page_token = base64url(json) "." base64url(first 16 bytes of HMAC-SHA256(secret, json)).
///
/// Signed, not encrypted: a curious client can still decode the JSON. That is fine for integrity,
/// but if you don't want clients to depend on the format (they will), encrypt it.
class CursorCodec {
  public:
    explicit CursorCodec(std::string secret, std::optional<i64> ttl = {}) : secret_(std::move(secret)), ttl_(ttl) {}

    std::string encode(const Entry& position, const Json& query, i64 now = 0) const {
        const Json body = Json::object({{"k", Json::array({position.first, position.second})},
                                        {"q", query_fingerprint(query)},
                                        {"t", now},
                                        {"v", 1}});
        const std::string payload = body.canonical();
        return to_base64url(payload) + "." + to_base64url(tag(payload));
    }
    Entry decode(const std::string& token, const Json& query, i64 now = 0) const {
        const std::vector<std::string> parts = split(token, ".");
        if (parts.size() != 2) throw CursorError("malformed page_token");
        std::string payload, their_tag;
        try {
            payload = from_base64url(parts[0]), their_tag = from_base64url(parts[1]);
        } catch (const std::invalid_argument&) {
            throw CursorError("malformed page_token");
        }
        if (!constant_time_equal(their_tag, tag(payload))) throw CursorError("page_token signature mismatch");
        const Json body = Json::parse(payload);  // safe to read: only we can have signed it
        if (body["q"] != Json(query_fingerprint(query)))
            throw CursorError("page_token was issued for a different query");
        if (ttl_ && now - body["t"].integer() > *ttl_) throw CursorError("page_token expired");
        return {body["k"][0].integer(), body["k"][1].integer()};
    }

  private:
    std::string tag(const std::string& payload) const { return hmac(sha256, secret_, payload).substr(0, 16); }
    std::string secret_;
    std::optional<i64> ttl_;
};

struct ItemPage {
    std::vector<i64> items;
    std::string next_page_token;  ///< empty on the last page
};
/// GET /v1/items?page_size=&page_token=  ->  {items, next_page_token}  (AIP-158 shape).
/// Reads page_size + 1 rows to learn whether another page exists without a COUNT(*).
inline ItemPage list_items(Table& table, const CursorCodec& codec, const Json& query,
                           const std::string& page_token = "", i64 page_size = 0, i64 now = 0, i64 max_page_size = 100,
                           i64 default_page_size = 20) {
    if (page_size < 0) throw std::invalid_argument("page_size must be >= 0");
    const i64 size = std::min(page_size ? page_size : default_page_size, max_page_size);
    std::optional<Entry> after;
    if (!page_token.empty()) after = codec.decode(page_token, query, now);
    std::vector<Entry> rows = keyset_page(table, after, size + 1);
    ItemPage page;
    if (static_cast<i64>(rows.size()) > size) {
        rows.pop_back();
        page.next_page_token = codec.encode(rows.back(), query, now);
    }
    for (const auto& [key, id] : rows) page.items.push_back(id);
    return page;
}

// ---------------------------------------------------------------- traversal + audit

/// n rows with distinct ids. key_range > 0 draws sort keys from a small range (many ties, like
/// timestamps with one-second resolution); otherwise keys are distinct.
inline Table make_table(i64 n, Random& rng, i64 key_range = 0) {
    std::vector<i64> keys;
    if (key_range) {
        for (i64 i = 0; i < n; ++i) keys.push_back(rng.randrange(key_range));
    } else {
        keys = rng.sample_indices(n * 10, n);
    }
    std::vector<Entry> rows;
    for (i64 i = 0; i < n; ++i) rows.push_back({keys[i], i});
    return Table(rows);
}

/// Where a row goes when an edit changes its sort key: to the top (most-recently-edited first), to
/// the end (a sync API ordered by updated_at ascending) or anywhere.
enum class MoveTo { Anywhere, Top, End };

/// What other clients do between two page fetches.
struct Writes {
    int inserts = 0, deletes = 0;
    double head_fraction = 0.5;  ///< share of the inserts that go before every existing row (new posts in a feed)
    int moves = 0;               ///< rows whose SORT KEY changes: a moved row keeps its id and gets a new key
    MoveTo move_to = MoveTo::Anywhere;
};
/// Applies those writes to random rows. Keyset pagination is only stable if the sort key never
/// changes: moves break it.
class Mutator {
  public:
    Mutator(Random& rng, const Writes& writes) : rng_(rng), w_(writes) {}

    void operator()(Table& table) {
        for (int i = 0; i < w_.inserts; ++i) {
            const bool at_top = rng_.random() < w_.head_fraction && table.size() > 0;
            table.insert(at_top ? before_all(table) : rng_.randrange(-1'000'000, 10'000'000), next_id_);
            ++next_id_;
        }
        for (i64 i = std::min<i64>(w_.deletes, table.size()); i > 0; --i) {
            const i64 victim = any_entry(table).second;
            table.erase(victim);
            deleted.insert(victim);
        }
        for (i64 i = std::min<i64>(w_.moves, table.size()); i > 0; --i) {
            const i64 row = any_entry(table).second;
            table.erase(row);
            table.insert(new_key(table), row);
        }
    }
    std::set<i64> deleted;

  private:
    const Entry& any_entry(const Table& t) { return t.entries[rng_.randrange(t.size())]; }
    i64 before_all(const Table& t) { return t.entries.front().first - 1 - rng_.randrange(3); }
    i64 new_key(const Table& t) {
        if (t.size() == 0) return 0;
        if (w_.move_to == MoveTo::Top) return before_all(t);
        if (w_.move_to == MoveTo::End) return t.entries.back().first + 1 + rng_.randrange(3);
        return any_entry(t).first;  // next to a random row
    }
    Random& rng_;
    Writes w_;
    i64 next_id_ = 1'000'000'000;
};

enum class Paging { Offset, Keyset };
inline std::string name(Paging p) { return p == Paging::Offset ? "offset" : "keyset"; }

/// Page through the whole table like a client would, calling `mutate` between fetches. Returns the
/// ids in the order the client received them.
inline std::vector<i64> traverse(Table& table, Paging method, i64 limit, const std::function<void(Table&)>& mutate = {},
                                 bool tiebreak = true, i64 max_pages = 100'000) {
    std::vector<i64> seen;
    std::optional<Entry> after;
    for (i64 page_number = 0; page_number < max_pages; ++page_number) {
        const std::vector<Entry> page = method == Paging::Offset ? offset_page(table, page_number * limit, limit)
                                                                 : keyset_page(table, after, limit, tiebreak);
        if (page.empty()) break;
        after = page.back();
        for (const auto& [key, id] : page) seen.push_back(id);
        if (mutate) mutate(table);
    }
    return seen;
}

struct Anomalies {
    i64 duplicates = 0, skips = 0;
    i64 stable = 0;  ///< rows that existed all the time: each must be returned exactly once
};
/// A row that existed when paging started and was never deleted is "stable": it must be returned
/// exactly once. Rows inserted or deleted mid-way may or may not appear (both are correct), but no
/// row may ever appear twice.
inline Anomalies audit(const std::vector<i64>& initial_ids, const std::vector<i64>& returned,
                       const std::set<i64>& deleted) {
    const std::set<i64> distinct(returned.begin(), returned.end());
    Anomalies a;
    a.duplicates = static_cast<i64>(returned.size() - distinct.size());
    for (const i64 id : initial_ids) {
        if (deleted.count(id)) continue;
        ++a.stable;
        a.skips += !distinct.count(id);
    }
    return a;
}

/// One full traversal with mutations. Pages are capped at 3x what the table needs: with offsets, if
/// more rows are inserted ahead of the reader per page than the page holds, the reader never reaches
/// the end. A moved row (new sort key, same id) still counts as stable: it existed before and after,
/// so it must appear exactly once.
inline Anomalies anomaly_rate(Paging method, i64 n, i64 limit, const Writes& writes, u64 seed, i64 key_range = 0,
                              bool tiebreak = true) {
    Random rng(seed);
    Table table = make_table(n, rng, key_range);
    const std::vector<i64> initial = table.ids();
    Mutator mutator(rng, writes);
    const auto returned = traverse(table, method, limit, std::ref(mutator), tiebreak, 3 * (n / limit + 1) + 10);
    return audit(initial, returned, mutator.deleted);
}

struct PageCost {
    std::vector<i64> offset, keyset;
};
/// Measured rows read to fetch the page that starts at each depth (rows from the top).
inline PageCost rows_read_at_depth(i64 n, i64 limit, const std::vector<i64>& depths) {
    std::vector<Entry> rows;
    for (i64 i = 0; i < n; ++i) rows.push_back({10 * i, i});
    Table table(rows);
    PageCost cost;
    for (const i64 d : depths) {
        table.rows_read = 0;
        offset_page(table, d, limit);
        cost.offset.push_back(table.rows_read);
        table.rows_read = 0;
        keyset_page(table, d ? std::optional(table.entries[d - 1]) : std::nullopt, limit);
        cost.keyset.push_back(table.rows_read);
    }
    return cost;
}

}  // namespace api_design
