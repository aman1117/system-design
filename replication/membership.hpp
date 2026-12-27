#pragma once
/// @file
/// Failure detection and group membership, built from scratch on simulated time: the phi accrual
/// failure detector (Hayashibara, Defago, Yared and Katayama, SRDS 2004) and SWIM (Das, Gupta and
/// Motivala, DSN 2002), the two detectors behind Cassandra, Akka, Consul, Serf and Nomad.
///
/// Every replication scheme in this folder starts with "is that node dead?". A crashed node and a
/// slow one look the same from outside, so no detector is both complete (every crash detected) and
/// accurate (no live node ever suspected). Each design below picks a different way to trade detection
/// time against false positives and network load.
///
///   PhiAccrual         keeps a sliding window of heartbeat inter-arrival times, fits a normal
///                      distribution and outputs phi = -log10(P(a heartbeat arrives even later));
///                      the application picks a threshold (phi >= 8 means "about 1e-8 chance that
///                      this is a mistake" IF arrivals really are normal)
///   FixedTimeout       the baseline: suspect after a constant silence
///   heartbeat_link     a heartbeat stream with network jitter, loss and GC-like sender pauses
///   detector_run       replays a stream through a detector: mistakes (live node suspected) and
///                      detection time (crash just after a heartbeat was sent, as in the paper)
///
///   Swim               the SWIM protocol on a lossy simulated network: every protocol period each
///                      member pings one target (round-robin over a shuffled list); no ack before the
///                      timeout -> ask k random members to ping-req it; still nothing at the end of
///                      the period -> Suspect (or, without the suspicion subprotocol, Confirm dead).
///                      Updates (Alive / Suspect / Confirm with incarnation numbers) ride on pings and
///                      acks: infection-style dissemination, no extra packets. A suspected member
///                      refutes by raising its incarnation number.
///   overrides          the paper's preference rules between Alive, Suspect and Confirm messages
///   ProbeOrder         round-robin target selection, which bounds the time to detect any crash
///
///     ./run replication/membership

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/text.hpp"
#include "replication/sim.hpp"

namespace replication {

using namespace lab;

// ---------------------------------------------------------------- phi accrual

/// P(Z > z) for a standard normal Z, accurate far into the tail (1 - cdf would round to 0 there).
inline double normal_sf(double z) { return 0.5 * std::erfc(z / std::sqrt(2.0)); }

/// -log10(p), for a probability that may be too small to represent.
inline double phi_of(double p) { return -std::log10(std::max(p, 1e-320)); }

/// The z with -log10(P(Z > z)) = phi: halve an interval that contains it, 200 times.
inline double z_for_phi(double phi) {
    static std::map<double, double> known;  // detector_run asks for the same phi at every heartbeat
    const auto [entry, is_new] = known.try_emplace(phi, 0.0);
    if (is_new) {
        double lo = -10, hi = 40;
        for (int i = 0; i < 200; ++i) {
            const double mid = (lo + hi) / 2;
            if (phi_of(normal_sf(mid)) < phi) lo = mid;
            else hi = mid;
        }
        entry->second = (lo + hi) / 2;
    }
    return entry->second;
}

/// The phi accrual failure detector of Hayashibara et al.
///
/// phi(now) = -log10(P_later(now - T_last)) with P_later(t) = 1 - F(t), where F is the CDF of a normal
/// distribution whose mean and variance come from the last `window` inter-arrival times (kept with a
/// running sum and sum of squares, as in the paper). min_std_ms and acceptable_pause_ms are Akka's two
/// production guards: a floor on the standard deviation and a pause added to the mean, so that a very
/// regular link does not get a hair trigger.
class PhiAccrual {
  public:
    explicit PhiAccrual(std::size_t window = 1000, double min_std_ms = 0, double acceptable_pause_ms = 0)
        : window_(window), min_std_ms_(min_std_ms), acceptable_pause_ms_(acceptable_pause_ms) {}

    void heartbeat(double t) {
        if (last_) add(t - *last_);
        last_ = t;
    }

