# Design a video conferencing system (Zoom/Meet/Teams)

> **Asked at:** Zoom, Google (Meet), Microsoft (Teams), Meta, Amazon (Chime), Cisco (Webex), Discord, Slack, Twilio, Cloudflare · **Difficulty:** ★★★ · **Time:** 45–60 min
> **Concepts:** [`networking`](../networking/), [`reliability`](../reliability/), [`consensus`](../consensus/), [`blob_storage`](../blob_storage/), [`observability`](../observability/), [`estimation`](../estimation/), [`security`](../security/)
> **Prerequisite reading:** [`networking`](../networking/) sections 1–4 (counting round trips), 8 (power of two choices), 11 (GSLB and anycast), 14 (scaling WebSockets) and [section 15, real-time media](../networking/README.md#15-real-time-media-webrtc-sfus-simulcast-and-jitter-buffers) (mesh/SFU/MCU, simulcast, ICE/TURN, jitter buffers, congestion control, built in [`networking/rtc.hpp`](../networking/rtc.hpp)); [`consensus`](../consensus/) section 13 (leases and fencing); [`estimation`](../estimation/) sections 5 and 9 (Little's law, tail latency)

> **Practice first.** Close this file, set a 45-minute timer and design it on a blank page (or with [`_template.md`](_template.md)). Then read section by section and score yourself with the rubric in section 12.

A chat message can arrive a second late; a voice packet that arrives 300 ms late is useless. Video
conferencing is the design where **latency is a hard budget, bandwidth is the bill, and the
receiver's downlink, not the sender's camera, decides what gets sent**. The server in the middle is
neither a web server nor a CDN: it is a **Selective Forwarding Unit** that runs a congestion
controller per subscriber, picks which layer of which video each person receives, and forwards
packets in under a few milliseconds without decoding them.

---

## 0. The 45-minute plan

| Minutes | What you do | What the interviewer wants |
|---|---|---|
| 0–5 | Clarify: meeting sizes, 1:1 vs group vs webinar, regions, recording, E2EE, PSTN | Scope by meeting size; latency SLOs stated in ms |
| 5–12 | Estimates: concurrent participants, bitrates per layer, ingress/egress Tbps, packets/s, SFU boxes | Mesh vs SFU vs MCU bandwidth math; egress is the cost |
| 12–17 | APIs: REST for meetings, WebSocket signaling; data model | Signaling vs media plane separation |
| 17–25 | High-level design: signaling, meeting controller, SFUs, TURN, cascade, recording | The join sequence and the mouth-to-ear budget |
| 25–40 | Deep dives: topology and SFU capacity, simulcast/SVC and congestion control, ICE/TURN, cascading and large meetings, E2EE vs recording | Per-subscriber layer selection with numbers |
| 40–45 | Failures, observability (quality SLOs), cost | Client-side quality telemetry, \$ per participant-minute |

---

## 1. Clarify the problem

| Question | Why it matters |
|---|---|
| Meeting sizes: 1:1, 2–50, 1,000-person all-hands, 100k-viewer webinars? | Each size changes the topology (P2P, SFU, cascade, CDN) |
| Global or one region? | Cross-region meetings need cascaded SFUs and a latency budget |
| Recording, live transcription, dial-in (PSTN)? | These need the server to see media, which conflicts with E2EE |
| Is end-to-end encryption required, and by default? | Changes what the server can do (6.5) |
| Clients: browsers, native apps, mobile, room systems? | Codec support (H.264 hardware vs VP9/AV1 SVC), CPU and battery |
| Corporate networks that block UDP? | TURN over TLS 443 and its cost |

**Functional requirements**

1. Schedule and join meetings (link + optional passcode, waiting room); host controls (mute, remove,
   lock, roles).
2. Audio, video, screen share for up to 1,000 interactive participants; webinars with 100k view-only
   attendees.
3. Adaptive quality per receiver; active-speaker and gallery layouts.
4. Chat, reactions, raise hand (signaling-plane messages).
5. Cloud recording; optional E2EE meetings.

**Non-functional requirements**

| Requirement | Target | Why |
|---|---|---|
| Mouth-to-ear latency (one way) | p95 < 200 ms same continent, < 300 ms intercontinental | ITU-T G.114: up to 150 ms is fine for most conversations, beyond 400 ms is unacceptable; turn-taking breaks first |
| Join time | p50 < 1 s, p95 < 3 s from click to first remote audio | People judge the product by the join |
| Packet loss after recovery | < 1% audio concealment on 95% of call-minutes | Robotic audio is the top complaint |
| Video freezes | < 1 freeze > 500 ms per 10 participant-minutes (p95) | Stalls feel worse than lower resolution |
| Availability | 99.99% join success; an SFU failure costs < 3 s of media | Meetings are scheduled, high-visibility events |
| Privacy | Media encrypted in transit always; E2EE option | Enterprise and regulated customers |

**Out of scope:** codec design (use Opus, VP8/VP9/AV1, H.264), the meeting UI, calendar
integrations, PSTN carrier contracts (mention the gateway).

---

## 2. Back-of-the-envelope estimates

**Traffic assumptions.** 100M daily active participants × 2 meetings/day × 40 min = 8 × 10⁹
participant-minutes/day. Average meeting size 5; 60% of participants send video.

- Average concurrent participants: minutes used per day ÷ minutes in a day (Little's law) =
  8 × 10⁹ ÷ 1,440 min = **5.6M**; peak (business-hours overlap, 3x) = **16.7M**.
- Concurrent meetings at peak: 16.7M ÷ 5 = **3.3M**; meetings/day: 8 × 10⁹ ÷ (5 × 40) = **40M**.

**Bitrates (typical WebRTC settings; approximations, real encoders adapt continuously).**

| Stream | Resolution | Bitrate |
|---|---|---|
| Audio (Opus, 20 ms frames) | | ~32 kbps + headers |
| Video layer q | 320×180 | ~150 kbps |
| Video layer h | 640×360 | ~500 kbps |
| Video layer f | 1280×720 | ~1.5 Mbps |
| Simulcast upload (q + h + f) | | 2.15 Mbps = **1.43x** the top layer |
| Screen share | 1080p at low frame rate | 0.5–2 Mbps, bursty |

**Mesh vs SFU vs MCU for one 5-person meeting** (everyone on camera, top layer $b$ = 1.5 Mbps):

| Topology | Each client uploads | Each client downloads | Server egress | Server work |
|---|---|---|---|---|
| Mesh (P2P) | $(N-1)b$ = 6 Mbps, 4 encodes | $(N-1)b$ = 6 Mbps | 0 | None (TURN aside) |
| SFU + simulcast | 2.15 Mbps, 1 simulcast encode | ≤ $(N-1)$ chosen layers ≈ 2 Mbps | $N \times$ downlink ≈ 10 Mbps | Forward packets, no decode |
| MCU | $b$ = 1.5 Mbps | 1 composite ≈ 1.5 Mbps | $N \times b$ = 7.5 Mbps | Decode 5, compose, encode per layout |

At $N = 10$ a mesh needs 13.5 Mbps of uplink and 9 encodes per client: beyond many home and mobile
uplinks and laptop CPUs. The SFU's client cost is **constant** in $N$; its server egress grows
$O(N^2)$ only if everyone receives everyone (5 people receiving 4 others each is 20 streams, 10
people receiving 9 is 90), which layout and layer selection prevent.

**Fleet bandwidth at peak.**

- Ingress: 16.7M × 60% × (2.15 + 0.03) Mbps = **21.8 Tbps**.
- Egress: 16.7M × ~1.5 Mbps average downlink (mix of gallery, speaker view, audio-only, mobile)
  = **25 Tbps**.
- Packets, video: 25 Tbps ÷ (1,100 B × 8) = **2.8G packets/s** out (slightly high, since the
  25 Tbps also carries audio bytes).
- Packets, audio: every participant receives the top 3 speakers' audio (6.4) at 50 packets/s
  (20 ms Opus frames): 16.7M × 3 × 50 = **+2.5G packets/s** before DTX, as many packets as all the
  video for ~10% of the bytes. With Opus DTX (`"dtx": true`, section 3) a silent stream sends
  ~2.5 packets/s, so with ~1 of the 3 actually talking it is 16.7M × (50 + 2 × 2.5) ≈ 0.9G.
- Total: **~5.3G packets/s** before DTX, **~3.7G** with it. Every packet is individually
  encrypted per receiver (SRTP keys are per hop), so **packets/s, not bits/s, sizes the CPU**.

**SFU box (assumption to load-test).** 32 cores, 2 × 25 GbE. Plan at **20 Gbps egress**, 1/1,250
of the fleet, so ~3.0M packets/s with DTX (3.7G ÷ 1,250) and ~4.3M without. At ~4–5 µs of CPU per
forwarded packet including SRTP and syscalls that is 12–15 cores with DTX (17–21 without), plus
~3–4 cores to decrypt ~2M ingress packets/s once each: **~15–19 of 32 cores** with DTX, inside a
70% target (22 cores); without DTX ~20–25 cores, so the 20 Gbps point holds only with DTX on and a
per-box cap of ~3M egress packets/s, and placement balances packets/s as well as bits. At the
fleet-average 1.5 Mbps per downlink, one 5-person meeting is ~7.5 Mbps of egress →
~2,600 meetings or ~13,000 participants per box.

- Boxes at peak: 25 Tbps ÷ 20 Gbps = **1,250**; ÷ 70% target load = 1,786; plus one spare in each of
  ~30 regions, plus ~10% because each region is sized for its own peak hour: **~2,000 SFU boxes**.
- Real data point: Discord reported (2018) more than 2.6M concurrent voice users on more than 850
  voice servers in 13 regions, with 220 Gbps and 120M packets/s of egress: ~141k packets/s but only
  ~0.26 Gbps per server. Audio-heavy load is **packet-bound**: a 20 ms audio frame is ~50 packets/s
  per stream regardless of bitrate.

**Signaling.** 16.7M concurrent WebSockets; at ~100k connections per signaling server (memory-bound,
the model of [`networking/ws_fanout.hpp`](../networking/ws_fanout.hpp)) → ~170 servers + headroom.
Joins: 40M meetings × 5 ÷ 86,400 ≈ 2,300/s average, ~7,000/s peak, with top-of-the-hour spikes.

**Recording.** 5% of meetings recorded = 2M/day × 40 min; composite at ~1 Mbps = 300 MB each →
**600 TB/day, 18 PB/month**.

**So what**

1. **Egress bandwidth is the bill** (25 Tbps at peak), so the layer each subscriber receives is the
   main cost knob, and the UI layout is a capacity decision.
2. **An SFU, not mesh or MCU**: constant client cost, no decoding on the server, latency of a packet
   forward. Mesh only for 1:1; MCU only where a single mixed stream is required (PSTN, recording).
3. **Packets/s sizes the SFU CPU**; audio-heavy fleets hit packet limits long before NIC limits.
4. **Latency is a budget of ~150 ms**, so the media path cannot include anything that buffers:
   no queues, no TCP if avoidable, no transcoding on the hot path.

---

## 3. API design

**REST (meetings, joins).**

```http
POST /v1/meetings
Authorization: Bearer <user token>
Idempotency-Key: 8c1e...
{"topic": "Weekly sync", "start_time": "2026-11-19T15:00:00Z", "duration_min": 45,
 "settings": {"waiting_room": true, "e2ee": false, "auto_record": false, "max_participants": 300}}

201 Created
{"meeting_id": "842-117-5530", "join_url": "https://meet.example.com/j/8421175530?pwd=...",
 "host_key": "..."}
```

```http
POST /v1/meetings/842-117-5530/join
{"display_name": "Asha", "client": {"type": "web", "codecs": ["opus", "VP8", "VP9", "AV1", "H264"]}}

200 OK
{"participant_id": "p_7Kx", "join_token": "<JWT, 60 s TTL, meeting + role>",
 "signaling_url": "wss://sig-eu-west-3.example.com/v1/ws",
 "ice_servers": [{"urls": ["turn:edge-ams-12.example.com:3478?transport=udp",
                           "turns:edge-ams-12.example.com:443?transport=tcp"],
                  "username": "1763571600:p_7Kx", "credential": "<HMAC-SHA1(secret, username)>"}],
 "media_region": "eu-west"}
```

TURN credentials are **ephemeral** (expiry in the username, HMAC as password, the TURN REST API
convention), so a leaked credential cannot turn your relays into a free bandwidth service.

**Signaling (WebSocket, JSON; media itself never goes over it).**

```json
{"type": "join", "token": "<JWT>"}
{"type": "offer", "sdp": "v=0 ... a=simulcast:send q;h;f ..."}
{"type": "publish", "tracks": [
   {"track_id": "t_mic", "kind": "audio", "codec": "opus", "dtx": true},
   {"track_id": "t_cam", "kind": "video", "layers": [
      {"rid": "q", "max_bitrate": 150000, "scale_down": 4},
      {"rid": "h", "max_bitrate": 500000, "scale_down": 2},
      {"rid": "f", "max_bitrate": 1500000, "scale_down": 1}]}]}
{"type": "subscribe", "track_id": "t_cam@p_9Qa", "max_spatial": 1, "max_temporal": 2,
 "rendered_px": [320, 180]}
{"type": "roster_diff", "seq": 412, "joined": [{"id": "p_7Kx", "name": "Asha"}], "left": []}
{"type": "active_speaker", "participant_id": "p_9Qa"}
```

- `subscribe` carries the **rendered size**, so the SFU never sends 720p to a thumbnail.
- `roster_diff` events carry a sequence number; on reconnect the client sends its last `seq` and gets
  the missing diffs or a full snapshot (the resume pattern of [`networking`](../networking/)
  section 14).
- **Errors:** `403` waiting room or locked, `404` unknown meeting, `409` meeting full, `429` join rate
  limit (per meeting and per IP), close code `4001` token expired.

---

## 4. Data model and storage choice

```text
meetings        (SQL)   meeting_id PK, host_id, start_time, settings JSON, e2ee BOOL,
                        region_hint, recurring_rule, passcode_hash
meeting_live    (in-memory at the meeting controller, snapshotted to Redis)
                        meeting_id -> roster, roles, mute state, layout hints, sfu_ids,
                        recording state, roster seq, controller epoch
directory       (replicated KV)   meeting_id -> controller_id, epoch, sfu list   TTL = meeting end + 1 h
sfu_registry    (in-memory, from heartbeats)  sfu_id -> region, load (egress Gbps, pps, meetings)
recordings      (SQL + object store)  recording_id, meeting_id, track_manifest_uri, composite_uri,
                        status, retention
qos_events      (stream -> OLAP)  per participant per 10 s: rtt, jitter, loss, bitrate, freezes,
                        concealed_audio_ms, layer, network type, client version
```

| Access pattern | Rate | Key | Store |
|---|---|---|---|
| Create/read scheduled meeting | ~500/s | `meeting_id` | SQL, read-through cache |
| Find a live meeting's controller and SFUs | ~7k joins/s peak | `meeting_id` | Directory KV (strongly consistent per key) |
| Roster and mute updates | Bursty, per meeting | `meeting_id` | Controller memory; Redis snapshot |
| Pick an SFU for a new meeting | ~2k/s | `(region)` | Placement service's in-memory load view |
| QoS telemetry | 16.7M ÷ 10 s = 1.7M events/s | `(meeting_id, participant_id, ts)` | Log → OLAP |
| Recording upload | 2M/day | `recording_id` | Object store, multipart |

**Why these choices.** Live meeting state changes many times a second and dies with the meeting, so
it lives in memory at a single owner (the meeting controller), with snapshots for failover; nothing
on the join path touches a disk-backed database except the scheduled-meeting lookup. The directory
must never map one meeting to two controllers (a split meeting where half the participants cannot
hear the other half), so ownership is a lease with a fencing epoch ([`consensus`](../consensus/)
section 13, [`consensus/lock.hpp`](../consensus/lock.hpp)): an SFU or client rejects instructions
carrying an older epoch.

---

## 5. High-level design

```mermaid
flowchart LR
    Client["Clients<br/>web, desktop, mobile, rooms"] -->|"HTTPS"| API["Meeting API<br/>auth, schedule, join"]
    Client -->|"WebSocket"| Sig["Signaling servers<br/>connections, roster fan-out"]
    Sig --> Ctrl["Meeting controller<br/>one owner per meeting, leased"]
    Ctrl --> Dir["Directory<br/>meeting to controller and SFUs"]
    Ctrl --> Place["Placement<br/>SFU load per region"]
    Client <-->|"SRTP over UDP or ICE-TCP 443"| SFUA["Edge SFU region A"]
    Client2["Clients far away"] <-->|"SRTP"| SFUB["Edge SFU region B"]
    SFUA <-->|"cascade over backbone<br/>each track and layer once"| SFUB
    Client2 -.->|"UDP blocked"| TURN["TURN relays<br/>TLS 443"]
    TURN -.-> SFUB
    Ctrl -->|"forwarding rules, epoch"| SFUA
    Ctrl --> SFUB
    SFUA --> Rec["Recorder<br/>raw track capture"]
    Rec --> Obj["Object store"]
    Obj --> Comp["Compositor<br/>async, spot CPU"]
    SFUA --> PSTN["PSTN gateway<br/>audio mixing"]
    Client -->|"QoS stats every 10 s"| Tel["Telemetry<br/>stream, OLAP"]
```

- **Meeting API** authenticates, applies the waiting room, finds or creates the live meeting via the
  directory, returns a short-lived join token, the signaling URL and TURN credentials.
- **Signaling servers** hold WebSocket connections and fan out roster diffs, active-speaker changes
  and chat; they are stateless apart from connections ([`networking`](../networking/) section 14).
- **Meeting controller** is the single owner of a live meeting's state: roster, roles, which SFUs
  host it, recording and E2EE epoch. It programs SFUs with forwarding rules.
- **Edge SFUs** terminate ICE, DTLS-SRTP and congestion control per participant, receive simulcast
  or SVC layers, and forward to each subscriber the layer that fits its bandwidth and rendered size.
  Media never passes through the controller or signaling.
- **Cascade links** connect SFUs in different regions (and boxes in one region for large meetings);
  each (track, layer) crosses once, however many subscribers want it.
- **TURN relays** carry media for clients whose networks block UDP to the SFU, and P2P 1:1 calls that
  cannot connect directly.
- **Recorder** captures raw tracks at the SFU into object storage; the **compositor** produces the
  final video asynchronously. The **PSTN gateway** is the one MCU-like component: phones need one
  mixed audio stream.

**Critical path: joining a meeting** (40 ms RTT to the nearest edge)

```mermaid
sequenceDiagram
    participant C as Client
    participant A as Meeting API
    participant S as Signaling
    participant M as Meeting controller
    participant F as Edge SFU
    C->>A: POST join, cached DNS, TLS 1.3, about 2 RTT
    A->>M: lookup via directory, admit, assign SFU
    A-->>C: join token, signaling URL, ICE servers
    C->>S: WebSocket upgrade, 1 RTT on the same TLS edge
    S->>M: join p_7Kx
    M->>F: forwarding rules for p_7Kx, epoch 9
    C->>S: SDP offer with simulcast
    S-->>C: SDP answer, SFU candidates
    C->>F: ICE connectivity checks, 1 to 2 RTT
    C->>F: DTLS handshake, keys for SRTP
    C->>F: publish audio and video layers
    F->>F: request keyframes from publishers the client subscribes to
    F-->>C: first audio packets, then first video keyframe
    M-->>S: roster diff to all participants
```

**Join budget.** ~2 RTT for TLS + join call (cached DNS), ~1 RTT WebSocket, ~1 RTT offer/answer,
1–2 RTT ICE, 1–2 RTT DTLS, ~1 RTT plus encode time for the first keyframe: ~8 RTT ≈ 320 ms + ~150 ms
of server work ≈ **0.5 s**, with camera start-up overlapping. The p95 is set by the failure cases:
UDP blocked (the ICE timeout before falling back to TCP/TLS), so race candidates in parallel instead of
sequentially, and pre-connect while the user is in the waiting room or the device preview.

**Mouth-to-ear budget (one way, same region; approximations).**

| Stage | ms |
|---|---|
| Capture, 20 ms Opus frame, encoder look-ahead | 25 |
| Pacing, OS, Wi-Fi | 5 |
| Access network and metro to the edge SFU | 20 |
| SFU: decrypt, select, encrypt, forward | 2 |
| Edge SFU to receiver | 20 |
| Adaptive jitter buffer | 40 |
| Decode, mix, playout device buffer | 20 |
| **Total** | **~132** |

A cross-region cascade adds the backbone one-way delay (~35–40 ms New York–London; fiber alone is
~28 ms, because light in glass covers ~200 km per ms and the distance is ~5,600 km): ~170 ms. Every
stage is a budget line: a TCP fallback, a server-side
transcode or a deep jitter buffer each spends tens of milliseconds the design does not have.

---

## 6. Deep dives

### 6.1 Media topology and SFU capacity

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Mesh (P2P) | Every client sends to every other | No server media cost; lowest latency for 2 | Uplink and encodes grow with $N - 1$; 6 Mbps up at $N = 5$ | 1:1 calls with a direct path |
| SFU | Clients send once (simulcast/SVC); server forwards chosen layers | Constant client cost; no decode; ~ms of added latency; works with E2EE | Server egress; per-subscriber congestion control to build | **Default for 3+** |
| MCU | Server decodes, composites, re-encodes | Thin clients get one stream; legacy and PSTN interop | Decode + encode per meeting (orders of magnitude more CPU per stream than forwarding), extra latency, incompatible with E2EE, one layout for all | PSTN audio, SIP rooms, recording composites |
| Hybrid | P2P for 1:1, SFU when the third person joins; MCU only for gateways | Saves SFU egress on 1:1 calls | A media-path switch mid-call (a brief glitch) | Large consumer products |

**Choice:** SFU for every meeting of 3 or more; P2P for 1:1 when ICE finds a direct path, otherwise
the 1:1 call goes through an SFU (which then is the relay). Assume 30% of meetings are 1:1: they are
2 × 30% × 40M × 40 min ≈ 0.96 × 10⁹ participant-minutes, only 12% of the total, because a 1:1 call
has 2 people and the average meeting 5; with ~85% connecting
directly, P2P removes ~10% of SFU egress.

**SFU capacity is packets, crypto and memory.** Per forwarded packet the SFU decrypts once on ingress
(SRTP), then for each subscriber rewrites headers (SSRC, sequence numbers and timestamps when it
switches layers), encrypts with that subscriber's key and sends: ~4–5 µs of CPU per output packet with
batched syscalls (assumption; kernel-bypass or GSO lowers it). The 20 Gbps planning point is ~3.0M
egress packets/s with audio DTX (~4.3M without, section 2), so audio, not video, decides whether the
box fits; an audio-heavy box saturates on packets first (Discord's ~141k packets/s per server at
~0.26 Gbps). Per-subscriber state (BWE, NACK history of the last ~1 s of packets, layer selector) is
a few hundred KB, so 13,000 participants ≈ a few GB of RAM: memory is not the limit.

**Placement.** A new meeting goes to the participant's nearest region (anycast/GSLB,
[`networking`](../networking/) section 11), then to a box chosen by **power of two choices** on
predicted egress (`PowerOfTwoChoices` in [`networking/lb.hpp`](../networking/lb.hpp), section 8): pick
two boxes at random and take the less loaded one. That avoids most bad picks, while
"least loaded" herds every new meeting onto the box that just reported a low number. Scheduled large
meetings declare their expected size, so the placement reserves capacity or a cascade up front
instead of discovering it at 10:00:00.

### 6.2 Simulcast, SVC, per-subscriber layer selection and congestion control

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Single stream | One encode at one bitrate | Cheapest uplink | The weakest receiver drags everyone down, or the server must transcode | 1:1 |
| Simulcast | 3 independent encodes (180p/360p/720p); SFU picks one per subscriber | Works with any codec incl. hardware H.264; simple SFU | 1.43x uplink; 3 encoders; a layer switch needs a keyframe | **Default for compatibility** |
| SVC (VP9/AV1 spatial + temporal layers) | One layered stream; SFU drops layers it does not need | Less uplink than simulcast (layering costs roughly 10–30% over a single layer at equal quality); temporal down/up-switching is instant | Codec and hardware-encoder support uneven; SFU must parse the dependency descriptor | Modern clients, large meetings |
| Server transcoding | Server re-encodes per receiver | Perfect fit for each receiver | CPU, latency, breaks E2EE | Gateways only |

**Choice:** simulcast with temporal layers (VP8 or H.264) as the baseline everybody can do, SVC (VP9
or AV1) where both ends support it. The SFU treats both the same way: a set of (spatial, temporal)
layers per track.

**Per-subscriber layer selection is a knapsack against the downlink estimate**: fill a bag of limited
size with the most valuable things, here simply in order of value. Example: a subscriber's
estimated downlink is 1.2 Mbps, the layout shows one speaker large and 8 thumbnails.

1. Audio first: forward only the 3 loudest speakers (the SFU reads the RFC 6464 audio-level header
   extension without decoding): 3 × 32 kbps ≈ 0.1 Mbps.
2. Screen share, if any, next (text must stay readable; drop its frame rate, not its resolution).
3. Active speaker: 720p (1.5 Mbps) does not fit, so 360p: 0.5 Mbps.
4. Thumbnails at 180p: 0.6 Mbps buys 4 of 8; the other 4 show a static avatar until bandwidth allows.
5. Total 1.2 Mbps. Never send more than the rendered size (`rendered_px`), never send a layer of a
   track that is off-screen, and tell publishers to **pause** layers nobody subscribes to (saves their
   uplink and CPU).

**Congestion control (GCC, the algorithm in libwebrtc).** Receivers report per-packet arrival times
(transport-wide congestion control feedback); the sender's **delay-based** estimator filters the
one-way delay gradient (the slope of a trendline over recent packet groups: if delay keeps rising, a
queue is filling somewhere) and an overuse detector with an
adaptive threshold drives an increase/hold/decrease state machine (decrease to ~85% of the measured
receive rate). A **loss-based** controller backs it up: increase while loss < 2%, hold between 2% and
10%, cut in proportion above 10%. The SFU runs this **per downlink** (it is the sender toward each
subscriber) and feeds the estimate into the layer selector above; the publisher's GCC uses the SFU's
feedback on the uplink and drops its top simulcast layer when the uplink shrinks. Up-switching needs
evidence: the SFU probes with padding or retransmissions before moving a subscriber to a higher
layer, and switches only at a keyframe (simulcast, spatial SVC) or a temporal-layer switch point.

**Loss and jitter.**

- **Jitter buffer:** adaptive (libwebrtc's NetEQ for audio), sized near a high percentile (~p95–p97)
  of recent delay variation; packets later than the buffer are lost for playout. Too shallow →
  concealment; too deep → latency. If 19 of 20 packets vary by at most 20 ms and one comes 60 ms late,
  a 20 ms buffer loses 5% of the audio, and a 60 ms buffer loses nothing but delays every word by 40 ms
  more. Audio stretches or compresses playout slightly to move the target
  without gaps.
- **NACK + retransmission** works when RTT is smaller than the jitter buffer headroom: at 40 ms RTT a
  video packet can be resent in time; across an ocean (~80 ms RTT) it often cannot from the far SFU,
  which is one reason to cascade and recover loss on the short local leg.
- **FEC:** Opus in-band FEC or RED for audio (redundancy costs tens of percent of a tiny bitrate);
  FlexFEC/ULPFEC for video under random loss. **PLI/FIR** keyframe requests for unrecoverable video,
  coalesced at the SFU (6.4).

### 6.3 Connectivity: ICE, STUN, TURN and relay cost

ICE gathers candidates (host addresses, the server-reflexive address learned from STUN, relayed
addresses from TURN), pairs them and runs connectivity checks, picking the best pair that works.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Direct UDP via STUN | Client learns its public mapping; peers send UDP directly | Cheapest, lowest latency | Fails behind symmetric NATs and UDP-blocking firewalls | P2P first attempt |
| TURN over UDP | A relay allocates an address and forwards both directions | Works through symmetric NATs | Relay pays ingress + egress; an extra hop | P2P fallback |
| TURN over TLS on 443 | Media tunneled through TLS/TCP to the relay | Passes strict firewalls and many proxies | TCP retransmission and head-of-line blocking add latency spikes under loss | Locked-down corporate networks |
| Clients connect straight to the SFU (public IP, ICE-lite), UDP plus ICE-TCP or TLS on 443 | The SFU is the server end of every leg | No separate relay hop for SFU meetings; NAT type is irrelevant because the client always dials out | SFU must accept TCP; TCP legs need care in BWE | **Default for SFU meetings** |

**Choice:** for SFU meetings, the client dials the SFU directly over UDP (any NAT allows outbound UDP
and the reply), falling back to TCP/TLS on 443 to the SFU or a co-located TURN on the same edge.
Microsoft documents the same shape for Teams: media over UDP 3478–3481 to its relays and media
processors, with TCP 443 as a last-resort fallback that degrades quality. Dedicated TURN relays are
needed mainly for P2P 1:1 calls.

**Relay cost.** A *separate* (third-party or remote) relay forwards its participant's upload to the
SFU **and** everything it downloads from the SFU, so billed relay egress per relayed participant is
(1 + (n − 1)) streams, the third-party formula of `turn_cost_per_month` in
[`networking/rtc.hpp`](../networking/rtc.hpp) (an "up + down = 2 streams" model says 2 where an 8-person
call pays for 8, too low by a factor n/2 = 4; networking section 15 prices it at \$9k–\$36k/month per
million meeting-minutes a day for 4-person 1 Mb/s calls at 5–20% relayed). A relay co-located with
the SFU adds ~0 internet egress (the colocated case of the same function): the SFU pays the downlink
anyway and the
relay↔SFU legs are internal. Here the upload is the 2.18 Mbps simulcast +
audio and the n − 1 downloaded streams sum to the 1.5 Mbps average downlink. If 10% of
participants needed a separate relay (an assumption; it varies by market and
by how many networks block UDP), relayed traffic would be 16.7M × 10% × (2.18 + 1.5) Mbps = 6.1 Tbps
at peak. On cloud egress at an assumed \$0.05/GB: ~2 Tbps average × 2.63 × 10⁶ s ÷ 8 = 670 PB/month
≈ **\$34M/month**; on your own edge at an assumed \$0.50 per Mbps-month: 6.1 Tbps ≈ \$3M. With the
SFU acting as the relay and TURN used only for failed P2P (~1% of traffic), it is a rounding error.
Keep TURN credentials short-lived (section 3) and rate-limit allocations per user: an open relay is a
free anonymizing proxy for attackers.

### 6.4 Cascaded SFUs, meeting placement and large meetings

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| One SFU per meeting, first joiner's region | Everyone dials one box | Simple; one owner of all media state | Far participants get long RTT, slow loss recovery; meeting size capped by one box | Small single-region meetings |
| Cascaded SFUs | Each participant joins the nearest edge; edges exchange the needed (track, layer) once over the backbone | Short last-mile RTT, local NACK and BWE; meetings larger than one box; region isolation | Inter-SFU routing and state; an extra hop | **Default for multi-region and large** |
| SFU tree for webinars | Origin SFU → relay SFUs → edge SFUs | 100k view-only attendees at real-time latency | Depth adds a few ms per hop; more boxes to coordinate | Webinars, interactive Q&A |
| Hand off to CDN streaming (LL-HLS/DASH) | Transcode once, segment, serve from CDN | Cheapest per viewer, millions of viewers | 2–10 s of latency, no interactivity | View-only beyond ~10k |

**Where cascading pays.** Cross-region bandwidth equals the number of **distinct** (track, layer)
pairs needed remotely, not the number of remote viewers. A 1,000-person all-hands with 400 viewers in
Europe watching a US speaker: without a cascade, 400 × 1.5 Mbps = **600 Mbps** crosses the Atlantic
on 400 long legs; with one, the speaker's layers cross once, ≤ **2.15 Mbps**. For a 10-person
meeting split 5/5, the bandwidth saving is small (5 tracks once vs 5 × 5 subscriptions), and the win
is latency: each participant's retransmissions and bandwidth estimation run on a 20 ms leg instead
of an 80 ms one, and the long haul uses your backbone instead of the public internet.

**Large meetings (up to 1,000 interactive).**

- **Last-N video:** forward video only for the N most recent speakers plus the subscriber's visible
  gallery page; audio only for the top 3 speakers by audio level. Egress per subscriber stays ~1–2
  Mbps however big the meeting.
- **Subscriptions follow the viewport:** a gallery page change subscribes to 25 new tracks at 180p
  and unsubscribes the old ones.
- **Join storms and keyframes:** 1,000 people joining at 10:00:00 ≈ 17 joins/s for a minute; each
  new subscriber needs a keyframe from every publisher it watches, and keyframes are several times
  the size of delta frames. The SFU coalesces keyframe requests (at most one per publisher layer per
  ~0.5–1 s) and the publisher's encoder ignores the rest.
- **Roster fan-out:** 1,000 joins × 1,000 receivers = 1M roster messages in a minute; batch diffs
  every 500 ms (120 batches × 1,000 = 120k messages) and send counts, not full lists, to attendees
  of huge meetings.
- **Webinars:** panelists publish; attendees only subscribe. 100k attendees × 1.5 Mbps = 150 Gbps:
  an SFU tree whose edge layer is 150 ÷ 20 = 7.5 boxes at full load, **~11 edge boxes in total**
  at the 70% target (150 ÷ 14 Gbps), spread 2–4 per region over the attendees' 3–4 regions (the
  30% headroom absorbs one box's loss), or LL-HLS through a CDN when 2–10 s of delay is acceptable
  ([`10-video-streaming.md`](10-video-streaming.md)). "Promote to panelist" moves
  one attendee from the subscribe-only path to a publishing leg.

**Placement and ownership.** The meeting controller is chosen by consistent hashing of the
`meeting_id` over the controller fleet and holds a lease with a fencing epoch in the directory; when
the meeting outgrows its box or gains a far region, the controller adds an SFU and a cascade link
and redirects new joiners there. Running media never depends on the controller: if it dies, SFUs keep
forwarding with their last rules and a new controller (higher epoch) rebuilds state from the Redis
snapshot and the SFUs' reports (static stability, [`reliability`](../reliability/) section 14).

### 6.5 End-to-end encryption vs recording and server features

By default WebRTC media is encrypted **hop by hop**: DTLS-SRTP between client and SFU, so the SFU can
decrypt. That is what allows server recording, transcription, PSTN mixing and MCU layouts, and it
means the provider can technically access media.

| Option | How it works | Pros | Cons | When |
|---|---|---|---|---|
| Hop-by-hop DTLS-SRTP | Each leg has its own keys; the SFU decrypts and re-encrypts | Every server feature works | Provider can access media | Default meetings |
| E2EE with SFrame (RFC 9605) via insertable streams / WebRTC Encoded Transform; keys from MLS (RFC 9420) | Clients encrypt each encoded frame before packetization; the SFU still sees RTP headers, audio level and the dependency descriptor, enough to forward and select layers | Provider cannot decrypt media; SFU, simulcast and SVC still work | No server recording, transcription, PSTN mixing or MCU; key changes on every join/leave; metadata (who speaks when, frame sizes) visible | Sensitive meetings, opt-in |
| E2EE + a customer-controlled recorder member | A recording client joins the group and holds keys | E2EE plus compliance recording | Trust moves to whoever runs that client | Regulated customers |
| Server mixing (MCU) | Server decodes everything | Maximum interop | Incompatible with E2EE | PSTN, legacy SIP |

**Choice:** hop-by-hop by default; E2EE as a per-meeting option that visibly disables the features it
breaks (Zoom's E2EE mode likewise turns off cloud recording and other server-side features).

**The mechanics and their costs.**

- **Overhead:** SFrame adds a short header and an authentication tag **per frame**, not per packet.
  For a 500 kbps, 30 fps video frame (~2,100 bytes) a 16-byte tag is < 1%; for an 80-byte, 20 ms
  Opus frame it is 20%, which is why RFC 9605 also defines AES-CTR + HMAC suites with truncated tags
  (down to 4 bytes) suited to audio.
- **Key distribution:** with MLS, a member add or remove is a commit that costs $O(\log n)$
  encrypted keys (the members sit at the leaves of a binary tree; for 1,000 of them it is 10 levels
  deep, so one change renews ~10 keys, not 1,000)
  and produces a new epoch secret; each sender derives its SFrame key from it. Removing a
  member must rotate keys so the leaver cannot decrypt future media; a 1,000-person meeting with 5
  joins/s would change epochs 5 times a second, so batch membership changes into one commit every
  ~1–2 s and accept that a joiner hears audio only after the next commit.
- **Identity:** the server must not be able to add a silent member. Clients verify each other's
  identity keys (key fingerprints, key transparency) and show the member list derived from the
  cryptographic group, not from the server's roster.
- **Recording under E2EE** is a client-side or customer-run recorder; transcription and live captions
  move to devices.

**Recording without E2EE.** Do not run an MCU for every recorded meeting. The SFU already has every
packet: write one layer per track (e.g. 360p, 0.5 Mbps) plus all audio to object storage as raw RTP
or containerized track files (multipart uploads, [`blob_storage`](../blob_storage/) section 10), then
composite asynchronously on spot CPU, or only when someone presses play. A 5-person meeting's raw
tracks are ~2.5 Mbps vs ~1 Mbps composite, so raw tracks are kept for days, composites for the
retention period.

---

## 7. Scaling and evolution

| Growth | What breaks | Fix |
|---|---|---|
| 10x participants | Egress (250 Tbps peak), peering capacity, SFU fleet | Own backbone and peering in more metros; AV1/SVC to cut bits; layout-driven layer caps |
| 10x meeting size (10k interactive) | One controller's roster fan-out, keyframe storms, MLS epochs | Hierarchical rosters (counts, not lists), stage model, SFU trees, epoch batching |
| New regions | Latency for users far from any SFU | Edge SFUs in more metros (small boxes) with cascade to regional hubs |
| AI features (captions, translation, summaries) | Need server access to audio | Server-side for non-E2EE meetings; on-device for E2EE; GPU pools sized from talk-minutes |
| Spatial audio, 4K screen share | Bitrate per subscriber | Per-subscriber layer caps; screen share via SVC temporal layers |

**Multi-region.** Media is per-region by nature (edges near users, cascades between them). Control
state is per meeting and lives in the region of the meeting's controller; the directory is replicated
globally with per-key strong consistency so two regions never create the same live meeting twice. A
region failure moves its participants to the next-nearest edge via ICE restart and DNS/anycast
failover; meetings continue with a few seconds of interruption for those participants.

---

## 8. Reliability and failure modes

| Failure | Detection | Mitigation | User impact |
|---|---|---|---|
| SFU box dies | Missing heartbeats; clients see no media for ~1 s | Controller assigns a new box; clients ICE-restart to it; publishers re-send keyframes | 2–3 s freeze/silence for that box's participants |
| Cascade link degrades | Inter-SFU RTT/loss | Reroute via another region's SFU or the public internet | Brief quality drop for remote participants |
| Meeting controller dies | Lease expiry | New controller with higher epoch from the snapshot; media unaffected | Roster/mute actions pause seconds |
| Signaling server dies | WebSocket close | Clients reconnect with last `seq`; media unaffected | None visible except delayed roster updates |
| Client network degrades | BWE drop, loss | Layer down-switch, audio priority, FEC | Lower resolution, audio intact |
| UDP blocked | ICE checks fail | TCP/TLS 443 to SFU or TURN | Higher latency under loss |
| Join storm at the top of the hour | Join rate, keyframe rate | Rate-limit joins per meeting, coalesce keyframes, pre-place scheduled meetings | Joins take longer |
| Region outage | Health checks, GSLB | Fail over to the next region; ICE restart | Seconds of interruption; higher latency |
| Bad client release (e.g. encoder bug) | Freeze rate per client version | Staged rollouts, kill switch to a safe codec config | Limited to the canary cohort |
| Directory split (two owners) | Epoch conflict | Fencing: SFUs and signaling reject the older epoch | None if fencing works |

**Static stability.** The data plane (SFUs forwarding to subscribed participants) keeps working when
every control component is down; only joins, roster changes and layout requests wait. Load
shedding at joins (429 with retry) protects the media of meetings already in progress
([`reliability`](../reliability/) sections 6 and 14).

---

## 9. Security, privacy and abuse

- **Meeting access:** unguessable meeting IDs plus passcodes, waiting rooms, authenticated-only
  meetings for enterprises, host lock; join rate limits per meeting and per IP (the "zoombombing"
  class of abuse is an access-control problem first).
- **Transport:** DTLS-SRTP always; signaling over TLS; join tokens short-lived and bound to meeting and
  role; SFUs check the token's epoch and role before forwarding a participant's media.
- **E2EE:** per 6.5, with identity verification so the server cannot inject members.
- **IP privacy:** participants see the SFU's address, not each other's (P2P mode exposes IPs; offer a
  "relay only" setting, which is one reason Discord routes all media through its servers).
- **Abuse of infrastructure:** ephemeral TURN credentials, allocation quotas, no relaying to private
  address ranges.
- **Recordings:** encrypted at rest with per-tenant keys, retention policies, consent notification to
  all participants when recording starts, data residency for recordings and transcripts.

---

## 10. Observability and SLOs

Quality is measured **at the clients**: the SFU sees packets it forwarded, not the freeze the user saw.
Every client sends a stats sample every 10 s (RTT, jitter, loss before and after recovery, concealed
audio ms, freezes, decode time, layer, network type, client version) → 1.7M events/s at peak.

| SLI | SLO |
|---|---|
| Join success rate | ≥ 99.99% |
| Join time (click to first remote audio) | p50 < 1 s, p95 < 3 s |
| Mouth-to-ear latency estimate (RTT/2 + jitter buffer + device) | p95 < 200 ms same continent, < 300 ms intercontinental |
| Audio concealment | < 1% concealed on 95% of call-minutes |
| Video freezes > 500 ms | < 1 per 10 participant-minutes at p95 |
| Unexpected disconnects | < 0.1% of sessions |
| Recovery after SFU failure | p99 < 3 s |

- **Dimensions that matter:** network type (Wi-Fi, cellular, wired), client version, region, ISP and
  ASN, SFU box, codec, TCP vs UDP. Most quality incidents are a slice: one ISP's peering, one client
  release, one box.
- **Percentiles from sketches**, merged across regions ([`observability`](../observability/) sections
  4–5, [`observability/sketches.hpp`](../observability/sketches.hpp)); burn-rate alerts on join success
  and freeze rate ([`observability`](../observability/) section 12,
  [`observability/slo.hpp`](../observability/slo.hpp)).
- **Server dashboards:** egress and packets/s per box, CPU per packet, keyframe request rate, cascade
  link RTT and loss, TURN allocation rate, joins/s per region.

---

## 11. Cost

Assumptions (approximate, state them in the interview): owned SFU servers in colocation ≈ \$1,200
per box-month all-in; IP transit and peering blended ≈ \$0.50 per Mbps-month at the 95th percentile
(which for a daily business-hours peak is close to the peak); object storage \$0.02 per GB-month;
CPU \$0.02 per core-hour; cloud egress list price ≈ \$0.05 per GB at very high volume.

| Item | Arithmetic | Monthly |
|---|---|---|
| Bandwidth (own network) | 25 Tbps × \$0.50 per Mbps | ≈ \$12.5M |
| SFU fleet | 2,000 boxes × \$1,200 | ≈ \$2.4M |
| Recording compositing | 2M/day × 40 min ÷ 1,440 = 55.6k concurrent × 2 cores × \$0.02 × 730 | ≈ \$1.6M |
| Recording storage | 18 PB (30-day average retention) × \$0.02/GB | ≈ \$0.36M |
| Signaling, controllers, API, directory, telemetry | ~600 servers | ≈ \$0.7M |
| TURN for P2P fallback | ~1% of traffic ≈ 0.25 Tbps of relay egress (each relayed 1:1 leg = 1 + (n − 1) = 2 streams) × \$0.50 per Mbps ≈ \$0.13M, plus relay servers | ≈ \$0.2M |
| **Total** | | **≈ \$17.8M** |

Per unit: 8 × 10⁹ × 30 = 2.4 × 10¹¹ participant-minutes/month → **≈ \$0.07 per 1,000
participant-minutes**. The same egress bought as cloud egress: average 25 ÷ 3 ≈ 8.3 Tbps × 2.63 ×
10⁶ s ÷ 8 = 2.7 EB/month × \$0.05/GB ≈ **\$137M/month**, 8x the whole bill: at this scale owning
the network edge and peering is the architecture, not an optimization.

**Levers, largest first:**

1. **Bits per subscriber.** Bandwidth is ~70% of the bill. Cap layers by rendered size, pause video
   for hidden tabs and minimized windows, last-N in big meetings: cutting the average downlink from
   1.5 to 1.2 Mbps saves ~\$2.5M/month.
2. **Codec efficiency.** AV1 or VP9 SVC deliver the same quality at noticeably fewer bits than VP8/H.264
   (often quoted at roughly 30% or more, content-dependent), at the cost of encoder CPU on clients.
3. **Peering** with the ISPs where your users are, instead of transit.
4. **Recording**: composite on demand instead of always (most recordings are never watched).
5. **P2P for 1:1** removes ~10% of SFU egress.

---

## 12. What great looks like: senior vs staff vs principal

| Dimension | Senior | Staff | Principal |
|---|---|---|---|
| Scope / requirements | Clients send video to a server that sends it to everyone | SFU with simulcast, signaling vs media planes, latency SLOs in ms | Topology by meeting size (P2P, SFU, cascade, CDN); E2EE as a product trade-off; quality measured at clients |
| Data & storage | Store meetings and recordings | Live state in a leased per-meeting owner; raw-track recording | Recording strategy driven by watch rates; residency and retention for recordings and transcripts |
| Scaling | More media servers | Per-subscriber layer selection, cascades, last-N, keyframe coalescing | Egress as the unit of capacity and cost; layout and codecs as capacity knobs; packets/s sizing |
| Failure handling | Reconnect | ICE restart to a new SFU in seconds, controller failover with fencing | Static stability: media survives control-plane loss; join-storm admission; per-client-version canaries |
| Cost / operability | Servers are the cost | \$ per participant-minute, TURN costs | Owning edge and peering vs cloud egress (8x); bits per subscriber as the KPI |
| Evolution | Add features | SVC/AV1, E2EE option | AI features vs E2EE, webinars to CDN, regional edges, protocol evolution (WebTransport, MoQ) |

**Principal-only insights**

- **The receiver's downlink decides what gets sent.** Every meeting is N congestion-controlled
  downlinks, and the SFU's layer allocator is the product's quality and cost engine at once. Design
  it first, the topology second.
- **The UI is a capacity decision.** Gallery size, thumbnail resolution, hidden-tab behaviour and
  last-N change egress by tens of percent; product and infrastructure teams must own that knob
  together, with \$ per participant-minute on the dashboard.
- **Bandwidth economics decide build vs buy.** At 25 Tbps, cloud egress at list prices would cost ~8x
  the whole bill of section 11; at small scale, a managed SFU/CPaaS is cheaper than any network team
  you would hire. Know where the crossover is for your company.
- **E2EE is a feature trade, not a checkbox.** It removes recording, transcription, PSTN and every
  future server-side AI feature for that meeting; ship it as an explicit mode with the trade-offs
  visible, and invest in on-device alternatives.
- **Do not build** your own codec, your own congestion controller from scratch or an MCU fleet for
  layouts. Build placement, the layer allocator, cascading, the quality telemetry pipeline and the
  network edge: those are the differentiators.
- **Measure quality where the human is.** Server health can be green while one ISP's peering drops
  2% of packets for a city; client telemetry sliced by ASN and client version is the only reliable
  pager for media quality.

---

## 13. Common mistakes and red flags

- Proposing a mesh for group calls, or an MCU for every meeting.
- Routing media through the signaling WebSocket, or through TCP by default.
- One bitrate for everyone (no simulcast/SVC), or the server sending 720p to thumbnails.
- No numbers for egress; treating the SFU as CPU-bound by bitrate instead of packets.
- Ignoring the latency budget (adding a transcoding hop, a deep buffer or a cross-ocean leg for loss
  recovery).
- Treating TURN as free, or using long-lived TURN credentials.
- Claiming E2EE while also offering server-side recording and transcription in the same meeting.
- Monitoring server metrics only, with no client-side quality telemetry.

---

## 14. Follow-up questions

1. **Why not use P2P mesh for small group calls to save server cost?**

   <details><summary>Answer</summary>

   Uplink and encoder cost grow with $N - 1$: at 5 participants a client uploads 6 Mbps and encodes 4
   streams, beyond many home and mobile uplinks and battery budgets, and the slowest uplink limits what
   everyone gets. It also exposes IP addresses and requires TURN for symmetric NATs. P2P is worth it for
   1:1 calls with a direct path (~10% of SFU egress saved); from 3 participants the SFU wins.

   </details>

2. **A participant on a 1 Mbps downlink joins a 9-person meeting. What do they receive and send?**

   <details><summary>Answer</summary>

   The SFU's estimate for their downlink drives the allocator: top-3 audio (~0.1 Mbps), the active
   speaker at 360p (0.5 Mbps) or 180p, and as many 180p thumbnails as fit (2–3), avatars for the rest.
   On the uplink their GCC estimate may drop the 720p simulcast layer so they send 180p + 360p. As the
   estimate grows, the SFU probes and upgrades one track at a time.

   </details>

3. **An SFU box dies with 13,000 participants on it. What happens?**

   <details><summary>Answer</summary>

   Clients notice missing media within ~1 s (no packets, no RTCP) and SFUs' heartbeats stop. The
   controller of each affected meeting picks a new box (power of two choices in the same region) and
   tells clients through signaling; clients ICE-restart to it, re-publish, and the new box requests
   keyframes. Target: < 3 s of freeze. Spread meetings so that one box failure is many small
   interruptions, and rate-limit the reconnect herd (jittered retries, admission at the new boxes).

   </details>

4. **How do you run a 1,000-person all-hands with 5 presenters?**

   <details><summary>Answer</summary>

   Stage model: 5 publishers, 995 subscribers; audio from the stage plus a moderated "raise hand"
   promotion path. Cascade per region so each presenter's layers cross regions once; each region's
   edge boxes fan out. Pre-place it from the calendar (expected size), batch roster updates, coalesce
   keyframe requests during the join storm, and offer LL-HLS overflow for view-only attendees if the
   audience grows past the SFU plan.

   </details>

5. **Why do layer switches cause keyframe storms, and how do you prevent them?**

   <details><summary>Answer</summary>

   A subscriber switching up to a simulcast layer (or a new spatial SVC layer) cannot decode until a
   keyframe arrives, so the SFU requests one from the publisher; with many subscribers switching, or
   many joiners, requests multiply, and keyframes are several times larger than delta frames, spiking
   the publisher's uplink. Coalesce requests per publisher layer (at most one per ~0.5–1 s), schedule
   up-switches to piggyback on the next periodic keyframe, and use temporal-layer switches, which need
   no keyframe, where possible.

   </details>

6. **Why UDP? What do you do on networks that block it?**

   <details><summary>Answer</summary>

   Real-time media prefers a lost packet to a late one; TCP retransmits and blocks later data behind
   the lost segment (head-of-line), turning 1% loss into stalls of an RTT or more, and stacks its
   congestion control under GCC's. When UDP is blocked, fall back to ICE-TCP or TLS on 443 directly to
   the SFU (or a co-located TURN), accept the quality hit, and measure the fraction of TCP sessions per
   customer network so their IT can open UDP (Microsoft's Teams guidance asks for UDP 3478–3481 for
   exactly this reason).

   </details>

7. **How can you offer E2EE and still let a customer record?**

   <details><summary>Answer</summary>

   Only a member of the cryptographic group can decrypt, so recording must happen at a client: the
   host's device, or a customer-operated recorder that joins as a visible member and stores to the
   customer's storage. The server never gets keys. Transcription and summaries likewise move to the
   devices or the customer's recorder. Be explicit in the UI that the recorder is a participant.

   </details>

8. **How does the SFU detect the active speaker without decoding audio?**

   <details><summary>Answer</summary>

   Clients put an audio-level value in an RTP header extension (RFC 6464) on every audio packet, which
   the SFU reads even when the payload is encrypted. A smoothed score over a short window (with
   hysteresis so the speaker does not flicker) drives active-speaker events, top-3 audio forwarding and
   last-N video. Under E2EE this level is metadata the server still sees.

   </details>

9. **How do you know call quality got worse after a release?**

   <details><summary>Answer</summary>

   Client telemetry sliced by client version: freeze rate, concealment, join time and crash rate,
   compared between the canary cohort and the control on the same networks and regions. Releases go
   out in stages with automatic halts on regressions; server-side metrics alone would miss encoder or
   jitter-buffer bugs.

   </details>

10. **How do you keep audio and video in sync (lip sync)?**

    <details><summary>Answer</summary>

    Each RTP stream has its own timestamp clock; RTCP sender reports map those timestamps to a common
    wall-clock time per sender, so the receiver can align audio and video from the same participant and
    delay whichever arrives earlier (usually audio waits for video's larger jitter buffer). The SFU must
    forward sender reports consistently when it rewrites timestamps during layer switches, or lip sync
    breaks after every switch.

    </details>

### Variants to practice

1. **Audio-only voice channels for a gaming platform: 10M concurrent users, rooms of 2–50, many people idle but connected.**

   <details><summary>What changes</summary>

   Bits stop mattering and packets take over: 10M users × an average of ~3 active speakers forwarded
   to each listener × 50 packets/s (20 ms Opus frames) ≈ 1.5G packets/s of egress at ~32 kbps per
   stream, so boxes are sized by packets/s and per-packet crypto (Discord's ~141k packets/s per server
   at ~0.26 Gbps). The decision that flips is the per-packet path: discontinuous transmission (no
   packets during silence) and forwarding only the top speakers cut packets more than any bitrate
   change, and kernel-bypass or batched I/O matters more than NIC speed. Rooms are tiny, so cascading
   is rare; placement packs rooms by packets/s, and idle-but-connected users cost only signaling
   connections ([`networking`](../networking/) section 14, [`estimation`](../estimation/) on sizing by
   the binding resource).

   </details>

2. **A 100,000-viewer company town hall with 5 presenters, live Q&A and a 2-second latency requirement for viewers.**

   <details><summary>What changes</summary>

   100k × 1.5 Mbps = 150 Gbps of egress: an SFU tree (origin → regional relays → ~11 edge boxes
   in total at the 70% target, 2–4 per region, as in 6.4) can meet 2 s easily,
   while LL-HLS through a CDN is cheaper but typically sits at 2–5 s,
   so the latency requirement flips the choice toward the SFU tree for the main stream, with HLS as
   overflow. Viewers subscribe to one composite-free stream (the active presenter) at a layer chosen
   per viewer, so the per-viewer allocator still runs but with one track. The new bottleneck is the
   control plane: 100k joins in a few minutes need admission at ~1k joins/s per region, roster counts
   instead of lists, and Q&A as a moderated signaling channel. Promotion of a viewer to the stage moves
   them to a publishing leg with a sub-second handoff ([`10-video-streaming.md`](10-video-streaming.md),
   [`reliability`](../reliability/) section 6 on admission control).

   </details>

3. **A regulated customer requires E2EE in every meeting and also mandatory compliance recording and retention for 7 years.**

   <details><summary>What changes</summary>

   The default of 6.5 flips: hop-by-hop with server recording is not allowed, so recording happens at a
   customer-operated recorder that joins every meeting as a visible MLS member and writes encrypted
   tracks to the customer's own object storage with object lock/retention ([`blob_storage`](../blob_storage/)
   section 11). The new bottleneck is availability of that recorder: a meeting cannot start (or must
   warn) if the recorder is absent, so it becomes a highly available service in the customer's
   environment with its own SLO. Key epochs change on every join/leave and the recorder must keep up;
   batch commits every ~1–2 s. PSTN dial-in and server transcription are disabled for these meetings, and
   the platform's audit log records who was in the cryptographic group, not just the roster
   ([`security`](../security/)).

   </details>

4. **The next growth market is mobile-first: 300 kbps downlinks, 5% random loss and 150 ms RTT on cellular networks.**

   <details><summary>What changes</summary>

   At 150 ms RTT, NACK-based recovery usually misses a jitter buffer sized for interactivity, so the
   decision that flips is loss recovery: FEC (Opus in-band FEC or RED for audio, FlexFEC for video)
   replaces retransmission as the primary tool, paying ~20–50% overhead on small bitrates. The 300 kbps
   budget means audio (~32 kbps plus FEC) is protected first, video defaults to 180p with temporal
   layers (7.5–15 fps), and gallery thumbnails become avatars. Edge SFUs move closer to the mobile
   carriers (in-country PoPs) to cut RTT, and the allocator's loss-based controller must not mistake
   random radio loss for congestion ([`networking`](../networking/) real-time media section,
   [`reliability`](../reliability/)).

   </details>

---

## 15. Real-world references

- **Discord:** Jozsef Vass, *How Discord Handles Two and Half Million Concurrent Voice Users using
  WebRTC*, Discord blog, 2018: all media through servers (protects users' IPs, enables moderation), a
  C++ SFU, Elixir signaling, a minimal session setup instead of full SDP, more than 850 voice servers in
  13 regions serving 2.6M concurrent voice users with 220 Gbps and 120M packets/s of egress.
- **Zoom:** the *Zoom Cryptography Whitepaper* (formerly *E2E Encryption for Zoom Meetings*), published
  on GitHub from 2020: the E2EE design and its trade-offs; Zoom documents that enabling E2EE disables
  features such as cloud recording. In April 2020 Zoom reported 300M daily meeting participants and
  later clarified that this counts participants, not unique users.
- **Microsoft Teams:** Microsoft Learn network guidance: media over UDP 3478–3481 to Teams relays and
  media processors, TCP 443 as a last-resort fallback that degrades quality; Call Quality Dashboard
  for client-measured quality.
- **WebRTC standards:** RFC 3550 (RTP, 2003), RFC 3711 (SRTP, 2004), RFC 5764 (DTLS-SRTP, 2010),
  RFC 7667 (RTP topologies, incl. SFU and MCU, 2015), RFC 8445 (ICE, 2018), RFC 8489 (STUN, 2020),
  RFC 8656 (TURN, 2020), RFC 6464 (audio level header extension, 2011), RFC 6716 (Opus, 2012),
  RFC 9420 (MLS, 2023), RFC 9605 (SFrame, 2024); W3C WebRTC 1.0 (Recommendation, 2021) and WebRTC
  Encoded Transform (insertable streams). Google open-sourced the WebRTC code base in 2011.
- **Congestion control:** Carlucci, De Cicco, Holmer and Mascolo, *Analysis and Design of the Google
  Congestion Control for Web Real-time Communication (WebRTC)*, ACM MMSys 2016; the IETF draft
  *A Google Congestion Control Algorithm for Real-Time Communication* (draft-ietf-rmcat-gcc).
- **Latency targets:** ITU-T Recommendation G.114, *One-way transmission time*, 2003.
- **Open-source SFUs:** Jitsi Videobridge (with Octo for cascading bridges across regions), mediasoup,
  LiveKit (built on the Pion WebRTC stack), Janus.
- **Cloudflare:** Cloudflare Calls (announced 2022), an SFU running on Cloudflare's anycast network
  instead of in a few central regions.

Related designs: [`06-chat-system.md`](06-chat-system.md) (WebSocket connection servers and presence),
[`10-video-streaming.md`](10-video-streaming.md) (the CDN path for view-only audiences),
[`20-collaborative-editor.md`](20-collaborative-editor.md) (real-time state per session with a single
owner).
