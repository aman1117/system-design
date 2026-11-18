"""
Step-by-step terminal walkthrough of what happens when you type https://www.example.com/feed
and press Enter: DNS resolution down the hierarchy, the TCP three-way handshake, the TLS 1.3
handshake, the HTTP/2 request, TCP slow start delivering a 100 KB response, then the same
request over a warm connection, TLS 0-RTT and HTTP/3. Every number comes from
request_timeline.py; the last step follows the request inside the data center through an L4
balancer (Maglev table from lb.py) and an L7 proxy choosing a backend with power-of-two-choices.

Key idea: count round trips. With RTT 100 ms, the cold request costs 670 ms, of which only
30 ms is the server doing work; a warm connection gets the same bytes in 330 ms.

Run:
    python networking/request_visual.py              (press Enter between steps)
    python networking/request_visual.py --no-pause
"""
from __future__ import annotations

import sys

from lb import PowerOfTwoChoices, h64, maglev_table
from request_timeline import (INITCWND, MSS, PROTOCOLS, dns_ms, slow_start_rounds, timeline,
                              total_ms)

RTT = 100.0
RESOLVER_RTT = 20.0
AUTH_RTT = 40.0
SIZE = 100_000
SERVER_MS = 30.0
PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv


def pause() -> None:
    if PAUSE:
        input("  [Enter] ")


def header(n: int, title: str) -> None:
    print(f"\n{'=' * 78}\n STEP {n}. {title}\n{'=' * 78}")


def arrow(left_to_right: bool, label: str, t: float) -> None:
    line = f"{label:^44s}"
    if left_to_right:
        print(f"  client |---{line}--->| server   t = {t:6.0f} ms")
    else:
        print(f"  client |<--{line}----| server   t = {t:6.0f} ms")


def bar(ms: float, scale: float = 0.08) -> str:
    return "#" * max(1, int(round(ms * scale)))


