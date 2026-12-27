/// Webhooks (webhooks.hpp): signing, forging by timing, retry schedules, storms, and two receivers.
///
///     ./run api_design/webhooks
#include "api_design/webhooks.hpp"

#include "common/fmt.hpp"

using namespace api_design;

int main() {
    const std::string secret = "whsec_test", payload = R"({"id": "evt_1", "type": "invoice.paid"})";
    const i64 now = 1'700'000'000;
    const std::string header = sign_header({secret}, now, payload);
    print("1. Signing");
    print("  Webhook-Signature: {}...", header.substr(0, 40));
    const auto receive = [&](const char* label, const std::string& body, i64 at) {
        const Verdict v = verify(secret, header, body, at);
        print("  {:<24} -> ({}, {!r})", label, v.ok, v.reason);
    };
    receive("valid", payload, now + 30);
    receive("body tampered", replace_all(payload, "paid", "void"), now);
    receive("replayed 10 min later", payload, now + 600);

    print("\n2. Timing attack on the signature check (forge a valid v1 without the secret)");
    const std::string target = signature(secret, now, payload);
    const auto attack = [&](const char* label, Comparison compare) {
        const Forgery forged = timing_attack(compare, target);
        print("  {:<14} forged == real: {}   ({:,} oracle queries)", label, forged.signature == target, forged.queries);
    };
    attack("leaky ==", leaky_equals);
    attack("constant-time", constant_time_equals);

    print("\n3. Retry schedule: base 60 s, x2, cap 6 h");
    std::vector<std::string> minutes;
    for (const double d : retry_delays(12)) minutes.push_back(f("{:.0f}", d / 60));
    print("  delays (min): {}", join(minutes, ", "));
    print("  attempts within 3 days: {}", attempts_within(3 * 86'400));

    print("\n4. Retry storm: 10,000 events, endpoint down 30 min, then 50 req/s");
    for (const Jitter jitter : {Jitter::None, Jitter::Equal, Jitter::Full}) {
        const Storm r = simulate_storm(10'000, 1800, 50, jitter, 1);
        const std::string done =
            r.delivered == 10'000 ? f("{:.0f} min", r.all_delivered_s / 60) : "never (30 attempts exhausted)";
        print(
            "  jitter {:<5} attempts {:>7,}  peak after recovery {:>6,} req/s  delivered in 24 h {:>6,}  all delivered "
            "after {}",
            name(jitter), r.attempts, r.peak_after_recovery, r.delivered_24h, done);
    }

    print("\n5. Receivers under at-least-once, reordered delivery (20 objects x 10 versions)");
    const std::vector<Event> events = make_events(20, 10);
    Random rng(2);
    const std::vector<Event> stream = deliver(events, rng);
    const States want = latest_state(events);
    const auto judge_receiver = [&](const char* label, auto receiver) {
        for (const Event& e : stream) receiver.handle(e);
        int stale = 0;
        for (const auto& [object, state] : want) stale += !(receiver.state.get(object) == state);
        print("  {:<14} deliveries {:,}  emails {:,} (want {:,})  objects in a stale state {}", label, stream.size(),
              receiver.emails, events.size(), stale);
    };
    judge_receiver("NaiveReceiver", NaiveReceiver{});
    judge_receiver("SafeReceiver", SafeReceiver{});

    print("\n6. Long-running operation done after 95 s: polling cost");
    const auto poll = [](const char* label, const Polling& p) {
        print("  {:<20} polls {:>3}  noticed {:5.1f} s late", label, p.polls, p.delay);
    };
    poll("every 1 s", poll_cost(95));
    poll("every 10 s", poll_cost(95, 10));
    poll("1 s, x1.5, cap 60 s", poll_cost(95, 1, 1.5));
}