    /// The normal distribution of the time between two heartbeats, as learned from the window.
    struct Fit {
        double mu, sigma;  ///< mean and standard deviation (ms)
    };
    /// Needs at least two heartbeats.
    Fit fit() const {
        const auto n = static_cast<double>(intervals_.size());
        const double mean = sum_ / n, variance = std::max(sum_sq_ / n - mean * mean, 0.0);
        return {mean + acceptable_pause_ms_, std::max(std::sqrt(variance), min_std_ms_)};
    }

    /// Suspicion level at time t_now: -log10 of the probability that a normal variable with the mean
    /// and standard deviation of fit() is larger than the silence so far, t_now - (time of the last
    /// heartbeat). It only grows while the silence lasts, and is capped at 320 (the tail is clamped at
    /// 1e-320). No side effects. Hayashibara et al. 2004. README section 14; graded by check section 8
    /// ("phi == -log10 of the numerically integrated normal tail").
    double phi(double t_now) const {
        const auto [mu, sigma] = fit();
        const double z = (t_now - *last_ - mu) / std::max(sigma, 1e-9);
        return phi_of(normal_sf(z));  // -log10 of P(Z > z), Z standard normal
    }

    /// The silence after which phi reaches `threshold`. Between heartbeats phi only grows, so a
    /// threshold on phi IS an adaptive timeout.
    double timeout(double threshold) const {
        const auto [mu, sigma] = fit();
        return mu + z_for_phi(threshold) * sigma;
    }
    double last() const { return *last_; }

  private:
    void add(double interval) {
        intervals_.push_back(interval);
        sum_ += interval;
        sum_sq_ += interval * interval;
        if (intervals_.size() <= window_) return;
        const double old = intervals_.front();
        intervals_.pop_front();
        sum_ -= old;
        sum_sq_ -= old * old;
    }

    std::size_t window_;
    double min_std_ms_, acceptable_pause_ms_;
    std::deque<double> intervals_;
    double sum_ = 0, sum_sq_ = 0;
    std::optional<double> last_;
};

/// Suspect after timeout_ms of silence, whatever the link looks like.
class FixedTimeout {
  public:
    explicit FixedTimeout(double timeout_ms) : timeout_ms_(timeout_ms) {}
    void heartbeat(double) {}
    double timeout(double = 0) const { return timeout_ms_; }

