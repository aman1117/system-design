/// Offset vs keyset pagination (pagination.hpp): cost at depth, anomalies under writes, page tokens.
///
///     ./run api_design/pagination
#include "api_design/pagination.hpp"

using namespace api_design;

void show(const std::string& label, const Anomalies& a) {
    print("  {:<34} duplicates {:>4}   skipped stable rows {:>4} / {}", label, a.duplicates, a.skips, a.stable);
}

int main() {
    print("Rows read to fetch one page of 20 at increasing depth (1,000,000-row table)");
    const std::vector<i64> depths = {0, 1'000, 10'000, 100'000, 999'000};
    const PageCost cost = rows_read_at_depth(1'000'000, 20, depths);
    print("  {:>9} {:>10} {:>8}", "depth", "offset", "keyset");
    for (std::size_t i = 0; i < depths.size(); ++i)
        print("  {:>9,} {:>10,} {:>8,}", depths[i], cost.offset[i], cost.keyset[i]);
    i64 all_pages = 0;
    for (i64 page = 0; page < 500; ++page) all_pages += page * 20 + 20;
    print("  paging through 10,000 rows 20 at a time: offset reads {:,} rows, keyset reads 10,000 (x{:.0f})", all_pages,
          static_cast<double>(all_pages) / 10'000);

    print("\nOne traversal of 2,000 rows, page 20, 2 inserts + 2 deletes between pages");
    const Writes writes{.inserts = 2, .deletes = 2};
    show("offset", anomaly_rate(Paging::Offset, 2'000, 20, writes, 1));
    show("keyset", anomaly_rate(Paging::Keyset, 2'000, 20, writes, 1));
    show("keyset (no id tiebreak), ties", anomaly_rate(Paging::Keyset, 2'000, 20, writes, 1, 400, false));
    show("keyset, ties", anomaly_rate(Paging::Keyset, 2'000, 20, writes, 1, 400));

    print("\nKeyset over a MUTABLE sort key: same traversal, plus 2 rows re-keyed between pages");
    const auto with_edits = [](MoveTo to) {
        return anomaly_rate(Paging::Keyset, 2'000, 20, {.inserts = 2, .deletes = 2, .moves = 2, .move_to = to}, 1);
    };
    show("keyset, edits move rows anywhere", with_edits(MoveTo::Anywhere));
    show("keyset, edited rows go to the top", with_edits(MoveTo::Top));
    show("keyset, edited rows go to the end", with_edits(MoveTo::End));

    print("\nRunaway offsets: 200 rows, page 5, 6 new posts at the top between fetches");
    for (const Paging method : {Paging::Offset, Paging::Keyset}) {
        Random table_rng(4), write_rng(5);
        Table t = make_table(200, table_rng);
        Mutator posts(write_rng, {.inserts = 6, .head_fraction = 1.0});
        const std::vector<i64> seen = traverse(t, method, 5, std::ref(posts), true, 1'000);
        print("  {:<7} pages fetched {:>5} (40 needed), distinct rows {:>4}, rows returned {:>5}", name(method),
              seen.size() / 5, std::set<i64>(seen.begin(), seen.end()).size(), seen.size());
    }

    print("\nOpaque page tokens");
    const CursorCodec codec("server-side secret", 3600);
    Random rng(3);
    Table table = make_table(50, rng);
    const Json query = Json::object({{"filter", "status=open"}, {"order_by", "create_time desc"}});
    const ItemPage page1 = list_items(table, codec, query, "", 5);
    print("  page 1 items {}", page1.items);
    print("  next_page_token {}", page1.next_page_token);
    print("  page 2 items {}", list_items(table, codec, query, page1.next_page_token, 5).items);
    const auto attempt = [&](const char* label, const std::string& token, const Json& q, i64 now) {
        try {
            list_items(table, codec, q, token, 5, now);
            print("  {}: accepted (bug!)", label);
        } catch (const CursorError& e) {
            print("  {}: 400 INVALID_ARGUMENT ({})", label, e.what());
        }
    };
    std::string tampered = page1.next_page_token;
    tampered[0] = 'f';  // was 'e': one character of the position
    attempt("tampered", tampered, query, 0);
    attempt("other query", page1.next_page_token, Json::object({{"filter", "status=closed"}}), 0);
    attempt("expired", page1.next_page_token, query, 7200);
}
