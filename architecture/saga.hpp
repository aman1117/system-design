#pragma once
/// @file
/// An orchestrated saga from scratch: a trip booking (flight + hotel + payment) that is
/// all-or-nothing without a distributed transaction, over an unreliable network, with an
/// orchestrator that can crash at any point and resume from its durable log.
///
/// What it builds:
///   - Three services (InventoryService for flights and for hotels, PaymentService) with local state
///     and an idempotency table: a retried request returns the stored result instead of executing
///     twice. Reservations are *holds* (a semantic lock: "held" is visible to everyone) that are
///     later confirmed or cancelled.
///   - Network: every call can lose the request (nothing happened) or lose the response (it DID
///     happen, you just don't know). Both look like a timeout to the caller.
///   - Orchestrator: runs the steps in order and writes every decision to a SagaLog *before* acting
///     on it. Steps 1-2 are compensatable (cancel the hold), step 3 (charge) is the PIVOT: once it
///     succeeds the saga can only go forward; steps 4-5 (confirm) are retriable and are retried until
///     they succeed. If a step before the pivot fails, the orchestrator runs the compensations of
///     every step it STARTED, in reverse order.
///   - Crash recovery: a new Orchestrator rebuilds the saga's state from the log and continues;
///     re-sending a step whose outcome is unknown is safe because of the idempotency key.
///   - Tombstones: cancelling a reservation that never arrived records the key as cancelled, so a
///     delayed reserve with that key is refused instead of leaking a seat.
///
/// Key idea: no step is ever "undone"; it is *compensated* by a new, semantically inverse step.
/// Correctness rests on three things: a durable log, idempotent steps, and a pivot.
///
/// Programs: saga.cpp runs hundreds of sagas with and without each ingredient, saga_visual.cpp shows
/// one saga message by message.

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"

namespace architecture {

using namespace lab;

// ---------------------------------------------------------------- what can go wrong

/// The caller got no answer. The request may or may not have executed.
struct Timeout : std::runtime_error {
    Timeout() : std::runtime_error("timeout") {}
};
/// The orchestrator process died.
struct Crash : std::runtime_error {
    Crash() : std::runtime_error("orchestrator crashed") {}
};
/// A step failed. If the service said so (`definitive`), nothing happened; otherwise it may have.
struct StepFailed : std::runtime_error {
    StepFailed(const std::string& why, bool definitive) : std::runtime_error(why), definitive(definitive) {}
    bool definitive;
};
/// A definitive "no" from a service: sold out, insufficient funds, cancelled key.
struct BusinessError : StepFailed {
    explicit BusinessError(const std::string& why) : StepFailed(why, true) {}
};
/// A compensatable step kept timing out: its outcome is unknown, so it must be compensated.
struct GiveUp : StepFailed {
    GiveUp() : StepFailed("gave up", false) {}
};

// ---------------------------------------------------------------- services

/// What the orchestrator asks a service to do. Only the fields the operation needs are set.
struct Request {
    std::string op;            ///< "reserve", "confirm", "cancel", "charge" or "refund"
    std::string key;           ///< idempotency key: "<saga>:<the step that created the hold or charge>"
    std::string item = "";     ///< reserve: which flight or hotel
    std::string account = "";  ///< charge: who pays
    int amount = 0;            ///< charge: how much, in dollars
};

/// Every service keeps an idempotency table in front of its real operations: a request seen before
/// gets the stored answer, so retrying is always safe.
class Service {
  public:
    explicit Service(std::string service_name, bool idempotent = true)
        : name(std::move(service_name)), idempotent_(idempotent) {}
    virtual ~Service() = default;

    std::string handle(const Request& r) {
        const std::pair<std::string, std::string> id{r.op, r.key};
        if (const auto it = seen_.find(id); idempotent_ && it != seen_.end()) {
            if (it->second.refused) throw BusinessError(it->second.answer);
            return it->second.answer;
        }
        ++executions;
        try {
            const std::string answer = perform(r);
            seen_[id] = {answer, false};
            return answer;
        } catch (const BusinessError& refusal) {
            seen_[id] = {refusal.what(), true};
            throw;
        }
    }

