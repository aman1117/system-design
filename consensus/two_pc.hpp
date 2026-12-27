#pragma once
/// @file
/// Two-phase commit (2PC) from scratch, with crashes: atomic commit across participants, the
/// presumed-abort optimization, recovery from durable logs, and the reason 2PC is called a
/// *blocking* protocol.
///
/// Phase 1: the coordinator sends PREPARE; each participant either votes NO (and aborts) or forces a
/// "prepared" record to its log, keeps its locks, and votes YES. From that moment it has given up
/// the right to decide alone. Phase 2: if every vote is YES the coordinator forces "commit" to its
/// log *before* telling anyone (that log write is the commit point), then sends COMMIT; otherwise
/// ABORT. With presumed abort, a coordinator that finds no decision in its log after a crash
/// answers ABORT.
///
/// If the coordinator dies after the participants voted YES and before they hear the decision, they
/// are stuck holding locks until it comes back: they cannot commit (someone may have voted NO) and
/// cannot abort (the coordinator may have logged COMMIT and told someone). The cooperative
/// termination protocol (ask the other participants) helps only if one of them knows the outcome or
/// has not voted. The real fix is to make the coordinator itself fault-tolerant by replicating its
/// log with consensus (Spanner, CockroachDB): then "the coordinator is down" lasts one leader
/// election.
///
/// two_pc.cpp shows the blocking case by case and measures 2,000 random transactions per variant.

#include <algorithm>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "common/random.hpp"
#include "consensus/raft.hpp"  // Sim, Range, Names

namespace consensus {

inline constexpr double TIMEOUT = 50.0;  ///< ms a participant waits before acting on silence

enum class Outcome { Commit, Abort };
inline std::string name(Outcome o) { return o == Outcome::Commit ? "commit" : "abort"; }

struct Msg {
    enum Type { Prepare, Vote, Decision, Ack, Query, Answer, PeerQuery, PeerAnswer } type;
    std::string src;
    bool yes = false;                  ///< in a Vote
    std::optional<Outcome> outcome{};  ///< in Decision, Answer and PeerAnswer; empty: "I don't know"
};

/// The coordinator or a participant: a durable log that survives a crash, and volatile state that
/// does not.
struct Party {
    std::vector<std::string> log;  ///< durable
    bool crashed = false;
    int gen = 0;  ///< a timer started under an older number is stale

    Party() = default;
    Party(const Party&) = delete;  // the network and the timers hold its address
    virtual ~Party() = default;
    virtual void receive(const Msg& m) = 0;
    bool logged(const std::string& record) const { return std::find(log.begin(), log.end(), record) != log.end(); }
    void crash() {
        crashed = true;
        ++gen;
    }
};

/// Reliable but slow delivery to live nodes; messages to a crashed node are lost.
class Net {
  public:
    Net(Sim& sim, Random rng) : sim_(sim), rng_(std::move(rng)) {}
    std::map<std::string, Party*> nodes;

    void send(const std::string& dst, const Msg& msg) {
        sim_.after(rng_.uniform(1.0, 5.0), [this, dst, msg] {
            Party& node = *nodes.at(dst);
            if (!node.crashed) node.receive(msg);
        });
    }

  private:
    Sim& sim_;
    Random rng_;
};

/// Where a scripted coordinator crash happens.
enum class CrashPoint { Never, BeforeDecision, AfterCommitLogged, AfterFirstSend };
inline std::string name(CrashPoint p) {
    static const Names names = {"never", "before_decision", "after_commit_logged", "after_first_send"};
    return names[static_cast<std::size_t>(p)];
}

struct CoordinatorConfig {
    bool log_before_send = true;                 ///< false: the classic bug (negative control)
    CrashPoint crash_point = CrashPoint::Never;  ///< scripted crash for demos ...
    double downtime = 0;                         ///< ... and how long it lasts
};

class Coordinator : public Party {
  public:
    Coordinator(Sim& sim, Net& net, Names participants, CoordinatorConfig cfg = {})
        : sim_(sim), net_(net), parts_(std::move(participants)), cfg_(cfg) {
        net.nodes["C"] = this;
    }

