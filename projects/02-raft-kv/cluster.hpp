#pragma once
/// @file
/// The servers as real processes, with a Link between every two of them. kill() is `kill -9`: the process gets no
/// chance to clean up. Its files stay, and start() brings it back with them.
///
/// What kill() can't test: a missing fsync. The operating system survives, and it still writes what the dead
/// process gave it. Only a power cut loses that.

#include <atomic>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/process.hpp"
#include "common/text.hpp"
#include "projects/02-raft-kv/proxy.hpp"

namespace raftkv {

/// The path of a program of this project, built next to the one that is running.
inline std::string program_path(const std::string& name) {
    std::filesystem::path p = std::filesystem::path(self_path()).parent_path() / name;
#if defined(_WIN32)
    p += ".exe";
#endif
    return p.string();
}

class Cluster {
  public:
    struct Options {
        std::string server;  ///< path of the server program
        std::string mode;    ///< passed on to it
        std::string folder;  ///< emptied at the start
        int nodes = 3;
        bool show_output = false;
    };

    explicit Cluster(Options o) : o_(std::move(o)), nodes_(static_cast<std::size_t>(o_.nodes)) {
        std::filesystem::remove_all(o_.folder);
        for (int i = 0; i < o_.nodes; ++i) std::filesystem::create_directories(data(i));
        links_.resize(nodes_.size() * nodes_.size());
        for (int i = 0; i < o_.nodes; ++i)
            for (int j = 0; j < o_.nodes; ++j)
                if (i != j) at(i, j) = std::make_unique<Link>([this, j] { return port(j); });
        for (int i = 0; i < o_.nodes; ++i) start(i);
    }
    ~Cluster() {
        for (int i = 0; i < o_.nodes; ++i) kill(i);
    }
    Cluster(const Cluster&) = delete;
    Cluster& operator=(const Cluster&) = delete;

    int count() const { return o_.nodes; }
    /// The port of a server, or 0 while it is down.
    int port(int i) const { return nodes_[static_cast<std::size_t>(i)].port; }
    bool running(int i) const { return port(i) != 0; }
    std::string data(int i) const { return o_.folder + "/node" + std::to_string(i); }
    Link& link(int from, int to) { return *at(from, to); }

    /// Start one server and wait until it listens. Does nothing if it runs already.
    void start(int i) {
        Node& n = nodes_[static_cast<std::size_t>(i)];
        if (n.process) return;
        const std::string port_file = data(i) + "/port";
        std::filesystem::remove(port_file);  // it names the port of the last life
        std::vector<std::string> command = {o_.server, "--id", std::to_string(i), "--data", data(i)};
        if (!o_.mode.empty()) {
            command.push_back("--mode");
            command.push_back(o_.mode);
        }
        command.push_back("--peers");
        for (int j = 0; j < o_.nodes; ++j) command.push_back(std::to_string(i == j ? 0 : link(i, j).port()));
        n.process = std::make_unique<Child>(command, std::map<std::string, std::string>{}, !o_.show_output);
        const double give_up = now_ms() + 15'000;
        while (!file_exists(port_file)) {
            if (now_ms() > give_up)
                throw std::runtime_error("server " + std::to_string(i) + " did not announce its port: " + o_.server);
            sleep_ms(3);
        }
        n.port = std::stoi(read_file(port_file));
    }
    void kill(int i) {
        Node& n = nodes_[static_cast<std::size_t>(i)];
        if (!n.process) return;
        n.port = 0;
        n.process->kill();
        n.process.reset();
    }

    /// Cut every link between this group and the other servers, in both directions.
    void isolate(const std::vector<int>& group) {
        const auto inside = [&](int i) { return std::find(group.begin(), group.end(), i) != group.end(); };
        for_links([&](int i, int j, Link& l) {
            const bool cut = inside(i) != inside(j);
            l.cut(cut, cut);
        });
    }
    /// Nothing that server i sends arrives, but it still hears the others.
    void mute(int i) {
        for_links([&](int from, int to, Link& l) { l.cut(from == i, to == i); });
    }
    void slow(double ms) {
        for_links([&](int, int, Link& l) { l.slow(ms); });
    }
    void break_connections() {
        for_links([&](int, int, Link& l) { l.reset(); });
    }
    void heal() {
        for_links([&](int, int, Link& l) { l.heal(); });
    }

  private:
    struct Node {
        std::unique_ptr<Child> process;
        std::atomic<int> port{0};
    };
    std::unique_ptr<Link>& at(int i, int j) { return links_[static_cast<std::size_t>(i * o_.nodes + j)]; }
    template <class F>
    void for_links(const F& f) {
        for (int i = 0; i < o_.nodes; ++i)
            for (int j = 0; j < o_.nodes; ++j)
                if (i != j) f(i, j, link(i, j));
    }

    Options o_;
    std::vector<Node> nodes_;
    std::vector<std::unique_ptr<Link>> links_;  // after nodes_: the links end first, and they ask for ports
};

}  // namespace raftkv
