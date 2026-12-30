/// YOUR part of the project: one server of a store that is replicated with Raft.
///
/// As it stands, this program starts, listens, and refuses every request. The harness therefore reports UNAVAILABLE.
/// Build it in this order; each step has a run that shows whether it works:
///
///   1. Elections. Terms, votes, heartbeats, random timeouts. Write currentTerm and votedFor to me.data, with fsync,
///      BEFORE you answer a vote.
///   2. Replication. The leader appends a client's request to its log, sends it to the others, and answers the client
///      only when a majority has it on disk.              ./run projects/02-raft-kv/run --faults none
///   3. Crashes. Read the log back at the start.          ./run projects/02-raft-kv/run --faults kills
///   4. Partitions. A leader without a majority must not answer reads: use ReadIndex.
///                                                        ./run projects/02-raft-kv/run --faults partitions
///   5. Sessions. Carry out (client, seq) once, even if it arrives twice or at two leaders.
///   6. Snapshots, so that the log does not grow for ever.
///   7. The negative control: a mode "local-reads" in which a leader answers reads without asking anybody.
///                                 ./run projects/02-raft-kv/run --mode local-reads --runs 20 --expect-violation
///
/// The rules are in ../../consensus/raft.hpp, which runs in simulated time. How a process listens, answers and reads
/// its log after a crash is in one_leader_server.cpp. Delete this list when it is done.
#include <optional>
#include <thread>

#include "projects/02-raft-kv/node.hpp"

using namespace raftkv;

namespace {

/// The answer to one message. Clients send the requests described in wire.hpp; the messages between servers are yours
/// to design. They arrive here too, because every server has only one port.
Json answer(const NodeOptions&, const Json&) { return Json::object({{"status", "not_leader"}, {"leader", -1}}); }

}  // namespace

int main(int argc, char** argv) {
    const NodeOptions me = NodeOptions::parse(argc, argv);
    Listener listener;
    me.announce(listener.port());
    while (true) {
        std::optional<Socket> s = listener.accept();
        if (!s) continue;
        std::thread([&me, socket = std::move(*s)]() mutable {
            socket.no_delay();
            while (const std::optional<Json> message = receive_message(socket))
                if (!send_message(socket, answer(me, *message))) return;
        }).detach();
    }
}
