#pragma once
/// @file
/// GraphQL's N+1 problem from scratch: a tiny executor, a DataLoader that batches, and a query
/// cost limit that refuses to run a query that would read a million rows.
///
/// The key idea: a GraphQL server resolves a query field by field. Resolve `users(first: 20)
/// { posts(first: 5) { comments(first: 3) { author { name } } } }` naively and every user issues
/// its own posts query, every post its own comments query, every comment its own author query:
///
///     up to 1 + 20 + 100 + 300 = 421 database queries for one HTTP request
///
/// A DataLoader collects every key requested at one level of the tree and issues ONE batched
/// query per field (`WHERE author_id IN (...)`), deduplicating and caching keys for the request:
///
///     1 + 1 + 1 + 1 = 4 queries (one per level), whatever the page sizes
///
/// A batched `WHERE fk IN (...)` cannot apply `first: 5` per parent, so it reads every child and
/// slices in memory; `execute_batched(db, query, true)` pushes the limit into the query per key
/// (ROW_NUMBER() OVER (PARTITION BY fk ORDER BY id) <= 5, or a LATERAL ... LIMIT 5 join).
///
/// Batching fixes the database side; it does not stop a client from asking for an exponential
/// amount of data. So public GraphQL APIs compute a cost BEFORE executing: every connection must
/// carry `first`, and the worst-case node count must stay under a limit. GitHub documents such a
/// node limit (`first`/`last` in 1..100, at most 500,000 nodes per call) and counts only
/// connections: the sum over connections of the product of `first` along the path (`max_nodes`).
/// `max_objects` also counts single-object fields such as `author`, i.e. everything the server may
/// have to load.
///
///     ./run api_design/graphql_n1     (the demo, graphql_n1.cpp)

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "common/dict.hpp"
#include "common/json.hpp"
#include "common/random.hpp"

namespace api_design {

using namespace lab;

/// One field of a query: `posts(first: 5) { ... }`, `author { ... }` or a plain column like `title`.
struct Selection {
    std::string name;
    std::optional<i64> first = {};
    std::vector<Selection> fields = {};  ///< empty for a plain column
};
/// users(first) { name posts(first) { title comments(first) { body author { name } } } }
inline Selection page_query(i64 users, i64 posts, i64 comments) {
    const Selection author{"author", {}, {{"name"}}};
    const Selection comment_list{"comments", comments, {{"body"}, author}};
    const Selection post_list{"posts", posts, {{"title"}, comment_list}};
    return {"users", users, {{"name"}, post_list}};
}
/// The query of the README.
inline const Selection QUERY = page_query(20, 5, 3);

/// How a field leads from one table to another: rows of `table` whose `column` equals the parent's `parent_key`.
struct Relation {
    std::string table, column, parent_key;
    bool is_list = false;
};
/// The relation a field stands for, or null for a plain column.
inline const Relation* relation(const std::string& field) {
    static const std::map<std::string, Relation> all = {{"posts", {"posts", "author_id", "id", true}},
                                                        {"comments", {"comments", "post_id", "id", true}},
                                                        {"author", {"users", "id", "author_id", false}}};
    const auto it = all.find(field);
    return it == all.end() ? nullptr : &it->second;
}

// ---------------------------------------------------------------- the database

using Row = Json;  ///< column name -> value
using Rows = std::vector<const Row*>;

/// Three tables, plus counters: every call to `select` is one round trip to the database.
class DB {
  public:
    explicit DB(u64 seed = 0, i64 n_users = 500) {
        Random rng(seed);
        std::vector<Row>&users = tables_["users"], &posts = tables_["posts"], &comments = tables_["comments"];
        for (i64 u = 0; u < n_users; ++u) users.push_back(Json::object({{"id", u}, {"name", f("user{}", u)}}));
        for (i64 u = 0; u < n_users; ++u) {
            for (i64 n = rng.randrange(9); n > 0; --n) {
                const std::size_t post = posts.size();
                posts.push_back(Json::object({{"id", post}, {"author_id", u}, {"title", f("post{}", post)}}));
                for (i64 k = rng.randrange(6); k > 0; --k) {
                    const std::size_t comment = comments.size();
                    comments.push_back(Json::object({{"id", comment},
                                                     {"post_id", post},
                                                     {"author_id", rng.randrange(n_users)},
                                                     {"body", f("comment{}", comment)}}));
                }
            }
        }
        for (const auto& [table, all] : tables_)
            for (const Row& row : all)
                for (const char* column : {"id", "author_id", "post_id"})
                    if (row.contains(column)) index_[{table, column}][row[column].integer()].push_back(&row);
    }
    DB(const DB&) = delete;  // the index points into the tables
    DB& operator=(const DB&) = delete;

