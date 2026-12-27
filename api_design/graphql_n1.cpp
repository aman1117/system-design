/// GraphQL's N+1 problem (graphql_n1.hpp): three executors for one query, growth, and cost limits.
///
///     ./run api_design/graphql_n1
#include "api_design/graphql_n1.hpp"

using namespace api_design;

int main() {
    print("1. One query, three executors");
    DB naive_db, batched_db, limited_db;
    const auto show = [](const char* label, const DB& db, const Json& result) {
        print("  {:<27} {:>4} SQL queries, {:>5} rows read, {} objects returned", label, db.queries, db.rows,
              count_nodes(result));
    };
    const Json naive = execute_naive(naive_db, QUERY);
    show("naive resolvers", naive_db, naive);
    const Json batched = execute_batched(batched_db, QUERY);
    show("DataLoader batching", batched_db, batched);
    const Json limited = execute_batched(limited_db, QUERY, true);
    show("DataLoader + first per key", limited_db, limited);
    print(
        "  identical JSON: {} (a plain `WHERE fk IN (...)` reads every child and slices in memory;\n"
        "  per-key ROW_NUMBER() OVER (PARTITION BY fk ORDER BY id) <= first reads only what is returned)",
        naive == batched && batched == limited);
    print(
        "  a REST client doing the same walk over a 50 ms RTT: {} sequential calls ~ {:.1f} s, "
        "or 4 levels x 50 ms = 0.2 s if each level is fetched in parallel",
        naive_db.queries, static_cast<double>(naive_db.queries) * 0.05);

    print("\n2. Queries vs page size (users = posts = comments = n)");
    for (const i64 n : {1, 5, 10, 20, 50}) {
        const Selection q = page_query(n, n, n);
        DB a, b;
        execute_naive(a, q);
        execute_batched(b, q);
        print("  n={:>3}: naive {:>6,}   batched {}   connection nodes {:>7,}   objects incl. authors {:>7,}", n,
              a.queries, b.queries, max_nodes(q), max_objects(q));
    }

    print("\n3. Cost limits (GitHub's rules: `first` required, 1..100, <= 500,000 connection nodes)");
    const auto ask = [](const char* label, const Selection& q) {
        try {
            const i64 nodes = max_nodes(q);
            print("  {:<48} accepted, {:,} nodes ({:,} objects incl. authors)", label, nodes, max_objects(q));
        } catch (const QueryTooExpensive& e) {
            print("  {:<48} rejected: {}", label, e.what());
        }
    };
    ask("users(100){posts(100){comments(100){author}}}", page_query(100, 100, 100));
    ask("users(50){posts(20){comments(10){author}}}", page_query(50, 20, 10));
    ask("posts without first", {"users", 5, {{"posts", {}, {{"title"}}}}});
}
