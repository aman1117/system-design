/// Three ways to add a tenant filter, an injection, and what row-level security does about the filter
/// somebody forgot. The logic is in rls.hpp.
///
///     ./run security/rls
#include <set>

#include "security/rls.hpp"

using namespace security;

int main() {
    Random rng(3);
    const Table table = random_table(rng);
    const std::string filter = "status = 'open' OR priority = 'high'";
    print("1. Tenant T0 asks for: {}", filter);
    const auto show = [](const std::string& name, const std::vector<Row>& rows) {
        std::set<std::string> others;
        for (const Row& row : rows)
            if (row.at("tenant_id") != "T0") others.insert(row.at("tenant_id"));
        print("   {:13} {:3} rows, other tenants' rows: {:3} {}", name, rows.size(), foreign_rows(rows, "T0"),
              std::vector<std::string>(others.begin(), others.end()));
    };
    show("naive_concat", naive_concat(table, "T0", filter));
    show("paren_concat", paren_concat(table, "T0", filter));
    show("scoped_query", scoped_query(table, "T0", filter));

    print("\n2. Injection through the filter: {}", INJECTION);
    const std::vector<Row> rows = paren_concat(table, "T0", INJECTION);
    print("   paren_concat  {} rows, {} from other tenants", rows.size(), foreign_rows(rows, "T0"));
    try {
        scoped_query(table, "T0", INJECTION);
    } catch (const QuerySyntaxError& e) {
        print("   scoped_query  rejected: {}", e.what());
    }

    print("\n3. Leak rate over 300 random filters (4 tenants, 120 rows)");
    for (const auto& [method, rate] : leak_rates()) print("   {:22} {:5.1f}% of queries leak", method, 100 * rate);

    const Row& victim =
        *std::find_if(table.rows.begin(), table.rows.end(), [](const Row& r) { return r.at("tenant_id") == "T2"; });
    print("\n4. IDOR: T0 requests ticket {} (owned by T2): unscoped -> {} row, scoped -> {} rows", victim.at("id"),
          get_by_id_unscoped(table, "T0", victim.at("id")).size(),
          get_by_id_scoped(table, "T0", victim.at("id")).size());
}