def main() -> None:
    print("What happens when you type https://www.example.com/feed and press Enter?")
    print(f"Assumptions: RTT client<->server {RTT:.0f} ms, "
          f"client<->resolver {RESOLVER_RTT:.0f} ms,")
    print(f"resolver<->each name server {AUTH_RTT:.0f} ms, response {SIZE:,} B, server work "
          f"{SERVER_MS:.0f} ms.")
    pause()

    header(1, "Parse the URL")
    print("  scheme https -> TLS over TCP port 443 (or QUIC over UDP 443 if the server")
    print("                  advertised HTTP/3 with an Alt-Svc header or an HTTPS DNS record)")
    print("  host   www.example.com -> needs an IP address: DNS")
    print("  path   /feed -> goes inside the encrypted HTTP request; the network never sees it")
    pause()

    header(2, "DNS: browser cache -> OS stub resolver -> recursive resolver -> hierarchy")
    t = 0.0
    hops = [("browser cache, then OS cache", 0.0, "miss"),
            ("recursive resolver (e.g. your ISP's or 1.1.1.1)", RESOLVER_RTT,
             "miss in its cache, it recurses:"),
            ("  root server: who serves .com?", AUTH_RTT, "-> a.gtld-servers.net (TTL 2 days)"),
            ("  .com TLD server: who serves example.com?", AUTH_RTT,
             "-> ns1.example.com (TTL 2 days)"),
            ("  example.com authoritative: www?", AUTH_RTT, "-> A 203.0.113.10, TTL 300 s")]
    for name, ms, result in hops:
        t += ms
        print(f"  {name:48s} +{ms:4.0f} ms  {result}")
    assert t == dns_ms("recursive", RESOLVER_RTT, AUTH_RTT)
    print(f"  DNS done at t = {t:.0f} ms. The resolver now caches every answer for its TTL:")
    print("  the next lookup of www.example.com from anyone using it costs one resolver RTT"
          f" ({RESOLVER_RTT:.0f} ms),")
    print("  and the OS caches it too, so your next request costs 0 ms of DNS.")
    pause()

    header(3, "TCP three-way handshake (1 RTT before any data)")
    arrow(True, "SYN  seq=x", t)
    arrow(False, "SYN-ACK  seq=y ack=x+1", t + RTT / 2)
    t += RTT
    arrow(True, "ACK  (+ first data may ride along)", t)
    print("  Both sides now agree on sequence numbers; the kernel allocated socket buffers.")
    pause()

    header(4, "TLS 1.3 handshake (1 RTT; TLS 1.2 needed 2)")
    arrow(True, "ClientHello + key_share (ECDHE) + ALPN h2", t)
    arrow(False, "ServerHello, {Cert, CertVerify, Finished}", t + RTT / 2)
    t += RTT
    arrow(True, "{Finished} + {HTTP request}", t)
    print("  The client guessed the key-exchange group, so keys exist after one round trip;")
    print("  certificate and everything after ServerHello are already encrypted.")
    pause()

    header(5, "HTTP/2 request, server work, response under TCP slow start")
    arrow(True, "HEADERS :method GET :path /feed", t)
    t += RTT / 2 + SERVER_MS
    print(f"  {'':9s}server works {SERVER_MS:.0f} ms (the only part your code controls)")
    rounds = slow_start_rounds(SIZE)
    sent, cwnd = 0, INITCWND
    for r in range(rounds):
        chunk = min(cwnd * MSS, SIZE - sent)
        sent += chunk
        arrow(False, f"DATA {chunk:,} B (cwnd {cwnd} segments)", t)
        if r < rounds - 1:
            print(f"  {'':9s}...wait for ACKs: one more RTT before the window can grow")
            t += RTT
        cwnd *= 2
    t += RTT / 2
    steps = timeline("h2-tls13", RTT, dns="recursive", response_bytes=SIZE, server_ms=SERVER_MS)
    assert abs(t - total_ms(steps)) < 1e-9
    print(f"  Last byte at t = {t:.0f} ms. Initial window {INITCWND} x {MSS} B = "
          f"{INITCWND * MSS:,} B, then doubling: {rounds} rounds for {SIZE:,} B.")
    pause()

    header(6, "Where did the time go?")
    for s in steps:
        print(f"  {s.name:46s} {s.ms:5.0f} ms  {bar(s.ms)}")
    print(f"  {'total':46s} {total_ms(steps):5.0f} ms")
    print(f"  Server work is {100 * SERVER_MS / total_ms(steps):.0f}% of the total. The rest is "
          "round trips: move closer (CDN/edge),")
    print("  or remove round trips (keep-alive, TLS 1.3, 0-RTT, QUIC).")
    pause()

    header(7, "The same request over other protocols (DNS cached from now on)")
    for key in ("h1-tls12", "h2-tls13", "h2-tls13-0rtt", "h3", "h3-0rtt", "warm"):
        s = timeline(key, RTT, response_bytes=SIZE, server_ms=SERVER_MS)
        print(f"  {PROTOCOLS[key][0]:32s} {total_ms(s):5.0f} ms  {bar(total_ms(s))}")
    big = timeline("warm", RTT, response_bytes=SIZE, server_ms=SERVER_MS, warm_cwnd_segments=80)
    print(f"  {'warm, cwnd already grown to 80':32s} {total_ms(big):5.0f} ms  {bar(total_ms(big))}")
    print("  0-RTT early data can be replayed by an attacker: only for idempotent requests.")
    pause()

    header(8, "Inside the data center: anycast edge -> L4 balancer -> L7 proxy -> backend")
    names = [f"l7-proxy-{i}" for i in range(6)]
    table = maglev_table(names, 251)
    flow = "198.51.100.7:51515->203.0.113.10:443/tcp"
    proxy = table[h64(flow) % len(table)]
    print(f"  Router ECMP spreads packets over L4 balancers; each hashes the 5-tuple")
    print(f"  {flow} into its Maglev table (251 entries) -> {names[proxy]}.")
    print("  Every L4 balancer has the same table, so every packet of this connection reaches")
    print("  the same proxy even if ECMP sends it through a different balancer.")
    p2c = PowerOfTwoChoices(8, seed=3)
    p2c.outstanding = [3, 0, 7, 2, 5, 1, 4, 6]
    choice = p2c.pick()
    print(f"\n  {names[proxy]} terminates TLS, reads ':path /feed', routes to the feed service.")
    print(f"  In-flight requests per feed backend: {p2c.outstanding}")
    print(f"  P2C samples two backends at random and picks the less loaded -> backend {choice}")
    print("\nDone. Next: python networking/lb_sim.py to see why that last choice matters.")


if __name__ == "__main__":
    main()