  private:
    double timeout_ms_;
};

/// When the heartbeats of one monitored process left and arrived (ms), in order of arrival.
struct Heartbeats {
    std::vector<double> sends, arrivals;
};
struct Pauses {
    double probability = 0;  ///< of a pause before one heartbeat
    double ms = 0;           ///< its typical length
};
struct Link {
    double jitter_ms = 5;  ///< the network adds 1 ms + |N(0, jitter_ms)|
    double loss = 0;       ///< and drops each heartbeat with this probability
    Pauses minor_gc = {};  ///< the process stops for Exp(mean ms)
    Pauses major_gc = {};  ///< the process stops for a log-normal time with median ms (sigma 0.5)
};
/// Two links that one fleet-wide setting has to serve: a quiet one, and a busy JVM with frequent
/// short stop-the-world pauses (one heartbeat in five waits Exp(150 ms)) and rare long ones.
inline const Link QUIET = {.jitter_ms = 5};
inline const Link BUSY = {.jitter_ms = 5, .loss = 0.001, .minor_gc = {0.2, 150}, .major_gc = {0.0005, 1500}};

/// Send n heartbeats over the link, one every interval_ms. A paused process sends late, and its timer
/// then resumes from the late send.
inline Heartbeats heartbeat_link(int n, int seed, const Link& link, double interval_ms = 1000) {
    Random rng(seed);
    const auto happens = [&](const Pauses& p) { return p.probability > 0 && rng.random() < p.probability; };
    std::vector<std::pair<double, double>> heartbeats;  // (arrival, send)
    double t = 0;
    for (int i = 0; i < n; ++i) {
        t += interval_ms;
        if (happens(link.minor_gc)) t += rng.expovariate(1.0 / link.minor_gc.ms);
        if (happens(link.major_gc)) t += link.major_gc.ms * std::exp(rng.gauss(0.0, 0.5));
        if (rng.random() < link.loss) continue;
        heartbeats.push_back({t + 1.0 + std::fabs(rng.gauss(0.0, link.jitter_ms)), t});
    }
    std::sort(heartbeats.begin(), heartbeats.end());
    Heartbeats h;
    for (const auto& [arrival, send] : heartbeats) {
        h.arrivals.push_back(arrival);
        h.sends.push_back(send);
    }
    return h;
}

struct DetectorScore {
    int gaps = 0;          ///< between two heartbeats, after the warm-up
    int mistakes = 0;      ///< gaps during which the detector already suspected the (live) process
    double per_hour = 0;   ///< mistakes per hour
    double fraction = 0;   ///< mistakes per gap
    double detect_ms = 0;  ///< mean time from a crash to the suspicion
};
/// Replay a heartbeat stream through a detector (PhiAccrual or FixedTimeout).
///
/// A mistake is a gap longer than the detector's timeout at that moment. detect_ms takes the worst
/// case the paper measures, a crash right after heartbeat i was sent (it still arrives):
/// arrival_i + timeout_i - send_i. The first `warmup` heartbeats only fill the window (the paper drops
/// its warm-up as well).
template <class Detector>
DetectorScore detector_run(const Heartbeats& h, Detector&& detector, double threshold = 8, std::size_t warmup = 1000) {
    DetectorScore s;
    double detect = 0;
    for (std::size_t i = 0; i < h.arrivals.size(); ++i) {
        detector.heartbeat(h.arrivals[i]);
        if (i < warmup || i + 1 >= h.arrivals.size()) continue;
        const double timeout = detector.timeout(threshold);
        ++s.gaps;
        s.mistakes += h.arrivals[i + 1] - h.arrivals[i] > timeout;
        detect += h.arrivals[i] + timeout - h.sends[i];
    }
    const double hours = (h.arrivals.back() - h.arrivals[warmup]) / 3.6e6;
    s.per_hour = s.mistakes / hours;
    s.fraction = static_cast<double>(s.mistakes) / s.gaps;
    s.detect_ms = detect / s.gaps;
    return s;
}

// ---------------------------------------------------------------- SWIM: what members tell each other

/// The paper's Alive, Suspect and Confirm (= dead).
enum class Status { Alive, Suspect, Dead };
inline std::string message_name(Status s) {
    return s == Status::Alive ? "Alive" : s == Status::Suspect ? "Suspect" : "Confirm";
}

/// An opinion about one member. Only the member itself raises its incarnation number.
struct Update {
    Status status = Status::Alive;
    int incarnation = 0;
    bool operator==(const Update&) const = default;
};

/// SWIM section 4.2: does the update `fresh` replace what is `known` about the same member? Alive(i)
/// beats Suspect(j) and Alive(j) if i > j; Suspect(i) beats Suspect(j) if i > j and Alive(j) if
/// i >= j; Confirm beats everything, and nothing beats Confirm.
inline bool overrides(const Update& fresh, const Update& known) {
    if (known.status == Status::Dead) return false;  // nothing overrides Confirm
    if (fresh.status == Status::Dead) return true;   // Confirm overrides everything else
    if (fresh.status == Status::Suspect && known.status == Status::Alive) return fresh.incarnation >= known.incarnation;
    return fresh.incarnation > known.incarnation;  // Alive over anything, or Suspect over Suspect
}

/// SWIM section 4.3: probe targets round-robin over a randomly shuffled membership list, reshuffled
/// after each full traversal. Each member is probed once per traversal, so two probes of the same
/// target are at most 2m - 1 protocol periods apart, where m is the number of targets in the list (the
/// other members): first in one traversal, last in the next. With round_robin = false targets are
/// drawn uniformly at random (the basic protocol): the same average, but no bound.
class ProbeOrder {
  public:
    std::vector<int> members;

    ProbeOrder(std::vector<int> others, Random& rng, bool round_robin = true)
        : members(std::move(others)), round_robin_(round_robin) {
        rng.shuffle(members);
    }

    void remove(int member) {
        const auto it = std::find(members.begin(), members.end(), member);
        if (it == members.end()) return;
        if (static_cast<std::size_t>(it - members.begin()) < next_) --next_;
        members.erase(it);
    }
    /// Whom to probe now; nothing if everybody else is gone.
    std::optional<int> next(Random& rng) {
        if (members.empty()) return std::nullopt;
        if (!round_robin_) return rng.choice(members);
        if (next_ >= members.size()) {
            rng.shuffle(members);
            next_ = 0;
        }
        return members[next_++];
    }

