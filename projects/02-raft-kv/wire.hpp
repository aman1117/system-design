#pragma once
/// @file
/// Messages between processes: a length of 4 bytes, then that many bytes of JSON. TCP is a stream of bytes without
/// borders, so a program that wants messages has to mark where each one ends.
///
/// The protocol between a client and a server is one request, then one reply:
///
///     {"client": "c3", "seq": 17, "op": "put", "key": "x", "a": "new value"}
///     {"client": "c3", "seq": 18, "op": "get", "key": "x"}
///     {"client": "c3", "seq": 19, "op": "cas", "key": "x", "a": "expected", "b": "new value"}
///
///     {"status": "ok", "value": ...}          put: null; get: the value, or null; cas: true or false
///     {"status": "not_leader", "leader": 2}   the request was NOT carried out and never will be; -1: leader unknown
///
/// A client sends the same request again (same client, same seq) when a reply does not come. The server must carry it
/// out only once. "a" can be null in a cas: "write b if the key does not exist".

#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>

#include "common/json.hpp"
#include "common/net.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#endif

namespace raftkv {

using namespace lab;

/// Milliseconds since this program started. All times of a history come from this one clock.
inline double now_ms() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}
/// Wait about this long, at most 1 or 2 ms longer. Use it for the timers of a server too. macOS saves power by waking
/// programs late: there std::this_thread::sleep_for and std::condition_variable::wait_for took 80 ms for a wait of
/// 10 ms (measured in a program without a window). With such a clock, heartbeats come too late and elections never end.
inline void sleep_ms(double ms) {
    if (ms <= 0) return;
#if defined(_WIN32)
    std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(ms));
#else
    ::poll(nullptr, 0, static_cast<int>(std::ceil(ms)));
#endif
}
/// Wait until this moment, to a fraction of a millisecond. The last bit costs processor time.
inline void sleep_until_ms(double moment) {
    if (const double left = moment - now_ms(); left > 1) sleep_ms(std::floor(left - 0.5));
    while (now_ms() < moment) std::this_thread::yield();
}

inline constexpr std::size_t MAX_MESSAGE = 64u << 20;

/// False if the connection is gone. True does NOT mean that the other side has received it.
inline bool send_message(Socket& s, const Json& message) {
    const std::string body = message.dump();
    const auto n = static_cast<std::uint32_t>(body.size());
    std::string bytes;
    for (int shift = 24; shift >= 0; shift -= 8) bytes += static_cast<char>(n >> shift & 0xFF);
    return s.send_all(bytes + body);  // in one piece: two small packets would wait for each other
}

/// The next message. Empty if the connection ended, sent nonsense, or took longer than its timeout. The stream may then
/// stand in the middle of a message, so close the connection.
inline std::optional<Json> receive_message(Socket& s) {
    unsigned char head[4];
    if (!s.receive_exact(head, 4)) return std::nullopt;
    std::size_t n = 0;
    for (const unsigned char byte : head) n = n << 8 | byte;
    if (n > MAX_MESSAGE) return std::nullopt;
    std::string body(n, '\0');
    if (!s.receive_exact(body.data(), n)) return std::nullopt;
    try {
        return Json::parse(body);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

/// Is there something to read (or the end of the stream) within this time?
inline bool readable(const Socket& s, int ms) {
#if defined(_WIN32)
    WSAPOLLFD p{static_cast<SOCKET>(s.fd()), POLLIN, 0};
    return WSAPoll(&p, 1, ms) > 0;
#else
    pollfd p{static_cast<int>(s.fd()), POLLIN, 0};
    return ::poll(&p, 1, ms) > 0;
#endif
}

/// Programs started from now on do not get a copy of this connection. A copy would keep it open after we close it.
inline void keep_private(const Socket& s) {
#if defined(_WIN32)
    SetHandleInformation(reinterpret_cast<HANDLE>(s.fd()), HANDLE_FLAG_INHERIT, 0);
#else
    fcntl(static_cast<int>(s.fd()), F_SETFD, FD_CLOEXEC);
#endif
}

}  // namespace raftkv
