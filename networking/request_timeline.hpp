#pragma once
/// @file
/// The cost of a request in round trips. Given an RTT (round-trip time), it computes the timeline of
/// one HTTPS request (DNS, TCP handshake, TLS handshake, request, TCP slow start, server time) for
/// HTTP/1.1 + TLS 1.2, HTTP/2 + TLS 1.3, TLS 1.3 0-RTT resumption, HTTP/3 over QUIC (1-RTT and
/// 0-RTT), and a warm keep-alive connection. It also models head-of-line (HOL) blocking under
/// packet loss: HTTP/2 multiplexes streams over one TCP byte stream, so one lost packet stalls
/// every stream behind it; HTTP/3 (QUIC) delivers each stream in order independently.
///
/// Key idea: on a long path you pay in round trips, not bytes. A cold HTTPS request over TCP with
/// TLS 1.3 costs 3 RTTs before the first response byte (TCP 1, TLS 1, request 1), 4 with TLS 1.2,
/// 2 with QUIC, 1 on a warm connection. Each extra slow-start round (initial window 10 x 1460 B
/// = 14.6 KB, then doubling) adds another RTT to the transfer.
///
///     ./run networking/request_timeline

#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/stats.hpp"

namespace networking {

using namespace lab;

inline constexpr int MSS = 1460;     ///< bytes of payload per TCP segment on a 1500-byte Ethernet MTU
inline constexpr int INITCWND = 10;  ///< initial congestion window in segments (RFC 6928)

/// A way to reach the server, and the round trips it costs before the request can leave.
struct Protocol {
    std::string label;
    int tcp = 0;              ///< round trips of the TCP handshake (none for QUIC or an open connection)
    int crypto = 0;           ///< round trips of the handshake named below
    std::string handshake{};  ///< TLS over TCP, or QUIC's combined one
    bool early_data = false;  ///< 0-RTT: the request travels inside the first flight
};
inline const Dict<std::string, Protocol> PROTOCOLS = {
    {"h1-tls12", {"HTTP/1.1 + TLS 1.2 (full)", 1, 2, "TLS 1.2 handshake"}},
    {"h1-tls12-resume", {"HTTP/1.1 + TLS 1.2 (resumed)", 1, 1, "TLS 1.2 handshake"}},
    {"h2-tls13", {"HTTP/2 + TLS 1.3", 1, 1, "TLS 1.3 handshake"}},
    {"h2-tls13-0rtt", {"HTTP/2 + TLS 1.3 0-RTT", 1, 0, "TLS 1.3 handshake", true}},
    {"h3", {"HTTP/3 (QUIC)", 0, 1, "QUIC handshake (transport + TLS 1.3 together)"}},
    {"h3-0rtt", {"HTTP/3 (QUIC) 0-RTT", 0, 0, "QUIC handshake (transport + TLS 1.3 together)", true}},
    {"warm", {"reused keep-alive connection"}},
};

/// Round trips needed to deliver nbytes from a fresh connection with no loss and no receive-window
/// limit. The window starts at initcwnd segments of mss bytes and doubles every RTT, so after k
/// rounds 1 + 2 + 4 + ... + 2^(k-1) = 2^k - 1 initial windows have been sent: return the smallest
/// k >= 1 with initcwnd * mss * (2^k - 1) >= nbytes (1 even for an empty response).
/// Graded by the check line "slow-start rounds == brute-force cwnd doubling".
inline int slow_start_rounds(i64 nbytes, int initcwnd = INITCWND, int mss = MSS) {
    const i64 window = i64{initcwnd} * mss;
    int k = 1;
    while (window * ((i64{1} << k) - 1) < nbytes) ++k;  // 1 << k is 2^k
    return k;
}

/// Where the answer to "which IP address is www.example.com?" comes from.
enum class Dns {
    cached,    ///< the OS or browser cache
    resolver,  ///< the recursive resolver has it cached
    recursive  ///< the resolver must ask the root, TLD and authoritative servers (3 round trips)
};
inline double dns_ms(Dns answer, double resolver_rtt_ms = 20, double auth_rtt_ms = 40) {
    if (answer == Dns::cached) return 0;
    return resolver_rtt_ms + (answer == Dns::recursive ? 3 * auth_rtt_ms : 0);
}

struct Step {
    std::string name;
    int rtts;  ///< round trips on the client <-> server path (0 for DNS and server time)
    double ms;
};
struct RequestOptions {
    Dns dns = Dns::cached;
    i64 response_bytes = 14600;
    double server_ms = 0;
    /// Congestion window kept by a reused connection (0 = restart at INITCWND, which is what Linux
    /// does after an idle period by default).
    int warm_cwnd_segments = 0;
};
/// Steps of one request from "nothing open" (or a warm connection) to the last byte. `protocol` is
/// a key of PROTOCOLS.
inline std::vector<Step> timeline(const std::string& protocol, double rtt_ms, const RequestOptions& o = {}) {
    const Protocol& p = PROTOCOLS.at(protocol);
    std::vector<Step> steps;
    if (o.dns != Dns::cached)
        steps.push_back({f("DNS lookup ({})", o.dns == Dns::recursive ? "recursive" : "resolver"), 0, dns_ms(o.dns)});
    if (p.tcp) steps.push_back({"TCP handshake (SYN, SYN-ACK)", p.tcp, p.tcp * rtt_ms});
    if (p.crypto) steps.push_back({p.handshake, p.crypto, p.crypto * rtt_ms});
    steps.push_back(
        {p.early_data ? "request in 0-RTT early data -> first byte" : "request -> first response byte", 1, rtt_ms});
    if (o.server_ms > 0) steps.push_back({"server think time", 0, o.server_ms});
    const bool grown = protocol == "warm" && o.warm_cwnd_segments > 0;
    const int extra = slow_start_rounds(o.response_bytes, grown ? o.warm_cwnd_segments : INITCWND) - 1;
    if (extra)
        steps.push_back({f("slow start: {} more round(s) for {:,} B", extra, o.response_bytes), extra, extra * rtt_ms});
    return steps;
}
inline double total_ms(const std::vector<Step>& steps) {
    double sum = 0;
    for (const Step& s : steps) sum += s.ms;
    return sum;
}
inline int total_rtts(const std::vector<Step>& steps) {
    int sum = 0;
    for (const Step& s : steps) sum += s.rtts;
    return sum;
}

// ---------------------------------------------------------------- head-of-line blocking under loss

/// Completion time (ms) of every stream of one page load.
struct StreamTimes {
    std::vector<double> h2, h3;
};
/// One page load: n_streams responses of pkts_per_stream packets each, interleaved round
/// robin on the wire (one packet every pkt_ms). Each lost transmission delays that packet by
/// one RTT (loss detected by duplicate ACKs, then retransmitted). HTTP/2 runs over TCP: the
/// receiver hands bytes to the application strictly in connection order. HTTP/3 runs over QUIC:
/// in order within each stream only.
inline StreamTimes hol_trial(int n_streams, int pkts_per_stream, double loss, double rtt_ms, double pkt_ms,
                             Random& rng) {
    StreamTimes done{std::vector<double>(n_streams, 0.0), std::vector<double>(n_streams, 0.0)};
    double connection_ready = 0;
    for (int k = 0; k < n_streams * pkts_per_stream; ++k) {
        const int s = k % n_streams;
        double arrival = k * pkt_ms + rtt_ms / 2;
        while (rng.random() < loss) arrival += rtt_ms;
        connection_ready = std::max(connection_ready, arrival);
        done.h2[s] = connection_ready;               // TCP: wait for every earlier byte
        done.h3[s] = std::max(done.h3[s], arrival);  // QUIC: wait for earlier bytes of this stream
    }
    return done;
}

struct HolResult {
    double loss, h2_mean, h3_mean, h2_p95, h3_p95;  ///< of the stream completion times (ms)
    double page;                                    ///< mean time until the whole page is complete
};
struct HolOptions {
    int trials = 300, n_streams = 10, pkts_per_stream = 10;
    double rtt_ms = 50, pkt_ms = 1;
    int seed = 0;
};
/// Mean and p95 stream completion time, and mean page completion, over many page loads.
inline HolResult hol_experiment(double loss, const HolOptions& o = {}) {
    Random rng(o.seed);
    std::vector<double> h2, h3;
    double page = 0;
    for (int trial = 0; trial < o.trials; ++trial) {
        const StreamTimes t = hol_trial(o.n_streams, o.pkts_per_stream, loss, o.rtt_ms, o.pkt_ms, rng);
        h2.insert(h2.end(), t.h2.begin(), t.h2.end());
        h3.insert(h3.end(), t.h3.begin(), t.h3.end());
        page += *std::max_element(t.h2.begin(), t.h2.end());
    }
    std::sort(h2.begin(), h2.end());
    std::sort(h3.begin(), h3.end());
    const auto p95 = static_cast<std::size_t>(0.95 * static_cast<double>(h2.size()));
    return {loss, average(h2), average(h3), h2[p95], h3[p95], page / o.trials};
}

}  // namespace networking