    /// SELECT * FROM table WHERE column IN (values) ORDER BY id. With limit_per_key = k, only the
    /// first k rows (by id) of EACH value are read, as SQL does with
    /// ROW_NUMBER() OVER (PARTITION BY column ORDER BY id) <= k or a LATERAL ... LIMIT k join.
    Rows select(const std::string& table, const std::string& column, const std::vector<i64>& values,
                std::optional<i64> limit_per_key = {}) {
        ++queries;
        Rows out;
        const auto& by_value = index_.at({table, column});
        for (const i64 v : values) {
            const auto found = by_value.find(v);
            if (found == by_value.end()) continue;
            const Rows& match = found->second;  // in id order, because the tables are
            const i64 n = std::min(static_cast<i64>(match.size()), limit_per_key.value_or(INT64_MAX));
            out.insert(out.end(), match.begin(), match.begin() + n);
        }
        std::stable_sort(out.begin(), out.end(), [](const Row* a, const Row* b) { return id(*a) < id(*b); });
        rows += static_cast<i64>(out.size());
        return out;
    }
    Rows first_users(i64 n) {
        ++queries;
        Rows out;
        for (const Row& user : tables_["users"])
            if (static_cast<i64>(out.size()) < n) out.push_back(&user);
        rows += static_cast<i64>(out.size());
        return out;
    }

    i64 queries = 0, rows = 0;

  private:
    static i64 id(const Row& r) { return r["id"].integer(); }
    std::map<std::string, std::vector<Row>> tables_;
    std::map<std::pair<std::string, std::string>, Dict<i64, Rows>> index_;
};

/// The first `first` rows (all of them without a limit).
inline Rows take_first(Rows rows, const std::optional<i64>& first) {
    if (first && static_cast<i64>(rows.size()) > *first) rows.resize(static_cast<std::size_t>(*first));
    return rows;
}

// ---------------------------------------------------------------- naive executor

/// Depth-first: each object resolves its own relations with its own query.
inline Json resolve_naive(DB& db, const Row& object, const std::vector<Selection>& fields) {
    Json out = Json::object();
    for (const Selection& sel : fields) {
        const Relation* rel = relation(sel.name);
        if (!rel) {
            out[sel.name] = object[sel.name];
            continue;
        }
        const Rows rows = db.select(rel->table, rel->column, {object[rel->parent_key].integer()});
        if (rel->is_list) {
            Json list = Json::array();
            for (const Row* row : take_first(rows, sel.first)) list.push_back(resolve_naive(db, *row, sel.fields));
            out[sel.name] = list;
        } else {
            out[sel.name] = rows.empty() ? Json() : resolve_naive(db, *rows[0], sel.fields);
        }
    }
    return out;
}
inline Json execute_naive(DB& db, const Selection& query) {
    Json users = Json::array();
    for (const Row* user : db.first_users(query.first.value())) users.push_back(resolve_naive(db, *user, query.fields));
    return Json::object({{"users", users}});
}

// ---------------------------------------------------------------- batched (DataLoader)

/// Per-request batching + caching for one relation. `load_many(keys)` issues one query for all keys
/// not already cached (Facebook's DataLoader does this per event-loop tick).
class DataLoader {
  public:
    DataLoader(DB& db, std::string table, std::string column, std::optional<i64> limit_per_key = {})
        : db_(db), table_(std::move(table)), column_(std::move(column)), limit_per_key_(limit_per_key) {}

    /// The rows of every key asked for so far.
    const Dict<i64, Rows>& load_many(const std::vector<i64>& keys) {
        std::set<i64> missing;
        for (const i64 k : keys)
            if (!cache_.contains(k)) missing.insert(k);
        if (missing.empty()) return cache_;
        for (const i64 k : missing) cache_[k] = {};
        for (const Row* row : db_.select(table_, column_, {missing.begin(), missing.end()}, limit_per_key_))
            cache_[(*row)[column_].integer()].push_back(row);
        return cache_;
    }

