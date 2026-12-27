/// ETags and If-Match (etag.hpp): the status codes, then the lost update and what it costs to stop it.
///
///     ./run api_design/etag
#include "api_design/etag.hpp"

using namespace api_design;

int main() {
    print("1. HTTP conditional requests");
    const auto draft = [](const char* title) {
        return Json::object({{"title", title}, {"count", 0}, {"log", Json::array()}});
    };
    DocumentStore s(true);
    const std::string tag1 = s.create("d1", draft("draft")).etag;
    print("  GET  -> ETag {}", tag1);
    print("  PUT without If-Match            -> {}", s.put("d1", Json::object({{"title", "x"}})).status);
    const DocResponse ok = s.put("d1", draft("final"), tag1);
    print("  PUT If-Match {}  -> {}, new ETag {}", tag1, ok.status, ok.etag);
    print("  PUT If-Match {}  -> {} (stale validator)", tag1,
          s.put("d1", Json::object({{"title", "stale"}}), tag1).status);
    print("  GET If-None-Match current       -> {}  (0 body bytes instead of {})", s.get("d1", ok.etag).status,
          s.get("d1").nbytes);

    print("\n2. 8 clients x 50 read-modify-write increments, random interleaving");
    for (const bool use : {false, true}) {
        const EditRun r = simulate_edits(8, 50, use, 3);
        print("  {:<9}  final count {:>3} / {}  lost {:>3}  412s {:>4}  HTTP requests per successful write {:.2f}",
              use ? "If-Match" : "blind PUT", r.final_count, r.expected, r.lost, r.conflicts, r.requests_per_write);
    }

    print("\n3. Contention: requests per successful write with If-Match");
    for (const int n : {1, 2, 4, 8, 16, 32}) {
        const EditRun r = simulate_edits(n, 20, true, 5), blind = simulate_edits(n, 20, false, 5);
        print("  {:>2} clients: {:5.2f} req/write   (blind PUT loses {:5.1%} of updates)", n, r.requests_per_write,
              static_cast<double>(blind.lost) / static_cast<double>(blind.expected));
    }
}