  private:
    bool round_robin_;
    std::size_t next_ = 0;
};

/// 0, 1, ..., n - 1 without `me`.
inline std::vector<int> everyone_but(int me, int n) {
    std::vector<int> others;
    for (int i = 0; i < n; ++i)
        if (i != me) others.push_back(i);
    return others;
}

// ---------------------------------------------------------------- SWIM: the protocol

struct SwimOptions {
    double loss = 0;          ///< every message (ping, ping-req, ack) is lost with this probability
    int k = 3;                ///< members asked to ping-req the target
    double period_ms = 1000;  ///< protocol period T'
    double timeout_ms = 50;   ///< direct-ping timeout before the indirect probe (well below T' / 3)
    int lambda = 3;           ///< one member passes on an update at most lambda * ceil(ln(n + 1)) times
    int suspicion_mult = 3;   ///< suspicion timeout = suspicion_mult * ceil(ln(n + 1)) protocol periods
    bool suspicion = true;    ///< false = basic SWIM: no ack in a period -> Confirm dead at once
    bool round_robin = true;
    bool aligned = false;           ///< all members start their periods together, not at random moments
    std::size_t max_piggyback = 6;  ///< updates carried per message (the paper's prototype: 6)
};

/// SWIM on a simulated network. Times in ms; the one-way delay is 0.5 ms + Exp(1 ms).
class Swim {
  public:
    struct Rumour {
        Update update;
        int sent = 0;  ///< how often this member has passed it on
    };
    struct Probe {
        i64 number;
        int target;
        bool acked = false;
    };
    struct Member {
        int id;
        ProbeOrder order;
        std::vector<Update> view;         ///< what this member believes about each member
        int incarnation = 0;              ///< its own
        Dict<int, Rumour> buffer = {};    ///< updates it still gossips, by subject
        bool up = true;                   ///< the process is running
        double paused_until = 0;          ///< a GC-like stop-the-world pause
        bool evicted = false;             ///< it was (falsely) confirmed dead
        std::optional<Probe> probe = {};  ///< of the current period
    };
    struct Message {
        enum Kind { Ping, PingReq, Ack } kind;
        int from, to;
        i64 probe = 0;   ///< number of the probe it belongs to
        int about = -1;  ///< PingReq: the member to ping; Ping, Ack: the member that asked for it (-1: nobody)
    };
    struct Change {
        double t;
        int observer, subject;
        Status status;
    };
    struct TraceLine {
        std::string text;
        i64 probe = 0;  ///< the probe a message belongs to; 0 for other events
    };

    const double period_ms, suspicion_ms;
    std::vector<Member> members;
    i64 sent = 0, probes = 0;
    i64 failed_probes = 0;                        ///< probes of a live member that got no ack
    std::vector<Change> changes;                  ///< every change of opinion, in time order
    std::optional<std::vector<TraceLine>> trace;  ///< set it to an empty list to record what happens
    std::vector<Message> drop_once;               ///< messages to lose on purpose, for demos

    Swim(int n, int seed, const SwimOptions& options = {})
        : period_ms(options.period_ms),
          suspicion_ms(options.suspicion_mult * std::ceil(std::log(n + 1)) * options.period_ms),
          options_(options),
          sends_per_update_(options.lambda * static_cast<int>(std::ceil(std::log(n + 1)))),
          rng_(seed) {
        const std::vector<Update> all_alive(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i)
            members.push_back({i, ProbeOrder(everyone_but(i, n), rng_, options.round_robin), all_alive});
        for (int i = 0; i < n; ++i) {
            const double phase = options.aligned ? 0.0 : rng_.uniform(0, period_ms);
            sim_.at(phase, [=, this] { period(i); });
        }
    }
    Swim(const Swim&) = delete;  // the scheduled events refer to this object
    Swim& operator=(const Swim&) = delete;

    void run_until(double t_end) { sim_.run_to(t_end); }
    Random& rng() { return rng_; }

    // ---- experiments

