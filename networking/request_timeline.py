"""
The cost of a request in round trips. Given an RTT, it computes the timeline of one HTTPS
request (DNS, TCP handshake, TLS handshake, request, TCP slow start, server time) for
HTTP/1.1 + TLS 1.2, HTTP/2 + TLS 1.3, TLS 1.3 0-RTT resumption, HTTP/3 over QUIC (1-RTT and
0-RTT), and a warm keep-alive connection. It also models head-of-line (HOL) blocking under
packet loss: HTTP/2 multiplexes streams over one TCP byte stream, so one lost packet stalls
every stream behind it; HTTP/3 (QUIC) delivers each stream in order independently.

Key idea: on a long path you pay in round trips, not bytes. A cold HTTPS request over TCP with
TLS 1.3 costs 3 RTTs before the first response byte (TCP 1, TLS 1, request 1), 4 with TLS 1.2,
2 with QUIC, 1 on a warm connection. Each extra slow-start round (initial window 10 x 1460 B
= 14.6 KB, then doubling) adds another RTT to the transfer.

Run:
    python networking/request_timeline.py
"""
from __future__ import annotations

import random
from typing import Dict, List, NamedTuple, Tuple

MSS = 1460          # bytes of payload per TCP segment on a 1500-byte Ethernet MTU
INITCWND = 10       # initial congestion window in segments (RFC 6928)


class Step(NamedTuple):
    name: str
    rtts: float      # round trips spent on the client <-> server path (0 for DNS / server)
    ms: float


PROTOCOLS: Dict[str, Tuple[str, int, int]] = {
    # key: (label, transport handshake RTTs, crypto handshake RTTs before the request can go)
    "h1-tls12":      ("HTTP/1.1 + TLS 1.2 (full)", 1, 2),
    "h1-tls12-resume": ("HTTP/1.1 + TLS 1.2 (resumed)", 1, 1),
    "h2-tls13":      ("HTTP/2 + TLS 1.3", 1, 1),
    "h2-tls13-0rtt": ("HTTP/2 + TLS 1.3 0-RTT", 1, 0),
    "h3":            ("HTTP/3 (QUIC)", 0, 1),
    "h3-0rtt":       ("HTTP/3 (QUIC) 0-RTT", 0, 0),
    "warm":          ("reused keep-alive connection", 0, 0),
}


def slow_start_rounds(nbytes: int, initcwnd: int = INITCWND, mss: int = MSS) -> int:
    """Round trips needed to deliver nbytes from a fresh connection with no loss and no
    receive-window limit: the window starts at initcwnd segments and doubles every RTT, so
    after k rounds initcwnd * mss * (2^k - 1) bytes have been sent."""
    if nbytes <= 0:
        return 1
    k = 1
    while initcwnd * mss * (2 ** k - 1) < nbytes:
        k += 1
    return k


def dns_ms(mode: str, resolver_rtt_ms: float = 20.0, auth_rtt_ms: float = 40.0) -> float:
    """cached: answer in the OS/browser cache. resolver: the recursive resolver has it cached.
    recursive: resolver must ask root, TLD and authoritative servers (3 round trips)."""
    if mode == "cached":
        return 0.0
    if mode == "resolver":
        return resolver_rtt_ms
    if mode == "recursive":
        return resolver_rtt_ms + 3 * auth_rtt_ms
    raise ValueError(mode)


def timeline(protocol: str, rtt_ms: float, dns: str = "cached", response_bytes: int = 14600,
             server_ms: float = 0.0, warm_cwnd_segments: int = 0) -> List[Step]:
    """Steps of one request from 'nothing open' (or a warm connection) to the last byte.
    warm_cwnd_segments: congestion window kept by a reused connection (0 = restart at
    INITCWND, which is what Linux does after an idle period by default)."""
    label, transport, crypto = PROTOCOLS[protocol]
    steps: List[Step] = []
    if dns != "cached":
        steps.append(Step(f"DNS lookup ({dns})", 0, dns_ms(dns)))
    if transport:
        steps.append(Step("TCP handshake (SYN, SYN-ACK)", transport, transport * rtt_ms))
    if protocol.startswith("h3"):
        name = "QUIC handshake (transport + TLS 1.3 together)"
        if crypto:
            steps.append(Step(name, crypto, crypto * rtt_ms))
    elif crypto:
        tls = "TLS 1.2" if "tls12" in protocol else "TLS 1.3"
        steps.append(Step(f"{tls} handshake", crypto, crypto * rtt_ms))
    early = protocol.endswith("0rtt")
    req_name = "request in 0-RTT early data -> first byte" if early else \
        "request -> first response byte"
    steps.append(Step(req_name, 1, rtt_ms))
    if server_ms:
        steps.append(Step("server think time", 0, server_ms))
    cwnd = warm_cwnd_segments if (protocol == "warm" and warm_cwnd_segments) else INITCWND
    extra = slow_start_rounds(response_bytes, cwnd) - 1
    if extra:
        steps.append(Step(f"slow start: {extra} more round(s) for {response_bytes:,} B", extra,
                          extra * rtt_ms))
    return steps