    void start() {
        for (const std::string& p : parts_) net_.send(p, {Msg::Prepare, "C"});
        sim_.after(3 * TIMEOUT, [this, g = gen] {
            // A participant is slow or dead: abort is always allowed.
            if (g == gen && !crashed && !decision_) decide(Outcome::Abort);
        });
    }
    void receive(const Msg& m) override {
        if (m.type == Msg::Vote && !decision_) {
            if (!m.yes) return decide(Outcome::Abort);
            yes_votes_.insert(m.src);
            if (yes_votes_.size() < parts_.size()) return;
            if (scripted_crash(CrashPoint::BeforeDecision)) return;  // all are prepared; nobody knows the outcome
            decide(Outcome::Commit);
        } else if (m.type == Msg::Ack) {
            acks_.insert(m.src);
            if (acks_.size() == parts_.size() && !logged("end")) log.push_back("end");
        } else if (m.type == Msg::Query && decision_) {
            net_.send(m.src, {Msg::Answer, "C", false, decision_});
        }
    }
    void recover() {  // volatile state is gone; the log says what happened
        crashed = false;
        yes_votes_.clear();
        acks_.clear();
        // Presumed abort: no commit record in the log means the transaction aborted.
        decision_ = logged("commit") ? Outcome::Commit : Outcome::Abort;
        if (!logged("end")) send_decision();
    }

  private:
    void decide(Outcome decision) {
        decision_ = decision;
        if (decision == Outcome::Commit) {
            if (!cfg_.log_before_send) {  // BUG: tells the participants first and logs a moment later
                send_decision();
                sim_.after(2.0, [this] {
                    if (!crashed) log.push_back("commit");
                });
                return;
            }
            // The commit point: forced to disk before anybody hears about it.
            log.push_back("commit");
            if (scripted_crash(CrashPoint::AfterCommitLogged)) return;  // decided, but only the log knows
        }
        send_decision();
    }
    void send_decision() {
        for (const std::string& p : parts_) {
            net_.send(p, {Msg::Decision, "C", false, decision_});
            if (p == parts_.front() && scripted_crash(CrashPoint::AfterFirstSend)) return;  // only P1 will hear it
        }
    }
    bool scripted_crash(CrashPoint here) {
        if (cfg_.crash_point != here) return false;
        cfg_.crash_point = CrashPoint::Never;
        crash();
        sim_.after(cfg_.downtime, [this] { recover(); });
        return true;
    }

    Sim& sim_;
    Net& net_;
    Names parts_;
    CoordinatorConfig cfg_;
    std::set<std::string> yes_votes_, acks_;
    std::optional<Outcome> decision_;
};

struct ParticipantConfig {
    bool vote_yes = true;
    bool cooperative = false;  ///< when the coordinator is silent, also ask the other participants
    bool impatient = false;    ///< BUG on purpose: aborts alone after voting YES
};

class Participant : public Party {
  public:
    Participant(std::string name, Sim& sim, Net& net, const Names& all, ParticipantConfig cfg)
        : name(std::move(name)), cfg(cfg), sim_(sim), net_(net), peers_(all) {
        std::erase(peers_, this->name);
        net.nodes[this->name] = this;
    }
    const std::string name;
    const ParticipantConfig cfg;
    std::optional<double> prepared_at, decided_at;  ///< it holds its locks between the two

    /// "init", "prepared", "commit" or "abort", read from the log: it survives a crash.
    std::string state() const {
        for (const char* record : {"commit", "abort", "prepared"})
            if (logged(record)) return record;
        return "init";
    }
    bool undecided() const { return !logged("commit") && !logged("abort"); }

    void start() { arm(); }
    void receive(const Msg& m) override {
        const std::string s = state();
        if (m.type == Msg::Prepare) {
            if (s == "init" && cfg.vote_yes) {
                log.push_back("prepared");  // forced before voting YES
                prepared_at = sim_.now;
                arm();
            } else if (s == "init") {
                finish(Outcome::Abort);
            }
            if (s == "init" || s == "prepared") net_.send("C", {Msg::Vote, name, cfg.vote_yes});
        } else if (m.type == Msg::PeerQuery) {
            if (s == "init") finish(Outcome::Abort);  // promise never to vote YES: the transaction aborts
            std::optional<Outcome> known;
            if (!undecided()) known = logged("commit") ? Outcome::Commit : Outcome::Abort;
            net_.send(m.src, {Msg::PeerAnswer, name, false, known});
        } else if (m.outcome) {  // Decision, Answer or PeerAnswer
            finish(*m.outcome);
            if (m.type == Msg::Decision) net_.send("C", {Msg::Ack, name});
        }
    }
    void recover() {
        crashed = false;
        if (undecided()) arm();  // if prepared: still bound by its YES vote; keep asking
    }