    std::string name;
    int executions = 0;  ///< operations really performed, repeats not counted

  protected:
    /// The real operation; throws BusinessError if the business says no.
    virtual std::string perform(const Request& r) = 0;

  private:
    struct Stored {
        std::string answer;
        bool refused = false;
    };
    bool idempotent_;
    std::map<std::pair<std::string, std::string>, Stored> seen_;
};

/// Flights or hotel rooms: a capacity per item, and holds named by the key that created them.
class InventoryService : public Service {
  public:
    enum class Status { Held, Confirmed, Cancelled };
    struct Hold {
        std::string item;
        Status status = Status::Held;
    };
    static std::string status_name(Status s) {
        return s == Status::Held ? "held" : s == Status::Confirmed ? "confirmed" : "cancelled";
    }

    InventoryService(const std::string& service_name, Dict<std::string, int> item_capacity, bool idempotent = true)
        : Service(service_name, idempotent), capacity(std::move(item_capacity)), available(capacity) {}

    std::string reserve(const std::string& key, const std::string& item) {
        if (tombstones.count(key)) throw BusinessError("cancelled before it arrived");
        if (available.at(item) <= 0) throw BusinessError(item + " sold out");
        --available[item];
        holds[key].push_back({item, Status::Held});
        return name + "-hold-" + key;
    }
    std::string confirm(const std::string& key) {
        holds.at(key).back().status = Status::Confirmed;
        return "confirmed";
    }
    std::string cancel(const std::string& key) {
        if (!holds.contains(key)) {
            tombstones.insert(key);
            return "tombstoned";
        }
        Hold& hold = holds.at(key).back();
        if (hold.status != Status::Cancelled) {
            hold.status = Status::Cancelled;
            ++available[hold.item];
        }
        return "cancelled";
    }

    std::vector<Hold> active_holds(const std::string& key) const {
        std::vector<Hold> out;
        for (const Hold& h : holds.get(key))
            if (h.status != Status::Cancelled) out.push_back(h);
        return out;
    }

    Dict<std::string, int> capacity, available;
    Dict<std::string, std::vector<Hold>> holds;
    std::set<std::string> tombstones;  ///< keys cancelled before their reservation arrived

  protected:
    std::string perform(const Request& r) override {
        if (r.op == "reserve") return reserve(r.key, r.item);
        if (r.op == "confirm") return confirm(r.key);
        if (r.op == "cancel") return cancel(r.key);
        throw std::invalid_argument(name + " cannot " + r.op);
    }
};

class PaymentService : public Service {
  public:
    struct Charge {
        std::string account;
        int amount = 0;
        bool refunded = false;
    };

    explicit PaymentService(Dict<std::string, int> account_balances, bool idempotent = true)
        : Service("payment", idempotent), balances(std::move(account_balances)) {}

    std::string charge(const std::string& key, const std::string& account, int amount) {
        if (tombstones.count(key)) throw BusinessError("refunded before it arrived");
        if (balances.at(account) < amount) throw BusinessError("insufficient funds");
        balances[account] -= amount;
        merchant += amount;
        charges[key].push_back({account, amount, false});
        return "charge-" + key;
    }
    std::string refund(const std::string& key) {
        if (!charges.contains(key)) {
            tombstones.insert(key);
            return "tombstoned";
        }
        Charge& c = charges.at(key).back();
        if (!c.refunded) {
            c.refunded = true;
            balances[c.account] += c.amount;
            merchant -= c.amount;
        }
        return "refunded";
    }

    /// What the customer has paid for this key, refunds deducted.
    int net_charged(const std::string& key) const {
        int sum = 0;
        for (const Charge& c : charges.get(key)) sum += c.refunded ? 0 : c.amount;
        return sum;
    }

