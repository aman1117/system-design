/// Raft, message by message: a terminal walkthrough of a 5-server cluster (built on raft.hpp).
///
///   1. an election: one server times out first, asks for votes, becomes leader
///   2. a write: the leader appends, replicates, counts a majority, commits, answers
///   3. a partition isolates the leader with one follower: its new write can never commit
///   4. the majority side times out, elects a new leader in a higher term, commits writes
///   5. the partition heals: the old leader sees the higher term and steps down, and its
///      uncommitted entry is overwritten (log repair: reject, back up, resend, truncate)
///
///     ./run consensus/raft_visual               (press Enter between steps)
///     ./run consensus/raft_visual --no-pause
#include "common/args.hpp"
#include "common/term.hpp"
#include "consensus/raft.hpp"

using namespace consensus;

namespace {

std::string show(const Entry& e) {
    if (!e.command) return "no-op";
    const Action& x = e.command->action;
    return x.kind == Kind::Put ? x.key + "=" + consensus::show(x.a) : name(x.kind) + " " + x.key;
}

std::string show(const Message& msg) {
    return std::visit(
        Overloaded{
            [](const RequestVote& m) {
                return f("RequestVote(term {}, last log {}@t{})", m.term, m.last_log_index, m.last_log_term);
            },
            [](const RequestVoteReply& m) { return f("vote {} (term {})", m.granted ? "GRANTED" : "refused", m.term); },
            [](const AppendEntries& m) {
                Names body;
                for (const Entry& e : m.entries) body.push_back(show(e));
                return f("AppendEntries(term {}, prev {}@t{}, [{}], commit {})", m.term, m.prev_index, m.prev_term,
                         body.empty() ? "heartbeat" : join(body, ", "), m.leader_commit);
            },
            [](const AppendEntriesReply& m) {
                if (m.success) return f("ok, match {} (term {})", m.match, m.term);
                if (m.hint) return f("REJECT (term {}), retry from {}", m.term, m.hint);
                return f("REJECT: stale term (my term is {})", m.term);
            },
            [](const InstallSnapshot& m) {
                return f("InstallSnapshot(term {}, up to {}@t{})", m.term, m.last_index, m.last_term);
            },
            [](const InstallSnapshotReply& m) { return f("snapshot ok, match {} (term {})", m.match, m.term); },
            [](const ClientRequest& m) {
                const Action& x = m.command.action;
                return f("client: {} {}={}", name(x.kind), x.key, consensus::show(x.a));
            },
            [](const ClientReply& m) {
                if (m.ok) return std::string("reply OK");
                return "reply: not leader (" + (m.leader_hint ? "try " + *m.leader_hint : "leader unknown") + ")";
            },
        },
        msg);
}

/// Records every message of a cluster and prints the new ones on request.
class Trace {
  public:
    explicit Trace(Cluster& cl) { cl.net.trace = &messages_; }

    void print_new(bool hide_heartbeats, std::size_t limit = 34) {
        std::size_t shown = 0, skipped = 0, hidden = 0;
        for (; next_ < messages_.size(); ++next_) {
            const Network::Traced& m = messages_[next_];
            if (is_heartbeat(m) && hide_heartbeats) {
                ++hidden;
            } else if (shown == limit) {
                ++skipped;
            } else {
                print("   {}t={:7.1f} ms  {:>5s} → {:<5s} {}{}", m.delivered ? "  " : "✗ ", m.t, m.src, m.dst,
                      show(m.msg), m.delivered ? "" : "   (cut by the partition)");
                ++shown;
            }
        }
        if (skipped) print("     ... {} more messages", skipped);
        if (hidden) print("     ({} heartbeat messages not shown)", hidden);
    }

  private:
    /// An AppendEntries without entries that arrived, or the answer to one.
    bool is_heartbeat(const Network::Traced& m) {
        if (!m.delivered) return false;
        if (const auto* a = std::get_if<AppendEntries>(&m.msg))
            return last_was_empty_[{m.src, m.dst}] = a->entries.empty();
        const auto* reply = std::get_if<AppendEntriesReply>(&m.msg);
        return reply && reply->success && last_was_empty_[{m.dst, m.src}];
    }
    std::vector<Network::Traced> messages_;
    std::size_t next_ = 0;
    std::map<std::pair<std::string, std::string>, bool> last_was_empty_;  // by (leader, follower)
};

void header(const std::string& title) {
    const std::string rule = repeat("─", 100);
    print("\n{}\n{}\n{}", rule, title, rule);
}

/// One line per server: role, term, commit index, and the log as [index|term command].
void end_step(const Cluster& cl) {
    print();
    for (const RaftNode& nd : cl.nodes) {
        std::string cells;
        for (i64 i = 1; i <= nd.last_index(); ++i) cells += f("[{}|t{} {:6s}]", i, *nd.term_at(i), show(*nd.entry(i)));
        print("   {} {:9s} term {}  commit {}  {}", nd.id, nd.crashed ? "CRASHED" : name(nd.state), nd.current_term,
              nd.commit_index, cells);
    }
    print();
}

}  // namespace