  private:
    void arm() {
        sim_.after(TIMEOUT, [this, g = ++gen] {
            if (g == gen && !crashed) on_timeout();
        });
    }
    void on_timeout() {
        if (state() == "init") return finish(Outcome::Abort);  // never voted: free to abort alone
        if (!undecided()) return;
        if (cfg.impatient) return finish(Outcome::Abort);  // BUG: a prepared participant gave up its vote
        net_.send("C", {Msg::Query, name});
        if (cfg.cooperative)
            for (const std::string& p : peers_) net_.send(p, {Msg::PeerQuery, name});
        arm();
    }
    void finish(Outcome decision) {
        if (!undecided()) return;
        log.push_back(consensus::name(decision));
        decided_at = sim_.now;
        ++gen;
    }

    Sim& sim_;
    Net& net_;
    Names peers_;
};

struct TransactionOptions {
    int n = 3;
    double p_no = 0.1;  ///< probability that a participant votes NO
    bool coord_crash = true;
    Range downtime = {50.0, 2000.0};  ///< of the coordinator, ms
    double part_crash = 0.2;          ///< probability that a participant crashes too
    bool cooperative = false, impatient = false, log_before_send = true;
    double horizon = 20'000.0;
};
struct TransactionResult {
    Names states;        ///< of every participant at the end
    bool atomic = true;  ///< not some "commit" and some "abort"
    bool valid = true;   ///< no commit despite a NO vote
    int undecided = 0;
    double lock_hold_ms = 0;  ///< the longest time between "prepared" and the decision
};

namespace detail {
inline Names participant_names(int n) {
    Names names;
    for (int i = 1; i <= n; ++i) names.push_back("P" + std::to_string(i));
    return names;
}
inline TransactionResult outcome_of(const std::deque<Participant>& parts, double horizon) {
    TransactionResult r;
    bool committed = false, aborted = false, all_yes = true;
    for (const Participant& p : parts) {
        r.states.push_back(p.state());
        committed |= p.logged("commit"), aborted |= p.logged("abort"), all_yes &= p.cfg.vote_yes;
        r.undecided += p.undecided();
        if (p.prepared_at) r.lock_hold_ms = std::max(r.lock_hold_ms, p.decided_at.value_or(horizon) - *p.prepared_at);
    }
    r.atomic = !(committed && aborted);
    r.valid = !(committed && !all_yes);
    return r;
}
}  // namespace detail

/// One transaction with random votes and random crash times.
inline TransactionResult run_transaction(i64 seed, const TransactionOptions& o = {}) {
    Random rng(seed);
    Sim sim;
    Net net(sim, Random(rng.random()));
    const Names names = detail::participant_names(o.n);
    std::deque<Participant> parts;
    for (const std::string& p : names)
        parts.emplace_back(p, sim, net, names, ParticipantConfig{rng.random() >= o.p_no, o.cooperative, o.impatient});
    Coordinator coord(sim, net, names, {.log_before_send = o.log_before_send});
    for (Participant& p : parts) p.start();
    coord.start();
    if (o.coord_crash) {
        const double down = o.downtime.draw(rng), t = rng.uniform(0.0, 25.0);
        sim.at(t, [&] { coord.crash(); });
        sim.at(t + down, [&] { coord.recover(); });
    }
    for (Participant& p : parts)
        if (rng.random() < o.part_crash) {
            const double t = rng.uniform(0.0, 25.0);
            sim.at(t, [&p] { p.crash(); });
            sim.at(t + rng.uniform(10.0, 500.0), [&p] { p.recover(); });
        }
    sim.run_until(o.horizon);
    return detail::outcome_of(parts, o.horizon);
}

/// Every participant votes YES; the coordinator crashes at a scripted point and is down for
/// `downtime` ms. How long do the participants hold their locks?
inline TransactionResult blocking_demo(CrashPoint crash_point, double downtime, bool cooperative = false, int n = 3) {
    Sim sim;
    Net net(sim, Random(0));
    const Names names = detail::participant_names(n);
    std::deque<Participant> parts;
    for (const std::string& p : names)
        parts.emplace_back(p, sim, net, names, ParticipantConfig{.cooperative = cooperative});
    Coordinator coord(sim, net, names, {.crash_point = crash_point, .downtime = downtime});
    coord.start();
    for (Participant& p : parts) p.start();
    const double horizon = downtime + 5'000.0;
    sim.run_until(horizon);
    return detail::outcome_of(parts, horizon);
}

}  // namespace consensus