    Dict<std::string, int> balances;
    int merchant = 0;
    Dict<std::string, std::vector<Charge>> charges;
    std::set<std::string> tombstones;

  protected:
    std::string perform(const Request& r) override {
        if (r.op == "charge") return charge(r.key, r.account, r.amount);
        if (r.op == "refund") return refund(r.key);
        throw std::invalid_argument(name + " cannot " + r.op);
    }
};

// ---------------------------------------------------------------- the network and crashes

/// Loses a request with probability p_req (nothing executes) or a response with probability p_resp
/// (it executed). Both look the same to the caller: a Timeout.
class Network {
  public:
    enum class Fault { LostRequest, LostResponse };
    /// Faults forced on the nth call of one operation, for the visual: {service, op, nth} -> fault.
    using Script = std::map<std::tuple<std::string, std::string, int>, Fault>;

    explicit Network(Random rng, double p_req = 0, double p_resp = 0, Script script = {})
        : rng_(std::move(rng)), p_req_(p_req), p_resp_(p_resp), script_(std::move(script)) {}
    virtual ~Network() = default;

    virtual std::string call(Service& service, const Request& r) {
        ++calls;
        const int nth = ++counts_[{service.name, r.op}];
        const auto forced = script_.find({service.name, r.op, nth});
        const auto lost = [&](Fault fault, double p) {
            return forced != script_.end() ? forced->second == fault : rng_.random() < p;
        };
        const std::string what = f("{}.{}({})", service.name, r.op, r.key);
        if (lost(Fault::LostRequest, p_req_)) {
            trace.push_back(what + " -> request lost");
            throw Timeout();
        }
        std::string answer;
        try {
            answer = service.handle(r);
        } catch (const BusinessError& refusal) {
            trace.push_back(what + " -> REFUSED: " + refusal.what());
            throw;
        }
        if (lost(Fault::LostResponse, p_resp_)) {
            trace.push_back(what + " -> executed, response lost");
            throw Timeout();
        }
        trace.push_back(what + " -> " + answer);
        return answer;
    }

    int calls = 0;
    std::vector<std::string> trace;  ///< what really happened to every call

  private:
    Random rng_;
    double p_req_, p_resp_;
    Script script_;
    std::map<std::pair<std::string, std::string>, int> counts_;
};

/// Kills the orchestrator right after a log record is written: with probability p, or after the
/// record numbers listed in `at` (for the check and the visual).
class CrashInjector {
  public:
    explicit CrashInjector(Random rng, double p = 0, std::set<int> at = {})
        : rng_(std::move(rng)), p_(p), at_(std::move(at)) {}

    void after_write(int n_records) {
        if (at_.erase(n_records)) throw Crash();
        if (p_ > 0 && rng_.random() < p_) throw Crash();
    }

  private:
    Random rng_;
    double p_;
    std::set<int> at_;
};

/// What one saga books.
struct Trip {
    std::string flight, hotel, account;
    int amount = 0;
};

struct LogRecord {
    std::string saga;
    /// begin, step_started, step_done, step_failed, compensating, comp_done, committed or compensated
    std::string type;
    int step = -1;            ///< index into STEPS, for the types that name a step
    std::string reason = "";  ///< step_failed: why
    bool definitive = false;  ///< step_failed: the service refused, so nothing happened
    Trip trip = {};           ///< begin: what to book
};

/// The orchestrator's durable state: an append-only list of records, written before acting. In a real
/// system this is a table or a workflow engine's history.
class SagaLog {
  public:
    virtual ~SagaLog() = default;
    virtual void append(CrashInjector& crash, const LogRecord& r) {
        records.push_back(r);
        crash.after_write(static_cast<int>(records.size()));
    }
    std::vector<LogRecord> for_saga(const std::string& saga) const {
        std::vector<LogRecord> out;
        for (const LogRecord& r : records)
            if (r.saga == saga) out.push_back(r);
        return out;
    }