  private:
    DB& db_;
    std::string table_, column_;
    std::optional<i64> limit_per_key_;
    Dict<i64, Rows> cache_;
};
/// One loader per (table, column, limit), shared by the whole request.
using Loaders = std::map<std::tuple<std::string, std::string, std::optional<i64>>, DataLoader>;

/// Resolve `fields` for ALL objects of one level: objects[i] fills outs[i]. Then descend.
inline void resolve_level(DB& db, const Rows& objects, const std::vector<Json*>& outs,
                          const std::vector<Selection>& fields, Loaders& loaders, bool per_key_limit) {
    for (const Selection& sel : fields) {
        const Relation* rel = relation(sel.name);
        if (!rel) {
            for (std::size_t i = 0; i < objects.size(); ++i) (*outs[i])[sel.name] = (*objects[i])[sel.name];
            continue;
        }
        std::vector<i64> keys;
        for (const Row* o : objects) keys.push_back((*o)[rel->parent_key].integer());
        const std::optional<i64> limit = rel->is_list && per_key_limit ? sel.first : std::nullopt;
        DataLoader& loader =
            loaders.try_emplace({rel->table, rel->column, limit}, db, rel->table, rel->column, limit).first->second;
        const Dict<i64, Rows>& found = loader.load_many(keys);

        Rows children;
        std::vector<Json*> child_outs;  // valid until outs[i] gets its next field, which is after the descent below
        for (std::size_t i = 0; i < objects.size(); ++i) {
            const Rows rows = rel->is_list ? take_first(found.at(keys[i]), sel.first) : found.at(keys[i]);
            Json& out = (*outs[i])[sel.name];
            if (rel->is_list) {
                out = Json(Json::List(rows.size(), Json::object()));
                children.insert(children.end(), rows.begin(), rows.end());
                for (Json& child : out.items()) child_outs.push_back(&child);
            } else if (!rows.empty()) {
                out = Json::object();
                children.push_back(rows[0]);
                child_outs.push_back(&out);
            }
        }
        if (!children.empty()) resolve_level(db, children, child_outs, sel.fields, loaders, per_key_limit);
    }
}
/// Breadth-first: resolve one level for ALL parents, then descend. A plain batched query (`WHERE fk
/// IN (...)`) cannot apply `first: 5` per parent, so it reads every child and slices in memory;
/// per_key_limit = true pushes `first` into the query per parent key instead.
inline Json execute_batched(DB& db, const Selection& query, bool per_key_limit = false) {
    const Rows users = db.first_users(query.first.value());
    Json out(Json::List(users.size(), Json::object()));
    std::vector<Json*> outs;
    for (Json& o : out.items()) outs.push_back(&o);
    Loaders loaders;
    resolve_level(db, users, outs, query.fields, loaders, per_key_limit);
    return Json::object({{"users", out}});
}

// ---------------------------------------------------------------- query cost

struct QueryTooExpensive : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// An object-valued field, and the most objects it can return: the product of `first` along the path.
struct Bound {
    std::string field;
    i64 count = 0;
    bool is_list = false;
    i64 first = 0;
};
/// Call visit(bound) for every object-valued field, parents before children. Refuses a list without
/// `first` and a query that is too deep.
inline void visit_bounds(const Selection& sel, const std::function<void(const Bound&)>& visit, int max_depth = 10,
                         i64 parents = 1, int depth = 1) {
    if (sel.fields.empty()) return;
    if (depth > max_depth) throw QueryTooExpensive(f("depth > {}", max_depth));
    const Relation* rel = relation(sel.name);
    const bool is_list = !rel || rel->is_list;  // `users`, the root, is a list too
    if (is_list && !sel.first) throw QueryTooExpensive(f("`{}` needs a `first` argument", sel.name));
    const i64 first = is_list ? *sel.first : 1;
    visit({sel.name, parents * first, is_list, first});
    for (const Selection& child : sel.fields) visit_bounds(child, visit, max_depth, parents * first, depth + 1);
}

/// Worst-case objects the query can return, computed statically before execution: every
/// object-valued field counts, lists AND single-object relations (`author`). This is what the
/// server may have to load and serialize. Check max_nodes first: it bounds every `first`, so that
/// the products here cannot overflow.
inline i64 max_objects(const Selection& query, int max_depth = 10) {
    i64 total = 0;
    visit_bounds(query, [&](const Bound& b) { total += b.count; }, max_depth);
    return total;
}

/// GitHub's node limit, as GitHub documents it: every connection needs `first` (or `last`) in
/// 1..100, and the node count is the sum over CONNECTIONS of the product of `first` along the path
/// (single-object fields such as `author` are not counted); more than 500,000 is rejected.
/// users(100){posts(100){comments(100){author}}} = 100 + 10,000 + 1,000,000 = 1,010,100 nodes.
inline i64 max_nodes(const Selection& query, i64 limit = 500'000, i64 max_first = 100, int max_depth = 10) {
    i64 total = 0;
    const auto add = [&](const Bound& b) {
        if (!b.is_list) return;
        if (b.first < 1 || b.first > max_first)
            throw QueryTooExpensive(f("`{}(first: {})` outside 1..{}", b.field, b.first, max_first));
        total += b.count;
    };
    visit_bounds(query, add, max_depth);
    if (total > limit) throw QueryTooExpensive(f("query may return {:,} nodes (limit {:,})", total, limit));
    return total;
}

/// Objects actually returned below the root: every JSON object, whether it is a list element (a
/// user, a post, a comment) or a single-object field value (an author), counts 1.
inline i64 count_nodes(const Json& result) {
    i64 n = 0;
    if (result.is_array())
        for (const Json& item : result.items()) n += item.is_object() + count_nodes(item);
    if (result.is_object())
        for (const auto& [field, value] : result.members()) n += value.is_object() + count_nodes(value);
    return n;
}

/// {users, posts, comments, authors} counted level by level from a page_query result: the
/// independent reference that count_nodes is checked against.
inline std::array<i64, 4> count_direct(const Json& result) {
    std::array<i64, 4> n{};
    for (const Json& user : result["users"].items()) {
        ++n[0];
        for (const Json& post : user["posts"].items()) {
            ++n[1];
            for (const Json& comment : post["comments"].items()) {
                ++n[2];
                n[3] += !comment["author"].is_null();
            }
        }
    }
    return n;
}

}  // namespace api_design