    void crash(int id) {
        members[id].up = false;
        log(0, "{} CRASHES", id);
    }
    /// Stop the world: the member neither answers nor probes for duration_ms.
    void pause(int id, double duration_ms) {
        members[id].paused_until = sim_.now + duration_ms;
        log(0, "{} PAUSES for {:,.0f} ms", id, duration_ms);
    }
    std::vector<int> live() const {
        std::vector<int> out;
        for (const Member& m : members)
            if (m.up && !m.evicted) out.push_back(m.id);
        return out;
    }
    /// The first time anybody marked `subject` as `at_least` this bad (Suspect includes Confirm).
    std::optional<double> first_time(int subject, Status at_least) const {
        for (const Change& c : changes)
            if (c.subject == subject && c.status >= at_least) return c.t;
        return std::nullopt;
    }
    /// The time at which the last of `observers` did so; nothing if one of them never did.
    std::optional<double> all_know_time(int subject, Status at_least, const std::vector<int>& observers) const {
        std::map<int, double> first;
        for (const Change& c : changes)
            if (c.subject == subject && c.status >= at_least) first.try_emplace(c.observer, c.t);
        double last = 0;
        for (const int o : observers) {
            const auto it = first.find(o);
            if (it == first.end()) return std::nullopt;
            last = std::max(last, it->second);
        }
        return last;
    }

  private:
    using Gossip = std::vector<std::pair<int, Update>>;  // (subject, update) pairs that ride on a message

    template <class... A>
    void log(i64 probe, std::string_view spec, const A&... a) {
        if (trace) trace->push_back({rstrip(f("  t={:8.1f} ms  ", sim_.now) + f(spec, a...)), probe});
    }
    static std::string kind_name(Message::Kind k) {
        return k == Message::Ping ? "ping" : k == Message::PingReq ? "ping-req" : "ack";
    }

    // ---- one protocol period

    void period(int id) {
        Member& m = members[id];
        if (!m.up || m.evicted) return;
        if (sim_.now < m.paused_until) {  // the timer fires late, after the pause
            sim_.at(m.paused_until, [=, this] { period(id); });
            return;
        }
        sim_.after(period_ms, [=, this] { period(id); });
        const std::optional<int> target = m.order.next(rng_);
        if (!target) return;
        const i64 number = ++probes;
        m.probe = Probe{number, *target};
        log(0, "period   {:>2} probes {}", id, *target);
        send({Message::Ping, id, *target, number});
        sim_.after(options_.timeout_ms, [=, this] { ask_helpers(id, number); });
        sim_.after(period_ms - 1e-6, [=, this] { end_of_period(id, number); });
    }
    bool still_silent(const Member& m, i64 number) const {
        return m.up && m.probe && m.probe->number == number && !m.probe->acked;
    }

    /// No ack yet: ask k others to ping the target, in case only the link between us is bad.
    void ask_helpers(int id, i64 number) {
        const Member& m = members[id];
        if (!still_silent(m, number)) return;
        const int target = m.probe->target;
        std::vector<int> others = m.order.members;
        std::erase(others, target);
        const i64 k = std::min(options_.k, static_cast<int>(others.size()));
        for (const int helper : rng_.sample(others, k)) send({Message::PingReq, id, helper, number, target});
    }
    void end_of_period(int id, i64 number) {
        Member& m = members[id];
        if (!still_silent(m, number) || m.evicted) return;
        const int target = m.probe->target;
        if (members[target].up && !members[target].evicted) ++failed_probes;
        _apply(m, target, {options_.suspicion ? Status::Suspect : Status::Dead, m.view[target].incarnation});
    }

    // ---- messages

