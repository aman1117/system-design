/// Step-by-step terminal walkthrough of an idempotency key at work, driving the real PaymentServer
/// from idempotency.hpp one message at a time:
///
///   1. POST /v1/payments succeeds on the server, but the response is lost: the client times out
///   2. the client retries with the SAME key: the server replays the stored response, no new charge
///   3. a double-click: two copies race; one runs, the other gets 409, then a replay
///   4. a client bug: the same key with a different amount -> 422
///   5. the server crashes after charging but before saving the response: the key stays in flight
///      (409) until its lock expires; the retry re-runs the handler, and only the key passed down
///      to the processor stops a second charge
///   6. the contrast: the same lost response without a key -> the customer is charged twice
///
///     ./run api_design/idempotency_visual              (press Enter between steps)
///     ./run api_design/idempotency_visual --no-pause
#include "api_design/idempotency.hpp"

#include "common/args.hpp"
#include "common/term.hpp"
#include "common/text.hpp"

using namespace api_design;

// ---------------------------------------------------------------- drawing

const std::size_t WIDTH = 92;
/// The three lanes of the sequence diagram and their columns.
enum Lane : std::size_t { CLIENT = 2, SERVER = 40, PROCESSOR = 78 };

void title(const std::string& text) {
    const std::string line = repeat("═", WIDTH);
    print("\n{}\n  {}\n{}", line, text, line);
    print("  {:<38}{:<38}PROCESSOR", "CLIENT", "SERVER");
}

/// One arrow between two lanes. The label goes on the arrow if it fits, otherwise on its own line
/// just above it.
void arrow(Lane from, Lane to, const std::string& text, bool lost = false) {
    std::u32string row(WIDTH, U' ');
    for (const Lane lane : {CLIENT, SERVER, PROCESSOR}) row[lane] = U'│';
    const std::size_t left = std::min(from, to), right = std::max(from, to);
    const std::string blank = rstrip(utf8_encode(row.substr(0, left + 2)));
    const bool to_right = to > from;
    for (std::size_t x = left + 1; x < right; ++x) row[x] = U'─';
    row[to_right ? to - 1 : to + 1] = to_right ? U'▶' : U'◀';

    const std::u32string label = utf8_decode(" " + text + " ");
    if (lost) row.replace(to_right ? to - 5 : to + 3, 3, U"╳╳╳");
    if (!lost && label.size() <= right - left - 4) row.replace(left + 2, label.size(), label);
    else print("{}{}{}", ljust(blank, left + 2), text, lost ? "   (lost in the network)" : "");
    print("{}", rstrip(utf8_encode(row)));
}

/// The two places that must agree: the server's key store and the card network's ledger.
void state(const PaymentServer& server) {
    std::vector<std::string> keys, ledger;
    for (const auto& [key, r] : server.store->records) {
        const std::string response = r.response ? f("{} {}", r.response->status, r.response->body["id"].str()) : "-";
        keys.push_back(f("{:<10} {:<9} fp={}…  locked_at={:<4} runs={}  response={}", key, name(r.state),
                         r.fingerprint.substr(0, 8), r.locked_at, r.executions, response));
    }
    for (const Charge& c : server.processor.charges) ledger.push_back(f("{}  {:>5}¢  {}", c.id, c.amount, c.customer));
    if (keys.empty()) keys = {"(empty)"};
    if (ledger.empty()) ledger = {"(no charges)"};

    const auto box_width = [](const std::vector<std::string>& rows, std::size_t at_least) {
        for (const std::string& r : rows) at_least = std::max(at_least, utf8_len(r) + 2);
        return at_least;
    };
    const std::size_t w1 = box_width(keys, 24), w2 = box_width(ledger, 26), rows = std::max(keys.size(), ledger.size());
    keys.resize(rows), ledger.resize(rows);
    print("  ┌─ idempotency store {}┐  ┌─ card network ledger {}┐", repeat("─", w1 - 20), repeat("─", w2 - 22));
    for (std::size_t i = 0; i < rows; ++i) print("  │ {}│  │ {}│", ljust(keys[i], w1 - 1), ljust(ledger[i], w2 - 1));
    print("  └{}┘  └{}┘", repeat("─", w1), repeat("─", w2));
}

/// "201 id=pay_1, charge=ch_1, amount=500" or "422 idempotency_key_reused".
std::string summary(const Response& r) {
    if (r.status >= 400) return f("{} {}", r.status, r.body["error"]["code"].str());
    std::vector<std::string> fields;
    for (const auto& [key, value] : r.body.members())
        fields.push_back(key + "=" + (value.is_string() ? value.str() : value.dump()));
    return f("{} {}", r.status, join(fields, ", "));
}
const std::string& last_event(const PaymentServer& server) { return server.log.back().event; }

Request payment(i64 amount, const char* customer, const std::optional<std::string>& key) {
    return {"POST", "/v1/payments", Json::object({{"amount", amount}, {"customer", customer}}), key};
}

// ---------------------------------------------------------------- the six scenes

