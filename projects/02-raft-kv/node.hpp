#pragma once
/// @file
/// What every server program needs to run inside the harness: its options, and a way to say on which port it listens.
///
///     int main(int argc, char** argv) {
///         const NodeOptions me = NodeOptions::parse(argc, argv);
///         Listener listener;               // a free port
///         ... load the state from me.data ...
///         me.announce(listener.port());    // from now on clients come
///         ... accept connections ...
///     }
///
/// Other servers are reached through 127.0.0.1:peers[j]. That is a proxy of the harness, which can cut or slow down the
/// link. It accepts connections even while server j is down, and closes them again.

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "common/args.hpp"
#include "common/text.hpp"
#include "projects/02-raft-kv/wire.hpp"

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace raftkv {

struct NodeOptions {
    int id = 0;
    std::vector<int> peers;  ///< peers[j]: the port for messages to server j; peers[id] is 0
    std::string data;        ///< the folder of this server; it survives a crash
    std::string mode;        ///< a switch of your own, for example "local-reads" for the negative control

    int count() const { return static_cast<int>(peers.size()); }
    int majority() const { return count() / 2 + 1; }

    static NodeOptions parse(int argc, char** argv) {
        leave_with_parent();
        Args args(argc, argv, "One server of the store. The harness starts it: ./run projects/02-raft-kv/run");
        NodeOptions o;
        o.id = static_cast<int>(args.integer("--id", 0, "number of this server, from 0"));
        for (const i64 port : args.integers("--peers", {0}, "one port per server"))
            o.peers.push_back(static_cast<int>(port));
        o.data = args.str("--data", ".", "folder for the log and the snapshots");
        o.mode = args.str("--mode", "", "a variant of the server");
        args.done();
        return o;
    }

    /// Tell the harness the port. Written under another name first, so nobody reads half a file.
    void announce(int port) const {
        write_file(data + "/port.new", std::to_string(port));
        std::filesystem::rename(data + "/port.new", data + "/port");
    }

  private:
    /// Close the connections inherited from the harness, and end when the harness ends (even if it crashed).
    static void leave_with_parent() {
#if !defined(_WIN32)
        for (int fd = 3; fd < 1024; ++fd) ::close(fd);
        std::thread([parent = getppid()] {
            while (getppid() == parent) std::this_thread::sleep_for(std::chrono::milliseconds(200));
            std::_Exit(0);
        }).detach();
#endif
    }
};

}  // namespace raftkv