    std::vector<LogRecord> records;
};

// ---------------------------------------------------------------- the orchestrator

struct Step {
    std::string name, service, op;
    std::optional<std::string> compensation;  ///< none after the pivot
    bool retry_forever = false;               ///< retriable: past the pivot only success is allowed
};
inline const std::vector<Step> STEPS = {{"reserve_flight", "flight", "reserve", "cancel", false},
                                        {"reserve_hotel", "hotel", "reserve", "cancel", false},
                                        {"charge_payment", "payment", "charge", "refund", false},  // the pivot
                                        {"confirm_flight", "flight", "confirm", std::nullopt, true},
                                        {"confirm_hotel", "hotel", "confirm", std::nullopt, true}};
inline const int PIVOT = 2;

/// Everything a new orchestrator needs to know about a saga, read from its log records alone.
struct SagaState {
    Trip trip;
    std::vector<int> started, done;  ///< steps by index
    std::vector<int> refused;        ///< steps a service definitively refused: nothing to undo
    std::vector<int> compensated;
    bool compensating = false;
    std::optional<std::string> outcome;  ///< "committed" or "compensated" once finished
};
inline bool has(const std::vector<int>& steps, int step) {
    return std::find(steps.begin(), steps.end(), step) != steps.end();
}

inline SagaState rebuild(const std::vector<LogRecord>& records) {
    SagaState s;
    for (const LogRecord& r : records) {
        if (r.type == "begin") s.trip = r.trip;
        else if (r.type == "step_started" && !has(s.started, r.step)) s.started.push_back(r.step);
        else if (r.type == "step_done") s.done.push_back(r.step);
        else if (r.type == "compensating") s.compensating = true;
        else if (r.type == "step_failed" && r.definitive) s.refused.push_back(r.step);
        else if (r.type == "comp_done") s.compensated.push_back(r.step);
        else if (r.type == "committed" || r.type == "compensated") s.outcome = r.type;
    }
    return s;
}

class Orchestrator {
  public:
    Orchestrator(std::map<std::string, Service*> services, Network& net, SagaLog& log, CrashInjector& crash,
                 int max_attempts = 3)
        : services_(std::move(services)), net_(net), log_(log), crash_(crash), max_attempts_(max_attempts) {}

    /// Record a new saga, then run it.
    std::string start(const std::string& saga, const Trip& trip) {
        log_.append(crash_, {.saga = saga, .type = "begin", .trip = trip});
        return resume(saga);
    }

    /// Drive `saga` to "committed" or "compensated" from whatever its durable log says (fresh, or
    /// after a crash at any record). Log step_started BEFORE each call; a StepFailed up to and
    /// including the pivot logs step_failed and switches to compensation: undo every started, not
    /// definitively refused step, newest first, each retried until it succeeds. Throws Crash when the
    /// process dies.
    /// README section 6; graded by architecture_check.cpp section 2 ("all-or-nothing + money
    /// conserved", "crash after EVERY log record ... same outcome").
    std::string resume(const std::string& saga) {
        SagaState s = rebuild(log_.for_saga(saga));
        if (s.outcome) return *s.outcome;
        if (!s.compensating) {
            bool failed = false;
            for (int i = 0; i < static_cast<int>(STEPS.size()); ++i) {
                if (has(s.done, i)) continue;
                log_.append(crash_, {.saga = saga, .type = "step_started", .step = i});
                const Step& step = STEPS[i];
                try {
                    call(step, step.op, saga, s.trip, step.retry_forever);
                } catch (const StepFailed& e) {  // refused (BusinessError) or timed out too often (GiveUp)
                    if (i > PIVOT) throw std::logic_error("a retriable step must not fail");
                    // A refusal is definitive: thanks to the idempotency key, nothing happened.
                    // Giving up after timeouts is not: the step may have executed.
                    const LogRecord why{.saga = saga, .type = "step_failed", .step = i, .reason = e.what(), .definitive = e.definitive};
                    log_.append(crash_, why);
                    log_.append(crash_, {.saga = saga, .type = "compensating"});
                    failed = true;
                    break;
                }
                log_.append(crash_, {.saga = saga, .type = "step_done", .step = i});
            }
            if (!failed) {
                log_.append(crash_, {.saga = saga, .type = "committed"});
                return "committed";
            }
            s = rebuild(log_.for_saga(saga));
        }
        // Compensate every step that was STARTED and not definitively refused (it may have executed),
        // newest first. Compensations are idempotent and retried forever.
        std::vector<int> undo = s.started;
        std::sort(undo.begin(), undo.end(), std::greater<>());
        for (const int i : undo) {
            const Step& step = STEPS[i];
            if (!step.compensation || has(s.compensated, i) || has(s.refused, i)) continue;
            call(step, *step.compensation, saga, s.trip, true);
            log_.append(crash_, {.saga = saga, .type = "comp_done", .step = i});
        }
        log_.append(crash_, {.saga = saga, .type = "compensated"});
        return "compensated";
    }