def total_ms(steps: List[Step]) -> float:
    return sum(s.ms for s in steps)


def total_rtts(steps: List[Step]) -> float:
    return sum(s.rtts for s in steps)


# --- head-of-line blocking under loss -------------------------------------------------------

def hol_trial(n_streams: int, pkts_per_stream: int, loss: float, rtt_ms: float,
              pkt_ms: float, rng: random.Random) -> Tuple[List[float], List[float]]:
    """One page load: n_streams responses of pkts_per_stream packets each, interleaved round
    robin on the wire (one packet every pkt_ms). Each lost transmission delays that packet by
    one RTT (loss detected by duplicate ACKs, then retransmitted). Returns the completion time
    of every stream under HTTP/2 (TCP: the receiver hands bytes to the application strictly in
    connection order) and HTTP/3 (QUIC: in order within each stream only)."""
    arrivals: List[float] = []
    stream_of: List[int] = []
    k = 0
    for j in range(pkts_per_stream):
        for s in range(n_streams):
            t = k * pkt_ms + rtt_ms / 2
            while rng.random() < loss:
                t += rtt_ms
            arrivals.append(t)
            stream_of.append(s)
            k += 1
    h2 = [0.0] * n_streams
    h3 = [0.0] * n_streams
    conn_ready = 0.0
    stream_ready = [0.0] * n_streams
    for t, s in zip(arrivals, stream_of):
        conn_ready = max(conn_ready, t)
        stream_ready[s] = max(stream_ready[s], t)
        h2[s] = conn_ready
        h3[s] = stream_ready[s]
    return h2, h3


def hol_experiment(loss: float, trials: int = 300, n_streams: int = 10, pkts_per_stream: int = 10,
                   rtt_ms: float = 50.0, pkt_ms: float = 1.0, seed: int = 0) -> Dict[str, float]:
    """Mean and p95 stream completion time, and mean page completion, over many page loads."""
    rng = random.Random(seed)
    h2_all: List[float] = []
    h3_all: List[float] = []
    page = 0.0
    for _ in range(trials):
        h2, h3 = hol_trial(n_streams, pkts_per_stream, loss, rtt_ms, pkt_ms, rng)
        h2_all += h2
        h3_all += h3
        page += max(h2)
    h2_all.sort()
    h3_all.sort()
    p95 = int(0.95 * len(h2_all))
    return {"loss": loss, "h2_mean": sum(h2_all) / len(h2_all),
            "h3_mean": sum(h3_all) / len(h3_all), "h2_p95": h2_all[p95], "h3_p95": h3_all[p95],
            "page": page / trials}


def _main() -> None:
    print("Time to the last byte of a 14.6 KB response (10 segments: one slow-start round),")
    print("DNS answer cached, no server time. Totals in RTTs and ms:\n")
    rtts = (10, 50, 100, 200)
    print(f"  {'protocol':32s} {'RTTs':>5s}" + "".join(f"{r:>8d} ms" for r in rtts))
    for key, (label, _, _) in PROTOCOLS.items():
        row = [total_ms(timeline(key, r)) for r in rtts]
        print(f"  {label:32s} {total_rtts(timeline(key, 50)):5.0f}"
              + "".join(f"{v:11.0f}" for v in row))

    print("\nOne cold request at RTT 100 ms, recursive DNS, 100 KB response, 30 ms server time:")
    steps = timeline("h2-tls13", 100.0, dns="recursive", response_bytes=100_000, server_ms=30.0)
    clock = 0.0
    for s in steps:
        clock += s.ms
        print(f"  {s.name:48s} +{s.ms:6.0f} ms   t = {clock:6.0f} ms")

    print("\nSlow-start rounds by response size (initcwnd 10, MSS 1460):")
    for size in (1_000, 14_600, 14_601, 50_000, 100_000, 1_000_000):
        print(f"  {size:>9,} B -> {slow_start_rounds(size)} RTT(s)")

    print("\nHOL blocking: 10 streams x 10 packets, RTT 50 ms, 300 page loads per loss rate")
    print(f"  {'loss':>5s} {'h2 mean':>9s} {'h3 mean':>9s} {'h2 p95':>8s} {'h3 p95':>8s} "
          f"{'page':>7s}  (ms)")
    for loss in (0.0, 0.005, 0.01, 0.02, 0.05):
        r = hol_experiment(loss)
        print(f"  {100 * loss:4.1f}% {r['h2_mean']:9.1f} {r['h3_mean']:9.1f} {r['h2_p95']:8.1f} "
              f"{r['h3_p95']:8.1f} {r['page']:7.1f}")


if __name__ == "__main__":
    _main()
