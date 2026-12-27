/// Watch a booking saga run, fail, compensate, crash and resume, one message at a time.
///
/// Part 1, a saga that must be COMPENSATED: the flight is reserved, the hotel reservation's response
/// is lost (the orchestrator retries with the same idempotency key and gets the same hold back, not a
/// second room), then the payment is refused for insufficient funds. The orchestrator logs the
/// failure and runs the compensations in reverse order: cancel the hotel, cancel the flight. Nothing
/// leaks.
///
/// Part 2, a saga that COMMITS through a crash: the orchestrator dies right after logging that the
/// payment (the pivot) succeeded. A brand-new orchestrator reads the saga log, sees that steps 1-3 are
/// done, and continues with the retriable confirmations; one confirmation request is lost and simply
/// retried.
///
/// You see each log record as it is written (the log is written BEFORE acting), each network message,
/// and the state of the three services after every step.
///
///     ./run architecture/saga_visual               (press Enter for the next step)
///     ./run architecture/saga_visual --no-pause
#include "architecture/saga.hpp"
#include "common/args.hpp"
#include "common/term.hpp"
#include "common/text.hpp"

using namespace architecture;

/// The three services of one small world: 2 seats, 2 rooms, and Alice's account.
struct Trio {
    explicit Trio(int alice_balance) : payment({{"alice", alice_balance}}) {}
    std::map<std::string, Service*> all() { return {{"flight", &flight}, {"hotel", &hotel}, {"payment", &payment}}; }

    InventoryService flight{"flight", {{"FL1", 2}}}, hotel{"hotel", {{"HT1", 2}}};
    PaymentService payment;
};

std::string holds_of(const InventoryService& s) {
    std::vector<std::string> out;
    for (const auto& [key, holds] : s.holds)
        for (const InventoryService::Hold& h : holds) out.push_back(split(key, ":")[0] + "=" + InventoryService::status_name(h.status));
    return out.empty() ? "none" : join(out, ", ");
}

/// Draw the state of the services in a box.
void show(const Trio& t) {
    const std::vector<std::string> lines = {
        f("flight FL1: {}/{} seats free; holds: {}", t.flight.available.at("FL1"), t.flight.capacity.at("FL1"), holds_of(t.flight)),
        f("hotel  HT1: {}/{} rooms free; holds: {}", t.hotel.available.at("HT1"), t.hotel.capacity.at("HT1"), holds_of(t.hotel)),
        f("payment   : alice ${}, merchant ${}; executions {}", t.payment.balances.at("alice"), t.payment.merchant, t.payment.executions)};
    int width = 0;
    for (const std::string& l : lines) width = std::max(width, static_cast<int>(l.size()));
    const std::string edge = repeat("─", width + 2);
    print("      ┌{}┐", edge);
    for (const std::string& l : lines) print("      │ {} │", ljust(l, width));
    print("      └{}┘", edge);
}

/// Prints every record as it is written, before the orchestrator acts on it.
class LoudLog : public SagaLog {
  public:
    void append(CrashInjector& crash, const LogRecord& r) override {
        std::string line = f("  LOG #{:<2} {}", records.size() + 1, r.type);
        if (r.step >= 0) line += f(" step {} ({})", r.step + 1, STEPS[r.step].name);
        if (!r.reason.empty()) line += " reason=" + repr(r.reason);
        print("{}", yellow(line));
        SagaLog::append(crash, r);
    }
};

/// Prints every message and what came back, then the state of the services.
class LoudNetwork : public Network {
  public:
    LoudNetwork(const Trio& services, Script script) : Network(Random(0), 0, 0, std::move(script)), services_(services) {}

    std::string call(Service& service, const Request& r) override {
        const auto report = [&](const std::string& result) {
            print("  orchestrator ──{}({})──▶ {}\n      {}", r.op, r.key, service.name, result);
            show(services_);
            lab::pause();
        };
        try {
            const std::string answer = Network::call(service, r);
            report(green("✓ " + answer));
            return answer;
        } catch (const Timeout&) {
            const std::string& what = trace.back();
            report(red("✗ timeout: " + what.substr(what.find("-> ") + 3)) + "  (outcome unknown to the orchestrator)");
            throw;
        } catch (const BusinessError& refusal) {
            report(red(std::string("✗ refused: ") + refusal.what()));
            throw;
        }
    }

  private:
    const Trio& services_;
};

const std::string RULE(78, '=');

void part1() {
    print("{}", RULE);
    print("PART 1: trip-A for alice ($300 in her account, the trip costs $900)");
    print("        the hotel's first response is lost; the payment is refused");
    print("{}", RULE);
    Trio services(300);
    LoudNetwork net(services, {{{"hotel", "reserve", 1}, Network::Fault::LostResponse}});
    LoudLog log;
    CrashInjector no_crash(Random(0));
    const std::string outcome = Orchestrator(services.all(), net, log, no_crash).start("trip-A", {"FL1", "HT1", "alice", 900});
    print("\n  outcome: {}. The hotel received 3 messages but executed {} operations (one reserve, one cancel); the refused charge needed no refund; "
          "every seat and room is back; alice still has ${}.",
          cyan(upper(outcome)), services.hotel.executions, services.payment.balances.at("alice"));
    lab::pause();
}

void part2() {
    print("{}", RULE);
    print("PART 2: trip-B for alice ($2,000): the orchestrator crashes right after logging");
    print("        that the payment (the pivot) succeeded; a new process resumes the saga");
    print("{}", RULE);
    Trio services(2000);
    LoudNetwork net(services, {{{"flight", "confirm", 1}, Network::Fault::LostRequest}});
    LoudLog log;
    CrashInjector crash(Random(0), 0, {7});
    try {
        Orchestrator(services.all(), net, log, crash).start("trip-B", {"FL1", "HT1", "alice", 900});
    } catch (const Crash&) {
        print("{}", red("\n  ✗✗ ORCHESTRATOR CRASHED after LOG #7. Its memory is gone; the log is not.\n"));
        lab::pause();
    }
    print("  A new orchestrator starts and replays the saga log:");
    int n = 0;
    for (const LogRecord& r : log.records) print("    #{} {}{}", ++n, r.type, r.step >= 0 ? f(" step {}", r.step + 1) : "");
    print("  -> steps 1-3 done, past the pivot: only forward from here.\n");
    lab::pause();
    const std::string outcome = Orchestrator(services.all(), net, log, crash).resume("trip-B");
    print("\n  outcome: {}. alice was charged exactly once (payment executions={}), both holds confirmed, {} log records in total.", cyan(upper(outcome)),
          services.payment.executions, log.records.size());
}

int main(int argc, char** argv) {
    Args args(argc, argv, "Watch a booking saga compensate, then one that survives a crash.");
    if (args.flag("--no-pause", "do not wait for Enter between the steps")) no_pause();
    args.done();
    part1();
    part2();
}