  private:
    /// confirm and cancel act on the hold that the reserve step created, so they share its key.
    static std::string key(const std::string& saga, const Step& step) {
        return saga + ":" + (step.service == "payment" ? "charge_payment" : "reserve_" + step.service);
    }

    /// Call the step's service and retry timeouts with the same key. Unless `forever`, give up after
    /// max_attempts: the outcome is then unknown.
    void call(const Step& step, const std::string& op, const std::string& saga, const Trip& trip, bool forever) {
        Request r{.op = op, .key = key(saga, step)};
        if (op == "reserve") r.item = step.service == "flight" ? trip.flight : trip.hotel;
        if (op == "charge") r.account = trip.account, r.amount = trip.amount;
        for (int attempts = 1;; ++attempts) {
            try {
                net_.call(*services_.at(step.service), r);
                return;
            } catch (const Timeout&) {
                if (!forever && attempts >= max_attempts_) throw GiveUp();
                if (attempts > 10'000) throw std::runtime_error("network never recovers");
            }
        }
    }

    std::map<std::string, Service*> services_;
    Network& net_;
    SagaLog& log_;
    CrashInjector& crash_;
    int max_attempts_;
};

// ---------------------------------------------------------------- simulation + invariants

struct World {
    InventoryService flight, hotel;
    PaymentService payment;
    Network net;
    SagaLog log;
    CrashInjector crash;
    int initial_money;