    void send(const Message& msg) {
        ++sent;
        const Gossip gossip = pick_gossip(members[msg.from]);
        const auto same = [&](const Message& d) { return d.kind == msg.kind && d.from == msg.from && d.to == msg.to; };
        const bool on_purpose = std::erase_if(drop_once, same) > 0;
        if (on_purpose || rng_.random() < options_.loss) {
            log(msg.probe, "{:8} {:>2} -> {:<2} LOST", kind_name(msg.kind), msg.from, msg.to);
            return;
        }
        sim_.after(0.5 + rng_.expovariate(1.0), [=, this] { deliver(msg, gossip); });
    }
    /// Up to max_piggyback updates to ride on a message, the least-gossiped first. An update that has
    /// been sent often enough is dropped.
    Gossip pick_gossip(Member& m) {
        Gossip out;
        if (m.buffer.empty()) return out;
        std::vector<int> subjects = m.buffer.keys();
        const auto less_sent = [&](int a, int b) { return m.buffer.at(a).sent < m.buffer.at(b).sent; };
        std::stable_sort(subjects.begin(), subjects.end(), less_sent);
        if (subjects.size() > options_.max_piggyback) subjects.resize(options_.max_piggyback);
        for (const int subject : subjects) {
            Rumour& r = m.buffer.at(subject);
            out.push_back({subject, r.update});
            if (++r.sent >= sends_per_update_) m.buffer.erase(subject);
        }
        return out;
    }
    void deliver(const Message& msg, const Gossip& gossip) {
        Member& m = members[msg.to];
        if (!m.up || sim_.now < m.paused_until) return;
        if (trace) {
            const std::string whom = msg.kind == Message::PingReq ? f(" (for {})", msg.about) : "";
            const std::string updates = gossip.empty() ? "" : f(", carries {} update(s)", gossip.size());
            log(msg.probe, "{:8} {:>2} -> {:<2}{}{}", kind_name(msg.kind), msg.from, msg.to, whom, updates);
        }
        for (const auto& [subject, update] : gossip) _apply(m, subject, update);
        if (m.evicted) return;
        const bool for_somebody_else = msg.about != -1 && msg.about != m.id;
        if (msg.kind == Message::Ping) send({Message::Ack, m.id, msg.from, msg.probe, msg.about});
        else if (msg.kind == Message::PingReq) send({Message::Ping, m.id, msg.about, msg.probe, msg.from});
        else if (for_somebody_else) send({Message::Ack, m.id, msg.about, msg.probe, msg.about});  // pass it on
        else if (m.probe && m.probe->number == msg.probe) m.probe->acked = true;
    }

    // ---- membership state

    /// Take in `update` about `subject` at member m. About another member: if it overrides() m's view,
    /// store it, record the change, put it in m's buffer to gossip it further, stop probing a Dead
    /// subject and start the suspicion timer of a Suspect one. About m itself: Confirm means that m has
    /// been evicted; a Suspect with an incarnation >= its own is refuted: m raises its incarnation
    /// above it and gossips Alive (other updates about itself are old news).
    /// README section 14; graded by check section 8 (false removals under loss, spread of an update,
    /// every crash removed everywhere).
    void _apply(Member& m, int subject, const Update& update) {
        if (subject == m.id) {
            if (update.status == Status::Dead && !m.evicted) {
                m.evicted = true;
                record(m.id, subject, update.status);
            }
            if (update.status == Status::Suspect && update.incarnation >= m.incarnation) {
                m.incarnation = update.incarnation + 1;
                m.buffer[m.id] = {{Status::Alive, m.incarnation}};
                log(0, "{} hears it is suspected -> Alive, incarnation {}", m.id, m.incarnation);
            }
            return;
        }
        if (!overrides(update, m.view[subject])) return;
        m.view[subject] = update;
        m.buffer[subject] = {update};
        record(m.id, subject, update.status);
        if (update.status == Status::Dead) m.order.remove(subject);
        if (update.status == Status::Suspect)
            sim_.after(suspicion_ms, [=, this, id = m.id] { suspicion_timeout(id, subject, update); });
    }
    void record(int observer, int subject, Status status) {
        changes.push_back({sim_.now, observer, subject, status});
        log(0, "{} marks {} {}", observer, subject, message_name(status));
    }
    void suspicion_timeout(int id, int subject, const Update& suspicion) {
        Member& m = members[id];
        if (m.up && !m.evicted && m.view[subject] == suspicion)
            _apply(m, subject, {Status::Dead, suspicion.incarnation});
    }

