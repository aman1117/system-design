#pragma once
/// @file
/// Tenant isolation from scratch: a tiny engine for SQL-like WHERE clauses, three ways to add the
/// tenant filter (two of them wrong), and row-level security enforced by the table itself.
///
/// In a pooled multi-tenant database every row carries a tenant_id, and EVERY query must be limited
/// to the caller's tenant. One forgotten or badly composed filter shows one customer the data of
/// another, the worst incident a SaaS company can have. This file shows why "append AND tenant_id =
/// ?" is not enough, and what holds:
///
///     naive_concat          "tenant_id = 'A' AND " + user_filter
///                           AND binds tighter than OR, as x binds tighter than +. So the user filter
///                           "status = 'open' OR priority = 'high'" becomes
///                           (tenant AND open) OR high  -> every tenant's high-priority rows
///     paren_concat          "tenant_id = 'A' AND (" + user_filter + ")"
///                           repairs the precedence, but a filter that contains ") OR (" escapes from
///                           the parentheses (injection): we are still gluing strings together
///     scoped_query          parse the user filter ON ITS OWN into a tree, then build
///                           and(tenant_id = 'A', tree): nothing can escape from a tree
///     row-level security    the TABLE applies a policy to every scan, using the session's tenant. Even
///                           a code path that forgets the filter (a report, an admin script, a new
///                           endpoint) cannot read other tenants' rows
///
///     ./run security/rls

#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace security {

using namespace lab;

struct QuerySyntaxError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---------------------------------------------------------------- WHERE clauses

/// A piece of the filter text. `kind` is "(", ")", "AND", "OR", "NOT", "op", "str" or "ident".
struct FilterToken {
    std::string kind, text;
};
inline std::vector<FilterToken> tokenize(const std::string& s) {
    const auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    const auto skip_spaces = [&](std::size_t from) { return s.find_first_not_of(" \t\r\n", from); };
    std::vector<FilterToken> out;
    for (std::size_t i = skip_spaces(0); i < s.size(); i = skip_spaces(i)) {
        const std::size_t begin = i;
        if (s[i] == '(' || s[i] == ')') {
            out.push_back({s.substr(i++, 1), ""});
        } else if (s[i] == '=' || s.compare(i, 2, "!=") == 0) {
            i += s[i] == '=' ? 1 : 2;
            out.push_back({"op", s.substr(begin, i - begin)});
        } else if (s[i] == '\'' && s.find('\'', i + 1) != std::string::npos) {
            i = s.find('\'', i + 1) + 1;
            out.push_back({"str", s.substr(begin + 1, i - begin - 2)});
        } else if (letter(s[i])) {
            while (i < s.size() && (letter(s[i]) || digit(s[i]))) ++i;
            const std::string word = s.substr(begin, i - begin);
            const bool keyword = word == "AND" || word == "OR" || word == "NOT";
            out.push_back({keyword ? word : "ident", word});
        } else {
            throw QuerySyntaxError(f("bad input at {}: {!r}", i, s.substr(i, 10)));
        }
    }
    return out;
}

/// A parsed WHERE clause: either `column op 'value'`, or not / and / or over smaller clauses.
struct Filter {
    enum Kind { Compare, Not, And, Or } kind = Compare;
    std::string column{}, op{}, value{};  ///< Compare only
    std::vector<Filter> parts{};          ///< Not: one, And / Or: two
};
inline Filter equals(const std::string& column, const std::string& value) {
    return {Filter::Compare, column, "=", value};
}
inline Filter both(const Filter& a, const Filter& b) { return {Filter::And, "", "", "", {a, b}}; }

/// Recursive descent with SQL's precedence NOT > AND > OR: an OR of ANDs of NOTs. Each level asks the
/// next, tighter one for its operands.
class FilterParser {
  public:
    explicit FilterParser(const std::string& text) : tokens_(tokenize(text)) {}

    Filter parse() {
        const Filter tree = any();
        if (next_ != tokens_.size()) throw QuerySyntaxError(f("trailing tokens from {}", next_));
        return tree;
    }