int main(int argc, char** argv) {
    Args args(argc, argv, "An idempotency key at work, one message at a time.");
    if (args.flag("--no-pause", "do not wait for Enter between steps")) no_pause();
    args.done();

    i64 now = 0;
    PaymentServer server({}, std::make_unique<IdempotencyStore>(StoreLimits{.lock_timeout = 30}));
    server.clock = [&] { return now; };
    const Request pay = payment(500, "cus_ada", "key-A1");

    title("1. The response is lost: did the charge happen?");
    arrow(CLIENT, SERVER, "POST /v1/payments  Idempotency-Key: key-A1  amount=500");
    print("  server: INSERT key-A1 (IN_FLIGHT) atomically -> started");
    Response r = server.handle(pay).run();
    arrow(SERVER, PROCESSOR, "charge 500¢ (key-A1)");
    arrow(PROCESSOR, SERVER, server.processor.charges.back().id);
    print("  server: store response under key-A1, state DONE");
    arrow(SERVER, CLIENT, summary(r), true);
    print("  client: no answer after 10 s. The charge DID happen, but the client cannot know.");
    state(server);
    lab::pause();

    title("2. Retry with the same key: replay, no second charge");
    now = 12;
    arrow(CLIENT, SERVER, "POST /v1/payments  Idempotency-Key: key-A1  (same body)");
    r = server.handle(pay).run();
    print("  server: {}  (fingerprint matches, state DONE)", last_event(server));
    arrow(SERVER, CLIENT, summary(r));
    print("  The client gets the original 201 byte for byte. Ledger: still one charge.");
    state(server);
    lab::pause();

    title("3. Double-click: two copies of one request race");
    now = 20;
    const Request twice = payment(1200, "cus_bob", "key-B7");
    Task<Response> copy1 = server.handle(twice), copy2 = server.handle(twice);
    arrow(CLIENT, SERVER, "copy 1: POST key-B7 amount=1200");
    copy1.step();
    print("  server: {}   (atomic insert wins)", last_event(server));
    arrow(CLIENT, SERVER, "copy 2: POST key-B7 amount=1200");
    copy2.step();
    print("  server: {}   (key exists, IN_FLIGHT)", last_event(server));
    arrow(SERVER, CLIENT, f("copy 2: {}  (retry later)", summary(copy2.run())));
    copy1.step();
    arrow(SERVER, PROCESSOR, "charge 1200¢ (key-B7)");
    arrow(SERVER, CLIENT, "copy 1: " + summary(copy1.run()));
    now = 23;
    arrow(SERVER, CLIENT, f("copy 2 retried: {}  (replay)", summary(server.handle(twice).run())));
    state(server);
    lab::pause();

    title("4. Client bug: same key, different request");
    arrow(CLIENT, SERVER, "POST key-A1 amount=900  (key reused for a new payment!)");
    arrow(SERVER, CLIENT, summary(server.handle(payment(900, "cus_ada", "key-A1")).run()));
    print("  The fingerprint (hash of method, path, body) differs: refuse loudly instead of");
    print("  replaying a response that belongs to another request.");
    lab::pause();

    title("5. The server crashes between the charge and saving the response");
    now = 40;
    const Request unlucky = payment(300, "cus_cy", "key-C3");
    server.options.crash_rate = 1;
    arrow(CLIENT, SERVER, "POST key-C3 amount=300");
    try {
        server.handle(unlucky).run();
    } catch (const ServerCrash&) {
        arrow(SERVER, PROCESSOR, "charge 300¢ (key-C3)");
        print("  server: ✖ process dies before `store.complete`. key-C3 stays IN_FLIGHT, no response.");
    }
    server.options.crash_rate = 0;
    state(server);
    lab::pause();
    now = 50;
    arrow(CLIENT, SERVER, "retry at t=50: POST key-C3");
    arrow(SERVER, CLIENT, summary(server.handle(unlucky).run()) + "  (lock held until t=70)");
    now = 75;
    arrow(CLIENT, SERVER, "retry at t=75: POST key-C3");
    r = server.handle(unlucky).run();
    print("  server: {}   (lock expired: take over, run again)", last_event(server));
    arrow(SERVER, PROCESSOR, "charge 300¢ (key-C3)  <- same key, processor dedupes");
    arrow(SERVER, CLIENT, summary(r));
    print("  The handler ran twice, the card was charged once: the key went END TO END.");
    state(server);
    lab::pause();

    title("6. Contrast: the same lost response, no idempotency key");
    PaymentServer naive({.use_keys = false});
    const Request keyless = payment(500, "cus_dee", std::nullopt);
    arrow(CLIENT, SERVER, "POST /v1/payments amount=500 (no key)");
    arrow(SERVER, CLIENT, summary(naive.handle(keyless).run()), true);
    arrow(CLIENT, SERVER, "retry: POST /v1/payments amount=500");
    arrow(SERVER, CLIENT, summary(naive.handle(keyless).run()));
    state(naive);
    print("\n  Two charges for one click. Every non-idempotent POST that a client, SDK, proxy or");
    print("  load balancer may retry needs a key, or this is your next support ticket.");
}
