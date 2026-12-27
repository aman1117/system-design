# Networking: the request path from a URL to a backend and back

Every system you design in an interview starts with a box labelled "client" and an arrow to a
box labelled "load balancer". This folder opens both: you compute what a request costs in round
trips (DNS, TCP, TLS 1.2/1.3, HTTP/1.1, HTTP/2, HTTP/3 over QUIC, slow start, head-of-line
blocking), you build nine load-balancing algorithms and race them in a discrete-event simulation
against a silently slow server, you build Maglev's lookup table and consistent hashing with
bounded loads, you model a CDN with an origin shield, you size a WebSocket tier for a chat
system, including the reconnect storm when a server dies, and you work out the media path of a
video call (mesh vs SFU vs MCU, simulcast, jitter buffers, delay-based congestion control). No
nginx, no Envoy, no WebRTC stack: you see every line, and a check proves each one right.

> **Prerequisite:** [`../estimation/`](../estimation/) (latency numbers, Little's law, queueing:
> why a server at utilization > 1 has an unbounded queue, and why p99 is what users feel).
> Later modules build on this one: [`../api_design/`](../api_design/) (what goes inside the
> request), [`../caching/`](../caching/) (CDNs are caches), [`../partitioning/`](../partitioning/)
> (consistent hashing, in depth), [`../reliability/`](../reliability/) (timeouts, retries,
> load shedding at the balancer).
>
> **Used by:** [`../interviews/06-chat-system.md`](../interviews/06-chat-system.md) (WebSocket
> tier), [`../interviews/10-video-streaming.md`](../interviews/10-video-streaming.md) (CDN),
> [`../interviews/20-collaborative-editor.md`](../interviews/20-collaborative-editor.md)
> (real-time sync), [`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md)
> (load balancing on outstanding work, streaming),
> [`../interviews/32-video-conferencing.md`](../interviews/32-video-conferencing.md) (SFUs,
> simulcast, TURN, congestion control), and the edge of every other design, e.g.
> [`../interviews/01-url-shortener.md`](../interviews/01-url-shortener.md) and
> [`../interviews/07-notification-system.md`](../interviews/07-notification-system.md).

<!-- maths -->
> **Maths for this module:** [Rates: amount, time and rate](https://github.com/aman1117/math/blob/main/units/README.md#rates-amount-time-and-rate) (bandwidth and delay) · [Exponential growth](https://github.com/aman1117/math/blob/main/exponents_logs/README.md#exponential-growth) (slow start) · [Geometric: waiting for a success](https://github.com/aman1117/math/blob/main/distributions/README.md#geometric-waiting-for-a-success) (retransmits) · [Counting links and pairs](https://github.com/aman1117/math/blob/main/counting/README.md#counting-links-and-pairs) (calls with many people) · [Consistent hashing](https://github.com/aman1117/math/blob/main/sketches/README.md#consistent-hashing) (load balancers that remember) · [Two choices](https://github.com/aman1117/math/blob/main/sketches/README.md#two-choices) (picking a server) · [Jitter](https://github.com/aman1117/math/blob/main/randomness/README.md#jitter) (reconnect storms). [Every section, with the lessons that explain it](https://github.com/aman1117/math/blob/main/where_used/system-design.md#networking).
<!-- /maths -->

## Files

Each `*.hpp` holds the code, with its explanation at the top; the `*.cpp` of the same name is a small
program that prints its results.

| File | What it teaches |
|------|-----------------|
| `lb.hpp`, `lb.cpp` | Balancers with one method, `pick(key, now)`: `RoundRobin`, `WeightedRoundRobin` (nginx's smooth WRR), `RandomChoice`, `LeastOutstanding`, `PowerOfTwoChoices`, `PeakEWMA`, `ConsistentHash`, `BoundedLoadHash`, `maglev_table`/`Maglev`; a stable `h64` hash. |
| `lb_sim.hpp`, `lb_sim.cpp` | Discrete-event simulation: 10 backends (one 2x big, one silently 5x slow), Poisson + bursts, common random numbers; p50/p99 per algorithm. `balls_into_bins`, `stale_herding`, `bounded_load_experiment`. |
| `request_timeline.hpp`, `request_timeline.cpp` | RTT accounting of one request, `timeline(protocol, rtt, ...)`, for TLS 1.2/1.3, 0-RTT, QUIC, warm connections; `slow_start_rounds`; `hol_trial`: HOL blocking under loss, TCP vs QUIC. |
| `cdn.hpp`, `cdn.cpp` | TTL-cache hit ratio `λT/(1+λT)` (CDN and DNS), `origin_rate_analytic`, `simulate_cdn` (Zipf objects, P PoPs, optional origin shield). |
| `ws_fanout.hpp`, `ws_fanout.cpp` | Real-time tier: `servers_needed` (connections per box, fan-out CPU, N+2), `Cluster` (connection servers + topic pub/sub), `fanout_experiment`, `reconnect_storm` (lockstep vs jittered). |
| `rtc.hpp`, `rtc.cpp` | Real-time media: `topology_load` vs `flows` (mesh, SFU, MCU), `cascade_cross_region` (cascaded SFUs), `best_layer` and `simulcast_experiment`, `fixed_buffer` vs `adaptive_buffer` (jitter buffers), `cc_sim` (GCC-like delay-based vs loss-based congestion control), `turn_cost_per_month` (extra egress per relayed participant: (1 + (n − 1)) streams via third-party TURN, 0 co-located with the SFU, 2 for P2P 1:1) checked against `turn_extra_egress_kbps_from_flows`. |
| `networking_check.cpp` | 40 checks in about 1 s against theory, brute force and invariants, with seven **negative controls** (round robin + slow server, plain ring vs the load bound, stale "least loaded", lockstep reconnects, no simulcast, loss-based congestion control, billing co-located SFU↔relay legs). |
| `request_visual.cpp` | Terminal walkthrough of typing a URL: DNS, TCP, TLS 1.3, slow start, where 670 ms went, other protocols, then Maglev and P2C inside the data center. |
| `make_figures.cpp` → `images/` | Draws the eleven figures below from the module's own simulations. |

### Suggested order

1. Read sections 1–2 (the map and DNS). Run `./run networking/request_visual` and press
   Enter through the eight steps (~2 minutes of reading).
2. Read sections 3–5 (TCP, TLS, HTTP versions). Run `./run networking/request_timeline`
   and compare its table with the RTT counts you derive by hand.
3. Read sections 6–7. Run `./run networking/lb`, then `./run networking/lb_sim`, and read
   `lb.hpp` top to bottom: every algorithm fits on one screen.
4. Read sections 8–11 (two choices, consistent hashing, health checks, global traffic).
5. Run `./run networking/networking_check`: every claim so far, checked.
6. Read section 12 and run `./run networking/cdn`.
7. Read sections 13–14 and run `./run networking/ws_fanout`; then section 15 with
   `./run networking/rtc`, and section 16.
8. Read the case studies and the principal lens (17–18), then answer the interview questions
   out loud (20) and do the exercises (21).

To redraw the pictures: `./run networking/make_figures`. Run every command from the repo root.
The first run of a program compiles it; after that each one takes about a second or less.

---

## 1. What happens when you type a URL: count the round trips

The classic interview opener, "what happens when you type a URL and press Enter?", has a precise
answer, and the precision is in round trips. Light in fiber travels about 200 km per
millisecond, so New York to London (~5,600 km) is ~28 ms one way and **~56 ms RTT at the very
best**; real paths are longer and 70–80 ms is typical. No amount of server optimization removes
a round trip. The only levers are: **fewer round trips** (protocol design, connection reuse) and
**shorter round trips** (move the endpoint closer: CDN, edge, anycast).

```mermaid
sequenceDiagram
    participant B as Browser
    participant R as Recursive resolver
    participant N as Root, TLD, authoritative
    participant E as Edge (CDN or L7 proxy)
    participant S as Origin service
    B->>R: www.example.com A?
    R->>N: three referrals, cached for their TTLs
    N-->>R: A 203.0.113.10, TTL 300
    R-->>B: answer (DNS done)
    B->>E: TCP SYN
    E-->>B: SYN-ACK (1 RTT)
    B->>E: TLS 1.3 ClientHello + key share
    E-->>B: ServerHello, cert, Finished (1 RTT)
    B->>E: Finished + GET /feed
    E->>S: request over a warm pooled connection
    S-->>E: response
    E-->>B: response, slow start rounds (1+ RTT)
```

Measured by `./run networking/request_timeline` (DNS cached, a 14.6 KB response that fits in the first
congestion window, no server time):

| Protocol | RTTs to last byte | at 10 ms | at 50 ms | at 100 ms | at 200 ms |
|---|---|---|---|---|---|
| HTTP/1.1 + TLS 1.2 (full handshake) | 4 | 40 | 200 | 400 | 800 |
| HTTP/1.1 + TLS 1.2 (resumed session) | 3 | 30 | 150 | 300 | 600 |
| HTTP/2 + TLS 1.3 | 3 | 30 | 150 | 300 | 600 |
| HTTP/2 + TLS 1.3 0-RTT (resumption) | 2 | 20 | 100 | 200 | 400 |
| HTTP/3 (QUIC) | 2 | 20 | 100 | 200 | 400 |
| HTTP/3 (QUIC) 0-RTT | 1 | 10 | 50 | 100 | 200 |
| reused keep-alive connection | 1 | 10 | 50 | 100 | 200 |

A cold request at RTT 100 ms with recursive DNS (140 ms), a 100 KB response and 30 ms of server
work takes 670 ms (figure below, right). **Server work is 4% of the user's wait.** That
arithmetic is the case for CDNs, connection pooling, TLS 1.3, HTTP/3, and terminating TLS at an
edge near the user that talks to the origin over warm connections (paid once, not per user).

![Connection setup latency](images/setup_latency.svg)

**What to look at:** left, time to the last byte of a 50 KB response (three slow-start rounds)
plus 20 ms of server time, versus RTT. Every line is straight, and the slope *is* the number of
round trips, written at the end of the line: 6 for HTTP/1.1 + TLS 1.2 (1 TCP + 2 TLS + 1 request +
2 extra slow-start rounds), 5 for HTTP/2 + TLS 1.3, 4 for QUIC or TLS 0-RTT (the dashed green line
lies exactly on the wide red QUIC line), 3 for QUIC 0-RTT or a warm connection (also
overlapping). At RTT 300 ms the gap between the worst and best protocol is
1,820 − 920 = 900 ms (6 × 300 + 20 vs 3 × 300 + 20). Right, the cold 670 ms request at RTT 100 ms,
step by step: the server's 30 ms (green) is the shortest bar.

## 2. DNS: names, caching and TTLs

**The problem.** Clients know names; packets need addresses; the mapping must be served to
billions of devices, change when you fail over, and never be a single point of failure.

**The mechanism.** DNS is a hierarchical, cached, eventually consistent key-value store:

- The OS **stub resolver** asks a **recursive resolver** (your ISP's, 1.1.1.1, 8.8.8.8) over UDP
  53 (TCP for large answers; DoH/DoT encrypted). On a miss it walks the hierarchy: a **root
  server** (13 identities, a to m, each anycast from many sites) refers it to the **TLD**
  servers, which refer it to the domain's **authoritative** servers.
- Every answer carries a **TTL**; resolvers and clients cache it that long. TLD referrals live for
  days, so a resolver miss usually costs one round trip to the authoritative server, not three
  (`./run networking/request_visual` shows the worst case: 20 + 3 × 40 = 140 ms).
- Records you use in designs: `A`/`AAAA`, `CNAME` (alias, e.g. to a CDN hostname), `NS`, `SRV`
  (service discovery), and `HTTPS`/`SVCB` (can advertise HTTP/3 before the first connection).

**The numbers: the TTL cache formula.** Start with one request per second on average and a TTL of
10 s. A miss fetches the answer; during the next 10 s about 10 requests hit; then the answer
expires and the next request is a miss again. So every cycle has 1 miss and 10 hits: the hit
ratio is 10/11 = 0.909. In general a cache keeps an answer for $T$ seconds after each miss, and
Poisson requests (independent, at random moments) arrive at rate $\lambda$. On average
$\lambda T$ requests hit during those $T$ seconds, so a cycle has $1 + \lambda T$ requests, one of
them a miss:

```math
\text{hit ratio} = \frac{\lambda T}{1 + \lambda T}, \qquad \text{misses per second} = \frac{\lambda}{1 + \lambda T}
```

(`./run networking/cdn`: rate 1/s, TTL 10 s → 0.9091 by formula, 0.9090 simulated.) A resolver
serving 1,000 queries/s for your name with TTL 300 s asks you
$1000 / (1 + 300{,}000) \approx 0.0033$ times/s; at TTL 30 s, 0.033/s. Authoritative load scales
with **the number of resolvers**, not users, so low TTLs are affordable. **DNS failover is slower
than the TTL in practice**: some clients and resolvers clamp or ignore TTLs and open connections
never re-resolve, so keep the old endpoint serving until its traffic drains (minutes to hours).

**When not to use it.** DNS steers *where* a client connects (region, provider); it is too coarse
and slow to balance *requests* or fail over inside a region. It is also in the path of every new
connection: the October 2016 DDoS on Dyn made many large sites unreachable once resolver caches
expired, and Facebook's 2021 outage (section 17) looked to users like DNS failure. Large sites
run two independent authoritative DNS providers.

## 3. TCP: handshakes, slow start, and why bytes cost round trips

**Handshake: 1 RTT.** `SYN` → `SYN-ACK` → `ACK` agrees on initial sequence numbers. The
client may send data with the third packet, so a new connection costs one RTT before the
request leaves. (TCP Fast Open can carry data in the SYN on repeat connections, but middlebox
problems limited its deployment; QUIC solves the same problem differently.)

**Slow start.** The sender may have at most `cwnd` unacknowledged bytes in flight. It starts at
the **initial window**, 10 segments since RFC 6928 (2013): $10 \times 1460 = 14{,}600$ bytes on a
1,500-byte MTU, and doubles every RTT while no loss occurs. After 3 rounds the sender has sent
1 + 2 + 4 = 7 initial windows, or 102,200 bytes; after $k$ rounds it is
$1 + 2 + 4 + \dots + 2^{k-1} = 2^k - 1$ windows. The number of round trips is the smallest $k$ that
covers the response (`request_timeline.hpp`):

```cpp
inline int slow_start_rounds(i64 nbytes, int initcwnd = INITCWND, int mss = MSS) {
    const i64 window = i64{initcwnd} * mss;
    int k = 1;
    while (window * ((i64{1} << k) - 1) < nbytes) ++k;  // 1 << k is 2^k
    return k;
}
```

| Response size | RTTs to deliver (fresh connection) |
|---|---|
| 1,000 B | 1 |
| 14,600 B | 1 |
| 14,601 B | 2 |
| 50,000 B | 3 |
| 100,000 B | 3 |
| 1,000,000 B | 7 |

This is the origin of the "**keep the critical HTML under ~14 KB**" rule: one byte over the
initial window costs a full extra RTT. The check compares `slow_start_rounds` with a brute-force
window simulation for 2,004 sizes.

**Bandwidth-delay product.** Filling a path needs `cwnd` ≥ bandwidth × RTT: 1 Gb/s × 100 ms =
12.5 MB in flight, hence parallel streams or tuned buffers for cross-region bulk transfer. After
slow start, CUBIC/Reno cut the window on loss and BBR paces against a bottleneck model. Loss is
detected by duplicate ACKs (~1 RTT) or a retransmission timeout (≥ 200 ms on Linux): **one lost
packet on a fresh connection can cost more than the whole transfer**.

**Operational facts that show up in debugging and interviews:**

- **Reused connections are faster twice over**: no handshake, and possibly a grown window
  (`request_visual` step 7: a warm connection whose window has grown to 80 segments delivers
  100 KB in 130 ms instead of 330 ms). Linux restarts slow start after an idle period by
  default (`tcp_slow_start_after_idle`), so idle keep-alive connections lose that second
  benefit.
- **Ephemeral ports**: a client's connections to one `(dst IP, dst port)` are distinguished by
  the source port. Linux's default range is 32768–60999 (28,232 ports), and a closed connection
  sits in `TIME_WAIT` for 60 s on the side that closed first. By Little's law, ports in use =
  (new connections per second) × 60 s, and that cannot exceed 28,232. So a proxy opening fresh
  connections to one backend at more than ~470/s (28,232 / 60) exhausts its ports. The fix is
  connection pooling (or more backend IPs/ports), not kernel hacks.
- **Nagle + delayed ACK** can stall small writes by tens of ms; RPC stacks set `TCP_NODELAY`.
  Media and games that prefer a dropped packet to a stalled stream use UDP (RTP, WebRTC).

## 4. TLS: 2 RTTs, then 1, then 0

**The problem.** Encrypt and authenticate the stream, without adding so many round trips that
users notice.

| Handshake | RTTs before the request can go | How |
|---|---|---|
| TLS 1.2 full | 2 | ClientHello → ServerHello+cert → key exchange → Finished |
| TLS 1.2 resumed (session ID / ticket) | 1 | reuse the previous master secret |
| TLS 1.3 full (RFC 8446, 2018) | 1 | the client *guesses* the key-exchange group and sends its key share in the ClientHello; everything after ServerHello is encrypted |
| TLS 1.3, wrong key-share guess | 2 | the server answers with a **HelloRetryRequest** naming a group it supports; the client sends a second ClientHello: +1 RTT (clients send the share(s) they expect the server to take; see below for today's hybrid post-quantum default) |
| TLS 1.3 0-RTT resumption | 0 | the request rides in the first flight as "early data" under a key from the previous session |
| QUIC (TLS 1.3 inside) | 1 for transport + crypto together, 0 on resumption | the transport handshake *is* the TLS handshake |

**What a key share is.** Diffie-Hellman key exchange in miniature, with the public numbers $p = 23$
and $g = 5$ (together they are the *group*). The client picks a secret 6 and sends
$5^6 \bmod 23 = 8$; the server picks a secret 15 and sends $5^{15} \bmod 23 = 19$. These two public
numbers are the key shares. Now both can compute the same key: the client
$19^6 \bmod 23 = 2$, the server $8^{15} \bmod 23 = 2$. An eavesdropper sees 8 and 19 but not the
secrets, and with real groups (such as X25519, with 256-bit numbers) no computer of today can find
them. A large quantum computer could, so new handshakes add ML-KEM, a key exchange built on a
different problem, with bigger messages.

**What the first flights really weigh.** The RTT counts above assume each flight fits in the
network's first window, which is less true than it was:

- **Hybrid post-quantum key shares.** Recent Chrome and Edge releases (Chrome 131, late 2024) and
  Firefox default to the hybrid group **X25519MLKEM768**, usually sending a plain X25519 share
  alongside it so servers that don't support ML-KEM need no HelloRetryRequest. The hybrid share
  is ~1.2 KB (1,184-byte ML-KEM-768 encapsulation key + 32-byte X25519 key), so the ClientHello
  no longer fits in one ~1,500-byte packet and spans two. Servers and middleboxes that assumed a
  one-packet ClientHello (or choked on the new codepoint) broke during rollout, which is why
  browsers shipped enterprise switches to turn it off. Public CDN reports put post-quantum key
  agreement on a large and growing share of browser traffic since 2024; check current figures
  rather than quoting one.
- **Certificate chain vs initial window.** TCP's initial congestion window is 10 segments (RFC
  6928), ~14.6 KB at a 1,460-byte MSS. If the server's first flight (ServerHello, certificate
  chain, CertificateVerify, Finished) is larger, the server must wait for an ACK: +1 RTT. Long
  chains, many-SAN certificates and future post-quantum signatures push past it. **Certificate
  compression** (RFC 8879; brotli, zlib or zstd) shrinks the chain, and trimming it (no root, one
  intermediate, ECDSA keys) helps more.
- **Revocation without a round trip.** **OCSP stapling** has the server attach a fresh signed
  OCSP response in the handshake, so the client doesn't open a separate connection to the CA
  (it costs a few hundred bytes in the first flight). Some CAs have since retired OCSP for CRLs,
  with browsers distributing compressed revocation sets instead.
- **QUIC's 3× anti-amplification limit** (RFC 9000 section 8): until the client's address is
  validated, a server may send at most three times the bytes it has received. The client pads
  its Initial to at least 1,200 bytes, so a ~3.6 KB budget; a server flight bigger than that
  stalls for one RTT until the client replies. Compressed certificates matter even more here
  (a two-packet post-quantum ClientHello roughly doubles the budget, to ~7.2 KB).

**0-RTT's catch: replay.** Early data is not protected against replay: an attacker who records
the first flight can send it again, and the server may process the request twice. RFC 8446
section 8 gives servers three defences, which can be combined: **single-use tickets** (a shared store
of outstanding tickets, each deleted when used; an unknown ticket falls back to a full
handshake), **ClientHello recording** (remember a unique value from each ClientHello, such as the
random or the PSK binder, and refuse 0-RTT for a repeat) and a **freshness window** (the client's
obfuscated ticket age must match the server's view within a small window, so recordings only
need to cover that window). The RFC requires at least that each server instance accept a given
0-RTT flight once, which still allows one replay per instance or zone if state isn't shared, and
it cannot stop the second threat: a client that retries after a network error. So only allow
0-RTT for idempotent requests (`GET` of a page, not `POST /payments`; HTTP's `Early-Data` header
and `425 Too Early` let a backend refuse), and say so in an interview; idempotency is designed
in [`../api_design/`](../api_design/).

**0-RTT's second catch: no forward secrecy for early data.** It is encrypted only under a key
derived from the resumption PSK, not a fresh (EC)DHE exchange (RFC 8446 section 2.3), so whoever
later steals the server's ticket-encryption key (often shared across a fleet, rotated every few
hours or days) can decrypt every recorded 0-RTT flight. The rest of the connection is
forward-secret with `psk_dhe_ke`, not with `psk_ke`. Rotate ticket keys and keep secrets out of
0-RTT requests.

**Where to terminate TLS.** At the edge (CDN or L7 balancer) for latency and so the proxy can see
HTTP; re-encrypt to the backend if the network between is not trusted (zero-trust: mTLS between
services, often done by a sidecar, section 16). Terminating at an L4 pass-through balancer is
impossible by definition: it only sees encrypted bytes. TLS termination costs CPU (asymmetric
crypto per handshake, symmetric per byte) and puts private keys on the edge; the handshake rate,
not the byte rate, is usually what limits a TLS tier, which matters for reconnect storms
(section 14).

## 5. HTTP/1.1, HTTP/2, HTTP/3 and head-of-line blocking

**HTTP/1.1** (1997; current text RFC 9112): one request at a time per connection.
*Keep-alive* reuses the connection; *pipelining* (sending several requests without waiting)
exists but responses must come back in order, so one slow response blocks those behind it:
**application-level head-of-line (HOL) blocking**. Browsers effectively disabled pipelining and
open about **6 parallel connections per host** instead, each with its own handshake and slow
start.

**HTTP/2** (RFC 7540, 2015; RFC 9113): many concurrent **streams** multiplexed over one TCP
connection as interleaved binary frames, with header compression (HPACK) and stream
priorities (RFC 7540's priority tree was deprecated by RFC 9113 because few servers implemented it
well; RFC 9218's simpler `Priority` header replaced it).
Application-level HOL blocking is gone, and one connection means one handshake and one shared,
well-grown congestion window. But TCP still delivers one ordered byte stream: **a lost packet
stalls every stream behind it until the retransmission arrives (TCP-level HOL blocking)**.

**HTTP/3** (RFC 9114, 2022) runs over **QUIC** (RFC 9000, 2021): a transport over UDP, in user
space, with TLS 1.3 built in, streams as a first-class transport concept (each stream ordered
independently), connection IDs that survive a client's IP change (Wi-Fi → cellular migration),
and 1-RTT/0-RTT setup. Costs: more CPU per byte than kernel TCP, and UDP is blocked on some
networks (clients fall back to TCP).

`hol_trial` in `request_timeline.hpp` models the difference. Ten responses of ten packets each are
interleaved on the wire; a lost transmission arrives one RTT late; TCP releases bytes to the
application in connection order, QUIC in stream order:

```cpp
    for (int k = 0; k < n_streams * pkts_per_stream; ++k) {
        const int s = k % n_streams;
        double arrival = k * pkt_ms + rtt_ms / 2;
        while (rng.random() < loss) arrival += rtt_ms;
        connection_ready = std::max(connection_ready, arrival);
        done.h2[s] = connection_ready;               // TCP: wait for every earlier byte
        done.h3[s] = std::max(done.h3[s], arrival);  // QUIC: wait for earlier bytes of this stream
    }
```

Results over 300 page loads per loss rate (RTT 50 ms, 1 ms per packet), from
`./run networking/request_timeline`:

| Loss | HTTP/2 mean stream (ms) | HTTP/3 mean stream (ms) | HTTP/2 p95 | HTTP/3 p95 | Whole page (both) |
|---|---|---|---|---|---|
| 0% | 119.5 | 119.5 | 124.0 | 124.0 | 124.0 |
| 0.5% | 126.2 | 120.3 | 161.0 | 124.0 | 130.6 |
| 1% | 131.2 | 121.0 | 166.0 | 124.0 | 135.9 |
| 2% | 139.7 | 122.6 | 169.0 | 149.0 | 143.7 |
| 5% | 158.3 | 127.6 | 201.0 | 167.0 | 163.3 |

![HOL blocking under loss](images/hol_blocking.svg)

**What to look at:** with no loss the two protocols are identical (the check asserts equal
completion times). At 1% loss the HTTP/2 p95 stream jumps from 124 ms to 166 ms (+42 ms, almost one
full RTT) while HTTP/3's p95 hardly moves (124 to 127 ms here, 124 in the table's run), because a
loss now delays only its own stream. The dotted line is the subtle part: **the whole page finishes
at the same time under both**, because the last byte waits for the worst retransmission either way
(the check asserts this too). HOL blocking hurts *time to useful content* (the CSS, the first rows
of the feed, the first frames) and *interactive multiplexing* (many RPCs on one connection), not
bulk transfer. That is why QUIC's measured wins are largest on lossy mobile networks and at the
tail.

**Interview comparison.**

| | HTTP/1.1 | HTTP/2 | HTTP/3 |
|---|---|---|---|
| Transport | TCP | TCP | QUIC over UDP |
| Concurrency | 1 request per connection (~6 connections per host) | many streams per connection | many streams per connection |
| HOL blocking | application and TCP | TCP only | none across streams |
| Setup (cold, TLS 1.3) | 2 RTT + request | 2 RTT + request | 1 RTT + request |
| Connection migration | no | no | yes (connection IDs) |
| Use when | simple clients, debugging | default between services (gRPC) | user-facing, mobile, lossy or long paths |

**When not to bother:** inside a data center (RTT ~0.1–0.5 ms, near-zero loss) HTTP/3 buys
little; the internal win is *connection reuse*, not the protocol version.

## 6. Proxies and load balancers: L4 vs L7

**The problem.** One server is neither big enough nor reliable enough. You need many, a single
stable address in front of them, and something that decides, per connection or per request,
which one serves it.

A **forward proxy** acts for clients (corporate egress, a caching proxy, a VPN exit); the
server sees the proxy. A **reverse proxy** acts for servers: clients think it *is* the service.
Every load balancer, CDN edge, API gateway and service-mesh sidecar is a reverse proxy.

| | L4 (transport) | L7 (application) |
|---|---|---|
| Sees | packets / TCP or UDP connections: the 5-tuple | parsed HTTP: method, path, headers, cookies, gRPC method |
| Balances | connections (or flows) | individual requests |
| TLS | passes it through (cannot read it) | terminates it |
| Can do | consistent per-flow forwarding, direct server return, millions of packets/s per box | path/header routing, retries, timeouts, per-request load awareness, auth, rate limits, compression, caching, rich metrics |
| Costs | blind to requests: one long-lived HTTP/2 connection = one unit of "load" | CPU per request, two TCP connections per path, adds ~0.1–1 ms, more failure modes |
| Examples | Google Maglev, AWS NLB, Linux IPVS, Cloudflare Unimog, kube-proxy | Envoy, nginx, HAProxy (HTTP mode), AWS ALB, Google GFE |

Big sites stack them: DNS/anycast gets the user to a nearby site, an L4 tier spreads packets over
a fleet of L7 proxies, and the L7 proxies route requests to services.

```mermaid
flowchart LR
    U["Users"] --> D["DNS / GSLB<br/>picks a region"]
    D --> A["Anycast edge PoP<br/>TLS termination, CDN cache"]
    A -->|"warm backbone connections"| R["Router: ECMP"]
    R --> L4a["L4 balancer 1<br/>Maglev table"]
    R --> L4b["L4 balancer 2<br/>same table"]
    L4a --> P1["L7 proxy"]
    L4a --> P2["L7 proxy"]
    L4b --> P1
    L4b --> P2
    P1 -->|"P2C on outstanding requests"| S1["feed service"]
    P1 --> S2["profile service"]
    P2 --> S1
    P2 --> S2
```

**The gRPC-behind-L4 trap.** gRPC multiplexes a client's calls on one long-lived HTTP/2
connection; an L4 balancer (or a Kubernetes `ClusterIP` Service) picks a backend per
*connection*, so 3 client pods and 10 server pods give at most 3 busy servers. Fix: L7 or
client-side per-request balancing, or a max connection age. **When not to add an L7 hop:** raw TCP
protocols, extreme packet rates, or when one more proxy to run is not worth it.

## 7. Load-balancing algorithms, and the slow-server test

Every algorithm in `lb.hpp` answers "which backend?" from what a balancer can actually know.

| Algorithm | Knows | Pros | Cons | Use when |
|---|---|---|---|---|
| Round robin / random | nothing | trivial, stateless | blind to speed and load | identical backends and requests |
| Weighted RR (smooth) | static weights | heterogeneous fleets | nominal, not current capacity | known size differences |
| Least outstanding (least connections at L4) | own in-flight counts | reacts instantly | each of many balancers sees a slice; black hole (section 10) | one or few balancers |
| Power of two choices | in-flight of 2 random backends | near-optimal, no herding, O(1) | slightly worse with perfect info | many balancers (section 8) |
| Peak EWMA | latency × (in-flight + 1) | sees slowness before queues build | tuning τ, cold start | latency-sensitive RPC |
| Consistent hash / Maglev | key | affinity, minimal reshuffle | load-blind, hot keys | per-backend caches, L4 flows |
| Bounded-load hash | key + in-flight | affinity *and* a load ceiling | affinity lost under skew | caching tiers with hot keys |

Even "trivial" hides care: nginx's smooth weighted round robin adds each weight to a running
score, picks the max and subtracts the total, so weights 5, 1, 1 give `a a b a c a a` rather
than five `a`s in a row (the check verifies exact shares in every window). Peak EWMA's idea
fits in its update: a slower-than-average sample replaces the average at once, a faster one is
blended with a weight that decays with *time*:

```cpp
    void on_finish(int i, double latency, double now = 0) override {
        Balancer::on_finish(i, latency, now);
        if (latency > ewma_[i]) {
            ewma_[i] = latency;
        } else {
            const double w = std::exp(-std::max(now - updated_[i], 0.0) / tau_);  // share of the old estimate
            ewma_[i] = ewma_[i] * w + latency * (1 - w);
        }
        updated_[i] = now;
    }
```

The old estimate keeps the share $w = e^{-\Delta t/\tau}$, where $\Delta t$ is the time since the last
sample and $\tau$ = 500 ms by default: after $\tau$ the old value still counts 37%, after $3\tau$
only 5%. `pick` then compares two random backends on `cost = ewma × (outstanding + 1)`.

**The experiment (`lb_sim.hpp`).** Ten backends: eight with 4 workers, one with 8 (weight 2), and
one with 4 workers that is **silently 5x slower** (100 ms mean service instead of 20 ms: a gray
failure that passes health checks). Nominal capacity, counting the slow backend at its nominal 20 ms
as a balancer configured with static weights does, is
$8 \times \frac{4}{20} + \frac{8}{20} + \frac{4}{20} = 2.2$ requests/ms; offered load 60% = 1,320
req/s (65% of the *real* capacity of 2.04 requests/ms), with 2x bursts for 100 ms of every second
(90% of the time at the normal rate and 10% at twice that, 0.9 × 1 + 0.1 × 2 = 1.1, so the mean
arrival rate is 1.1 × 1,320 ≈ 1,450 req/s); every algorithm sees the same 20,000 arrivals (~13.7 s
of traffic) and per-request work. Predict first: the slow backend can serve $4 / 100\text{ ms} = 40$
req/s. Round robin sends it $1{,}450 / 10 = 145$ req/s: utilization $\rho \approx 3.6$, so its queue
grows by ~105 requests every second for as long as traffic lasts (~1,400 after 13.7 s)
([`../estimation/`](../estimation/): an M/M/c queue with $\rho > 1$ has no steady state).

| Algorithm | p50 (ms) | p99 (ms) | p99.9 (ms) | share to slow backend |
|---|---|---|---|---|
| healthy fleet (no slow backend), least outstanding | 16.0 | 96.1 | 151.4 | 8.9% |
| peak EWMA | 20.5 | **124.4** | 293.0 | 1.5% |
| least outstanding | 17.5 | 133.7 | 372.4 | 2.2% |
| P2C | 19.6 | 191.7 | 444.1 | 2.5% |
| CH bounded loads (ε = 0.25) | 20.6 | 194.4 | 471.4 | 2.8% |
| weighted RR | 20.3 | 28,525.0 | 31,422.0 | 9.1% |
| random | 27.1 | 30,434.4 | 33,691.6 | 9.4% |
| round robin | 23.3 | 30,797.7 | 34,283.9 | 10.0% |
| Maglev | 27.2 | 34,122.0 | 37,876.1 | 10.3% |
| consistent hash | 27.3 | 35,255.4 | 38,379.2 | 10.5% |

![p99 per algorithm](images/lb_p99.svg)

**What to look at:** two clusters, 150 to 280 times apart. Every load-aware algorithm
(blue) keeps p99 within 1.3–2x of the healthy fleet's 96 ms; every load-blind one (red) is at
28–35 *seconds*. The p50s (grey) are almost identical, around 20 ms: **the average user never
notices, the p99 user times out**. That is what a gray failure looks like on a dashboard that
only shows the median. Peak EWMA wins because it sees latency directly; least outstanding
infers it from queue length; P2C sees only two candidates; bounded loads only caps the queue.

![Slow backend queue over time](images/lb_slow_queue.svg)

**What to look at:** left, the number of requests held by the slow backend (log scale). Under
round robin and random it climbs steadily to ~1,400 while traffic lasts and then needs another
~35 s to drain after arrivals stop; the check verifies it roughly doubles between the middle and
the end of the arrival period (430 → 841 in the check's shorter run). Under load-aware
algorithms it stays between 0 and 18 for the whole run. Right, the share of traffic each
algorithm sends to the slow backend; the dashed line is the share it can actually absorb
(40 / 1,450 = 2.8%). Load-blind algorithms sit at ~10% (its 1/N share); load-aware ones settle
at or below the line (bounded loads, which only caps the queue, sits right on it), which is
*exactly* the stability condition $\lambda_{\text{slow}} < \mu_{\text{slow}}$.

Weighted round robin did not help because weights encode *nominal* capacity, not *current*
health. **Default to a load-aware algorithm**; hash only when you need affinity, and then bound
the load. Least outstanding is the wrong choice with many independent balancers (use P2C,
section 8), with wildly different request costs (count work, e.g. tokens in
[`../interviews/24-llm-serving-platform.md`](../interviews/24-llm-serving-platform.md)), and
when backends fail *fast* (section 10).

## 8. The power of two choices, and why "least loaded" herds

**The math.** Throw 10,000 balls into 10,000 bins at random. The number of balls in one bin is
close to a Poisson variable with mean 1, so a bin gets exactly $k$ balls with probability about
$0.37/k!$, where $k! = 1 \times 2 \times \dots \times k$. That makes 3,700/720 ≈ 5 bins with 6 balls
and 3,700/5,040 ≈ 0.7 bins with 7: the fullest bin should hold 6 or 7 (measured: 6.8). In general
the fullest of $n$ bins holds the $k$ at which $k!$ grows past $n$, and that is
$\approx \frac{\ln n}{\ln \ln n}$ balls (leading term; $\ln$ is the natural logarithm, the power of
$e \approx 2.718$ that gives the number, and $\ln\ln n$ applies it twice).

Now let each ball look at $d \ge 2$ random bins and join the least full: the maximum drops to
$\frac{\ln \ln n}{\ln d} + O(1)$, where $O(1)$ is a constant that does not grow with $n$ (Azar,
Broder, Karlin, Upfal, *Balanced Allocations*, 1994). Why so low? With $d = 2$ a ball lands on top of
$k$ others only if *both* its bins already hold at least $k$. If a share $s$ of the bins does, the
probability is $s^2$, so at most a share $s^2$ of the bins gets to $k + 1$. Start with 1/4 of the
bins holding at least 2 balls: at most 1/16 hold 3, 1/256 hold 4, 1/65,536 hold 5. Squaring again
and again reaches $1/n$ after only about $\log_2 \log_2 n$ steps, which is the formula for $d = 2$ up
to a constant. Going from one choice to two is an **exponential** improvement; going from two to
three only changes the constant. Measured by `./run networking/lb_sim` (mean of 20 trials):

| n = m | random max load | $\ln n / \ln\ln n$ | P2C max load | $\ln\ln n / \ln 2$ |
|---|---|---|---|---|
| 100 | 4.5 | 3.02 | 2.5 | 2.20 |
| 1,000 | 5.5 | 3.57 | 3.0 | 2.79 |
| 10,000 | 6.8 | 4.15 | 3.1 | 3.20 |

(The random column sits above its leading term because the lower-order terms are not small at
practical $n$; the shape, growing with $n$, is the point. P2C barely moves.)

**Why not just always pick the least loaded?** With one balancer and perfect, instant
information, you should: it is optimal ("join the shortest queue"). Real fleets have dozens of
balancers (or every client is its own balancer), and load information is stale: it arrives with
the last response or a periodic report. `stale_herding` models balancers that share a load
snapshot refreshed every `batch` placements, with a steady population of 25 requests per backend
on 50 backends:

```
Stale load info, 50 backends, snapshot refreshed every 50 requests:
  random        worst backend holds 48 requests (mean is 25)
  least loaded  worst backend holds 67 requests (mean is 25)
  P2C           worst backend holds 31 requests (mean is 25)
```

![Balls into bins and herding](images/balls_bins.svg)

**What to look at:** left, random placement's maximum grows steadily with $n$ (2.7 → 7.9 from 10
to 100,000 bins) while two choices stays at 2–3.5 and three choices at 2–3. Right, the ratio of
the worst backend to the mean as information gets staler. With fresh information "least loaded"
is best (1.04x vs P2C's 1.16x); at 10 placements per refresh it has already crossed P2C (1.32x vs
1.20x), at 50 it passes random (2.68x vs 1.92x), and at 200 it is 8.04x: every balancer sees the
same "emptiest" backend and they all pile onto it (**herding**). P2C stays between 1.16x and
1.44x across the whole range because the random sampling breaks the symmetry (Mitzenmacher
analysed this in *How Useful Is Old Information?*, 2000). This is why Envoy's least-request
balancer, nginx's `random two least_conn`, and Finagle all use two random choices rather than a
global minimum.

**Subsetting.** $M$ clients fully meshed to $N$ backends hold $M \times N$ connections (1,000 ×
1,000 = 1 M, each with memory, health checks and TLS state). Each client instead uses a subset of
$k$ (deterministic subsetting in Google's SRE book; "aperture" in Finagle): $M \times k$
connections, chosen so every backend gets about the same number of clients.

## 9. Consistent hashing for affinity: ring, bounded loads, Maglev

**The problem.** Sometimes *which* backend matters: a per-backend cache (the same user or object
should hit the same warm cache), session state, a WebSocket room, or, at L4, every packet of a
TCP flow must reach the same server even when it arrives through a different balancer. Hashing
the key gives affinity; `hash(key) mod N` destroys it on every resize (moving $N/(N+1)$ of the
keys when you add one server). For 10 → 11 servers a key stays only if its hash leaves the same
remainder when divided by 10 and by 11: that is true for 10 of every 110 hash values, so 1/11 of
the keys stay and ~91% move.

**The ring** (Karger et al. 1997): backends own points on a hash circle (100 virtual nodes each
in `lb.hpp`); a key goes to the first point clockwise. Removing a backend moves only that
backend's keys: the check removes 1 of 10 backends and finds 2,233 of 20,000 keys moved, all of
them owned by the removed backend, and 0 others. The variance of ownership with virtual nodes
is covered in [`../partitioning/`](../partitioning/).

**Hot keys break pure hashing.** Hashing balances *keys*, not *load*. With ~400 requests in flight
over 10 backends (`bounded_load_experiment`), the worst backend carries 2.00x the average under
uniform keys and 3.91x under Zipf(1.0) keys (the $k$-th most popular key gets a share proportional
to $1/k$: the first is twice as popular as the second and ten times as popular as the tenth), and
nothing in the algorithm can react.

**Consistent hashing with bounded loads** (Mirrokni, Thorup, Zadimoghaddam, SODA 2018): give
each backend a capacity of $\lceil (1+\varepsilon) \cdot \text{average} \rceil$ and walk
clockwise past full backends:

```cpp
    int pick(const std::string& key = "", double = 0) override {
        const int cap = capacity();  // ceil((1 + eps) * (total outstanding + 1) / n)
        const std::size_t home = start(key);
        for (std::size_t step = 0; step < ring_.size(); ++step) {
            const int owner = ring_[(home + step) % ring_.size()].owner;
            if (outstanding[owner] < cap) return owner;
        }
        throw std::logic_error("unreachable: total capacity always exceeds total load");
    }
```

The walk always finds a backend: if all $n$ were at the cap, the total load would be at least
$1+\varepsilon$ times itself, which is impossible.

| ε | uniform keys: worst max/avg | off home | Zipf(1.0) keys: worst max/avg | off home |
|---|---|---|---|---|
| plain ring | 2.00 | 0% | 3.91 | 0% |
| 0.1 | 1.22 | 12.9% | 1.22 | 33.8% |
| 0.25 | 1.43 | 3.3% | 1.40 | 24.3% |
| 0.5 | 1.61 | 0.6% | 1.61 | 17.3% |
| 1.0 | 2.00 | 0.1% | 2.10 | 11.6% |

![Consistent hashing with bounded loads](images/bounded_loads.svg)

**What to look at:** left, the worst load ratio follows the $1+\varepsilon$ line (dashed) whatever the
key skew, while the plain ring sits at 2.00 (uniform) or 3.91 (Zipf). The measured points sit
slightly *above* $1+\varepsilon$ (e.g. 2.10 at ε = 1) because the cap is a ceiling of a small number
and is enforced *when a request is placed*; departures can then lower the average under an
already-full backend. The check asserts the exact rule at placement time: 0 violations in 20,000
operations, against 2,300 for the plain ring. Right, the price: the share of requests that do
not go to their home backend (cache affinity lost). With uniform keys, ε = 0.25 costs only 3.3%;
with skewed keys you pay 24%, which is the bound doing its job: the hot keys' overflow has to go
somewhere. Choose ε from how much overload a backend tolerates versus how much a cache miss
costs. In section 7 it also cut a 35 s p99 to 194 ms with no latency signal: a slow backend
fills to its cap and the rest overflows.

**Maglev hashing** (Eisenbud et al., NSDI 2016). An L4 balancer needs a lookup that is O(1) per
packet, identical on every balancer machine, nearly even, and barely changes when a backend
comes or goes. Each backend gets a pseudo-random permutation of $M$ table slots (start at an
offset, then jump by a fixed skip, both from its name's hash), and backends take turns claiming
their next preferred free slot:

```cpp
    const auto favourite = [&](int i) { return (offset[i] + next[i] * skip[i]) % m; };
    for (i64 filled = 0; filled < m; ++filled) {
        const int i = static_cast<int>(filled % n);  // whose turn it is
        while (table[favourite(i)] >= 0) ++next[i];  // taken: try its next choice
        table[favourite(i)] = i;
    }
```

$M$ is a prime number (e.g. 65,537), so that every skip visits all slots. Skips of 2 in a table of 6
visit only slots 0, 2, 4; in a table of 7 they visit 0, 2, 4, 6, 1, 3, 5.

Backends fill in strict rotation, so **entry counts differ by at most one** (409..410 for 10
backends, $M$ = 4,099). Removing a backend changes 45 of 3,690 surviving entries (1.22%; worst
1.83% in the check) versus ~90% for mod-N: Maglev trades exact minimal disruption for perfect
balance and a flat array lookup. It is load-blind (34 s p99 in section 7): use it where
*consistency across balancers* matters and put a load-aware L7 tier behind it.

With $N$ backends and $V$ virtual nodes per backend:

| Scheme | Lookup | Balance | Keys moved on change | Use |
|---|---|---|---|---|
| mod-N | O(1) | perfect | ~all | never for stateful backends |
| ring + vnodes | O(log NV) | std/mean ≈ $1/\sqrt{V}$ per backend: ~10% with 100 vnodes | minimal | caches, partitioned stores |
| rendezvous (HRW) | O(N) | good | minimal | small N, weights |
| jump hash | O(log N) | perfect | minimal, but only append/remove-last | numbered shards |
| Maglev | O(1) | ±1 entry | small, not minimal | L4 packet forwarding |
| bounded loads | O(log NV) + walk | ≤ ⌈(1+ε)·avg⌉ | minimal + overflow | caching tiers with hot keys |

(Why $1/\sqrt{V}$: a backend's share is the sum of $V$ random arcs of the circle. The mean of such a sum
grows like $V$ but its spread only like $\sqrt{V}$, because long and short arcs partly cancel.)

## 10. Health checks, outlier ejection, draining and slow start

**Active checks** probe `/healthz`; down after $k$ failures, up after $j$ successes, so detection
takes interval × $k$ (5 s × 3 = 15 s of errors). **Passive checks (outlier detection)** watch real
traffic: eject after, e.g., 5 consecutive 5xx or an error rate far above peers, for a growing
ejection time, never ejecting more than a set fraction of the fleet.

**Shallow vs deep.** A *deep* check ("I can query the database") fails on **every** instance at
once when the database blips, and the balancer removes the whole fleet: a dependency's partial
outage becomes your total outage. Check what the instance controls; handle dependencies with
timeouts, fallbacks and circuit breakers ([`../reliability/`](../reliability/)). And **fail
open**: when most backends look unhealthy, the check is the likelier liar (AWS load balancers
route to all targets when all are unhealthy; Envoy has a "panic threshold").

**The least-connections black hole.** A backend that fails *fast* (returns 500 in 1 ms because
its disk is full) has the fewest outstanding requests, so least-outstanding and P2C send it
*more* traffic. Combine load-aware balancing with error-aware outlier ejection (Finagle calls
it failure accrual: mark a host dead after consecutive failures).

**Draining**: stop new requests to a departing backend and let in-flight ones finish (30–300 s);
HTTP/2 `GOAWAY` moves clients to a new connection; WebSocket servers close gradually with jittered
reconnects (section 14). **Slow start**: a new instance has cold caches and zero in-flight
requests, so least-outstanding floods it; ramp its weight over 30–60 s (AWS ALB and Envoy support
this).

```mermaid
stateDiagram-v2
    [*] --> Warming: registered
    Warming --> Healthy: ramp complete
    Healthy --> Ejected: active check fails k times or outlier detected
    Ejected --> Probation: ejection time elapsed
    Probation --> Healthy: j successful checks
    Probation --> Ejected: fails again, longer ejection
    Healthy --> Draining: deploy or scale-in
    Draining --> [*]: in-flight done or timeout
```

## 11. Global traffic: DNS-based GSLB, anycast and failover

**The problem.** Users are everywhere; you have a few regions and many edge sites. Send each user
to a nearby, healthy site, and move them when a site fails.

**DNS-based global server load balancing (GSLB).** Your authoritative DNS answers with the IP of
the best region for the *resolver* asking (by geography, measured latency, health and capacity).
Coarse-grained (per resolver, per TTL), and the resolver is not always near the user (public
resolvers; the EDNS Client Subnet extension passes a truncated client subnet to fix this, at a
privacy and cache-efficiency cost). Failover takes TTL plus the long tail of clients that cache
longer.

**Anycast.** Announce the *same* IP prefix via BGP from every site; Internet routing delivers each
packet to the "closest" site in BGP terms (fewest AS hops and local policy, not necessarily
lowest latency). Strengths: no DNS lag, failover by withdrawing the route (BGP converges in
seconds to minutes), and a DDoS is automatically split across all sites. It is the standard for
DNS (root servers, public resolvers) and CDNs. TCP over anycast works because routes are stable
for the lifetime of most connections; a route change mid-connection lands packets at a site that
has no state for the flow, so long-lived connections need graceful handling, and within a site
ECMP + consistent hashing (Maglev) keeps each flow on one machine.

| | DNS GSLB | Anycast | Client-side selection |
|---|---|---|---|
| Granularity | resolver × TTL | network path | each client |
| Failover speed | TTL + tail (minutes) | BGP convergence (seconds to minutes) | immediate (client retries another region) |
| Load awareness | yes (authoritative decides) | no (routing decides) | if the client is told |
| Best for | choosing a region | edge/PoP entry, DNS, DDoS absorption | mobile apps, SDKs, internal RPC |

**Edge to origin.** The PoP that terminated the user's TLS 20 ms away forwards to the origin over
pre-warmed connections: the user pays handshake RTTs to the edge, not to the origin.

**Locality inside a region: zone-aware routing.** A balancer that spreads evenly over three
availability zones sends two thirds of calls across zones: ~1 ms instead of ~0.2 ms per hop
([`../estimation/`](../estimation/) latency table) and, on AWS, data-transfer charges of
\$0.01/GB in each direction between zones. A chatty internal service moving 1 PB/month across
zones pays ~\$20,000/month for the privilege. Zone-aware (locality-weighted) routing (Envoy's
zone-aware routing, Kubernetes topology-aware routing) prefers same-zone backends and spills over
only when the local zone lacks healthy capacity, which requires capacity per zone to track demand
per zone. The trap: a zone that loses half its backends but keeps its share of clients overloads
unless spillover kicks in on load, not just on health.

## 12. CDNs: edge caching, cache keys, TTLs, invalidation and the origin shield

**The problem.** Your origin is in one or two regions; users are 100+ ms away and millions of them
request the same images, scripts and video segments. Serve repeated bytes from near the user and
keep the origin's load bounded.

**The mechanism.**

- **Pull** (fetch on miss, cache per `Cache-Control`: `max-age` for browsers, `s-maxage` for
  shared caches) vs **push** (pre-populate edges: Netflix fills its appliances off-peak,
  section 17). Push wins when catalog and demand are predictable and objects are huge.
- **Cache key**: scheme + host + path + query by default. Normalize it (strip tracking
  parameters); `Vary: Cookie` or `Vary: User-Agent` can destroy the hit ratio.
- **Freshness**: TTLs, revalidation (`ETag` → `304`), purge by URL or tag,
  `stale-while-revalidate`, `stale-if-error`. The best invalidation is none: **version the URL**
  (`app.3f9a1c.js`, cached a year as `immutable`) and give only the HTML a short TTL.
- **Origin shield** (tiered cache): PoPs fill from a mid-tier cache, not the origin.
  **Request collapsing**: concurrent misses become one origin fetch ([`../caching/`](../caching/)).
- Also at the edge: TLS termination, signed URLs, WAF and DDoS absorption, and warm connections
  to the origin for uncacheable APIs.

**The numbers.** $P$ PoPs split object $o$'s rate $\lambda_o$. Roll a $P$-sided die for every request
to choose its PoP: what each PoP receives is again a Poisson stream, only slower, at rate
$\lambda_o / P$. So each PoP is a TTL cache with the formula of section 2, and the origin sees the
misses of all of them:

```math
\text{origin rate} = \sum_o P \cdot \frac{\lambda_o / P}{1 + \lambda_o T / P} = \sum_o \frac{\lambda_o}{1 + \lambda_o T / P}
```

More PoPs, less traffic per cache, lower hit ratio, more origin load. With a shield the origin
sees at most one fetch per object per TTL whatever $P$ is (the check: at most 10 fetches per
object in 300 s at TTL 30 s, vs 197 without a shield). The shield's input is not Poisson (a PoP
miss is followed by $T$ seconds of hits), so the formula does not apply there and the last column is
simulated (`simulate_cdn`). From `./run networking/cdn`, 500 req/s, 20,000 Zipf(0.9) objects (the
$k$-th most popular gets a share proportional to $1/k^{0.9}$), TTL 60 s:

| PoPs | edge hit ratio | origin req/s (formula) | (simulated) | with shield (simulated) |
|---|---|---|---|---|
| 1 | 75.5% | 122.3 | 122.0 | 122.0 |
| 10 | 49.0% | 255.0 | 254.8 | 120.0 |
| 100 | 26.2% | 368.9 | 370.1 | 122.7 |

![CDN origin load](images/cdn_origin.svg)

**What to look at:** left, origin load versus TTL. Without a shield, 100 PoPs (red) send the
origin 3x more than one PoP (green) at TTL 60 s (369 vs 122 req/s); the black markers (10 and 100
PoPs *with* a shield, simulated) sit on the single-PoP curve: **a shield makes a global CDN look
like one cache to the origin**. Right, edge hit ratio falls from 76% (1 PoP) to 26% (100) and 14%
(500) at TTL 60 s: hit-ratio quotes mean nothing without catalog, TTL and traffic per PoP.
Origin load is $(1-h) \cdot R$, so 90% → 99% cuts origin traffic **10x**, while 50% → 59% barely
matters. Real caches are also size-limited (eviction policies: [`../caching/`](../caching/)), and
the byte hit ratio, which egress bills follow, can differ widely from the request hit ratio.

**When not to use a CDN cache:** per-user responses (you still gain edge TLS termination), data
needing read-your-writes, and long tails with few requests per TTL (near-zero hit ratio).

## 13. Real-time communication: polling, long polling, SSE, WebSockets, webhooks

**The problem.** HTTP is client-initiated; chat, notifications, collaborative editing and LLM
token streams need the server to send when something happens.

| Option | How | Pros | Cons | Use when |
|---|---|---|---|---|
| Short polling | ask every $t$ s | stateless, cacheable | latency ≤ $t$, mostly empty replies | rare updates |
| Long polling | server holds the request until data or ~30 s timeout | works everywhere | one held request per client | fallback |
| SSE | one long `text/event-stream` response, server → client; auto-reconnect with `Last-Event-ID` | plain HTTP, resumable | one direction | feeds, LLM token streams |
| WebSocket | `Upgrade` → `101`, then full-duplex frames (RFC 6455; over HTTP/2: RFC 8441) | bidirectional, low overhead | stateful tier; idle proxies need pings | chat, games, editors, presence |
| Webhook | your server POSTs to a customer URL | no held connections | receiver must be reachable and idempotent ([`../api_design/`](../api_design/)) | events to third parties |
| Mobile push (APNs/FCM) | OS vendor's connection wakes the app | works when app is closed | best effort, small payloads | offline users |

**Polling math.** 10 M clients polling every 5 s = 2 M requests/s, almost all empty; the same
clients on WebSockets cost 10 M idle connections (memory) and CPU only for real messages.

**A connection is not a delivery guarantee.** Messages sent during a reconnect are lost unless
the client resumes with "last seen = 1041" and the server replays from a durable store. Persist
first, fan out second; the pub/sub layer can then be best-effort ([`../messaging/`](../messaging/)).

## 14. Scaling WebSockets: connection servers, pub/sub fan-out, reconnect storms

Chat, presence, notification and multiplayer back ends share one architecture: stateless services
own logic and persistence; **connection servers** (gateways) only hold sockets; a **pub/sub**
layer routes each message to the connection servers hosting its recipients.

```mermaid
flowchart LR
    C1["Client A"] --> LB["L4 load balancer<br/>long-lived TCP"]
    C2["Client B"] --> LB
    LB --> G1["Connection server 1<br/>sockets + sessions"]
    LB --> G2["Connection server 2"]
    G1 -->|"send message"| API["Chat service<br/>stateless"]
    API -->|"1. persist"| DB[("Message store")]
    API -->|"2. publish channel 42"| PS["Pub/sub<br/>topic per channel"]
    PS -->|"only servers subscribed to 42"| G1
    PS --> G2
    G1 -.->|"subscribe on first local member"| PS
    G2 -.-> PS
    API --> PR["Presence service"]
```

`Cluster::publish` in `ws_fanout.hpp`: one copy per *subscribed* server, then one write per local
member. The check churns connections through 3,000 publishes and verifies exactly-once delivery to
every online member and copies == distinct servers hosting online members.

```cpp
        for (const int server : broadcast ? every_server_ : subscribers_[channel]) {
            ++broker_msgs;
            for (const std::string& user : local_[{server, channel}]) {
                ++socket_writes;
                delivered.push_back(user);
            }
        }
```

**Capacity.** A connection server is bound by memory per connection (kernel buffers, TLS and
session state), file descriptors, outbound-message CPU and handshake rate. With `ConnServerSpec`'s
assumptions (64 GB box, half for connections, 32 KB per connection, 1 M fds, 200 k frames/s, 70%
target, N+2; **replace each with a load-test number**), memory allows
$64 \cdot 2^{20} \cdot 0.5 / 32 = 1{,}048{,}576$ connections (64 GB is $64 \cdot 2^{20}$ KB) and the
file descriptors allow $10^6$, so the descriptors are the tighter limit. At 70% a box holds
$10^6 \times 0.7 = 700$ k connections, and `./run networking/ws_fanout` prints:

| concurrent users | messages delivered per user/s | boxes by connections | boxes by fan-out | servers (N+2) |
|---|---|---|---|---|
| 1 M | 0.1 | 1.4 | 0.7 | 4 |
| 10 M | 0.1 | 14.3 | 7.1 | 17 |
| 10 M | 1.0 | 14.3 | 71.4 | 74 |
| 100 M | 0.5 | 142.9 | 357.1 | 360 |

For calibration, WhatsApp wrote in 2012 of over 2 million concurrent connections on one
FreeBSD/Erlang server: per-connection memory can go far below 32 KB when you own the stack.

**Fan-out cost.** A channel has $g$ members, each online with probability $p$ on a random one of $S$
servers. One member misses a given server with probability $1 - p/S$, and all $g$ miss it with
probability $(1 - p/S)^g$; otherwise that server gets a copy. Added up over the $S$ servers, the
average is exactly

```math
E[\text{copies}] = S \left(1 - \left(1 - \frac{p}{S}\right)^{g}\right) \approx \min(p\,g,\; S)
```

The simple form on the right is roughest at $pg = S$, where the truth is only 63% of $S$. With
$S$ = 200 and $p$ = 0.6, simulated vs formula: group of 2 → 1.2 vs 1.2 copies; 10 → 5.9 vs 5.9;
100 → 51.6 vs 51.9; 1,000 → 190.0 vs 190.1. Broadcast always costs 200.

![WebSocket servers and fan-out](images/ws_servers.svg)

**What to look at:** left, servers needed versus concurrent users: at 0.1 messages per user per
second the connections alone decide (green on the dotted line); at 0.5 and 2.0 it is fan-out-bound
and needs 2.5x and 10x more servers. **Size on delivered messages once users are chatty**
(typing indicators and presence multiply them). Right, pub/sub copies per message: for DMs and
small groups topic routing sends 1–6 copies where broadcast sends 50 or 500. Broadcast load
grows with messages × servers, quadratically as you scale out: the first thing to die at 10x.

**Huge channels** (1 M viewers of a live event) hit every server anyway: batch per server every
few hundred ms, relay through a fan-out tree, rate-limit per channel, and degrade (no typing
indicators, approximate member counts from [`../probabilistic/`](../probabilistic/)).
**Presence** multiplies fan-out by friends per status change: coalesce, send only for contacts on
screen, and use heartbeats (~30–60 s) rather than TCP close (mobile clients vanish silently).

**Reconnect storms.** When a connection server dies or is deployed, all its clients reconnect and
TLS handshakes become the bottleneck (section 4). `reconnect_storm`: 50,000 clients, a fleet that
completes 5,000 handshakes/s, so the ideal recovery is 10 s:

| retry policy | peak attempts/s | total attempts | everyone back | median client back |
|---|---|---|---|---|
| wait 1 s, then retry (lockstep) | 500,000 | 2,525,000 | 109.0 s | 55.1 s |
| exponential backoff + full jitter | 72,510 | 161,694 | 59.8 s | 5.1 s |

(Lockstep attempts: 100 waves, each 500 clients smaller than the one before, so the total is
500 × (100 + 99 + ... + 1) = 500 × 5,050 = 2,525,000.)

![Reconnect storm](images/reconnect_storm.svg)

**What to look at:** the red spikes are lockstep retries. All waiting clients arrive in the same 100
ms, 500 are accepted, the rest are refused, wait 1 s and come back together: one wave every 1.1 s,
with 1 s of idle capacity in between. Effective capacity collapses 11x (500 per 1.1 s = 455/s
instead of 5,000/s), recovery takes 109 s instead of 10, and 2.5 M refused handshakes burn CPU. With
full jitter (blue) the median client is back in 5.1 s with 16x fewer attempts; the 59.8 s tail is
the 60 s backoff cap (a server "retry after" hint shortens it). Rules: drain servers gradually on
deploys, make reconnects cheap (resume token + last sequence number), keep handshake headroom,
jitter every retry ([`../reliability/`](../reliability/)). **Sticky sessions** are a crutch: prefer
reconnects that can land anywhere and resume from durable state.

## 15. Real-time media: WebRTC, SFUs, simulcast and jitter buffers

**The problem.** A video call is not a chat over WebSockets. Every participant produces 0.15–2.5
Mb/s continuously, a packet that arrives after its playout time is as useless as a lost one
(ITU-T G.114 treats up to ~150 ms one way as acceptable for conversation), and the path jitters,
changes capacity and hides peers behind NATs. Real-time media trades completeness for
timeliness: RTP over UDP (encrypted as SRTP), few retransmissions (a NACK only when the RTT
leaves time), concealment of what is missing, and quality that adapts per receiver.
`rtc.hpp` models the parts that decide the architecture.

**Connectivity: ICE, STUN, TURN.** Peers exchange session descriptions (SDP offer/answer) over
*your* signalling channel (usually the WebSocket tier of section 14), then gather candidate
addresses: host (local), server-reflexive (a STUN server reports your public address and port)
and relayed (a TURN server allocates an address that forwards everything). ICE (RFC 8445)
probes candidate pairs and keeps the best that works; when both sides sit behind NATs or
firewalls that block it, media goes through TURN (RFC 8656), over UDP or, as a last resort, TCP or
TLS on port 443. TURN relays every byte: public measurements from 2016–2017 put relayed
sessions around 20% for peer-to-peer calls and far lower when one side is an SFU on a public IP,
and enterprise networks relay more; measure your own. In an SFU call a relayed participant's
TURN server carries its upload **and** the $n-1$ streams it downloads: $(1 + (n-1)) \times b$
per relayed participant, not "up + down" (half the truth at 4 people, 1/15 at 30). Whether that
is *extra* egress depends on where the relay runs, and `turn_cost_per_month` prices both
(`Relay::third_party`, `Relay::colocated`; the check derives each from the flows with a relay
inserted):

- **Third-party TURN, billed per relayed GB** (gross): the whole $(1 + (n-1))b$. At 1 M
  meeting-minutes a day, 4 participants and 1 Mb/s that is \$9,000/month at 5% relayed and
  \$36,000 at 20% (at an assumed \$0.05/GB).
- **TURN co-located with the SFU** (same host or zone): the relay↔SFU legs are internal, and the
  relay→client leg replaces the $(n-1)b$ downlink the SFU egresses anyway, so extra internet
  egress ≈ 0; you pay relay capacity (CPU, ports, sockets) and internal transfer instead.
- **Peer-to-peer 1:1 calls** have no SFU downlink to replace: each relayed participant adds
  $2b$ of egress wherever the relay runs (\$9,000/month at 20% relayed for the same 1 M
  meeting-minutes a day).

**Topologies: who sends what to whom.** With $n$ participants each sending $b$:

| Topology | Client up | Client down | Server | Use when |
|---|---|---|---|---|
| Mesh (peer-to-peer) | $(n-1)b$ | $(n-1)b$ | none (TURN aside) | 1:1 calls, maybe 3–4 people |
| SFU (selective forwarding unit) | $b$ (or all simulcast layers) | $(n-1) \times$ chosen layer | forwards, no decoding: egress $n(n-1) \times$ layer | the default for group calls |
| MCU (multipoint control unit) | $b$ | one composite | decodes $n$, encodes $n$ mixes: CPU-bound | legacy room systems, telephony bridges, very weak clients |

`topology_load` gives these by formula and `flows` by enumerating every stream; the check
compares them on 200 random calls. At 1.5 Mb/s (720p) and $n$ = 10, a mesh client must *upload*
13.5 Mb/s, more than many home uplinks; through an SFU it uploads 1.5 and the SFU sends out
135 Mb/s. At $n$ = 50 that egress is $50 \times 49 \times 1.5$ = 3.7 Gb/s for one meeting, which is
why no SFU forwards every camera at full quality: it forwards one or two active speakers at the
high layer and thumbnails at the low one (1.5 + 24 × 0.15 = 5.1 Mb/s per receiver for a 25-tile
grid, 255 Mb/s for the meeting), and stops forwarding video nobody is looking at.

![Mesh vs SFU vs MCU bandwidth](images/rtc_topologies.svg)

**What to look at:** left, a mesh client's uplink (red) crosses a 10 Mb/s home uplink at 8
participants, while through an SFU it stays flat (1.5 Mb/s, or 2.15 Mb/s with three simulcast
layers) and only the downlink grows. With simulcast and 180p tiles the downlink for 50 people is
7.3 Mb/s instead of 73.5. Right, the server's side: SFU egress grows as $n(n-1)$ (3.7 Gb/s at 50
people, 368 Mb/s with 180p tiles), an MCU sends only $n$ streams but decodes and re-encodes
$2n$ (dotted), which is why MCUs are CPU-bound and SFUs network-bound.

**Simulcast and SVC.** Receivers differ: a laptop on fibre and a phone on 3G watch the same
speaker. With **simulcast** the sender encodes the same camera three times (a typical ladder:
180p ≈ 150 kb/s, 360p ≈ 500 kb/s, 720p ≈ 1.5 Mb/s; implementations differ) and the SFU forwards
to each receiver the best layer that fits its estimated bandwidth (`best_layer`). Try it with 2,000
receivers whose downlinks are lognormal with median 1.2 Mb/s and $\sigma = 1$
(`simulcast_experiment`): the *logarithm* of the downlink is normally distributed, so half the
receivers are below 1.2 Mb/s and two thirds lie within a factor $e \approx 2.7$ of it. A share of
$\Phi(\ln(1.5/1.2)) = \Phi(0.22)$ = 59% should be below the 1.5 Mb/s of 720p ($\Phi$ is the normal
distribution function); this sample has 57.6%:

| SFU policy | Sender uploads | Smooth video per receiver | Receivers overloaded |
|---|---|---|---|
| simulcast, best layer per receiver | 2,150 kb/s | 853 kb/s | 1.8% (below 150 kb/s) |
| no simulcast, forward 720p to all | 1,500 kb/s | 635 kb/s | **57.6%** |
| no simulcast, encode for the slowest | 150 kb/s | 147 kb/s | 1.8% |

Simulcast costs the sender 43% more uplink and buys everyone the best quality they can carry.
**SVC** (scalable video coding: one stream with temporal and spatial layers, supported in WebRTC
for VP9 and AV1) gets the same per-receiver choice from one encode: the SFU drops the layers a
receiver can't take, with less uplink than simulcast but more codec complexity.

**Cascaded SFUs.** A meeting with 20 people in Europe and 5 each in the US and Asia on one
central SFU in Europe sends every remote upload and every stream a remote participant receives
across an ocean: 10 remote people × (1 up + 29 down) × 1.5 Mb/s = 450 Mb/s of inter-region traffic
(`cascade_cross_region`). With one SFU per region, each participant connects to the nearest SFU
(shorter RTT, fewer losses) and each stream crosses once per *remote region*: 30 streams × 2
regions × 1.5 Mb/s = 90 Mb/s, 5× less, and the intercontinental hop is between data centers on
good links. The cost is a mesh of SFUs per meeting to keep in sync (Jitsi's "Octo" is one public
implementation).

```mermaid
flowchart LR
    A["Alice, Paris<br/>3 simulcast layers up"] --> EU["SFU Frankfurt"]
    B["Bob, Berlin"] --> EU
    C["Carol, New York"] --> US["SFU Virginia"]
    D["Dave, Boston"] --> US
    EU -->|"each stream once per remote region"| US
    US --> EU
    EU -->|"best layer per receiver"| B
    US -->|"720p speaker, 180p tiles"| D
    S["Signalling over WebSockets<br/>SDP, ICE candidates"] -.-> A
    S -.-> C
    T["TURN relay<br/>UDP, or TLS on 443"] -.->|"only if direct UDP fails"| C
```

**The jitter buffer.** Packets leave every 20 ms but arrive with varying delay; the receiver holds
them for a playout delay $D$ so that late ones still play in order. A packet whose extra delay
exceeds $D$ is late: audio conceals it (stretches or interpolates), video freezes. For exponentially
distributed jitter with mean $m$, $P(\text{late}) = e^{-D/m}$: with a mean of 10 ms and a buffer of
30 ms, $e^{-3}$ = 5% (the check: within 5.3% of the formula at $D$ = 10, 20, 30 ms). On a trace
whose jitter mean jumps from 5 ms to 25 ms and back (Wi-Fi contention), from `./run networking/rtc`:

| Playout delay | 10 ms fixed | 30 ms fixed | 60 ms fixed | 100 ms fixed | adaptive (p95 of the last 5 s) |
|---|---|---|---|---|---|
| Packets late | 31.7% | 10.1% | 2.9% | 0.6% | 5.6% at **36 ms** mean |

A fixed buffer needs 44 ms for the adaptive buffer's 5.6% (the check): adapting spends delay
only during the noisy period. WebRTC's audio jitter buffer (NetEQ) does a refined version,
changing the delay by stretching or compressing audio.

**Loss recovery: protect, repair, refresh.** Concealment hides a lost 20 ms audio frame; it
cannot hide a lost video packet, because later frames are predicted from it. WebRTC combines
five tools, chosen by what the RTT leaves time for:

| Tool | How it works | Costs | Use when |
|---|---|---|---|
| **Opus in-band FEC** (RFC 6716) | each audio packet also carries a low-bitrate copy of the *previous* frame; a single lost packet is rebuilt from the next one | a few kb/s and a lower-quality frame; useless against burst loss | audio by default (negotiated as `useinbandfec=1`); the encoder spends bits on it only when loss is reported |
| **RED** (RFC 2198) | each packet repeats the last one or two encoded frames in full | ~2–3× the audio bitrate (audio is small) | lossy links, survives bursts of 1–2 packets |
| **NACK + RTX** (RFC 4585, RFC 4588) | the receiver NACKs a missing sequence number; the sender retransmits on a separate RTX stream so stats stay clean | one RTT per repair, so only if RTT + repair still fits the playout delay (tens of ms) | video on short-RTT paths; the SFU can answer NACKs from its own packet cache |
| **FEC for video** (ULPFEC, FlexFEC) | XOR parity packets over groups of media packets | a constant overhead, tens of percent when protection is high | long RTT where NACK is too slow |
| **PLI / FIR** (RFC 4585, RFC 5104) | when a frame can't be repaired, ask the sender for a new keyframe | a keyframe is several times a delta frame: a bitrate spike for every receiver of that layer | last resort; an SFU must rate-limit and coalesce PLIs from many receivers |

The SFU repairs best: it retransmits from its cache over the receiver's short leg and coalesces
PLIs per layer instead of forwarding hundreds (a keyframe storm).

**Congestion control: back off on delay, not on loss.** A bottleneck with a deep buffer (a home
router holding a second of traffic) is fatal for calls if the sender only reacts to loss: it
fills the buffer before it ever sees a drop. Google Congestion Control (GCC, described in
draft-ietf-rmcat-gcc) watches the *growth* of queueing delay instead: when the delay gradient
crosses a threshold it sets the rate to 0.85 × the received rate; otherwise it increases by up
to 8% per second (multiplicatively far from the last known capacity, additively near it); a
separate loss-based estimate caps it when loss is heavy. `cc_sim` puts a GCC-like controller and
a loss-based AIMD controller (additive increase, multiplicative decrease: add 200 kb/s every second,
halve on loss) on a 2 Mb/s link that drops to 0.8 Mb/s at 20 s and rises to 2.5 Mb/s at 40 s:

| Controller | Utilization | Queueing delay p50 | p95 | worst |
|---|---|---|---|---|
| delay-based (GCC-like) | 79% | 0 ms | 1 ms | 63 ms (the capacity drop) |
| loss-based AIMD | 93% | 638 ms | **2,448 ms** | 2,500 ms (buffer full) |

![Jitter buffer and congestion control](images/rtc_media.svg)

**What to look at:** left, the fixed-buffer trade-off curve (after the first 20 ms, each extra
20 ms of playout delay cuts late packets 2.1–2.4× on this trace) with the adaptive buffer below it.
Middle, the loss-based sender (red) overshoots capacity until the buffer overflows, halves, and
repeats; the delay-based sender (green) hugs capacity from below, drops within one step when
capacity falls at 20 s, and climbs slowly after 40 s: much of its lost utilization is that
15-second ramp at 8%/s from 0.8 to 2.5 Mb/s ($0.8 \times 1.08^t = 2.5$ gives
$t = \ln(2.5/0.8)/\ln 1.08 = 14.8$ s; our toy has only the multiplicative increase). Right, the
price of the loss-based sender's extra 14 points of utilization: seconds of queueing delay, far
beyond the 150 ms conversation threshold. Interactive media gives up a little throughput to keep the
queue empty.

**What libwebrtc runs today.** The 2016 draft mainly describes a *receiver-side* estimator that
reports a rate in **REMB** messages; that design is legacy. Current libwebrtc does **send-side
estimation**: each RTP packet carries a transport-wide sequence number (`transport-cc`), the
receiver only reports arrival times (TWCC feedback; RFC 8888 is the standardized equivalent), and
the sender fits a **trendline** to the accumulated delay variation (linear regression: the straight
line with the smallest squared misses; its slope says whether the queue grows). This replaces the
draft's Kalman filter (a running estimate that each new measurement corrects). The sender then takes
the lower of the delay- and loss-based estimates, and probes with padding bursts to find capacity
faster. In an SFU each receiver leg has its own send-side
estimate (the `budget_kbps` that `best_layer` uses), so a slow receiver gets a lower layer
instead of throttling the publisher.

**When not to use WebRTC:** one-to-many broadcast to thousands of viewers with a few seconds of
acceptable delay (segment-based HLS/DASH through a CDN, section 12, is far cheaper), recorded
content, and data that must arrive complete (use a reliable channel). Interview designs that use
this section: [`../interviews/32-video-conferencing.md`](../interviews/32-video-conferencing.md)
(the whole media path) and [`../interviews/06-chat-system.md`](../interviews/06-chat-system.md)
(signalling over the same connection tier).

## 16. RPC styles and service discovery

**REST vs gRPC vs GraphQL** (full treatment in [`../api_design/`](../api_design/)): REST/JSON is
universal and cacheable, the default at public edges; gRPC (Protobuf over HTTP/2) gives typed
contracts, streaming and deadlines between services, but needs per-request balancing (section 6);
GraphQL lets UIs fetch nested data in one round trip, at the cost of hard caching and query-cost
control.

**Service discovery: how does a client find healthy instances?**

| Pattern | How | Pros | Cons |
|---|---|---|---|
| DNS | name → instance IPs or a VIP | universal | TTL lag, no load info |
| Server-side LB | clients call one VIP | dumb clients | extra hop, shared failure domain |
| Client-side LB | clients read a registry (ZooKeeper, etcd, Consul) and balance (P2C) | no hop, per-request load awareness | a library per language, many connections (subsetting) |
| Sidecar / mesh | a local proxy (Envoy) per instance, endpoints pushed by a control plane | uniform mTLS, retries, metrics | two hops per call, CPU per pod, complex control plane |

The registry is a small strongly consistent store whose entries expire with their owner's
session or lease ([`../consensus/`](../consensus/)); clients must keep working on a stale list
when it is down (static stability).

## 17. Case studies

### Google Maglev: software L4 load balancing on commodity servers

- **Context:** Google's front-end traffic enters through Maglev, a distributed software L4
  balancer on ordinary Linux servers; the paper reports it serving Google since 2008.
- **Problem:** Hardware balancers scale up, not out, run as active-passive pairs (half idle) and
  are slow to change.
- **What they did:** Routers spread a VIP's packets over many Maglev machines with ECMP; each picks
  a backend with the Maglev table (section 9, `maglev_table`) plus local connection tracking. The
  two cover different failures: consistent hashing makes a flow's packets land on the same
  backend when they arrive at a *different* Maglev (all machines compute the same table), and
  each machine's connection table keeps existing flows on their backend when the *backend set*
  changes. Together a flow keeps its backend nearly always, but not when both happen at once (a
  flow moves to another Maglev, which has no entry for it, while the table has also changed), a
  rare case the paper discusses. Packet processing bypasses the kernel.
- **Trade-off / what it cost:** Slightly more than minimal disruption, in exchange for balance and
  O(1) lookup; load-blind, so load-aware choices live in the L7 tier behind it.
- **Lesson for your interviews:** "At L4 every balancer must agree where a flow goes: consistent
  hashing + connection tracking. I balance *requests* by load one tier later."
- **Source:** Eisenbud et al., *Maglev: A Fast and Reliable Software Network Load Balancer*,
  USENIX NSDI 2016.

### Cloudflare: anycast at the edge, a load balancer on every server

- **Context:** Cloudflare announces the same IP prefixes from data centers in hundreds of cities
  (section 11) and runs every service on every server.
- **Problem:** Reach a nearby location, absorb volumetric DDoS, and balance inside a location
  without dedicated balancer hardware.
- **What they did:** BGP anycast spreads users and attacks over all locations. Inside one, Unimog,
  an XDP-based L4 balancer on every server, forwards packets via a consistent hash table whose
  weights a control plane adjusts from measured load, keeping existing connections intact when
  the table changes.
- **Trade-off / what it cost:** BGP routes by policy, not latency, so some users land farther away;
  connection persistence across table changes adds forwarding complexity.
- **Lesson for your interviews:** "Anycast gets users to a nearby edge and dilutes DDoS; a
  consistent-hash L4 layer keeps flows stable while weights follow load."
- **Source:** Cloudflare blog, *Unimog: Cloudflare's edge load balancer*, 2020.

### Netflix Open Connect: a push CDN inside ISP networks

- **Context:** Video is the bulk of Netflix's traffic; Open Connect is its own CDN of Open Connect
  Appliances (OCAs) inside ISP networks and at internet exchange points.
- **Problem:** Serving a huge catalog at evening peak through third-party CDNs or ISP transit links
  is costly and leaves quality outside Netflix's control.
- **What they did:** A **push** CDN (section 12): OCAs are filled off-peak with the content
  predicted to be popular locally; a control plane in AWS steers each client to healthy, nearby
  OCAs holding the file (section 11), and the client streams directly from them.
- **Trade-off / what it cost:** Own hardware and ISP partnerships; prediction misses need
  fallbacks; it fits a catalog known in advance, not user-generated long tails.
- **Lesson for your interviews:** "For predictable heavy content I push to the edge off-peak and
  steer clients to a replica that has the file."
- **Source:** Netflix, *Open Connect Overview* (openconnect.netflix.com); Netflix Tech Blog.

### Discord: fan-out to millions of WebSocket sessions with Elixir

- **Context:** Discord's gateway keeps a WebSocket per connected client; in 2017 it described
  scaling Elixir to 5 million concurrent users.
- **Problem:** Each guild message must reach every connected member's session; for big guilds one
  guild process sending to tens of thousands of sessions on other nodes was the bottleneck.
- **What they did:** Guilds and sessions are Erlang/Elixir processes; their Manifold library
  groups a fan-out by destination node (one message per node, then local delivery): the "one copy
  per server, then local writes" rule of `Cluster::publish` (section 14).
- **Trade-off / what it cost:** Stateful processes pinned to nodes: losing a node means mass
  reconnects, and the largest guilds stay expensive.
- **Lesson for your interviews:** "Fan-out cost is copies per server plus local writes; batch per
  destination server, never per recipient across the network."
- **Source:** Discord blog, *How Discord Scaled Elixir to 5,000,000 Concurrent Users*, 2017.

### Discord voice: a homegrown SFU for millions of concurrent callers

- **Context:** Discord's voice and video channels; in 2018 it reported serving more than 2.6
  million concurrent voice users, with more than 220 Gb/s of egress and 120 million packets per
  second.
- **Problem:** Group voice at that scale cannot be peer-to-peer (each client would upload one
  stream per listener, section 15), and with a media server in every call, packets forwarded per
  server decide the bill.
- **What they did:** Each voice server has a signalling component and a **selective forwarding
  unit** written in C++ (section 15, `Topology::sfu` in `topology_load`): clients upload once, the SFU
  forwards to everyone else in the channel, drops packets of moderated users, bridges browser
  and native clients, and processes RTCP feedback to tell senders how much bandwidth is
  available for video. They used the WebRTC native library on clients but replaced the
  ~10 KB SDP exchange with about 1 KB of channel-join information.
- **Trade-off / what it cost:** owning a media server and a custom signalling protocol, in
  exchange for performance, cost and control (the post describes the SFU as tailored to their use
  case for maximum performance and lowest cost); group size still drives SFU egress as $n(n-1)$.
- **Lesson for your interviews:** "Group calls go through an SFU: one upload per person, egress
  that grows as n(n-1) unless I forward only what is visible, and congestion feedback from
  receivers back to senders."
- **Source:** Discord blog, *How Discord Handles Two and Half Million Concurrent Voice Users
  using WebRTC*, 2018.

### Slack: channel servers and gateway servers

- **Context:** Slack pushes messages, typing indicators and presence to every connected client.
- **Problem:** Route each event only to connections that care, across regions, with a stateful
  tier that survives node replacement.
- **What they did:** Stateful **channel servers** hold channel state in memory, assigned by
  consistent hashing (section 9); **gateway servers** hold the WebSockets and subscribe to the
  channel servers for their users' channels; presence servers track who is online. A message is
  persisted via the API, then pushed through its channel server to subscribed gateways (section
  14). Earlier, Flannel (an edge cache at the gateway) replaced a huge boot payload with lazily
  loaded workspace metadata.
- **Trade-off / what it cost:** Ring changes must be coordinated; huge channels concentrate load on
  one channel server.
- **Lesson for your interviews:** "Separate connection holding from channel state; gateways
  subscribe per channel, so fan-out goes only where members are connected."
- **Source:** Slack Engineering, *Real-time Messaging*, 2023; *Flannel: An Application-Level Edge
  Cache to Make Slack Scale*, 2017.

### Twitter Finagle (and Linkerd): P2C, peak EWMA and aperture

- **Context:** Finagle, Twitter's open-source JVM RPC library, balances on the client
  (section 16).
- **Problem:** Thousands of clients with stale information must avoid slow instances without
  herding, and without every client connecting to every server.
- **What they did:** Balancers combine **power of two choices** with least outstanding requests or
  **peak EWMA** (section 7, `PeakEWMA`); **aperture** restricts each client to a subset of servers
  (section 8). Linkerd, a proxy that grew out of Finagle, brought them to every language.
- **Trade-off / what it cost:** A library per language and version; aperture must give every
  server a fair share of clients.
- **Lesson for your interviews:** "With many balancers: two random choices on a latency-aware cost,
  never a global minimum, and subset the connections."
- **Source:** Finagle documentation, *Load Balancing*; Linkerd blog, *Beyond Round Robin: Load
  Balancing for Latency*, 2016.

### Facebook, October 4, 2021: the backbone vanished and DNS withdrew itself (postmortem)

- **Context:** Facebook, Instagram and WhatsApp were down worldwide for about six hours.
- **Problem:** During maintenance, a command meant to assess backbone capacity took down all
  backbone connections between data centers; the audit tool meant to block it had a bug.
- **What they did / what happened:** Facebook's DNS servers withdraw their anycast BGP announcements when they
  cannot reach the data centers, a health check meant to steer users away from one sick location
  (sections 10–11). With the backbone gone, *every* location failed the check and withdrew, so
  nobody could resolve Facebook's names. Internal tools depended on the same network; engineers
  needed physical access to data centers, slowed by deliberate security protections.
- **Trade-off / what it cost:** A check that is right for one failing site removed the whole
  service when all sites "failed" together: section 10's deep-health-check trap at global scale.
- **Lesson for your interviews:** "A health check that removes capacity must fail open when it
  would remove everything, and recovery tooling must not depend on the system it recovers."
- **Source:** Santosh Janardhan, *More details about the October 4 outage*, Engineering at Meta,
  October 5, 2021.
- **Full analysis:** [`case_studies/postmortems.md`, incident 15](../case_studies/postmortems.md#15-facebook-backbone-down-dns-withdrawn-doors-locked-2021-10-04): timeline, contributing factors and every fix.

## 18. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Load balancing | "an LB, round robin" | least-request/P2C, gray failures, outlier ejection | the L4 → L7 → client-side split, subsetting, behavior with stale info and partial failure |
| Latency | "use a CDN" | counts RTTs, pools connections, edge TLS | a per-hop, per-region p99 budget; which RTTs are removable and at what cost |
| Failure handling | health checks | shallow vs deep, draining, slow start, fail open | blast radius of edge/DNS config, static stability, out-of-band recovery |
| Real-time | "WebSockets" | connection servers + pub/sub, capacity per box | fan-out cost model, hot channels, reconnect storms, delivery via sequence numbers; for media, SFU egress and TURN relay as cost lines |
| Cost | — | CDN offload, instance counts | egress and hit-ratio math, proxy/sidecar tax, build vs buy for the edge |

- **The question behind the question.** "Design the load balancer" means "how does your system
  behave when one of N things is slow, and when the thing routing traffic is wrong?" Answer with
  the slow-server result (load-blind algorithms turn one 5x slow instance into a 30 s p99) and
  fail-open rules.
- **Egress dominates network cost.** At an assumed \$0.05/GB, 1 PB/month from the origin is
  ~\$50,000/month; a 95% CDN byte hit ratio leaves 50 TB (\~\$2,500) at origin prices, the rest at
  the CDN's (negotiated, usually lower) price. At 95%, each point of hit ratio is 20% of the
  remaining origin egress.
- **The proxy tax compounds.** A 0.25 vCPU sidecar on 4,000 pods is 1,000 vCPUs plus two hops per
  call. Choose where policy lives (library, sidecar, shared proxy tier) by language diversity
  and org maturity, and revisit as the fleet grows.
- **Edge and DNS config is your most dangerous global config**: rare changes, few owners, global
  effect (Facebook 2021). Stage it by region and percentage like code, with a break-glass path
  that does not depend on the production network.
- **How it ages and migrates.** Stateful real-time tiers outgrow their first design at ~10x
  (broadcast pub/sub dies first), so keep the connection tier's protocol and fan-out swappable.
  Move DNS providers, CDNs or LB tiers with weighted steering (1% → 10% → 50% → 100%), per-path
  dashboards, instant rollback, and TTLs lowered days ahead.

## 19. Practical tips, debugging and common interview mistakes

- **Split one request into phases**: `curl -w "dns %{time_namelookup} tcp %{time_connect} tls
  %{time_appconnect} ttfb %{time_starttransfer} total %{time_total}\n" -o /dev/null -s URL`.
  Big `tls − tcp`: handshakes per request (no pooling). Big `ttfb − tls`: the server. Big
  `total − ttfb`: slow start or bandwidth. Then `dig +trace`, `mtr`, `ss -ti` (rtt, cwnd,
  retransmits), `tcpdump`.
- **"p99 doubled after a deploy"**: a client without connection pooling (handshake per call,
  `TIME_WAIT`, port exhaustion), DNS resolved per request, no slow start for new instances, a
  changed LB algorithm, gRPC pinned behind L4, or one gray-failing host (look at per-host p99).
- **"Errors only for some clients"**: stale DNS, a bad PoP or anycast route, or an MTU problem on
  one path (large responses hang, small ones work).
- **Interview mistakes**: an "LB" box without L4/L7, algorithm, or slow-backend behavior;
  "WebSockets" without the connection tier, pub/sub routing, capacity, reconnect storms and
  sequence numbers; "CDN" without cache keys, invalidation and the shield; instant DNS failover;
  "HTTP/2 solved HOL blocking"; deep health checks; ignoring handshake cost in reconnects.

## 20. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. [Senior] What happens when you type a URL and press Enter? Where does the time go?
   <details><summary>Answer</summary>

   DNS (caches, then resolver → root/TLD/authoritative on a miss), TCP handshake (1 RTT), TLS 1.3
   (1 RTT; 1.2: 2), request (1 RTT + server time), extra slow-start rounds for big responses. At
   RTT 100 ms, recursive DNS and 100 KB: 670 ms, of which the server is 30 ms (section 1).

   **Follow-up:** The phone switches from Wi-Fi to LTE halfway through the page load. What happens
   to the open connections? — TCP connections are bound to the 4-tuple, so a new IP kills them: new
   TCP and TLS handshakes (TLS resumption at best) and the in-flight requests retry. QUIC identifies
   a connection by connection IDs, so it can migrate to the new path after a path validation instead
   of starting over.

   </details>

2. [Senior] Round trips to the last byte of a small response: TLS 1.2, TLS 1.3, TLS 0-RTT, QUIC, QUIC
   0-RTT, warm connection?
   <details><summary>Answer</summary>

   4, 3, 2 (TCP still costs 1), 2 (transport + TLS combined), 1, 1. Add one RTT per extra
   slow-start round.

   **Follow-up:** If QUIC 0-RTT is one round trip, why isn't everything using it? — 0-RTT only works
   on resumption (a first visit has no ticket), early data can be replayed so it is limited to
   idempotent requests and needs anti-replay state, UDP is blocked on some networks (clients fall
   back to TCP), and QUIC costs more CPU per byte than kernel TCP.

   </details>

3. [Senior] What is slow start, and why keep critical HTML under ~14 KB?
   <details><summary>Answer</summary>

   `cwnd` starts at 10 segments (RFC 6928) = 14,600 B and doubles per RTT. 14,600 B takes one
   round, 14,601 B two, 1 MB seven: one byte over the initial window costs a full RTT on a new
   connection.

   **Follow-up:** Your API's first response is 40 KB of JSON. How do you get it into one round trip?
   — Compress it (gzip or brotli often shrink JSON several-fold, under the 14.6 KB initial window),
   trim the payload, or serve it over an already-warm connection (an edge with pooled origin
   connections). Some CDNs also raise the server's initial congestion window; that is a tuning knob,
   not a protocol guarantee.

   </details>

4. [Senior] Why is DNS-based failover slow?
   <details><summary>Answer</summary>

   Answers are cached for their TTL by resolvers and clients; some clamp or ignore TTLs, and
   open connections never re-resolve. Expect minutes to hours of tail. Lower TTLs days before a
   planned move; use anycast or load balancers for fast failover.

   **Follow-up:** You need to fail a region over in under a minute. What do you use instead of DNS?
   — An anycast VIP whose route is withdrawn or shifted, a global L7 load balancer in front of the
   regions, or client-side region selection in your SDK with health probes. Keep the DNS answer
   stable and move traffic below it.

   </details>

5. [Senior] Derive the hit ratio of a TTL cache under Poisson requests and apply it to DNS.
   <details><summary>Answer</summary>

   Each miss caches for $T$; $\lambda T$ hits follow on average, so hit $= \lambda T/(1+\lambda T)$,
   misses/s $= \lambda/(1+\lambda T)$. A resolver at 1,000 queries/s with TTL 300 s asks upstream
   ~0.0033 times/s: authoritative load scales with resolvers, not users.

   **Follow-up:** Your authoritative DNS provider is down and a big ISP resolver's cache entry
   expires. What do its users see? — Resolution failures once the TTL runs out, unless the resolver
   implements serve-stale (RFC 8767) and answers with the expired record. Defences: two independent
   authoritative providers, longer TTLs on stable records, and no dependency of recovery tooling on
   your own DNS.

   </details>

6. [Senior] HTTP/1.1 vs HTTP/2 vs HTTP/3: what does each fix and leave?
   <details><summary>Answer</summary>

   1.1: keep-alive but one request at a time per connection (~6 connections per host). 2:
   multiplexed streams and header compression on one TCP connection, but a lost packet stalls
   every stream. 3: QUIC streams are independent, 1-RTT/0-RTT setup, connection migration; costs
   CPU, and UDP is sometimes blocked.

   **Follow-up:** If HTTP/3 is better, why keep HTTP/2 between your own services? — Inside a data
   center loss is near zero, so TCP head-of-line blocking rarely bites; kernel TCP is cheaper in
   CPU, has hardware offloads and mature tooling, and the gRPC ecosystem is built on HTTP/2. The
   internal win is connection reuse, not the protocol version.

   </details>

7. [Staff] Does HTTP/3 make a page load faster under packet loss?
   <details><summary>Answer</summary>

   Individual streams finish sooner (1% loss: p95 stream 166 ms on HTTP/2 vs 124 ms on HTTP/3 in
   our model), but the page's last byte arrives at the same time: it waits for the worst
   retransmission either way. The win is time to useful content and multiplexed-RPC tails.

   **Follow-up:** How would you prove the HTTP/3 win in production? — A/B by protocol (advertise
   HTTP/3 to a random half via Alt-Svc) and compare time to first byte and time to useful content at
   p75–p99, split by network type and country. Expect small median gains and larger tail gains on
   lossy mobile networks, which matches the model.

   </details>

8. [Senior] L4 vs L7 load balancing: when do you need L7?
   <details><summary>Answer</summary>

   L4 forwards flows by 5-tuple, cannot see HTTP, is cheap (Maglev, NLB). L7 terminates TLS,
   routes by path/header, balances per request, retries, enforces timeouts and auth. You need L7
   for per-request balancing of long-lived HTTP/2/gRPC connections and request-level policy.

   **Follow-up:** The L7 proxies themselves need balancing and failover. How? — Put an L4 tier in
   front (ECMP plus a consistent table such as Maglev, or anycast at the edge), keep the proxies
   stateless so any one can serve any request, and drain a proxy (stop new connections, `GOAWAY`)
   before deploying it.

   </details>

9. [Staff] One of ten backends turns 5x slower but passes health checks. What happens under round robin
   and weighted RR, and what fixes it?
   <details><summary>Answer</summary>

   It still gets 1/10 of traffic: ~145 req/s against 40 req/s of capacity ($\rho \approx 3.6$), so its
   queue grows without bound; p99 goes from 96 ms to ~31 s while p50 barely moves. Weights are
   static and do not help (28.5 s). Load-aware algorithms keep p99 at 124–194 ms.

   **Follow-up:** The slow backend is slow only for one endpoint, so its average latency looks fine.
   Now what? — Track latency and errors per host *per route* (or per request class) for outlier
   detection and dashboards, or let the balancer's cost depend on the request type. Fleet-wide
   per-host averages hide a gray failure confined to one code path.

   </details>

10. [Staff] Explain the power of two choices. Why not always pick the least-loaded backend?
    <details><summary>Answer</summary>

    Max load drops from about $\ln n/\ln\ln n$ (random) to $\ln\ln n/\ln 2 + O(1)$: exponentially
    better. "Least loaded" is optimal only with one balancer and fresh data; with stale shared
    information every balancer herds onto the same backend (8.04x the mean at staleness 200 vs
    1.44x for P2C).

    **Follow-up:** Every client is its own balancer: 5,000 of them. Does P2C still work? — Yes, that
    is where it shines: each client sees only its own outstanding counts, and random sampling keeps
    them from herding. Combine it with deterministic subsetting so each client keeps connections to
    only k backends and every backend still gets an even share of clients.

    </details>

11. [Senior] What is peak EWMA, and why "peak"?
    <details><summary>Answer</summary>

    A time-decayed latency estimate times (outstanding + 1), compared between two random
    backends. A sample above the average replaces it at once, so a newly slow backend is avoided
    immediately and forgiven slowly. Best p99 in our test (124 ms).

    **Follow-up:** A backend just restarted and has no latency samples. What does peak EWMA do with
    it? — With a zero or optimistic initial cost it attracts a flood exactly when its caches are
    cold. Initialise its estimate conservatively (the fleet average or a high default) and combine
    with slow start so its weight ramps over 30–60 s.

    </details>

12. [Staff] When do you hash at a load balancer, and what goes wrong?
    <details><summary>Answer</summary>

    For affinity: per-backend caches, session/room state, L4 flow consistency. A removed backend
    moves only its keys. But hashing balances keys, not load: Zipf keys put 3.91x the average on
    one backend, and a slow backend gets its full share (35 s p99 in our test).

    **Follow-up:** One key carries 30% of all traffic. Now what? — No hash function splits a single
    key. Replicate the hot key onto several backends (key#1..key#k picked at random), put a small
    local cache in front of the tier, or let bounded loads overflow it; detect hot keys continuously
    with a heavy-hitter sketch ([`../probabilistic/`](../probabilistic/)).

    </details>

13. [Staff] Explain consistent hashing with bounded loads. What does ε trade?
    <details><summary>Answer</summary>

    Capacity $\lceil(1+\varepsilon)\cdot\text{avg}\rceil$ per backend; walk clockwise past full ones.
    Small ε = tight balance but lost affinity: uniform keys lose 12.9% at ε = 0.1 and 3.3% at
    0.25; skewed keys lose more because hot keys must overflow somewhere.

    **Follow-up:** How do you choose ε in production? — From the overload a backend tolerates (its
    cap is (1 + ε) × average) and the cost of a miss when a request lands off its home backend:
    shadow-test a few values, watch the off-home fraction, the hit ratio and the p99, and pick the
    knee. Revisit when the key distribution changes.

    </details>

14. [Staff] How does Maglev build its table, and what does it guarantee?
    <details><summary>Answer</summary>

    Each backend has a permutation of $M$ slots (offset + j·skip mod prime $M$) and backends take
    turns claiming their next free slot: counts differ by at most 1, lookup is one array index,
    and removing one of 10 backends changes ~1.2% of the other entries (mod-N: ~90%).

    **Follow-up:** During a config push, two Maglev machines briefly disagree about the backend set.
    What breaks? — Packets of one flow arriving through both machines can map to different backends,
    resetting those connections (about the ~1% of entries that changed). Existing flows on one
    machine survive through its connection table; push table changes quickly and rarely, and keep
    backend churn low.

    </details>

15. [Senior] Shallow vs deep health checks?
    <details><summary>Answer</summary>

    Shallow for LB membership; handle dependencies with timeouts and circuit breakers. A deep
    check on a shared database fails everywhere at once and the LB removes the whole fleet. Fail
    open when most of the fleet looks unhealthy.

    **Follow-up:** The database is truly down. Should every instance keep reporting healthy? — For
    load-balancer membership, yes: no other instance would do better, so removing them all only
    turns degraded service into none. Fail fast or serve a degraded answer (cache, read-only), trip
    a circuit breaker, and alert on the SLO rather than on the health check.

    </details>

16. [Senior] What is the least-connections black hole?
    <details><summary>Answer</summary>

    A backend that fails fast has the fewest outstanding requests, so least-outstanding and P2C
    send it more traffic. Add error-rate outlier ejection or count failures as high cost.

    **Follow-up:** How does outlier ejection avoid ejecting the whole fleet when a shared dependency
    fails? — Cap the ejected fraction (e.g. at most 10–50% of hosts), compare each host's error rate
    with its peers rather than with an absolute threshold, and fail open (Envoy's panic threshold)
    when too much of the fleet looks bad.

    </details>

17. [Staff] Anycast vs DNS GSLB?
    <details><summary>Answer</summary>

    Anycast: same prefix from every site, BGP picks the nearest by policy, failover by route
    withdrawal (seconds to minutes), dilutes DDoS, no load awareness. GSLB: per-resolver answers
    using health/latency/capacity, but coarse and TTL-slow. Common: anycast to the edge, then the
    edge picks the origin region.

    **Follow-up:** One anycast PoP is healthy but overloaded. How do you shed some of its traffic
    without withdrawing it entirely? — Make its route less attractive for part of the Internet
    (withdraw it from some peers, or AS-path prepending), steer some hostnames elsewhere with DNS,
    or forward excess connections at L4 to neighbouring sites. Each acts on a different granularity,
    so you usually combine them.

    </details>

18. [Staff] Design CDN caching for a news site's articles and its JS/CSS bundles.
    <details><summary>Answer</summary>

    Bundles: content-hashed URLs, `max-age=31536000, immutable`, never purged. Articles: short
    `s-maxage` + `stale-while-revalidate`, purge by tag on edit, normalized cache key, no
    `Vary: Cookie`, origin shield and request collapsing for breaking news.

    **Follow-up:** An article is edited 30 seconds after publishing and readers keep seeing the
    typo. — Purge by URL or surrogate key on every edit (CDN purges propagate in seconds), keep the
    HTML's browser `max-age` short because a CDN purge can't reach browser caches, and rely on
    `stale-while-revalidate` so the purge does not cause a stampede.

    </details>

19. [Staff] What does an origin shield buy, quantitatively?
    <details><summary>Answer</summary>

    Without it the origin sees $\sum_o \lambda_o/(1+\lambda_o T/P)$, growing with $P$ (122 → 369
    req/s from 1 to 100 PoPs in our example). With it, at most one fetch per object per TTL
    whatever $P$ is (~122 req/s for 10 or 100 PoPs).

    **Follow-up:** The shield is one region. What happens when it fails? — Every PoP falls back to
    the origin and you are back to the unshielded load (369 req/s in the example instead of 122),
    right when something is already wrong. Run a shield per region or two with failover, collapse
    requests at the PoPs too, and make sure the origin can absorb the unshielded rate or degrade
    gracefully.

    </details>

20. [Senior] Polling, SSE or WebSockets for LLM token streaming, chat, and a dashboard updated every
    minute?
    <details><summary>Answer</summary>

    SSE (server → client over plain HTTP, resumable); WebSockets (bidirectional, with a
    connection tier and pub/sub); polling (stateless and cacheable; push is not worth a stateful
    tier at that rate).

    **Follow-up:** The LLM token stream must survive a client reconnect mid-answer. — Make the
    stream resumable: number the events, keep the generated tokens for the request in a short-lived
    buffer, and let the client reconnect with `Last-Event-ID` (or reattach to a generation job by
    request ID). Regenerating is expensive and not deterministic.

    </details>

21. [Staff] Size the WebSocket tier for 10 M concurrent users receiving 1 message/s each.
    <details><summary>Answer</summary>

    Assume 64 GB boxes, half for connections, 32 KB each, 1 M file descriptors, 70% target: 700 k
    connections per box → 14.3 boxes by connections. Fan-out: 10 M frames/s ÷ (200 k × 0.7) = 71.4
    boxes. Fan-out binds: 72 + 2 spares = 74. State assumptions, then measure them.

    **Follow-up:** Users are on phones and reconnect every five minutes as they move. What changes
    in the sizing? — Handshakes become a binding constraint next to connections: 10 M users reconnecting
    every 300 s is ~33,000 TLS handshakes/s at steady state. Use TLS session resumption, keep
    per-connection state cheap to rebuild, consider QUIC's connection migration, and size handshake
    CPU explicitly.

    </details>

22. [Senior] How many pub/sub copies does a message to a 10-member group need with 200 connection
    servers, if 60% of members are online?
    <details><summary>Answer</summary>

    One per server hosting an online member: $200(1-(1-0.6/200)^{10}) \approx 5.9$. Broadcast would
    send 200, and broadcast load grows with messages × servers, quadratically as you scale out.

    **Follow-up:** A celebrity posts to a channel with 5 million members. — Every server hosts
    members, so it is a broadcast: one copy per server (200), batched per server every few hundred
    ms, through a relay tier or fan-out tree if the broker can't take it, with per-channel rate
    limits and degraded extras (no typing indicators, approximate counts).

    </details>

23. [Staff] A connection server with 50,000 clients dies. What happens and how do you design for it?
    <details><summary>Answer</summary>

    Everyone reconnects and TLS handshakes bottleneck. Lockstep retries waste capacity: 109 s and
    2.5 M attempts to recover at 5,000 handshakes/s in our model; full jitter: median 5.1 s and
    162 k attempts. Also handshake headroom, resume tokens, and gradual draining on deploys.

    **Follow-up:** Now a whole zone dies: 30 servers, 1.5 M clients reconnect. — Even at 100,000
    handshakes/s of spare fleet capacity that is 15 s at best, so admission control matters: refuse
    cheaply before TLS with a retry-after hint, let resumable sessions in first, and rely on jitter
    to spread the rest. Size the surviving zones' handshake headroom for this event, not for steady
    state.

    </details>

24. [Staff] After moving an internal service to gRPC behind the same L4 balancer, p99 doubled. Why?
    <details><summary>Answer</summary>

    gRPC multiplexes each client's calls on one long-lived HTTP/2 connection and L4 balances
    connections, so a few backends take most requests. Use L7 or client-side P2C balancing, or a
    max connection age.

    **Follow-up:** You move to L7 balancing and every proxy now holds connections to every backend.
    — M × N connections (1,000 × 1,000 = 1 M) cost memory, health checks and TLS state. Use
    deterministic subsetting so each proxy talks to k backends, multiplex many requests per HTTP/2
    connection, and cap connections per backend.

    </details>

25. [Senior] Why does real-time media run over UDP rather than TCP, and when does it fall back to
    TCP?
    <details><summary>Answer</summary>

    A frame that arrives after its playout time is useless, and TCP delivers in order: one loss
    stalls every later packet for at least an RTT (a retransmission timeout if the loss is at the
    tail), and loss-based congestion control fills deep buffers (section 15: p95 queueing 2.4 s).
    Over UDP (RTP/SRTP) the receiver conceals, NACKs only when the RTT leaves time, and the sender
    backs off on delay. When UDP is blocked, ICE falls back to TCP or TURN over TLS on 443: it
    works, but every loss becomes a stall.

    **Follow-up:** 3% of users are on TURN over TLS with 2% Wi-Fi loss. What do they experience,
    and what do you do? — At 50 audio packets/s, a stall of ≥ 1 RTT roughly every second: the
    jitter buffer grows or audio glitches. Terminate TCP as close as possible (short RTT, short
    stalls), lower bitrate and layers on TCP legs, try UDP 443 first, and track TCP-leg share and
    quality as an SLI.

    </details>

26. [Staff] 10% of participants in 8-person SFU meetings need a TURN relay. What does that cost,
    and how do you cut it?
    <details><summary>Answer</summary>

    It depends on who runs the relay. A third-party TURN service bills the gross relayed volume:
    the participant's upload *and* its 7 downloads, $(1 + (n-1)) \times b$ = 8 Mb/s at 1 Mb/s per
    stream, 3.6 GB per relayed participant-hour, \$0.18 at an assumed \$0.05/GB, ~\$0.14 per
    meeting-hour at 10% relayed (`turn_cost_per_month` with `Relay::third_party`; "up +
    down" claims a quarter of that). Cut it by owning the relay next to the SFU: make the SFU
    itself reachable on 443 (public IP, ICE-TCP/TLS; the client always dials out, no extra hop),
    or co-locate TURN with the SFU, where the relay↔SFU legs are internal and the relay→client
    leg replaces the 7 Mb/s downlink the SFU egresses anyway: extra internet egress ≈ 0
    (`Relay::colocated`), leaving relay capacity and internal transfer. Standalone relay
    egress is real only for peer-to-peer 1:1 calls ($2b$ per relayed participant, nothing to
    replace)
    ([`../interviews/32-video-conferencing.md`](../interviews/32-video-conferencing.md) 6.3).

    **Follow-up:** Finance wants the relay share per country. What do you measure, and what would
    change the design? — ICE outcome per session (host, srflx, relay-UDP, relay-TCP) by country,
    ASN and customer, joined with bytes. If a few enterprise networks dominate, publish UDP ports
    and IP ranges for their firewalls; if relay-TCP dominates a region, put SFU edges there.

    </details>

27. [Staff] Size a jitter buffer: jitter is exponential with a 10 ms mean and you want at most 1%
    of packets late. Then the user's Wi-Fi gets busy.
    <details><summary>Answer</summary>

    $P(\text{late}) = e^{-D/m} = 1/100$ means $D/m = \ln 100 = 4.6$, so $D = 46$ ms. A fixed
    worst-case buffer wastes delay when the network is calm: on `rtc.hpp`'s trace (mean jitter 5 →
    25 → 5 ms) a fixed buffer needs 44 ms for 5.6% late, an adaptive one (p95 of the last 5 s) gets
    5.6% at a 36 ms mean. Change the delay during silence or by time-stretching (NetEQ) so nobody
    hears it.

    **Follow-up:** The one-way budget is 150 ms; propagation takes 70 ms and capture to render 40
    ms. Jitter rises to a 25 ms mean. What do you trade? — 40 ms of buffer is $e^{-40/25}$ = 20%
    late. Accept ~20% concealment (Opus FEC and RED help with isolated losses) or grow to ~115 ms
    for 1% and blow the budget. Measure mouth-to-ear delay *and* concealment rate, never one alone.

    </details>

28. [Staff] Simulcast or SVC for an SFU? And what changes if calls must be end-to-end encrypted
    (SFrame)?
    <details><summary>Answer</summary>

    Simulcast: 2–3 independent encodes (2,150 vs 1,500 kb/s here, +43% uplink), any codec
    including hardware H.264/VP8, layer switches only at keyframes (a PLI). SVC (VP9, AV1): one
    encode with temporal and spatial layers and less uplink; the SFU drops layers without a new
    keyframe, but needs codec support and must parse the layer structure. **SFrame** (RFC 9605)
    encrypts each frame with keys the SFU never sees (distributed e.g. by MLS, RFC 9420); the SFU
    still routes, picks layers and runs congestion control from RTP headers and header extensions.
    You lose server-side recording, transcription and dial-in mixing.

    **Follow-up:** A 1,000-person all-hands must be end-to-end encrypted. What breaks first? — Key
    management: each join or leave should re-key (newcomers can't read the past, leavers the
    future), and hundreds of joins a minute become a stream of MLS commits. Batch rotations,
    ratchet forward on join and re-key on leave, and accept that key IDs and rates stay visible.

    </details>

29. [Principal] One team changes DNS, CDN and LB config for the whole company. Risk and remedy?
    <details><summary>Answer</summary>

    The highest-blast-radius config you own: global, rarely changed, in front of everything
    (Facebook 2021). Treat it as code: validation, staged rollout by region and percentage,
    instant rollback, fail-open rules, break-glass access off the production network.

    **Follow-up:** Your DNS provider itself has a global outage. — Run two independent authoritative
    providers (both in your NS set, zones synchronised by automation and tested), keep TTLs on
    stable records long enough to ride out an hour, and make sure the break-glass path (status page,
    VPN, consoles) does not resolve through the same provider.

    </details>

30. [Principal] A service mesh is proposed for 300 services in five languages. How do you decide?
    <details><summary>Answer</summary>

    Benefits: uniform mTLS, retries, timeouts, balancing and metrics without per-language
    libraries. Costs: two extra hops per call, CPU per pod (0.25 vCPU × 4,000 pods = 1,000 vCPUs),
    a control plane as a new global failure domain. Pilot with SLO and cost dashboards, name an
    owner, and require static stability (the data plane keeps its last config).

    **Follow-up:** A year in, a control-plane outage stops every deploy and config push. — That is
    acceptable only if the data plane is statically stable: proxies keep serving on their last good
    config. Cell the control plane (per cluster or region), stage mesh upgrades like any other
    rollout, give the control plane its own SLO, and keep a documented bypass.

    </details>

31. [Principal] Design the media path for a meeting product with calls of 2 to 50 people on three
    continents: topology, quality adaptation and the main cost lines.
    <details><summary>Answer</summary>

    Group calls go through SFUs (1:1 can go peer-to-peer); senders publish simulcast layers (or
    SVC) and each receiver gets the best layer its bandwidth estimate allows, with the active
    speaker high and visible tiles low. One SFU per region, participants on the nearest, SFUs
    cascaded so each stream crosses an ocean once per remote region (90 vs 450 Mb/s for a 20/5/5
    meeting). Delay-based congestion control and an adaptive jitter buffer on every leg; TURN on
    443 for blocked networks. Cost lines: SFU egress (a 50-person grid is 3.7 Gb/s at full quality,
    ~255 Mb/s forwarding only a 25-tile view), inter-region traffic, and TURN: 1 + (n − 1)
    streams per relayed participant through a third-party TURN billed per relayed GB (\$9k to
    \$36k a month per million meeting-minutes a day at 5–20% relayed in 4-person calls), ≈ 0 extra
    egress with TURN co-located with the SFU (its client leg replaces the SFU's downlink), 2
    streams per relayed participant in P2P 1:1 calls.

    **Follow-up:** A webinar has 3 speakers and 20,000 viewers. Same design? — No: viewers don't
    send, and n(n−1) forwarding is pointless. Either a tree of cascaded SFUs acting as relays when
    sub-second interactivity matters, or transcode the speakers into HLS/DASH and serve through a
    CDN when a few seconds of delay are fine, which is far cheaper; promote a viewer to speaker by
    moving them into the SFU room.

    </details>

32. [Principal] When would you build your own edge or CDN instead of buying one?
    <details><summary>Answer</summary>

    When egress is a top cost line, the traffic is heavy and predictable (video catalogues), and
    you have the scale to place appliances inside ISPs or peer directly: Netflix's Open Connect.
    The arithmetic: at an assumed \$0.05/GB, 1 PB/month is ~\$50,000/month; your own edge costs
    hardware, colocation, peering and a team, so it pays only at many petabytes a month or when you
    need edge behaviour no vendor offers. Below that, buy, and usually from two vendors.

    **Follow-up:** You choose two CDNs instead. What is the hard part? — Keeping them equivalent:
    cache keys, purge APIs, TLS certificates and edge rules differ per vendor, so you need one
    config abstraction and tests. Then steering by real-user measurements, origin load during a
    failover (each CDN needs its own shield), and committed-spend contracts that make shifting
    traffic expensive.

    </details>

## 21. Exercises

1. **Break it: deterministic ties.** In `Balancer::cheapest` (`lb.hpp`), always `return tied[0];`.
   Predict which backends an idle fleet with least outstanding uses, run `./run networking/lb_sim`,
   and explain why the check still passes; add a check for spread among tied backends.
   <details><summary>Observed</summary>

   The check passes (40/40): no line looks at *which* tied backend is chosen, and under load ties
   are rare (least outstanding p99 133.7 → 132.0 ms, 2.2% → 2.0% to the slow backend). The harm
   is at low load: every tie goes to backend 0, so after a quiet period one machine takes every
   request. P2C does not have this problem, because its two candidates already come in random
   order. A check with teeth: with equal counts, 10,000 picks land within a few percent of 1/n.

   </details>
2. **Break it: remove the peak.** In `PeakEWMA::on_finish`, delete the `if (latency > ewma_[i])`
   branch, so that every sample is blended. Predict the change in the slow-server p99, measure it,
   and relate it to τ = 500 ms.
   <details><summary>Observed</summary>

   No check fails, and the p99 *improves*: 124.4 → 112.9 ms, 1.5% → 0.9% to the slow backend. It
   is slow from the start, so a plain time-decayed EWMA converges within a few τ (~1–2 s) and the
   peak adds nothing, while the peak rule costs something: one unlucky request makes a *healthy*
   backend look slow for ~τ. The peak pays when a backend turns slow mid-run: rerun with the
   slowdown starting at t = 10 s and compare the 2 s after it.

   </details>
3. **Break it: unbounded loads.** Make `BoundedLoadHash::capacity` return 1,000,000,000. Which two
   checks fail, and why does the algorithm now behave like the plain-ring control?
   <details><summary>Observed</summary>

   Exactly two: "bounded loads: load <= ceil(1.25 x average) after every placement" (2,146
   violations in 20,000 operations, worst max/avg 2.06) and "CH bounded loads: p99 within 3x of
   the healthy fleet" (20,986 vs 95 ms, 10.2% to the slow backend). No backend is ever full, so
   the walk always stops at the key's home: it *is* the plain, load-blind ring.

   </details>
4. **Extend: many balancers.** Route each request in `simulate` (`lb_sim.hpp`) through one of $k$
   independent balancers that see only their own counts. Success criteria: $k = 1$ reproduces
   the table (least outstanding **133.7 ms**, P2C **191.7 ms** p99); p99 of both for $k$ = 1, 2,
   4, 8, 16, 32; the crossover $k$ (or "none up to 32") explained with section 8's stale-load
   result (worst backend 67 requests for "least loaded" vs 31 for P2C, mean 25).
5. **Extend: the black hole.** Add an 11th backend that fails in 1 ms with probability 0.9.
   Success criteria: round robin sends it **9.1%** (1/11) and least outstanding measurably more
   (report share and error rate); with outlier ejection (5 consecutive errors → 5 s out) the
   error rate is **< 1%**, as a new check.
6. **Extend: slow start.** Add a backend at t = 5 s whose first 200 requests take 5× longer, and
   ramp its weight over 10 s. Success criteria: p99 over t = 5–15 s with and without the ramp;
   goal: within 1.5× of the healthy fleet's **96.1 ms** with it.
7. **Extend: rendezvous and jump hashing** in `lb.hpp`. Success criteria, as checks over 50,000
   keys: an 11th backend takes **9.1%** of keys (±0.5 points), all from the others; the counts over
   10 backends are even: chi-square, the sum of (count − 5,000)² / 5,000, is below **21.67**, which
   fair hashing exceeds only once in 100 runs (p = 0.01, 9 degrees of freedom: ten counts with a
   fixed total); a lookup-cost table (rendezvous 10 hashes, jump ~ln n steps, ring ~10 comparisons
   for 1,000 vnodes, Maglev one read).
8. **Extend: congestion control.** Halve a congestion window on loss in `hol_trial` (one window
   for HTTP/2, six windows of 1/6 the size for HTTP/1.1). Success criteria: at 0% loss both give
   the table's **119.5 ms** mean and **124.0 ms** p95; at 2% loss, mean and p95 per stream for
   both over 300 page loads (HTTP/2 without halving: **139.7 / 169.0 ms**), and why the winner
   wins (a loss halves all of HTTP/2's window but one sixth of HTTP/1.1's).
9. **Extend: GCC's additive increase.** The delay-based controller of `cc_sim` (`rtc.hpp`) only
   increases multiplicatively (8%/s), so it takes ~15 s to climb from 0.8 to 2.5 Mb/s. Add the
   draft's additive mode near the rate at which it last backed off (half a packet per response
   time), and reset to multiplicative when the received rate moves far above that average. Goal:
   utilization above 85% (today **79%**) with the p95 queueing delay still under 50 ms
   (today **1 ms**); add both as a check.
10. **Design: a WebSocket gateway for 50 M concurrent users in three regions.** One page using the
    [`../principal/`](../principal/) templates: `servers_needed` with your measured memory per
    connection, pub/sub choice, presence, drain strategy, cost.
    Success criteria:
    - Server count from `servers_needed` (`ws_fanout.hpp`; default box: 64 GB, 32 KB per connection,
      200k messages/s; 1 message/s per user): **122** per region for 16.7 M users (fan-out CPU
      binds; the connections alone need 24), **181** if a region must absorb half of a failed region's
      users (25 M); differences explained by your measured inputs.
    - Names the binding constraint (memory, fan-out CPU or handshakes) and the trade-off of
      broadcast vs topic-routed pub/sub at this size.
    - States \$/month for the gateway fleet with the arithmetic.
    - A drain plan for deploys (gradual, jittered reconnects, resume tokens) and the blast radius
      of losing one gateway, one zone and one region.
11. **Design: migrate from one CDN to two** without user-visible errors: DNS steering, warm-up,
    metric parity, rollback; compute origin load during the move with
    `origin_rate_analytic` (`cdn.hpp`).
    Success criteria:
    - Origin load per traffic step. Reference (`cdn.cpp`'s 500 req/s, 20,000 Zipf(0.9) objects, TTL
      60 s, 10 PoPs per CDN): one CDN **255 req/s**; warm 1%/10%/50% splits **257.5 / 271.6 /
      292.1** (+15% at 50/50, because each CDN pays its own miss per object and TTL: with
      $f(\lambda)$ misses at rate $\lambda$, two halves miss more: $2f(\lambda/2) > f(\lambda)$ always), plus up to the new CDN's
      whole share (5, 50, 250 req/s) for one TTL after each step. Show the origin holds, or add a
      shield/warm-up plan.
    - Metric parity defined (cache hit ratio, p95 time to first byte, error rate per CDN) with
      the threshold that halts the rollout.
    - Rollback within one DNS TTL, with TTLs lowered days ahead.
    - Scores ≥ 3 on each signal of [`../principal/templates/interview_scorecard.md`](../principal/templates/interview_scorecard.md).

## 22. Resources

- Eisenbud et al., *Maglev: A Fast and Reliable Software Network Load Balancer*, NSDI 2016.
- Mirrokni, Thorup, Zadimoghaddam, *Consistent Hashing with Bounded Loads*, SODA 2018
  ([arXiv:1608.01350](https://arxiv.org/abs/1608.01350)).
- Azar, Broder, Karlin, Upfal, *Balanced Allocations*, STOC 1994.
- Mitzenmacher, *The Power of Two Choices in Randomized Load Balancing*, IEEE TPDS 2001; *How
  Useful Is Old Information?*, IEEE TPDS 2000.
- Karger et al., *Consistent Hashing and Random Trees*, STOC 1997.
- Langley et al., *The QUIC Transport Protocol: Design and Internet-Scale Deployment*, SIGCOMM 2017.
- RFC 9000 (QUIC), 9114 (HTTP/3), 9113 (HTTP/2), 8446 (TLS 1.3; section 8 on 0-RTT anti-replay),
  8470 (Early Data in HTTP, `425 Too Early`), 6928 (initial window 10), 6455 (WebSocket),
  8441 (WebSockets over HTTP/2), 8445 (ICE), 8489 (STUN), 8656 (TURN).
- Holmer et al., *A Google Congestion Control Algorithm for Real-Time Communication*,
  IETF draft-ietf-rmcat-gcc (2016); ITU-T Recommendation G.114, *One-way transmission time*.
- Ilya Grigorik, *High Performance Browser Networking*, O'Reilly 2013.
- Beyer et al. (eds.), *Site Reliability Engineering*, O'Reilly 2016: "Load Balancing at the
  Frontend" and "Load Balancing in the Datacenter".
- The case-study sources in section 17 (Meta 2021 postmortem, Cloudflare Unimog, Discord, Slack,
  Finagle/Linkerd, Netflix Open Connect).