    std::map<std::string, Service*> services() { return {{"flight", &flight}, {"hotel", &hotel}, {"payment", &payment}}; }
};

struct SagaOptions {
    int sagas = 300;
    double p_req = 0.05, p_resp = 0.05;  ///< chance that a call loses its request / its response
    double p_crash = 0.02;               ///< chance that the orchestrator dies after a log write
    bool idempotent = true;              ///< services keep an idempotency table
    bool durable = true;                 ///< the saga log survives a crash
};

/// 100 customers with $300 to $5,000 each, 5 flights and 5 hotels with 40 to 70 places.
inline World make_world(int seed, const SagaOptions& o = {}, int n_customers = 100) {
    Random rng(seed);
    const std::vector<int> savings = {300, 1000, 2000, 5000};
    Dict<std::string, int> balances, flights, hotels;
    int money = 0;
    for (int i = 0; i < n_customers; ++i) {
        const int dollars = rng.choice(savings);
        balances["cust-" + std::to_string(i)] = dollars;
        money += dollars;
    }
    for (int i = 0; i < 5; ++i) flights["FL" + std::to_string(i)] = static_cast<int>(rng.randint(40, 70));
    for (int i = 0; i < 5; ++i) hotels["HT" + std::to_string(i)] = static_cast<int>(rng.randint(40, 70));
    return {InventoryService("flight", flights, o.idempotent),
            InventoryService("hotel", hotels, o.idempotent),
            PaymentService(balances, o.idempotent),
            Network(Random(seed + 1), o.p_req, o.p_resp),
            SagaLog(),
            CrashInjector(Random(seed + 2), o.p_crash),
            money};
}

struct SagaRun {
    std::string outcome;  ///< "committed", "compensated" or "abandoned"
    int crashes = 0;
};
/// Start a saga; after every crash a fresh orchestrator resumes it from the log. With durable = false
/// the in-flight state dies with the process and the saga is abandoned.
inline SagaRun run_one(World& w, const std::string& saga, const Trip& trip, bool durable = true, int max_attempts = 3) {
    int crashes = 0;
    do {
        Orchestrator orchestrator(w.services(), w.net, w.log, w.crash, max_attempts);
        try {
            return {crashes == 0 ? orchestrator.start(saga, trip) : orchestrator.resume(saga), crashes};
        } catch (const Crash&) {
            ++crashes;
        }
    } while (durable);
    return {"abandoned", crashes};
}

/// What must hold after any mix of faults: every saga is all or nothing, money is conserved, and no
/// seat or room is held without a trip behind it. Returns one sentence per violation.
inline std::vector<std::string> check_invariants(const World& w, const Dict<std::string, std::string>& outcomes) {
    std::vector<std::string> bad;
    using Holds = std::vector<InventoryService::Hold>;
    const auto confirmed_once = [](const Holds& h) { return h.size() == 1 && h[0].status == InventoryService::Status::Confirmed; };
    for (const auto& [saga, outcome] : outcomes) {
        const Holds seats = w.flight.active_holds(saga + ":reserve_flight");
        const Holds rooms = w.hotel.active_holds(saga + ":reserve_hotel");
        const std::string payment = saga + ":charge_payment";
        const int paid = w.payment.net_charged(payment);
        const bool charged_once = paid > 0 && w.payment.charges.get(payment).size() == 1;
        const bool ok = outcome == "committed" ? confirmed_once(seats) && confirmed_once(rooms) && charged_once
                                               : seats.empty() && rooms.empty() && paid == 0;
        if (!ok) bad.push_back(f("{} {}: flight holds {}, hotel holds {}, paid {}", saga, outcome, seats.size(), rooms.size(), paid));
    }
    int money = w.payment.merchant;
    for (const auto& [account, balance] : w.payment.balances) money += balance;
    if (money != w.initial_money) bad.push_back(f("money not conserved: {} vs {}", money, w.initial_money));
    for (const InventoryService* s : {&w.flight, &w.hotel}) {
        int held = 0, used = 0;
        for (const auto& [key, holds] : s->holds) held += static_cast<int>(s->active_holds(key).size());
        for (const auto& [item, capacity] : s->capacity) used += capacity - s->available.at(item);
        if (held != used) bad.push_back(f("{}: {} seats used but {} live holds", s->name, used, held));
    }
    return bad;
}

struct SagaStats {
    int committed = 0, compensated = 0, abandoned = 0;
    int crashes = 0, calls = 0;
    std::vector<std::string> violations;
};
/// Book many random trips one after the other, then check the invariants.
inline SagaStats simulate(int seed, const SagaOptions& o = {}) {
    World w = make_world(seed, o);
    Random rng(seed + 3);
    Dict<std::string, std::string> outcomes;
    SagaStats stats;
    for (int n = 0; n < o.sagas; ++n) {
        const std::string saga = f("trip-{:04d}", n);
        const Trip trip{.flight = f("FL{}", rng.randrange(5)),
                        .hotel = f("HT{}", rng.randrange(5)),
                        .account = f("cust-{}", rng.randrange(100)),
                        .amount = rng.choice(std::vector<int>{200, 400, 900})};
        const SagaRun run = run_one(w, saga, trip, o.durable);
        outcomes[saga] = run.outcome;
        stats.crashes += run.crashes;
        ++(run.outcome == "committed" ? stats.committed : run.outcome == "compensated" ? stats.compensated : stats.abandoned);
    }
    stats.calls = w.net.calls;
    stats.violations = check_invariants(w, outcomes);
    return stats;
}

}  // namespace architecture