  private:
    bool peek(const std::string& kind) const { return next_ < tokens_.size() && tokens_[next_].kind == kind; }
    std::string take(const std::string& kind) {
        if (!peek(kind)) throw QuerySyntaxError(f("expected {} at token {}", kind, next_));
        return tokens_[next_++].text;
    }
    Filter any() {
        Filter left = all();
        while (peek("OR")) {
            take("OR");
            left = {Filter::Or, "", "", "", {left, all()}};
        }
        return left;
    }
    Filter all() {
        Filter left = one();
        while (peek("AND")) {
            take("AND");
            left = both(left, one());
        }
        return left;
    }
    Filter one() {
        if (peek("NOT")) {
            take("NOT");
            return {Filter::Not, "", "", "", {one()}};
        }
        if (peek("(")) {
            take("(");
            const Filter inside = any();
            take(")");
            return inside;
        }
        const std::string column = take("ident"), op = take("op");
        return {Filter::Compare, column, op, take("str")};
    }

    std::vector<FilterToken> tokens_;
    std::size_t next_ = 0;
};
inline Filter parse_filter(const std::string& text) { return FilterParser(text).parse(); }

using Row = std::map<std::string, std::string>;  ///< column -> value

inline bool matches(const Filter& filter, const Row& row) {
    switch (filter.kind) {
        case Filter::Not:
            return !matches(filter.parts[0], row);
        case Filter::And:
            return matches(filter.parts[0], row) && matches(filter.parts[1], row);
        case Filter::Or:
            return matches(filter.parts[0], row) || matches(filter.parts[1], row);
        case Filter::Compare:
            break;
    }
    const auto it = row.find(filter.column);
    const bool same = it != row.end() && it->second == filter.value;
    return filter.op == "=" ? same : !same;
}

// ---------------------------------------------------------------- the database layer

class Table {
  public:
    explicit Table(std::vector<Row> rows) : rows(std::move(rows)) {}

    /// Like PostgreSQL's CREATE POLICY tenant_isolation USING (tenant_id = current_setting('app.tenant'))
    /// together with ALTER TABLE ... ENABLE (and FORCE) ROW LEVEL SECURITY.
    void enable_rls() {
        policy_ = [](const Row& row, const std::string& tenant) { return row.at("tenant_id") == tenant; };
    }
    std::vector<Row> scan(const Filter& where, const std::string& session_tenant) const {
        std::vector<Row> out;
        for (const Row& row : rows)
            if (matches(where, row) && (!policy_ || policy_(row, session_tenant))) out.push_back(row);
        return out;
    }
    std::vector<Row> scan(const std::string& where, const std::string& session_tenant) const {
        return scan(parse_filter(where), session_tenant);
    }

    std::vector<Row> rows;

  private:
    std::function<bool(const Row& row, const std::string& tenant)> policy_;
};

inline std::vector<Row> naive_concat(const Table& table, const std::string& tenant, const std::string& user_filter) {
    return table.scan("tenant_id = '" + tenant + "' AND " + user_filter, tenant);
}
inline std::vector<Row> paren_concat(const Table& table, const std::string& tenant, const std::string& user_filter) {
    return table.scan("tenant_id = '" + tenant + "' AND (" + user_filter + ")", tenant);
}
/// Parse the user's filter alone, where a stray parenthesis is a syntax error and not an escape, and
/// then combine the trees.
inline std::vector<Row> scoped_query(const Table& table, const std::string& tenant, const std::string& user_filter) {
    return table.scan(both(equals("tenant_id", tenant), parse_filter(user_filter)), tenant);
}
/// The code path that someone added later without the tenant filter (a report, an export).
inline std::vector<Row> forgot_filter(const Table& table, const std::string& tenant, const std::string& user_filter) {
    return table.scan(user_filter, tenant);
}
/// GET /tickets/{id} that checks the login but not the owner: IDOR, also called BOLA.
inline std::vector<Row> get_by_id_unscoped(const Table& table, const std::string& tenant, const std::string& id) {
    return table.scan(equals("id", id), tenant);
}
inline std::vector<Row> get_by_id_scoped(const Table& table, const std::string& tenant, const std::string& id) {
    return table.scan(both(equals("tenant_id", tenant), equals("id", id)), tenant);
}

