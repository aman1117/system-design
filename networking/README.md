# Networking: the request path from a URL to a backend and back

Every system you design in an interview starts with a box labelled "client" and an arrow to a
box labelled "load balancer". This folder opens both: you compute what a request costs in round
trips (DNS, TCP, TLS 1.2/1.3, HTTP/1.1, HTTP/2, HTTP/3 over QUIC, slow start, head-of-line
blocking), you build nine load-balancing algorithms and race them in a discrete-event simulation
against a silently slow server, you build Maglev's lookup table and consistent hashing with
bounded loads, you model a CDN with an origin shield, and you size a WebSocket tier for a chat
system, including the reconnect storm when a server dies. No nginx, no Envoy, no socket
library: you see every line, and a check proves each one right.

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
> (load balancing on outstanding work, streaming), and the edge of every other design, e.g.
> [`../interviews/01-url-shortener.md`](../interviews/01-url-shortener.md) and
> [`../interviews/07-notification-system.md`](../interviews/07-notification-system.md).

## Files

| File | What it teaches |
|------|-----------------|
| `lb.py` | Balancers with one method, `pick(key, now)`: `RoundRobin`, `WeightedRoundRobin` (nginx's smooth WRR), `RandomChoice`, `LeastOutstanding`, `PowerOfTwoChoices`, `PeakEWMA`, `ConsistentHash`, `BoundedLoadHash`, `maglev_table`/`Maglev`; a stable `h64` hash. |
| `lb_sim.py` | Discrete-event simulation: 10 backends (one 2x big, one silently 5x slow), Poisson + bursts, common random numbers; p50/p99 per algorithm. `balls_into_bins`, `stale_herding`, `bounded_load_experiment`. |
| `request_timeline.py` | RTT accounting of one request, `timeline(protocol, rtt, ...)`, for TLS 1.2/1.3, 0-RTT, QUIC, warm connections; `slow_start_rounds`; `hol_trial`: HOL blocking under loss, TCP vs QUIC. |
| `cdn.py` | TTL-cache hit ratio `λT/(1+λT)` (CDN and DNS), `origin_rate_analytic`, `simulate_cdn` (Zipf objects, P PoPs, optional origin shield). |
| `ws_fanout.py` | Real-time tier: `servers_needed` (memory, fds, fan-out CPU, N+2), `Cluster` (connection servers + topic pub/sub), `fanout_experiment`, `reconnect_storm` (lockstep vs jittered). |
| `networking_check.py` | 30 checks in ~5 s against theory, brute force and invariants, with four **negative controls** (round robin + slow server, plain ring vs the load bound, stale "least loaded", lockstep reconnects). |
| `request_visual.py` | Terminal walkthrough of typing a URL: DNS, TCP, TLS 1.3, slow start, where 670 ms went, other protocols, then Maglev and P2C inside the data center. |
| `make_figures.py` → `images/` | Draws the nine figures below from the module's own simulations (~55 s). |

### Suggested order

1. Read sections 1–2 (the map and DNS). Run `python networking/request_visual.py` and press
   Enter through the eight steps (~2 minutes of reading).
2. Read sections 3–5 (TCP, TLS, HTTP versions). Run `python networking/request_timeline.py`
   (< 1 s) and compare its table with the RTT counts you derive by hand.
3. Read sections 6–7. Run `python networking/lb.py` (< 1 s), then
   `python networking/lb_sim.py` (~4 s) and read `lb.py` top to bottom: every algorithm is 5–15
   lines.
4. Read sections 8–11 (two choices, consistent hashing, health checks, global traffic).
5. Run `python networking/networking_check.py` (~5 s): every claim so far, checked.
6. Read section 12 and run `python networking/cdn.py` (~5 s).
7. Read sections 13–15 and run `python networking/ws_fanout.py` (~4 s).
8. Read the case studies and the principal lens (16–17), then answer the interview questions
   out loud (19) and do the exercises (20).

To redraw the pictures: `python networking/make_figures.py` (~55 s, needs `matplotlib` and
`numpy`; everything else is standard library). Run every script from the repo root.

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

Measured by `request_timeline.py` (DNS cached, a 14.6 KB response that fits in the first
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

![Connection setup latency](images/setup_latency.png)

**What to look at:** left, time to the last byte of a 50 KB response (three slow-start rounds)
plus 20 ms of server time, versus RTT. Every line is straight, and the slope *is* the number of
round trips: 6 for
HTTP/1.1 + TLS 1.2 (1 TCP + 2 TLS + 1 request + 2 extra slow-start rounds), 5 for HTTP/2 +
TLS 1.3, 4 for QUIC or TLS 0-RTT (the dashed green line lies exactly on the red QUIC line), 3
for QUIC 0-RTT or a warm connection (also overlapping). At RTT 300 ms the gap between the worst
and best protocol is 1,820 − 920 = 900 ms (6 × 300 + 20 vs 3 × 300 + 20). Right, the cold
670 ms request at RTT 100 ms broken
down: the server's 30 ms (green) is the thinnest slice.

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
  (`request_visual.py` shows the worst case: 20 + 3 × 40 = 140 ms).
- Records you use in designs: `A`/`AAAA`, `CNAME` (alias, e.g. to a CDN hostname), `NS`, `SRV`
  (service discovery), and `HTTPS`/`SVCB` (can advertise HTTP/3 before the first connection).

**The numbers: the TTL cache formula.** A cache that keeps an answer for $T$ seconds after each
miss, fed by Poisson requests at rate $\lambda$: each miss opens a window of length $T$, during
which on average $\lambda T$ requests hit. So

```math
\text{hit ratio} = \frac{\lambda T}{1 + \lambda T}, \qquad \text{misses per second} = \frac{\lambda}{1 + \lambda T}
```

(`cdn.py`: rate 1/s, TTL 10 s → 0.9091 by formula, 0.9090 simulated.) A resolver serving 1,000
queries/s for your name with TTL 300 s asks you $1000 / (1 + 300{,}000) \approx 0.0033$ times/s;
at TTL 30 s, 0.033/s. Authoritative load scales with **the number of resolvers**, not users, so
low TTLs are affordable. **DNS failover is slower than the TTL in practice**: some clients and
resolvers clamp or ignore TTLs and open connections never re-resolve, so keep the old endpoint
serving until its traffic drains (minutes to hours).

**When not to use it.** DNS steers *where* a client connects (region, provider); it is too coarse
and slow to balance *requests* or fail over inside a region. It is also in the path of every new
connection: the October 2016 DDoS on Dyn made many large sites unreachable once resolver caches
expired, and Facebook's 2021 outage (section 16) looked to users like DNS failure. Large sites
run two independent authoritative DNS providers.

## 3. TCP: handshakes, slow start, and why bytes cost round trips

**Handshake: 1 RTT.** `SYN` → `SYN-ACK` → `ACK` agrees on initial sequence numbers. The
client may send data with the third packet, so a new connection costs one RTT before the
request leaves. (TCP Fast Open can carry data in the SYN on repeat connections, but middlebox
problems limited its deployment; QUIC solves the same problem differently.)

**Slow start.** The sender may have at most `cwnd` unacknowledged bytes in flight. It starts at
the **initial window**, 10 segments since RFC 6928 (2013): $10 \times 1460 = 14{,}600$ bytes on a
1,500-byte MTU, and doubles every RTT while no loss occurs. From `request_timeline.py`:

```python
def slow_start_rounds(nbytes: int, initcwnd: int = INITCWND, mss: int = MSS) -> int:
    k = 1
    while initcwnd * mss * (2 ** k - 1) < nbytes:
        k += 1
    return k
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
  (`request_visual.py` step 7: a warm connection whose window has grown to 80 segments delivers
  100 KB in 130 ms instead of 330 ms). Linux restarts slow start after an idle period by
  default (`tcp_slow_start_after_idle`), so idle keep-alive connections lose that second
  benefit.
- **Ephemeral ports**: a client's connections to one `(dst IP, dst port)` are distinguished by
  the source port. Linux's default range is 32768–60999 (28,232 ports), and a closed connection
  sits in `TIME_WAIT` for 60 s on the side that closed first. A proxy opening fresh connections
  to one backend at more than ~470/s (28,232 / 60) exhausts its ports. The fix is connection
  pooling (or more backend IPs/ports), not kernel hacks.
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
| TLS 1.3 0-RTT resumption | 0 | the request rides in the first flight as "early data" under a key from the previous session |
| QUIC (TLS 1.3 inside) | 1 for transport + crypto together, 0 on resumption | the transport handshake *is* the TLS handshake |

**0-RTT's catch: replay.** Early data is not protected against replay: an attacker who records
the first flight can send it again, and the server may process the request twice. Only allow
0-RTT for idempotent requests (`GET` of a page, not `POST /payments`), and say so in an
interview; idempotency is designed in [`../api_design/`](../api_design/).

**Where to terminate TLS.** At the edge (CDN or L7 balancer) for latency and so the proxy can see
HTTP; re-encrypt to the backend if the network between is not trusted (zero-trust: mTLS between
services, often done by a sidecar, section 15). Terminating at an L4 pass-through balancer is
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

`request_timeline.hol_trial` models the difference. Ten responses of ten packets each are
interleaved on the wire; a lost transmission arrives one RTT late; TCP releases bytes to the
application in connection order, QUIC in stream order:

```python
    for t, s in zip(arrivals, stream_of):
        conn_ready = max(conn_ready, t)          # TCP: wait for every earlier byte
        stream_ready[s] = max(stream_ready[s], t)  # QUIC: wait for earlier bytes of this stream
        h2[s] = conn_ready
        h3[s] = stream_ready[s]
```

Results over 300 page loads per loss rate (RTT 50 ms, 1 ms per packet), from
`python networking/request_timeline.py`:

| Loss | HTTP/2 mean stream (ms) | HTTP/3 mean stream (ms) | HTTP/2 p95 | HTTP/3 p95 | Whole page (both) |
|---|---|---|---|---|---|
| 0% | 119.5 | 119.5 | 124.0 | 124.0 | 124.0 |
| 0.5% | 126.2 | 120.3 | 161.0 | 124.0 | 130.6 |
| 1% | 131.2 | 121.0 | 166.0 | 124.0 | 135.9 |
| 2% | 139.7 | 122.6 | 169.0 | 149.0 | 143.7 |
| 5% | 158.3 | 127.6 | 201.0 | 167.0 | 163.3 |

![HOL blocking under loss](images/hol_blocking.png)

**What to look at:** with no loss the two protocols are identical (the check asserts equal
completion times). At 1% loss the HTTP/2 p95 stream jumps from 124 ms to 166 ms (+42 ms, almost
one full RTT) while HTTP/3's p95 does not move, because a loss now delays only its own stream.
The dotted line is the subtle part: **the whole page finishes at the same time under both**,
because the last byte waits for the worst retransmission either way (the check asserts this
too). HOL blocking hurts *time to useful content* (the CSS, the first rows of the feed, the
first frames) and *interactive multiplexing* (many RPCs on one connection), not bulk transfer.
That is why QUIC's measured wins are largest on lossy mobile networks and at the tail.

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

Every algorithm in `lb.py` answers "which backend?" from what a balancer can actually know.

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

```python
    def on_finish(self, i, latency, now=0.0):
        super().on_finish(i, latency, now)
        if latency > self.ewma[i]:
            self.ewma[i] = latency
        else:
            w = math.exp(-max(now - self.stamp[i], 0.0) / self.tau)
            self.ewma[i] = self.ewma[i] * w + latency * (1.0 - w)
        self.stamp[i] = now
```

and `pick` runs two random choices on `cost = ewma × (outstanding + 1)`.

**The experiment (`lb_sim.py`).** Ten backends: eight with 4 workers, one with 8 (weight 2), and
one with 4 workers that is **silently 5x slower** (100 ms mean service instead of 20 ms: a gray
failure that passes health checks). Nominal capacity, counting the slow backend at its nominal
20 ms as a balancer configured with static weights does, is
$8 \times \frac{4}{20} + \frac{8}{20} + \frac{4}{20} = 2.2$ requests/ms; offered load 60% = 1,320
req/s (65% of the *real* capacity of 2.04 requests/ms), with 2x bursts for 100 ms of every second
(so the mean arrival rate is 1.1 × 1,320 ≈ 1,450 req/s);
every algorithm sees the same 20,000 arrivals (~13.8 s of traffic) and per-request work. Predict
first: the slow backend can serve $4 / 100\text{ ms} = 40$ req/s. Round robin sends it
$1{,}450 / 10 = 145$ req/s: utilization $\rho \approx 3.6$, so its queue grows by ~105 requests
every second for as long as traffic lasts (~1,400 after 13.8 s)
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

![p99 per algorithm](images/lb_p99.png)

**What to look at:** two clusters three orders of magnitude apart. Every load-aware algorithm
(blue) keeps p99 within 1.3–2x of the healthy fleet's 96 ms; every load-blind one (red) is at
28–35 *seconds*. The p50s (grey) are almost identical, around 20 ms: **the average user never
notices, the p99 user times out**. That is what a gray failure looks like on a dashboard that
only shows the median. Peak EWMA wins because it sees latency directly; least outstanding
infers it from queue length; P2C sees only two candidates; bounded loads only caps the queue.

![Slow backend queue over time](images/lb_slow_queue.png)

**What to look at:** left, the number of requests held by the slow backend (log scale). Under
round robin and random it climbs steadily to ~1,400 while traffic lasts and then needs another
~35 s to drain after arrivals stop; the check verifies it roughly doubles between the middle and
the end of the arrival period (430 → 841 in the check's shorter run). Under load-aware
algorithms it oscillates between 1 and ~15 for the whole run. Right, the share of traffic each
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

**The math.** Throw $n$ balls into $n$ bins uniformly at random: the fullest bin gets
$\approx \frac{\ln n}{\ln \ln n}$ balls (leading term). Let each ball look at $d \ge 2$ random
bins and join the least full: the maximum drops to $\frac{\ln \ln n}{\ln d} + O(1)$ (Azar,
Broder, Karlin, Upfal, *Balanced Allocations*, 1994). Going from one choice to two is an
**exponential** improvement; going from two to three only changes the constant. Measured by
`lb_sim.py` (mean of 20 trials):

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

![Balls into bins and herding](images/balls_bins.png)

**What to look at:** left, random placement's maximum grows steadily with $n$ (2.7 → 7.9 from 10
to 100,000 bins) while two choices stays at 2–3.5 and three choices at 2–3. Right, the ratio of
the worst backend to the mean as information gets staler. With fresh information "least loaded"
is best (1.04x vs P2C's 1.16x); at 10 placements per refresh it has already crossed P2C (1.32x vs
1.20x), at 50 it passes random (2.68x vs 1.92x), and at 200 it is 8.04x: every balancer sees the
same "emptiest" backend and they all pile onto it (**herding**). P2C stays between 1.16x and
1.44x across the whole range because the random sampling breaks the symmetry (Mitzenmacher
analysed this in *How Useful Is Old Information?*, 2000). This is why Envoy's least-request balancer, nginx's `random two least_conn`, and Finagle all use
two random choices rather than a global minimum.

**Subsetting.** $M$ clients fully meshed to $N$ backends hold $M \times N$ connections (1,000 ×
1,000 = 1 M, each with memory, health checks and TLS state). Each client instead uses a subset of
$k$ (deterministic subsetting in Google's SRE book; "aperture" in Finagle): $M \times k$
connections, chosen so every backend gets about the same number of clients.

## 9. Consistent hashing for affinity: ring, bounded loads, Maglev

**The problem.** Sometimes *which* backend matters: a per-backend cache (the same user or object
should hit the same warm cache), session state, a WebSocket room, or, at L4, every packet of a
TCP flow must reach the same server even when it arrives through a different balancer. Hashing
the key gives affinity; `hash(key) mod N` destroys it on every resize (moving $N/(N+1)$ of the
keys when you add one server, i.e. ~90% for 10 → 11).

**The ring** (Karger et al. 1997): backends own points on a hash circle (100 virtual nodes each
in `lb.py`); a key goes to the first point clockwise. Removing a backend moves only that
backend's keys: the check removes 1 of 10 backends and finds 2,233 of 20,000 keys moved, all of
them owned by the removed backend, and 0 others. The variance of ownership with virtual nodes
is covered in [`../partitioning/`](../partitioning/).

**Hot keys break pure hashing.** Hashing balances *keys*, not *load*. With ~400 requests in flight
over 10 backends (`bounded_load_experiment`), the worst backend carries 2.00x the average under
uniform keys and 3.91x under Zipf(1.0) keys, and nothing in the algorithm can react.

**Consistent hashing with bounded loads** (Mirrokni, Thorup, Zadimoghaddam, SODA 2018): give
each backend a capacity of $\lceil (1+\varepsilon) \cdot \text{average} \rceil$ and walk
clockwise past full backends:

```python
    def pick(self, key=None, now=0.0):
        cap = self.capacity()   # ceil((1 + eps) * (total_outstanding + 1) / n)
        j = self._start(key)
        for step in range(len(self.ring_owner)):
            owner = self.ring_owner[(j + step) % len(self.ring_owner)]
            if self.outstanding[owner] < cap:
                return owner
```

| ε | uniform keys: worst max/avg | off home | Zipf(1.0) keys: worst max/avg | off home |
|---|---|---|---|---|
| plain ring | 2.00 | 0% | 3.91 | 0% |
| 0.1 | 1.22 | 12.9% | 1.22 | 33.8% |
| 0.25 | 1.43 | 3.3% | 1.40 | 24.3% |
| 0.5 | 1.61 | 0.6% | 1.61 | 17.3% |
| 1.0 | 2.00 | 0.1% | 2.10 | 11.6% |

![Consistent hashing with bounded loads](images/bounded_loads.png)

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
comes or goes. Each backend gets a pseudo-random permutation of $M$ table slots ($M$ prime, e.g.
65,537), and backends take turns claiming their next preferred free slot:

```python
    while True:
        for i in range(n):
            c = (offset[i] + nxt[i] * skip[i]) % m
            while table[c] >= 0:
                nxt[i] += 1
                c = (offset[i] + nxt[i] * skip[i]) % m
            table[c] = i
            nxt[i] += 1
            filled += 1
            if filled == m:
                return table
```

Backends fill in strict rotation, so **entry counts differ by at most one** (409..410 for 10
backends, $M$ = 4,099). Removing a backend changes 45 of 3,690 surviving entries (1.22%; worst
1.83% in the check) versus ~90% for mod-N: Maglev trades exact minimal disruption for perfect
balance and a flat array lookup. It is load-blind (34 s p99 in section 7): use it where
*consistency across balancers* matters and put a load-aware L7 tier behind it.

| Scheme | Lookup | Balance | Keys moved on change | Use |
|---|---|---|---|---|
| mod-N | O(1) | perfect | ~all | never for stateful backends |
| ring + vnodes | O(log V) | std/mean ≈ $1/\sqrt{V}$ per backend: ~10% with 100 vnodes | minimal | caches, partitioned stores |
| rendezvous (HRW) | O(N) | good | minimal | small N, weights |
| jump hash | O(log N) | perfect | minimal, but only append/remove-last | numbered shards |
| Maglev | O(1) | ±1 entry | small, not minimal | L4 packet forwarding |
| bounded loads | O(log V) + walk | ≤ ⌈(1+ε)·avg⌉ | minimal + overflow | caching tiers with hot keys |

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
  section 16). Push wins when catalog and demand are predictable and objects are huge.
- **Cache key**: scheme + host + path + query by default. Normalize it (strip tracking
  parameters); `Vary: Cookie` or `Vary: User-Agent` can destroy the hit ratio.
- **Freshness**: TTLs, revalidation (`ETag` → `304`), purge by URL or tag,
  `stale-while-revalidate`, `stale-if-error`. The best invalidation is none: **version the URL**
  (`app.3f9a1c.js`, cached a year as `immutable`) and give only the HTML a short TTL.
- **Origin shield** (tiered cache): PoPs fill from a mid-tier cache, not the origin.
  **Request collapsing**: concurrent misses become one origin fetch ([`../caching/`](../caching/)).
- Also at the edge: TLS termination, signed URLs, WAF and DDoS absorption, and warm connections
  to the origin for uncacheable APIs.

**The numbers.** $P$ PoPs split object $o$'s rate $\lambda_o$, so each is a TTL cache at
$\lambda_o / P$ and the origin sees

```math
\text{origin rate} = \sum_o P \cdot \frac{\lambda_o / P}{1 + \lambda_o T / P} = \sum_o \frac{\lambda_o}{1 + \lambda_o T / P}
```

More PoPs, less traffic per cache, lower hit ratio, more origin load. With a shield the origin
sees at most one fetch per object per TTL whatever $P$ is (the check: at most 10 fetches per
object in 300 s at TTL 30 s, vs 197 without a shield). The shield's input is not Poisson (a PoP
miss is followed by $T$ seconds of hits), so the formula does not apply there; `simulate_cdn` is
exact. From `python networking/cdn.py`, 500 req/s, 20,000 Zipf(0.9) objects, TTL 60 s:

| PoPs | edge hit ratio | origin req/s (formula) | (simulated) | with shield (simulated) |
|---|---|---|---|---|
| 1 | 75.5% | 122.3 | 122.0 | 122.0 |
| 10 | 49.0% | 255.0 | 254.8 | 120.0 |
| 100 | 26.2% | 368.9 | 370.1 | 122.7 |

![CDN origin load](images/cdn_origin.png)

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

`ws_fanout.Cluster.publish`: one copy per *subscribed* server, then one write per local member.
The check churns connections through 3,000 publishes and verifies exactly-once delivery to every
online member and copies == distinct servers hosting online members.

```python
        targets = range(self.n) if broadcast else sorted(self.subscribers[channel])
        for s in targets:
            self.broker_msgs += 1
            for user in sorted(self.local.get((s, channel), ())):
                self.socket_writes += 1
                delivered.append(user)
```

**Capacity.** A connection server is bound by memory per connection (kernel buffers, TLS and
session state), file descriptors, outbound-message CPU and handshake rate. With `ConnServerSpec`'s
assumptions (64 GB box, half for connections, 32 KB per connection, 1 M fds, 200 k frames/s, 70%
target, N+2; **replace each with a load-test number**), a box holds
$\min(64 \cdot 2^{20} \cdot 0.5 / 32,\; 10^6) \times 0.7 = 700$ k connections, and
`ws_fanout.py` prints:

| concurrent users | messages delivered per user/s | boxes by memory | boxes by fan-out | servers (N+2) |
|---|---|---|---|---|
| 1 M | 0.1 | 1.4 | 0.7 | 4 |
| 10 M | 0.1 | 14.3 | 7.1 | 17 |
| 10 M | 1.0 | 14.3 | 71.4 | 74 |
| 100 M | 0.5 | 142.9 | 357.1 | 360 |

For calibration, WhatsApp wrote in 2012 of over 2 million concurrent connections on one
FreeBSD/Erlang server: per-connection memory can go far below 32 KB when you own the stack.

**Fan-out cost.** A channel of $g$ members, each online with probability $p$, spread over $S$
servers, hits on average (exactly, by the binomial generating function)

```math
E[\text{copies}] = S \left(1 - \left(1 - \frac{p}{S}\right)^{g}\right) \approx \min(p\,g,\; S)
```

With $S$ = 200 and $p$ = 0.6, simulated vs formula: group of 2 → 1.2 vs 1.2 copies; 10 → 5.9 vs 5.9;
100 → 51.6 vs 51.9; 1,000 → 190.0 vs 190.1. Broadcast always costs 200.

![WebSocket servers and fan-out](images/ws_servers.png)

**What to look at:** left, servers needed versus concurrent users: at 0.1 messages per user per
second the fleet is memory-bound (green on the dotted line); at 0.5 and 2.0 it is fan-out-bound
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
| fixed 1 s (lockstep) | 500,000 | 2,525,000 | 109.0 s | 55.1 s |
| exponential backoff + full jitter | 72,510 | 161,694 | 59.8 s | 5.1 s |

![Reconnect storm](images/reconnect_storm.png)

**What to look at:** the red spikes are lockstep retries: every second all waiting clients arrive
in the same 100 ms, 500 are accepted, the rest refused, and the other 900 ms of capacity idle.
Effective capacity collapses 10x (500/s instead of 5,000/s), recovery takes 109 s instead of 10,
and 2.5 M refused handshakes burn CPU. With full jitter (blue) the median client is back in 5.1 s
with 15x fewer attempts; the 59.8 s tail is the 60 s backoff cap (a server "retry after" hint
shortens it). Rules: drain servers gradually on deploys, make reconnects cheap (resume token +
last sequence number), keep handshake headroom, jitter every retry
([`../reliability/`](../reliability/)). **Sticky sessions** are a crutch: prefer reconnects that
can land anywhere and resume from durable state.

## 15. RPC styles and service discovery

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

## 16. Case studies

### Google Maglev: software L4 load balancing on commodity servers

- **Context:** Google's front-end traffic enters through Maglev, a distributed software L4
  balancer on ordinary Linux servers; the paper reports it serving Google since 2008.
- **Problem:** Hardware balancers scale up, not out, run as active-passive pairs (half idle) and
  are slow to change.
- **What they did:** Routers spread a VIP's packets over many Maglev machines with ECMP; each picks
  a backend with the Maglev table (section 9, `maglev_table`) plus local connection tracking, so
  a flow's packets reach the same backend even via different Maglevs or after backend changes.
  Packet processing bypasses the kernel.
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
  per server, then local writes" rule of `Cluster.publish` (section 14).
- **Trade-off / what it cost:** Stateful processes pinned to nodes: losing a node means mass
  reconnects, and the largest guilds stay expensive.
- **Lesson for your interviews:** "Fan-out cost is copies per server plus local writes; batch per
  destination server, never per recipient across the network."
- **Source:** Discord blog, *How Discord Scaled Elixir to 5,000,000 Concurrent Users*, 2017.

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
  (section 15).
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

## 17. Principal-level lens

| Topic | Senior | Staff | Principal |
|---|---|---|---|
| Load balancing | "an LB, round robin" | least-request/P2C, gray failures, outlier ejection | the L4 → L7 → client-side split, subsetting, behavior with stale info and partial failure |
| Latency | "use a CDN" | counts RTTs, pools connections, edge TLS | a per-hop, per-region p99 budget; which RTTs are removable and at what cost |
| Failure handling | health checks | shallow vs deep, draining, slow start, fail open | blast radius of edge/DNS config, static stability, out-of-band recovery |
| Real-time | "WebSockets" | connection servers + pub/sub, capacity per box | fan-out cost model, hot channels, reconnect storms, delivery via sequence numbers |
| Cost | — | CDN offload, instance counts | egress and hit-ratio math, proxy/sidecar tax, build vs buy for the edge |

- **The question behind the question.** "Design the load balancer" means "how does your system
  behave when one of N things is slow, and when the thing routing traffic is wrong?" Answer with
  the slow-server result (load-blind algorithms turn one 5x slow instance into a 30 s p99) and
  fail-open rules.
- **Egress dominates network cost.** At an assumed \$0.05/GB, 1 PB/month from the origin is
  ~\$50,000/month; a 95% CDN byte hit ratio leaves 50 TB (~\$2,500) at origin prices, the rest at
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

## 18. Practical tips, debugging and common interview mistakes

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

## 19. Interview check

Answer each one out loud in under two minutes, then open the answer.

1. What happens when you type a URL and press Enter? Where does the time go?
   <details><summary>Answer</summary>

   DNS (caches, then resolver → root/TLD/authoritative on a miss), TCP handshake (1 RTT), TLS 1.3
   (1 RTT; 1.2: 2), request (1 RTT + server time), extra slow-start rounds for big responses. At
   RTT 100 ms, recursive DNS and 100 KB: 670 ms, of which the server is 30 ms (section 1).

   </details>

2. Round trips to the last byte of a small response: TLS 1.2, TLS 1.3, TLS 0-RTT, QUIC, QUIC
   0-RTT, warm connection?
   <details><summary>Answer</summary>

   4, 3, 2 (TCP still costs 1), 2 (transport + TLS combined), 1, 1. Add one RTT per extra
   slow-start round.

   </details>

3. What is slow start, and why keep critical HTML under ~14 KB?
   <details><summary>Answer</summary>

   `cwnd` starts at 10 segments (RFC 6928) = 14,600 B and doubles per RTT. 14,600 B takes one
   round, 14,601 B two, 1 MB seven: one byte over the initial window costs a full RTT on a new
   connection.

   </details>

4. Why is DNS-based failover slow?
   <details><summary>Answer</summary>

   Answers are cached for their TTL by resolvers and clients; some clamp or ignore TTLs, and
   open connections never re-resolve. Expect minutes to hours of tail. Lower TTLs days before a
   planned move; use anycast or load balancers for fast failover.

   </details>

5. Derive the hit ratio of a TTL cache under Poisson requests and apply it to DNS.
   <details><summary>Answer</summary>

   Each miss caches for $T$; $\lambda T$ hits follow on average, so hit $= \lambda T/(1+\lambda T)$,
   misses/s $= \lambda/(1+\lambda T)$. A resolver at 1,000 queries/s with TTL 300 s asks upstream
   ~0.0033 times/s: authoritative load scales with resolvers, not users.

   </details>

6. HTTP/1.1 vs HTTP/2 vs HTTP/3: what does each fix and leave?
   <details><summary>Answer</summary>

   1.1: keep-alive but one request at a time per connection (~6 connections per host). 2:
   multiplexed streams and header compression on one TCP connection, but a lost packet stalls
   every stream. 3: QUIC streams are independent, 1-RTT/0-RTT setup, connection migration; costs
   CPU, and UDP is sometimes blocked.

   </details>

7. Does HTTP/3 make a page load faster under packet loss?
   <details><summary>Answer</summary>

   Individual streams finish sooner (1% loss: p95 stream 166 ms on HTTP/2 vs 124 ms on HTTP/3 in
   our model), but the page's last byte arrives at the same time: it waits for the worst
   retransmission either way. The win is time to useful content and multiplexed-RPC tails.

   </details>

8. L4 vs L7 load balancing: when do you need L7?
   <details><summary>Answer</summary>

   L4 forwards flows by 5-tuple, cannot see HTTP, is cheap (Maglev, NLB). L7 terminates TLS,
   routes by path/header, balances per request, retries, enforces timeouts and auth. You need L7
   for per-request balancing of long-lived HTTP/2/gRPC connections and request-level policy.

   </details>

9. One of ten backends turns 5x slower but passes health checks. What happens under round robin
   and weighted RR, and what fixes it?
   <details><summary>Answer</summary>

   It still gets 1/10 of traffic: ~145 req/s against 40 req/s of capacity ($\rho \approx 3.6$), so its
   queue grows without bound; p99 goes from 96 ms to ~31 s while p50 barely moves. Weights are
   static and do not help (28.5 s). Load-aware algorithms keep p99 at 124–194 ms.

   </details>

10. Explain the power of two choices. Why not always pick the least-loaded backend?
    <details><summary>Answer</summary>

    Max load drops from ~$\ln n/\ln\ln n$ (random) to $\ln\ln n/\ln 2 + O(1)$: exponentially
    better. "Least loaded" is optimal only with one balancer and fresh data; with stale shared
    information every balancer herds onto the same backend (8.04x the mean at staleness 200 vs
    1.44x for P2C).

    </details>

11. What is peak EWMA, and why "peak"?
    <details><summary>Answer</summary>

    A time-decayed latency estimate times (outstanding + 1), compared between two random
    backends. A sample above the average replaces it at once, so a newly slow backend is avoided
    immediately and forgiven slowly. Best p99 in our test (124 ms).

    </details>

12. When do you hash at a load balancer, and what goes wrong?
    <details><summary>Answer</summary>

    For affinity: per-backend caches, session/room state, L4 flow consistency. A removed backend
    moves only its keys. But hashing balances keys, not load: Zipf keys put 3.91x the average on
    one backend, and a slow backend gets its full share (35 s p99 in our test).

    </details>

13. Explain consistent hashing with bounded loads. What does ε trade?
    <details><summary>Answer</summary>

    Capacity $\lceil(1+\varepsilon)\cdot\text{avg}\rceil$ per backend; walk clockwise past full ones.
    Small ε = tight balance but lost affinity: uniform keys lose 12.9% at ε = 0.1 and 3.3% at
    0.25; skewed keys lose more because hot keys must overflow somewhere.

    </details>

14. How does Maglev build its table, and what does it guarantee?
    <details><summary>Answer</summary>

    Each backend has a permutation of $M$ slots (offset + j·skip mod prime $M$) and backends take
    turns claiming their next free slot: counts differ by at most 1, lookup is one array index,
    and removing one of 10 backends changes ~1.2% of the other entries (mod-N: ~90%).

    </details>

15. Shallow vs deep health checks?
    <details><summary>Answer</summary>

    Shallow for LB membership; handle dependencies with timeouts and circuit breakers. A deep
    check on a shared database fails everywhere at once and the LB removes the whole fleet. Fail
    open when most of the fleet looks unhealthy.

    </details>

16. What is the least-connections black hole?
    <details><summary>Answer</summary>

    A backend that fails fast has the fewest outstanding requests, so least-outstanding and P2C
    send it more traffic. Add error-rate outlier ejection or count failures as high cost.

    </details>

17. Anycast vs DNS GSLB?
    <details><summary>Answer</summary>

    Anycast: same prefix from every site, BGP picks the nearest by policy, failover by route
    withdrawal (seconds to minutes), dilutes DDoS, no load awareness. GSLB: per-resolver answers
    using health/latency/capacity, but coarse and TTL-slow. Common: anycast to the edge, then the
    edge picks the origin region.

    </details>

18. Design CDN caching for a news site's articles and its JS/CSS bundles.
    <details><summary>Answer</summary>

    Bundles: content-hashed URLs, `max-age=31536000, immutable`, never purged. Articles: short
    `s-maxage` + `stale-while-revalidate`, purge by tag on edit, normalized cache key, no
    `Vary: Cookie`, origin shield and request collapsing for breaking news.

    </details>

19. What does an origin shield buy, quantitatively?
    <details><summary>Answer</summary>

    Without it the origin sees $\sum_o \lambda_o/(1+\lambda_o T/P)$, growing with $P$ (122 → 369
    req/s from 1 to 100 PoPs in our example). With it, at most one fetch per object per TTL
    whatever $P$ is (~122 req/s for 10 or 100 PoPs).

    </details>

20. Polling, SSE or WebSockets for LLM token streaming, chat, and a dashboard updated every
    minute?
    <details><summary>Answer</summary>

    SSE (server → client over plain HTTP, resumable); WebSockets (bidirectional, with a
    connection tier and pub/sub); polling (stateless and cacheable; push is not worth a stateful
    tier at that rate).

    </details>

21. Size the WebSocket tier for 10 M concurrent users receiving 1 message/s each.
    <details><summary>Answer</summary>

    Assume 64 GB boxes, half for connections, 32 KB each, 70% target: 700 k connections per box
    → 14.3 boxes by memory. Fan-out: 10 M frames/s ÷ (200 k × 0.7) = 71.4 boxes. Fan-out binds:
    72 + 2 spares = 74. State assumptions, then measure them.

    </details>

22. How many pub/sub copies does a message to a 10-member group need with 200 connection servers?
    <details><summary>Answer</summary>

    One per server hosting an online member: $200(1-(1-0.6/200)^{10}) \approx 5.9$. Broadcast would
    send 200, and broadcast load grows with messages × servers, quadratically as you scale out.

    </details>

23. A connection server with 50,000 clients dies. What happens and how do you design for it?
    <details><summary>Answer</summary>

    Everyone reconnects and TLS handshakes bottleneck. Lockstep retries waste capacity: 109 s and
    2.5 M attempts to recover at 5,000 handshakes/s in our model; full jitter: median 5.1 s and
    162 k attempts. Also handshake headroom, resume tokens, and gradual draining on deploys.

    </details>

24. After moving an internal service to gRPC behind the same L4 balancer, p99 doubled. Why?
    <details><summary>Answer</summary>

    gRPC multiplexes each client's calls on one long-lived HTTP/2 connection and L4 balances
    connections, so a few backends take most requests. Use L7 or client-side P2C balancing, or a
    max connection age.

    </details>

25. Principal: one team changes DNS, CDN and LB config for the whole company. Risk and remedy?
    <details><summary>Answer</summary>

    The highest-blast-radius config you own: global, rarely changed, in front of everything
    (Facebook 2021). Treat it as code: validation, staged rollout by region and percentage,
    instant rollback, fail-open rules, break-glass access off the production network.

    </details>

26. Principal: a service mesh is proposed for 300 services in five languages. How do you decide?
    <details><summary>Answer</summary>

    Benefits: uniform mTLS, retries, timeouts, balancing and metrics without per-language
    libraries. Costs: two extra hops per call, CPU per pod (0.25 vCPU × 4,000 pods = 1,000 vCPUs),
    a control plane as a new global failure domain. Pilot with SLO and cost dashboards, name an
    owner, and require static stability (the data plane keeps its last config).

    </details>

## 20. Exercises

1. **Break it: deterministic ties.** In `LeastOutstanding.pick`, `return tied[0]`. Predict which
   backends an idle fleet uses, run `python networking/lb_sim.py`, and explain why the check
   still passes; add a check for spread among tied backends.
2. **Break it: remove the peak.** In `PeakEWMA.on_finish`, delete the `if latency > self.ewma[i]`
   branch. Predict the change in the slow-server p99, measure it, and relate it to τ = 500 ms.
3. **Break it: unbounded loads.** Make `BoundedLoadHash.capacity` return `10 ** 9`. Which two
   checks fail, and why does the algorithm now behave like the plain-ring control?
4. **Extend: many balancers.** Route each request in `lb_sim.simulate` through one of $k$
   independent balancers that see only their own counts; plot p99 vs $k$ for least outstanding
   and P2C and find where P2C overtakes.
5. **Extend: the black hole.** Add a backend that fails in 1 ms with probability 0.9; show least
   outstanding sends it more traffic than round robin, then add outlier ejection (5 errors → 5 s)
   and a check that errors fall below 1%.
6. **Extend: slow start.** Add a backend at t = 5 s whose first 200 requests take 5x longer;
   ramp its weight over 10 s and compare p99 in the following 10 s.
7. **Extend: rendezvous and jump hashing** in `lb.py`, with checks for minimal movement and
   uniformity (chi-square, 50,000 keys); compare lookup cost with the ring and Maglev.
8. **Extend: congestion control.** Halve a congestion window on loss in `hol_trial` (one window
   for HTTP/2, six for HTTP/1.1's six connections). Which wins at 2% loss?
9. **Design: a WebSocket gateway for 50 M concurrent users in three regions.** One page using the
   [`../principal/`](../principal/) templates: `servers_needed` with your measured memory per
   connection, pub/sub choice, presence, drain strategy, cost.
10. **Design: migrate from one CDN to two** without user-visible errors: DNS steering, warm-up,
    metric parity, rollback; compute origin load during the move with
    `cdn.origin_rate_analytic`.

## 21. Resources

- Eisenbud et al., *Maglev: A Fast and Reliable Software Network Load Balancer*, NSDI 2016.
- Mirrokni, Thorup, Zadimoghaddam, *Consistent Hashing with Bounded Loads*, SODA 2018
  ([arXiv:1608.01350](https://arxiv.org/abs/1608.01350)).
- Azar, Broder, Karlin, Upfal, *Balanced Allocations*, STOC 1994.
- Mitzenmacher, *The Power of Two Choices in Randomized Load Balancing*, IEEE TPDS 2001; *How
  Useful Is Old Information?*, IEEE TPDS 2000.
- Karger et al., *Consistent Hashing and Random Trees*, STOC 1997.
- Langley et al., *The QUIC Transport Protocol: Design and Internet-Scale Deployment*, SIGCOMM 2017.
- RFC 9000 (QUIC), 9114 (HTTP/3), 9113 (HTTP/2), 8446 (TLS 1.3), 6928 (initial window 10),
  6455 (WebSocket), 8441 (WebSockets over HTTP/2).
- Ilya Grigorik, *High Performance Browser Networking*, O'Reilly 2013.
- Beyer et al. (eds.), *Site Reliability Engineering*, O'Reilly 2016: "Load Balancing at the
  Frontend" and "Load Balancing in the Datacenter".
- The case-study sources in section 16 (Meta 2021 postmortem, Cloudflare Unimog, Discord, Slack,
  Finagle/Linkerd, Netflix Open Connect).
