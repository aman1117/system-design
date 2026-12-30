/// A store that is simple and correct, to test the harness: server 0 is always the leader and answers alone. When it is
/// down or cut off, nobody can write. Raft exists to repair exactly that.
///
/// It is NOT a template for raft_server.cpp: there are no terms, no votes and no majority here. What you can take
/// from it is how a server listens, answers clients and reads its log after a crash.
///
/// Each mode adds one classic bug. The harness must find all of them (harness_check.cpp):
///     stale-reads     followers answer reads from their own copy
///     forgets         answers before the write is in the log file
///     applies-twice   does not remember which requests it has carried out
///     stalls          correct, but every second it does nothing for 300 ms
///     refuses         never carries out anything
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "projects/02-raft-kv/node.hpp"

using namespace raftkv;

namespace {

class Store {
  public:
    explicit Store(const NodeOptions& me) : me_(me), path_(me.data + "/log.jsonl") {
        if (leads()) load();
        log_ = std::fopen(path_.c_str(), "ab");
        if (!log_) throw std::runtime_error("cannot write " + path_);
        if (me_.mode == "forgets") std::setvbuf(log_, nullptr, _IOFBF, 1 << 20);
    }

    Json answer(const Json& request) {
        const std::lock_guard lock(m_);
        if (request.at("op").str() == "copy") {  // from the leader
            if (request.at("index").integer() == 0) data_.clear();
            apply(request.at("entry"));
            return Json::object({{"status", "ok"}, {"value", Json()}});
        }
        const bool read = request.at("op").str() == "get";
        if (me_.mode == "refuses" || (!leads() && !(read && me_.mode == "stale-reads")))
            return Json::object({{"status", "not_leader"}, {"leader", 0}});
        if (read) return ok(value(request.at("key").str()));

        const std::string client = request.at("client").str();
        const i64 seq = request.at("seq").integer();
        const auto last = sessions_.find(client);
        if (me_.mode != "applies-twice" && last != sessions_.end() && seq <= last->second.seq)
            return ok(last->second.answer);
        const std::string line = request.dump() + "\n";
        std::fwrite(line.data(), 1, line.size(), log_);
        if (me_.mode != "forgets") std::fflush(log_);  // enough for `kill -9`; a power cut needs fsync as well
        return ok(apply(request));
    }

    /// Send the log to one follower, again from the start whenever the connection breaks.
    void copy_to(int follower) {
        const int port = me_.peers[static_cast<std::size_t>(follower)];
        while (true) {
            try {
                Socket s = Socket::connect("127.0.0.1", port, 1);
                s.no_delay();
                for (std::size_t next = 0;;) {
                    Json entry;
                    {
                        const std::lock_guard lock(m_);
                        if (next < applied_.size()) entry = applied_[next];
                    }
                    if (entry.is_null()) {
                        sleep_ms(1);
                        continue;
                    }
                    const Json message = Json::object({{"op", "copy"}, {"index", next}, {"entry", entry}});
                    if (!send_message(s, message) || !receive_message(s)) break;
                    ++next;
                }
            } catch (const std::exception&) {
            }
            sleep_ms(20);
        }
    }

    void do_nothing(double ms) {
        const std::lock_guard lock(m_);
        sleep_ms(ms);
    }
    void flush() {
        const std::lock_guard lock(m_);
        std::fflush(log_);
    }

  private:
    struct Session {
        i64 seq;
        Json answer;
    };
    bool leads() const { return me_.id == 0; }
    static Json ok(const Json& value) { return Json::object({{"status", "ok"}, {"value", value}}); }
    Json value(const std::string& key) const {
        const auto it = data_.find(key);
        return it == data_.end() ? Json() : it->second;
    }

    Json apply(const Json& request) {
        const std::string key = request.at("key").str();
        Json result;
        if (request.at("op").str() == "put") {
            data_[key] = request.at("a");
        } else {
            const bool equal = value(key) == request.at("a");
            if (equal) data_[key] = request.at("b");
            result = equal;
        }
        sessions_[request.at("client").str()] = {request.at("seq").integer(), result};
        if (leads()) applied_.push_back(request);
        return result;
    }
    void load() {
        if (!file_exists(path_)) return;
        std::string good;
        for (const std::string& line : split_lines(read_file(path_))) {
            try {
                apply(Json::parse(line));
            } catch (const std::exception&) {
                break;  // the crash came in the middle of this line, so nobody got an answer to it
            }
            good += line + "\n";
        }
        write_file(path_, good);
    }

    const NodeOptions me_;
    const std::string path_;
    std::FILE* log_ = nullptr;
    std::mutex m_;
    std::map<std::string, Json> data_;
    std::map<std::string, Session> sessions_;
    std::vector<Json> applied_;
};

}  // namespace

int main(int argc, char** argv) {
    const NodeOptions me = NodeOptions::parse(argc, argv);
    Store store(me);
    Listener listener;
    me.announce(listener.port());
    if (me.id == 0)
        for (int j = 1; j < me.count(); ++j) std::thread([&store, j] { store.copy_to(j); }).detach();
    if (me.mode == "stalls")
        std::thread([&store] {
            while (true) {
                sleep_ms(700);
                store.do_nothing(300);
            }
        }).detach();
    if (me.mode == "forgets")
        std::thread([&store] {
            while (true) {
                sleep_ms(300);
                store.flush();
            }
        }).detach();
    while (true) {
        std::optional<Socket> s = listener.accept();
        if (!s) continue;
        std::thread([&store, socket = std::move(*s)]() mutable {
            socket.no_delay();
            while (const std::optional<Json> request = receive_message(socket)) {
                try {
                    if (!send_message(socket, store.answer(*request))) return;
                } catch (const std::exception&) {
                    return;  // not a request
                }
            }
        }).detach();
    }
}
