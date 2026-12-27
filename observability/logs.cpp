/// Scrub 50,000 log lines, index them in two ways, run the same queries on both, and price both for
/// 10 TB of logs a day (logs.hpp, compress.hpp).
///
///     ./run observability/logs
#include "observability/logs.hpp"

using namespace observability;

int main() {
    const Logs logs = make_logs();
    const Strings lines = logs.lines();
    const auto raw = static_cast<double>(raw_bytes(lines));
    print("{:,} log lines, {:.1f} MB raw, ~{:.0f} bytes each", lines.size(), raw / 1e6,
          raw / static_cast<double>(lines.size()));
    print("  e.g. {} ...", scrub(lines[7]).substr(0, 150));

    print("\n1. Scrubbing at the agent (before the line leaves the host)");
    const auto row = [&](const std::string& name, const ScrubQuality& q) {
        print("   {:24} PII leaked {:,}/{:,}   order ids kept {:,}/{:,}", name, q.leaked, q.planted, q.decoys_kept,
              q.decoys);
    };
    row("naive (email + \\d{16})", scrub_quality(logs, naive_scrub));
    row("scrub()", scrub_quality(logs, scrub));

    print("\n2. Two ways to index");
    const FullTextIndex full(lines);
    const LabelIndex label(logs.records);
    const auto packed = static_cast<double>(label.chunk_bytes()), index = static_cast<double>(full.index_bytes());
    print("   compressed chunks (LZ77)    {:6.2f} MB  ({:.1f}x smaller than raw)", packed / 1e6, raw / packed);
    print("   full-text inverted index    {:6.2f} MB  ({:.0%} of raw), {:,} terms", index / 1e6, index / raw,
          full.terms());
    print("   label index                 {:6.1f} KB  ({} streams, {} chunks)",
          static_cast<double>(label.index_bytes()) / 1e3, label.streams(), label.chunks());

    print("\n3. Queries: full-text reads postings; label-only decompresses and greps streams");
    const std::string request_id = split(split(lines[31'337], "req=")[1])[0];
    struct Query {
        std::string needle;
        std::vector<Labels> selectors;
    };
    for (const Query& q : {Query{request_id, {{{"svc", logs.records[31'337].labels.at("svc")}}, {}}},
                           Query{"upstream timeout", {{{"level", "error"}}, {}}}}) {
        const auto found = full.search(q.needle);
        print("   '{}': full-text {:,} hits, {:,} bytes of postings read", q.needle, found.ids.size(),
              found.bytes_read);
        for (const Labels& selector : q.selectors) {
            const auto r = label.query(selector, q.needle);
            print("   {}label-only {:18} {:,} hits, {} chunks, {:.1f} MB decompressed and scanned",
                  repeat(" ", static_cast<i64>(q.needle.size()) + 4), repr(selector), r.ids.size(), r.chunks,
                  static_cast<double>(r.scanned) / 1e6);
        }
    }

    const StorageCost cost = monthly_storage_cost(10, 30, raw / packed, index / raw);
    const StorageCost real = monthly_storage_cost(10, 30, raw / packed, 1 - packed / raw);
    print("\n4. 10 TB/day raw, 30-day retention ({:,.0f} TB raw), compression {:.2f}x, index {:.1%} of raw:",
          cost.raw_gb / 1e3, raw / packed, index / raw);
    print(
        "   full-text on SSD at $0.08/GB-month, 2 copies, disks 70% full: ${:,.0f}/month (${:,.0f} at an assumed 1.0x "
        "raw per copy for a full engine)",
        cost.full_text, real.full_text);
    print("   label-only chunks on object storage at $0.023/GB-month: ${:,.0f}/month", cost.label_only);
}
