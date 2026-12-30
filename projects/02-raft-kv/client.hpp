#pragma once
/// @file
/// A client of the store that writes down what it saw. Every operation ends in one of three ways:
///
///   done      a server answered "ok"
///   failed    every server that got the request refused it, so it certainly did not happen
///   unknown   some server got it and no answer came: it may have happened, or may still happen
///
/// Mixing up the last two is the classic mistake. If an unknown write counts as failed, the judge blames a correct
/// store; if it counts as done, the judge blames it too.

#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "common/random.hpp"
#include "consensus/linearizability.hpp"
#include "projects/02-raft-kv/cluster.hpp"

namespace raftkv {

using consensus::Kind;
using consensus::Op;
using consensus::Value;

inline Json to_json(const Value& v) {
    if (const auto* s = std::get_if<std::string>(&v)) return Json(*s);
    if (const auto* b = std::get_if<bool>(&v)) return Json(*b);
    if (const auto* i = std::get_if<i64>(&v)) return Json(*i);
    return Json();
}
inline Value to_value(const Json& j) {
    if (j.is_string()) return j.str();
    if (j.is_bool()) return j.boolean();
    if (j.is_int()) return j.integer();
    return {};
}

enum class Outcome { Done, Failed, Unknown };

struct ClientOptions {
    double attempt_ms = 300;   ///< how long to wait for one server
    double give_up_ms = 1500;  ///< how long to try altogether
    double wander = 0.1;       ///< how often to begin at a random server instead of the leader
    double hang_up = 0.03;     ///< how often to send a write, not wait for the answer, and send it again
};

class Client {
  public:
    /// `leader` is shared by all clients: the server that answered the last write, or -1.
    Client(Cluster& cluster, std::string name, i64 seed, std::atomic<int>& leader, ClientOptions options = {})
        : cluster_(cluster),
          name_(std::move(name)),
          rng_(seed),
          leader_(leader),
          o_(options),
          sockets_(static_cast<std::size_t>(cluster.count())) {}

    /// Carry out one operation. Fills in who, when, and the answer.
    Outcome perform(Op& op) {
        op.process = name_;
        op.invoke = now_ms();
        Json request =
            Json::object({{"client", name_}, {"seq", ++seq_}, {"op", consensus::name(op.kind)}, {"key", op.key}});
        if (op.kind != Kind::Get) request["a"] = to_json(op.a);
        if (op.kind == Kind::Cas) request["b"] = to_json(op.b);

        bool maybe = false;
        int server = leader_;
        if (server < 0 || rng_.random() < o_.wander) server = any_server();
        while (now_ms() < op.invoke + o_.give_up_ms) {
            const bool hang_up = op.kind != Kind::Get && rng_.random() < o_.hang_up;
            const Reply r = ask(server, request, hang_up);
            if (r.kind == Reply::Ok) {
                op.response = now_ms();
                op.result = r.value;
                if (op.kind != Kind::Get) leader_ = server;
                return Outcome::Done;
            }
            if (r.kind == Reply::Lost && op.kind != Kind::Get) maybe = true;
            server = r.leader >= 0 && r.leader < cluster_.count() ? r.leader : any_server();
            sleep_ms(rng_.uniform(2, 20));
        }
        return maybe ? Outcome::Unknown : Outcome::Failed;
    }

  private:
    struct Reply {
        enum { Ok, Refused, NotSent, Lost } kind = Lost;
        Value value{};
        int leader = -1;
    };

    int any_server() { return static_cast<int>(rng_.randrange(cluster_.count())); }

    Reply ask(int server, const Json& request, bool hang_up) {
        Socket& s = sockets_[static_cast<std::size_t>(server)];
        if (!s.ok()) {
            const int port = cluster_.port(server);
            if (port == 0) return {Reply::NotSent};
            try {
                s = Socket::connect("127.0.0.1", port, 0);
            } catch (const std::exception&) {
                return {Reply::NotSent};
            }
            keep_private(s);
            s.no_delay();
            s.set_timeout(o_.attempt_ms / 1000);
        }
        std::optional<Json> answer;
        if (send_message(s, request) && !hang_up) answer = receive_message(s);
        if (!answer || !answer->is_object()) {
            s.close();  // a late answer must not be taken for the answer to the next request
            return {Reply::Lost};
        }
        if (answer->get("status", "") == Json("ok")) return {Reply::Ok, to_value(answer->get("value"))};
        const Json leader = answer->get("leader", -1);
        return {Reply::Refused, {}, leader.is_int() ? static_cast<int>(leader.integer()) : -1};
    }

    Cluster& cluster_;
    std::string name_;
    Random rng_;
    std::atomic<int>& leader_;
    ClientOptions o_;
    std::vector<Socket> sockets_;
    i64 seq_ = 0;
};

/// The history of a run. Operations that failed are left out: they did not happen.
class Recorder {
  public:
    void add(const Op& op, Outcome outcome) {
        const std::lock_guard lock(m_);
        if (outcome == Outcome::Done) ++done_;
        if (outcome == Outcome::Failed) ++failed_;
        if (outcome == Outcome::Unknown) ++unknown_;
        if (outcome != Outcome::Failed) ops_.push_back(op);
    }
    // To be read when all clients have ended.
    const std::vector<Op>& ops() const { return ops_; }
    i64 done() const { return done_; }
    i64 failed() const { return failed_; }
    i64 unknown() const { return unknown_; }

  private:
    std::mutex m_;
    std::vector<Op> ops_;
    i64 done_ = 0, failed_ = 0, unknown_ = 0;
};

}  // namespace raftkv