    SwimOptions options_;
    int sends_per_update_;
    Random rng_;
    Sim sim_;
};

// ---------------------------------------------------------------- closed forms

/// P(a probe of a live member gets no ack). The direct probe needs 2 messages, ping and ack, so it
/// fails with probability 1 - q^2; each of the k detours needs 4 (ping-req, ping, ack, ack) and fails
/// with probability 1 - q^4; all of them must fail.
inline double false_probe_formula(double loss, int k) {
    const double q = 1 - loss;
    return (1 - std::pow(q, 2)) * std::pow(1 - std::pow(q, 4), k);
}
/// Expected protocol periods until some member probes a crashed one, with uniformly random targets:
/// each of the n - 1 others misses it with probability 1 - 1/(n - 1). Tends to e/(e - 1) as n grows.
inline double first_detection_formula(int n) { return 1.0 / (1.0 - std::pow(1.0 - 1.0 / (n - 1), n - 1)); }

// ---------------------------------------------------------------- experiments

/// All in protocol periods; empty if it did not happen (or was not waited for).
struct Detection {
    std::optional<double> first;    ///< from the crash to the first suspicion anywhere
    std::optional<double> spread;   ///< from there until every live member suspects it
    std::optional<double> removed;  ///< from the crash until every live member has removed it
};
enum class WaitFor { First, Suspected, Removed };

/// Crash one random member just before a period boundary of an aligned group, and measure. The
/// simulation ends as soon as what `wait` asks for has happened.
inline Detection detection_run(int n, int seed, WaitFor wait = WaitFor::Removed,
                               SwimOptions options = {.round_robin = false}, int periods_before = 3) {
    options.aligned = true;
    Swim sim(n, seed, options);
    const double period = sim.period_ms, crash = periods_before * period - 1.0;
    sim.run_until(crash);
    const int victim = static_cast<int>(sim.rng().randrange(n));
    sim.crash(victim);
    Detection d;
    const double limit = crash + (2 * n + 20) * period + sim.suspicion_ms;
    for (double t = crash; t < limit;) {
        t += period;
        sim.run_until(t);
        std::vector<int> others = sim.live();
        std::erase(others, victim);
        const std::optional<double> first = sim.first_time(victim, Status::Suspect);
        const std::optional<double> known = sim.all_know_time(victim, Status::Suspect, others);
        const std::optional<double> gone = sim.all_know_time(victim, Status::Dead, others);
        if (first) d.first = (*first - crash) / period;
        if (first && wait == WaitFor::First) break;
        if (known) d.spread = (*known - *first) / period;
        if (known && wait == WaitFor::Suspected) break;
        if (gone) d.removed = (*gone - crash) / period;
        if (gone) break;
    }
    return d;
}

struct FalsePositives {
    i64 probes = 0, failed = 0;  ///< failed: a live member was probed and no ack came back
    double fail_rate = 0;
    double msgs_per_member_period = 0;
    std::size_t removed = 0;  ///< live members that somebody declared dead
    std::size_t live = 0;     ///< group size at the end
};
/// Nobody crashes, but messages get lost: how many live members does the group throw out?
inline FalsePositives false_positive_run(int n, int seed, int periods, const SwimOptions& options) {
    Swim sim(n, seed, options);
    sim.run_until(periods * sim.period_ms);
    FalsePositives r;
    r.probes = sim.probes;
    r.failed = sim.failed_probes;
    r.fail_rate = static_cast<double>(r.failed) / static_cast<double>(r.probes);
    r.msgs_per_member_period = static_cast<double>(sim.sent) / (n * periods);
    std::set<int> removed;
    for (const Swim::Change& c : sim.changes)
        if (c.status == Status::Dead) removed.insert(c.subject);
    r.removed = removed.size();
    r.live = sim.live().size();
    return r;
}

/// The largest number of periods between two probes of the same target by one member.
inline int probe_gaps(int n, int periods, int seed, bool round_robin) {
    Random rng(seed);
    int worst = 0;
    for (int me = 0; me < n; ++me) {
        ProbeOrder order(everyone_but(me, n), rng, round_robin);
        std::map<int, int> last;
        for (int p = 0; p < periods; ++p) {
            const int target = *order.next(rng);
            if (const auto it = last.find(target); it != last.end()) worst = std::max(worst, p - it->second);
            last[target] = p;
        }
    }
    return worst;
}

}  // namespace replication