/// How many of these rows belong to somebody else?
inline int foreign_rows(const std::vector<Row>& rows, const std::string& tenant) {
    int n = 0;
    for (const Row& row : rows) n += row.at("tenant_id") != tenant;
    return n;
}

// ---------------------------------------------------------------- random tables and filters

inline const std::vector<std::pair<std::string, std::vector<std::string>>> COLUMNS = {
    {"status", {"open", "closed", "pending"}},
    {"priority", {"low", "high"}},
    {"owner", {"u0", "u1", "u2", "u3", "u4"}}};

inline Table random_table(Random& rng, int tenants = 4, int n_rows = 120) {
    std::vector<Row> rows;
    for (int i = 0; i < n_rows; ++i) {
        Row row = {{"id", f("t{}", i)}, {"tenant_id", f("T{}", rng.randrange(tenants))}};
        for (const auto& [column, values] : COLUMNS) row[column] = rng.choice(values);
        rows.push_back(row);
    }
    return Table(rows);
}

inline std::string random_filter(Random& rng, int depth = 0) {
    if (depth >= 3 || rng.random() < 0.35) {
        const auto& [column, values] = rng.choice(COLUMNS);
        const std::string op = rng.choice(std::vector<std::string>{"=", "!="});
        return f("{} {} '{}'", column, op, rng.choice(values));
    }
    const double kind = rng.random();
    if (kind < 0.15) return "NOT " + random_filter(rng, depth + 1);
    const std::string joiner = kind < 0.5 ? " AND " : " OR ";
    const std::string left = random_filter(rng, depth + 1), right = random_filter(rng, depth + 1);
    return rng.random() < 0.5 ? left + joiner + right : "(" + left + joiner + right + ")";
}

/// Brute-force reference: look at the tenant of every row first, then at the filter.
inline std::vector<Row> expected_rows(const Table& table, const std::string& tenant, const std::string& user_filter) {
    const Filter tree = parse_filter(user_filter);
    std::vector<Row> out;
    for (const Row& row : table.rows)
        if (row.at("tenant_id") == tenant && matches(tree, row)) out.push_back(row);
    return out;
}

/// Closes the parenthesis that paren_concat opened, and opens a new one.
inline const std::string INJECTION = "status = 'open') OR (status != 'nothing'";

/// The share of random queries that return at least one row of another tenant.
struct LeakRate {
    std::string method;
    double rate = 0;
};
inline std::vector<LeakRate> leak_rates(int trials = 300, int seed = 0) {
    using Method = std::vector<Row> (*)(const Table&, const std::string&, const std::string&);
    const std::vector<std::pair<std::string, Method>> methods = {{"naive_concat", naive_concat},
                                                                 {"paren_concat", paren_concat},
                                                                 {"scoped_query", scoped_query},
                                                                 {"forgot_filter", forgot_filter}};
    std::vector<LeakRate> leaks;
    for (const auto& [name, method] : methods) leaks.push_back({name});
    leaks.push_back({"forgot_filter + RLS"});
    Random rng(seed);
    for (int trial = 0; trial < trials; ++trial) {
        Table table = random_table(rng);
        const std::string tenant = f("T{}", rng.randrange(4)), filter = random_filter(rng);
        for (std::size_t i = 0; i < methods.size(); ++i)
            leaks[i].rate += foreign_rows(methods[i].second(table, tenant, filter), tenant) > 0;
        table.enable_rls();
        leaks.back().rate += foreign_rows(forgot_filter(table, tenant, filter), tenant) > 0;
    }
    for (LeakRate& l : leaks) l.rate /= trials;
    return leaks;
}

}  // namespace security
