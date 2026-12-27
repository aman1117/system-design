/// Idempotency keys (idempotency.hpp) against double-clicks, a lossy network, crashes and misuse.
///
///     ./run api_design/idempotency
#include "api_design/idempotency.hpp"

#include <set>

#include "common/text.hpp"

using namespace api_design;

int main() {
    const StoreLimits patient{.lock_timeout = 1'000'000};  // nobody is presumed dead in these races

    print("1. Five concurrent copies of one request (same Idempotency-Key)");
    const auto race = [](const char* label, std::unique_ptr<IdempotencyStore> store) {
        const Race r = run_concurrent_duplicates(5, 4, std::move(store));
        std::set<std::string> bodies;
        for (const auto& reply : r.replies) bodies.insert(reply->body.canonical());
        print("  {:<26} charges {}   distinct responses {}", label, r.charges, bodies.size());
    };
    race("atomic insert-if-absent", std::make_unique<IdempotencyStore>(patient));
    race("check-then-act (bug)", std::make_unique<CheckThenActStore>(patient));

    print("\n2. 2,000 payments, network loses each request/response with p = 0.2, clients retry");
    const double p = 0.2;
    const auto payments = [&](const char* label, const ServerOptions& options) {
        const PaymentStats r = simulate_payments(2'000, p, 11, options);
        print("  {:<38} charges/payment {:.3f}   double-charged {:>4}   unanswered {}", label, r.charges_per_payment,
              r.double_charged, 2'000 - r.answered);
    };
    payments("no idempotency key", {.use_keys = false});
    payments("key, no crashes", {});
    payments("key, 5% crashes, key not propagated", {.propagate = false, .crash_rate = 0.05});
    payments("key, 5% crashes, key propagated", {.crash_rate = 0.05});
    print("  theory without keys: 1/(1-p) = {:.3f} charges per payment", 1 / (1 - p));

    print("\n3. Misuse");
    PaymentServer server;
    const Request a{"POST", "/v1/payments", Json::object({{"amount", 500}, {"customer", "cus_9"}}), "k9"};
    const Request b{"POST", "/v1/payments", Json::object({{"amount", 900}, {"customer", "cus_9"}}), "k9"};
    for (const Request& req : {a, a, b}) {
        const Response r = server.handle(req).run();
        print("  amount {} key {} -> {} {}", req.body["amount"].integer(), *req.key, r.status,
              replace_all(r.body.dump(), "\"", "'"));
    }
}