int main(int argc, char** argv) {
    Args args(argc, argv, "Raft, message by message: election, write, partition, new leader, heal.");
    if (args.flag("--no-pause", "do not wait for Enter between the steps")) no_pause();
    args.done();
    const auto next_step = [] { pause("  [Enter] "); };

    Cluster cl({.seed = 3, .net = {.delay = {2.0, 8.0}}});
    Probe client(cl, "client");
    Trace trace(cl);

    header("1. Election. Every server starts as a follower with a random timeout in [150, 300] ms.");
    cl.run(1000.0, [&] { return cl.leader() != nullptr; });
    cl.run(20.0);
    trace.print_new(false);
    const std::string old = cl.leader()->id;
    print("\n   {} timed out first, became a candidate for term {}, got a majority (3 of 5) and is leader.", old,
          cl.node(old).current_term);
    print("   It appended a no-op to commit entries of earlier terms, and its heartbeats stop the others' timers.");
    end_step(cl);
    next_step();

    header(f("2. A write. The client sends x=1 to the leader {}.", old));
    client.submit(old, {Kind::Put, "x", 1});
    cl.run(40.0);
    trace.print_new(true);
    print("\n   Committed once 3 of 5 logs hold it (the leader counts itself); followers learn the new commit index");
    print("   on the next AppendEntries and apply it then.");
    end_step(cl);
    next_step();

    Names others = cl.ids;
    std::erase(others, old);
    const std::string buddy = others.front();
    others.erase(others.begin());
    header(f("3. Partition: {{{}, {}}} | {{{}}}. The client (next to {}) writes x=2 to the old leader.", old, buddy,
             join(others, ", "), old));
    cl.partition({{old, buddy, "client"}, others});
    client.submit(old, {Kind::Put, "x", 2});
    cl.run(60.0);
    trace.print_new(true, 16);
    print("\n   {} still believes it leads term {}. x=2 reaches only 2 of 5 logs: it can never commit,", old,
          cl.node(old).current_term);
    print("   so the client gets no answer (a timeout, not an error: it may or may not have happened).");
    end_step(cl);
    next_step();

    header("4. The majority side hears nothing for an election timeout and elects a new leader.");
    const auto new_leader = [&] {
        return std::find_if(others.begin(), others.end(),
                            [&](const std::string& id) { return cl.node(id).state == State::Leader; });
    };
    cl.run(600.0, [&] { return new_leader() != others.end(); });
    cl.run(30.0);
    trace.print_new(true);
    const std::string lead = *new_leader();
    Probe client2(cl, "client2");
    Names majority_side = others;
    majority_side.push_back("client2");
    cl.net.partition({{old, buddy, "client"}, majority_side});
    client2.submit(lead, {Kind::Put, "x", 3});
    cl.run(40.0);
    trace.print_new(true, 12);
    print("\n   {} won term {} with 3 votes (the election restriction holds: its log has x=1).", lead,
          cl.node(lead).current_term);
    print("   A second client next to it writes x=3, which commits on {}. Two leaders exist, in different terms;",
          join(others, ", "));
    print("   only the one in the higher term can commit anything.");
    end_step(cl);
    next_step();

    header("5. Heal. The old leader learns of the higher term, steps down, and its log is repaired.");
    cl.heal();
    cl.run(160.0);
    trace.print_new(true, 40);
    print("\n   {}'s uncommitted x=2 was overwritten by the new leader's entries; no acknowledged write was lost.",
          old);
    print("   All five logs are identical up to the commit index. Safety violations seen by the monitor: {}.",
          cl.monitor.violations.size());
    end_step(cl);
    print("   messages: {} sent, {} delivered, {} lost to the partition", cl.net.stats.sent, cl.net.stats.delivered,
          cl.net.stats.dropped);
}
