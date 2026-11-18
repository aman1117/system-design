"""
Failure detection and group membership, built from scratch on simulated time: the phi accrual
failure detector (Hayashibara, Defago, Yared and Katayama, SRDS 2004) and SWIM (Das, Gupta and
Motivala, DSN 2002), the two detectors behind Cassandra, Akka, Consul, Serf and Nomad.

Every replication scheme in this folder starts with "is that node dead?". A crashed node and a
slow one look the same from outside, so no detector is both complete (every crash detected)
and accurate (no live node ever suspected). Each design below picks a different way to trade
detection time against false positives and network load.

  PhiAccrual         keeps a sliding window of heartbeat inter-arrival times, fits a normal
                     distribution and outputs phi = -log10(P(a heartbeat arrives even later));
                     the application picks a threshold (phi >= 8 means "about 1e-8 chance this
                     is a mistake" IF arrivals really are normal)
  FixedTimeout       the baseline: suspect after a constant silence
  heartbeat_link     a heartbeat stream with network jitter, loss and GC-like sender pauses
  detector_run       replays a stream through a detector: mistakes (live node suspected) and
                     detection time (crash just after a heartbeat was sent, as in the paper)

  Swim               the SWIM protocol on a lossy simulated network: every protocol period each
                     member pings one target (round-robin over a shuffled list); no ack before
                     the timeout -> ask k random members to ping-req it; still nothing at the end
                     of the period -> Suspect (or, without the suspicion subprotocol, Confirm
                     dead). Updates (Alive / Suspect / Confirm with incarnation numbers) are
                     piggybacked on pings and acks: infection-style dissemination, no extra
                     packets. A suspected member refutes by bumping its incarnation number.
  overrides          the paper's preference rules between Alive, Suspect and Confirm messages
  ProbeOrder         round-robin target selection that gives time-bounded completeness

Run:
    python replication/membership.py      (~2 s)
"""
from __future__ import annotations

import heapq
import math
import random
from collections import deque

# ------------------------------------------------------------------ phi accrual

_Z_CACHE: dict = {}


def normal_sf(z: float) -> float:
    """P(Z > z) for a standard normal Z, accurate far into the tail (erfc, not 1 - cdf)."""
    return 0.5 * math.erfc(z / math.sqrt(2.0))


def z_for_phi(phi: float) -> float:
    """The z with -log10(P(Z > z)) = phi, by bisection (P(Z > z) is monotone)."""
    if phi not in _Z_CACHE:
        lo, hi = -10.0, 40.0
        for _ in range(200):
            mid = (lo + hi) / 2
            if -math.log10(max(normal_sf(mid), 1e-320)) < phi:
                lo = mid
            else:
                hi = mid
        _Z_CACHE[phi] = (lo + hi) / 2
    return _Z_CACHE[phi]


class PhiAccrual:
    """The phi accrual failure detector of Hayashibara et al.

    phi(t_now) = -log10(P_later(t_now - T_last)), P_later(t) = 1 - F(t), F the CDF of a normal
    distribution whose mean and variance come from the last `window` inter-arrival times (kept
    with a running sum and sum of squares, as in the paper). `min_std_ms` and
    `acceptable_pause_ms` are Akka's two production guards: a floor on the standard deviation
    and a pause added to the mean, so that a very regular link does not get a hair trigger."""

    def __init__(self, window: int = 1000, min_std_ms: float = 0.0,
                 acceptable_pause_ms: float = 0.0):
        self.window = window
        self.min_std_ms = min_std_ms
        self.acceptable_pause_ms = acceptable_pause_ms
        self.intervals: deque = deque()
        self.total = 0.0
        self.total_sq = 0.0
        self.last = None

    def heartbeat(self, t: float) -> None:
        if self.last is not None:
            x = t - self.last
            self.intervals.append(x)
            self.total += x
            self.total_sq += x * x
            if len(self.intervals) > self.window:
                old = self.intervals.popleft()
                self.total -= old
                self.total_sq -= old * old
        self.last = t

    def mean_std(self):
        n = len(self.intervals)
        mean = self.total / n
        var = max(self.total_sq / n - mean * mean, 0.0)
        return mean + self.acceptable_pause_ms, max(math.sqrt(var), self.min_std_ms)

    def phi(self, t_now: float) -> float:
        """Suspicion level at time t_now: -log10 of the normal tail P(gap > t_now - last), with
        mean and std from mean_std() (the window plus Akka's acceptable pause and min std).
        Pure (no state change); grows monotonically with silence; clamps the tail at 1e-320.
        Hayashibara et al. 2004. README section 14; graded by check section 8 ("phi ==
        -log10 of the integrated normal tail", the 10^-k mistake-rate and fleet lines)."""
        mean, std = self.mean_std()
        p_later = normal_sf((t_now - self.last - mean) / max(std, 1e-9))
        return -math.log10(max(p_later, 1e-320))

    def timeout(self, threshold: float) -> float:
        """Silence after the last heartbeat at which phi reaches `threshold` (phi only grows
        between heartbeats, so a threshold on phi IS an adaptive timeout)."""
        mean, std = self.mean_std()
        return mean + std * z_for_phi(threshold)


class FixedTimeout:
    """Suspect after `timeout_ms` of silence, whatever the link looks like."""

    def __init__(self, timeout_ms: float):
        self.timeout_ms = timeout_ms
        self.intervals = [0]

    def heartbeat(self, t: float) -> None:
        pass

    def timeout(self, threshold: float = 0.0) -> float:
        return self.timeout_ms


def heartbeat_link(n: int, seed: int, interval_ms: float = 1000.0, jitter_ms: float = 5.0,
                   loss: float = 0.0, minor_gc: tuple = (0.0, 0.0),
                   major_gc: tuple = (0.0, 0.0)):
    """Send and arrival times of `n` heartbeats from one monitored process.

    The sender's timer fires every `interval_ms`; the network adds 1 ms + |N(0, jitter_ms)|
    and drops each heartbeat with probability `loss`. GC-like sender pauses: before a
    heartbeat, with probability minor_gc[0] the process stops for Exp(mean minor_gc[1]) ms,
    with probability major_gc[0] for a log-normal pause with median major_gc[1] ms (sigma 0.5);
    a paused process sends late and its timer then resumes from the late send."""
    rng = random.Random(seed)
    sends, arrivals = [], []
    t = 0.0
    for _ in range(n):
        t += interval_ms
        if minor_gc[0] and rng.random() < minor_gc[0]:
            t += rng.expovariate(1.0 / minor_gc[1])
        if major_gc[0] and rng.random() < major_gc[0]:
            t += major_gc[1] * math.exp(rng.gauss(0.0, 0.5))
        if rng.random() < loss:
            continue
        sends.append(t)
        arrivals.append(t + 1.0 + abs(rng.gauss(0.0, jitter_ms)))
    order = sorted(range(len(arrivals)), key=arrivals.__getitem__)
    return [sends[i] for i in order], [arrivals[i] for i in order]


def detector_run(sends: list, arrivals: list, detector, threshold: float = 8.0,
                 warmup: int = 1000) -> dict:
    """Replay a heartbeat stream through `detector`.

    mistakes: gaps after which the detector would already suspect the (live) process, i.e.
              next arrival - last arrival > the detector's timeout at that moment
    detect_ms: mean time from a crash right after sending heartbeat i (it still arrives) until
               suspicion, the worst case the paper measures: arrival_i + timeout_i - send_i
    The first `warmup` heartbeats only fill the window (the paper also drops the warm-up)."""
    mistakes = gaps = 0
    detect = 0.0
    for i, a in enumerate(arrivals):
        detector.heartbeat(a)
        if i < warmup or i + 1 >= len(arrivals):
            continue
        tmo = detector.timeout(threshold)
        gaps += 1
        mistakes += arrivals[i + 1] - a > tmo
        detect += a + tmo - sends[i]
    hours = (arrivals[-1] - arrivals[warmup]) / 3.6e6
    return {"mistakes": mistakes, "gaps": gaps, "per_hour": mistakes / hours,
            "fraction": mistakes / gaps, "detect_ms": detect / gaps}


# Two links that one fleet-wide setting has to serve: a quiet one, and a busy JVM with frequent
# short stop-the-world pauses (one heartbeat in five waits Exp(150 ms)) and rare long ones.
QUIET = dict(jitter_ms=5.0, loss=0.0)
BUSY = dict(jitter_ms=5.0, loss=0.001, minor_gc=(0.2, 150.0), major_gc=(0.0005, 1500.0))


# ------------------------------------------------------------------ SWIM

ALIVE, SUSPECT, DEAD = 0, 1, 2
KIND = {ALIVE: "Alive", SUSPECT: "Suspect", DEAD: "Confirm"}


def overrides(new: tuple, old: tuple) -> bool:
    """SWIM section 4.2: does update `new` = (kind, incarnation) replace `old` for the same
    member?  Alive(i) beats Suspect(j) and Alive(j) if i > j; Suspect(i) beats Suspect(j) if
    i > j and Alive(j) if i >= j; Confirm beats everything (and nothing beats Confirm)."""
    (nk, ni), (ok, oi) = new, old
    if ok == DEAD:
        return False
    if nk == DEAD:
        return True
    if nk == ALIVE:
        return ni > oi
    return ni > oi if ok == SUSPECT else ni >= oi


class ProbeOrder:
    """SWIM section 4.3: probe targets round-robin over a randomly shuffled membership list,
    reshuffled after each full traversal. Each member is probed once per traversal, so two
    probes of the same target are at most 2n - 1 protocol periods apart, n being the number of
    targets in the list (the other members). With round_robin=False
    targets are drawn uniformly at random (the basic protocol): same average, no bound."""

    def __init__(self, members: list, rng: random.Random, round_robin: bool = True):
        self.rng = rng
        self.round_robin = round_robin
        self.members = list(members)
        rng.shuffle(self.members)
        self.pos = 0

    def remove(self, m) -> None:
        if m in self.members:
            i = self.members.index(m)
            self.members.pop(i)
            if i < self.pos:
                self.pos -= 1

    def next(self):
        if not self.members:
            return None
        if not self.round_robin:
            return self.rng.choice(self.members)
        if self.pos >= len(self.members):
            self.rng.shuffle(self.members)
            self.pos = 0
        self.pos += 1
        return self.members[self.pos - 1]


class _Member:
    def __init__(self, mid: int, others: list, rng: random.Random, round_robin: bool):
        self.id = mid
        self.view = {m: (ALIVE, 0) for m in others}   # what this member believes
        self.inc = 0                                  # own incarnation number
        self.order = ProbeOrder(others, rng, round_robin)
        self.buffer = {}                              # member -> [(kind, inc), times sent]
        self.up = True                                # process running
        self.paused_until = 0.0                       # a GC-like stop-the-world pause
        self.evicted = False                          # was (falsely) confirmed dead
        self.probe = None                             # (seq, target, acked) of this period


class Swim:
    """SWIM on a simulated network. Times in ms; one-way delay 0.5 ms + Exp(1 ms); every
    message (ping, ping-req, ack) is lost independently with probability `loss`.

    period_ms   protocol period T' (each member's own clock; random phase unless aligned)
    timeout_ms  direct-ping timeout before the indirect probe (well below T' / 3)
    k           members asked to ping-req the target
    lam         each update is piggybacked at most lam * ceil(ln(n + 1)) times
    susp_mult   suspicion timeout = susp_mult * ceil(ln(n + 1)) protocol periods
    suspicion   False = basic SWIM: no ack in a period -> Confirm dead at once
    max_piggy   updates carried per message (the paper's prototype: 6)"""

    def __init__(self, n: int, seed: int, loss: float = 0.0, k: int = 3,
                 period_ms: float = 1000.0, timeout_ms: float = 50.0, lam: int = 3,
                 susp_mult: int = 3, suspicion: bool = True, round_robin: bool = True,
                 aligned: bool = False, max_piggy: int = 6):
        self.n, self.loss, self.k = n, loss, k
        self.period, self.timeout_ms = period_ms, timeout_ms
        self.suspicion = suspicion
        self.max_piggy = max_piggy
        self.piggy_limit = lam * math.ceil(math.log(n + 1))
        self.susp_ms = susp_mult * math.ceil(math.log(n + 1)) * period_ms
        self.rng = random.Random(seed)
        self.now = 0.0
        self.queue: list = []
        self.seq = 0
        self.members = [_Member(i, [j for j in range(n) if j != i], self.rng, round_robin)
                        for i in range(n)]
        self.sent = 0
        self.probes = self.failed_probes = 0
        self.events: list = []        # (time, observer, subject, kind) for every state change
        self.trace = None             # list to append human-readable lines to, if set
        self.drop_once: list = []     # (src, dst, kind) messages to lose deliberately (demos)
        for m in self.members:
            phase = 0.0 if aligned else self.rng.uniform(0, period_ms)
            self._at(phase, self._period, m.id)

    # -- simulation plumbing
    def _at(self, t: float, fn, *args) -> None:
        self.seq += 1
        heapq.heappush(self.queue, (t, self.seq, fn, args))

    def run_until(self, t_end: float) -> None:
        while self.queue and self.queue[0][0] <= t_end:
            t, _, fn, args = heapq.heappop(self.queue)
            self.now = t
            fn(*args)
        self.now = t_end

    def _log(self, text: str) -> None:
        if self.trace is not None:
            self.trace.append(f"  t={self.now:8.1f} ms  {text}".rstrip())

    def _send(self, src: int, dst: int, kind: str, *payload) -> None:
        self.sent += 1
        piggy = self._piggyback(self.members[src])
        if (src, dst, kind) in self.drop_once:
            self.drop_once.remove((src, dst, kind))
            self._log(f"{kind:8s} {src:>2} -> {dst:<2} LOST")
            return
        if self.rng.random() < self.loss:
            self._log(f"{kind:8s} {src:>2} -> {dst:<2} LOST")
            return
        delay = 0.5 + self.rng.expovariate(1.0)
        self._at(self.now + delay, self._deliver, dst, src, kind, payload, piggy)

    def _piggyback(self, m: _Member) -> list:
        """Up to max_piggy buffered updates, least-gossiped first; drop after piggy_limit."""
        if not m.buffer:
            return []
        picked = sorted(m.buffer.items(), key=lambda kv: kv[1][1])[:self.max_piggy]
        out = []
        for subject, entry in picked:
            out.append((subject, entry[0]))
            entry[1] += 1
            if entry[1] >= self.piggy_limit:
                del m.buffer[subject]
        return out

    # -- membership state
    def _apply(self, m: _Member, subject: int, upd: tuple, start_timer: bool = True) -> bool:
        """Apply update `upd` about `subject` at member m with the preference rules; returns
        True if it changed m's view (and then m disseminates it further)."""
        if subject == m.id:
            if upd[0] == DEAD:
                if not m.evicted:
                    m.evicted = True
                    self._record(m.id, subject, DEAD)
                return False
            if upd[0] == SUSPECT and upd[1] >= m.inc:
                m.inc = upd[1] + 1                      # refute: bump own incarnation
                m.buffer[m.id] = [(ALIVE, m.inc), 0]
                self._log(f"{m.id} hears it is suspected -> Alive, incarnation {m.inc}")
            return False
        old = m.view.get(subject)
        if old is None or not overrides(upd, old):
            return False
        m.view[subject] = upd
        m.buffer[subject] = [upd, 0]
        self._record(m.id, subject, upd[0])
        if upd[0] == DEAD:
            m.order.remove(subject)
        elif upd[0] == SUSPECT and start_timer:
            self._at(self.now + self.susp_ms, self._suspect_timeout, m.id, subject, upd[1])
        return True

    def _record(self, observer: int, subject: int, kind: int) -> None:
        self.events.append((self.now, observer, subject, kind))
        self._log(f"{observer} marks {subject} {KIND[kind]}")

    def _suspect_timeout(self, mid: int, subject: int, inc: int) -> None:
        m = self.members[mid]
        if m.up and not m.evicted and m.view.get(subject) == (SUSPECT, inc):
            self._apply(m, subject, (DEAD, inc))

    # -- the protocol
    def _period(self, mid: int) -> None:
        m = self.members[mid]
        if not m.up or m.evicted:
            return
        if self.now < m.paused_until:                # the timer fires late after a pause
            self._at(m.paused_until, self._period, mid)
            return
        self._at(self.now + self.period, self._period, mid)
        target = m.order.next()
        if target is None:
            return
        self.seq += 1
        seq = self.seq
        m.probe = [seq, target, False]
        self.probes += 1
        self._log(f"period   {mid:>2} probes {target}")
        self._send(mid, target, "ping", seq, None)
        self._at(self.now + self.timeout_ms, self._ping_timeout, mid, seq)
        self._at(self.now + self.period - 1e-6, self._period_end, mid, seq)

    def _ping_timeout(self, mid: int, seq: int) -> None:
        m = self.members[mid]
        if not m.up or m.probe is None or m.probe[0] != seq or m.probe[2]:
            return
        target = m.probe[1]
        helpers = [x for x in m.order.members if x != target]
        for h in self.rng.sample(helpers, min(self.k, len(helpers))):
            self._send(mid, h, "ping-req", seq, target)

    def _period_end(self, mid: int, seq: int) -> None:
        m = self.members[mid]
        if not m.up or m.evicted or m.probe is None or m.probe[0] != seq or m.probe[2]:
            return
        target = m.probe[1]
        if self.members[target].up and not self.members[target].evicted:
            self.failed_probes += 1
        inc = m.view.get(target, (ALIVE, 0))[1]
        self._apply(m, target, (SUSPECT if self.suspicion else DEAD, inc))

    def _deliver(self, dst: int, src: int, kind: str, payload: tuple, piggy: list) -> None:
        m = self.members[dst]
        if not m.up or self.now < m.paused_until:
            return
        if self.trace is not None:
            about = f" (for {payload[1]})" if kind == "ping-req" else ""
            gossip = f", carries {len(piggy)} update(s)" if piggy else ""
            self._log(f"{kind:8s} {src:>2} -> {dst:<2}{about}{gossip}")
        for subject, upd in piggy:
            self._apply(m, subject, upd)
        if m.evicted:
            return
        if kind == "ping":                       # payload: (seq, relay_for)
            self._send(dst, src, "ack", payload[0], payload[1])
        elif kind == "ping-req":                 # payload: (seq, target)
            self._send(dst, payload[1], "ping", payload[0], src)
        elif kind == "ack":                      # payload: (seq, relay_for)
            seq, relay_for = payload
            if relay_for is not None and relay_for != dst:
                self._send(dst, relay_for, "ack", seq, relay_for)
            elif m.probe is not None and m.probe[0] == seq:
                m.probe[2] = True

    # -- experiments
    def crash(self, mid: int) -> None:
        self.members[mid].up = False
        self._log(f"{mid} CRASHES")

    def pause(self, mid: int, duration_ms: float) -> None:
        """Stop-the-world pause: the member neither answers nor probes for `duration_ms`."""
        self.members[mid].paused_until = self.now + duration_ms
        self._log(f"{mid} PAUSES for {duration_ms:,.0f} ms")

    def live(self) -> list:
        return [m.id for m in self.members if m.up and not m.evicted]

    def first_time(self, subject: int, kinds: tuple, observers=None):
        """Earliest time any (or, with observers, the time the LAST of those observers) marked
        `subject` with one of `kinds`; None if some observer never did."""
        seen = {}
        for t, obs, subj, kind in self.events:
            if subj == subject and kind in kinds and obs not in seen:
                seen[obs] = t
        if observers is None:
            return min(seen.values()) if seen else None
        if any(o not in seen for o in observers):
            return None
        return max(seen[o] for o in observers)


def false_probe_formula(loss: float, k: int) -> float:
    """P(a probe of a live member gets no ack): the direct ping or its ack is lost (1 - q^2),
    and each of the k indirect paths (ping-req, ping, ack, ack) loses a message (1 - q^4)."""
    q = 1.0 - loss
    return (1 - q ** 2) * (1 - q ** 4) ** k


def first_detection_formula(n: int) -> float:
    """Expected protocol periods until some member probes a crashed one, with uniformly random
    targets: each of the n - 1 others misses it with prob 1 - 1/(n - 1) -> e/(e - 1) as n grows."""
    return 1.0 / (1.0 - (1.0 - 1.0 / (n - 1)) ** (n - 1))


def detection_run(n: int, seed: int, loss: float = 0.0, round_robin: bool = False,
                  periods_before: int = 3, stop: str = "removed", **kw) -> dict:
    """Crash one member at a period boundary of an aligned group; measure, in periods, the first
    detection anywhere ("first"), the time from there until every live member suspects it
    ("spread"), and from the crash until every live member has removed it ("removed").
    stop = "first" / "suspected" / "removed" ends the simulation as soon as that is known."""
    sim = Swim(n, seed, loss=loss, round_robin=round_robin, aligned=True, **kw)
    per = sim.period
    t_crash = periods_before * per - 1.0
    sim.run_until(t_crash)
    victim = sim.rng.randrange(n)
    sim.crash(victim)
    others = [i for i in range(n) if i != victim]
    first = all_susp = all_dead = None
    t = t_crash
    limit = t_crash + (2 * n + 20) * per + sim.susp_ms
    while t < limit:
        t += per
        sim.run_until(t)
        others = [i for i in sim.live() if i != victim]
        first = sim.first_time(victim, (SUSPECT, DEAD))
        if first is None:
            continue
        if stop == "first":
            break
        all_susp = sim.first_time(victim, (SUSPECT, DEAD), observers=others)
        if all_susp is None or stop == "suspected":
            if all_susp is not None:
                break
            continue
        all_dead = sim.first_time(victim, (DEAD,), observers=others)
        if all_dead is not None:
            break
    return {"first": (first - t_crash) / per if first is not None else None,
            "spread": (all_susp - first) / per if all_susp is not None else None,
            "removed": (all_dead - t_crash) / per if all_dead is not None else None}


def false_positive_run(n: int, seed: int, loss: float, periods: int = 200, k: int = 3,
                       suspicion: bool = True, **kw) -> dict:
    """No crashes, lossy network: how many probes of live members fail, and how many live
    members end up confirmed dead (removed from the group) anyway."""
    sim = Swim(n, seed, loss=loss, k=k, suspicion=suspicion, **kw)
    sim.run_until(periods * sim.period)
    evicted = sum(m.evicted for m in sim.members)
    removed_somewhere = len({s for _, _, s, kind in sim.events if kind == DEAD})
    return {"probes": sim.probes, "failed": sim.failed_probes,
            "msgs_per_member_period": sim.sent / (n * periods),
            "fail_rate": sim.failed_probes / sim.probes, "evicted": evicted,
            "removed": removed_somewhere, "live": len(sim.live())}


def probe_gaps(n: int, periods: int, seed: int, round_robin: bool) -> int:
    """Largest number of periods between two probes of the same target by one member."""
    rng = random.Random(seed)
    worst = 0
    for me in range(n):
        order = ProbeOrder([j for j in range(n) if j != me], rng, round_robin)
        last = {}
        for p in range(periods):
            t = order.next()
            if t in last:
                worst = max(worst, p - last[t])
            last[t] = p
    return worst


def _demo():
    print("1. Phi accrual vs a fixed timeout (1 s heartbeats, 30,000 per link, ~8 h)\n")
    print(f"   {'link':6s} {'detector':28s} {'timeout':>9s} {'mistakes/h':>11s} "
          f"{'detect (ms)':>12s}")
    quiet_phi_timeout = None
    for name, link in (("quiet", QUIET), ("busy", BUSY)):
        s, a = heartbeat_link(30000, seed=7, **link)
        for label, det in (("phi, threshold 8", PhiAccrual()),
                           ("fixed 1,100 ms", FixedTimeout(1100.0)),
                           ("fixed 3,000 ms", FixedTimeout(3000.0))):
            r = detector_run(s, a, det, 8.0)
            tmo = det.timeout(8.0)
            if name == "quiet" and label.startswith("phi"):
                quiet_phi_timeout = tmo
            print(f"   {name:6s} {label:28s} {tmo:9,.0f} {r['per_hour']:11.2f} "
                  f"{r['detect_ms']:12,.0f}")
    print(f"\n   phi learned a {quiet_phi_timeout:,.0f} ms timeout on the quiet link; "
          "the same threshold stretches it on the busy one.")

    print("\n2. SWIM, one protocol period of member 0: the direct ping is lost\n")
    sim = Swim(8, seed=3, aligned=True)
    target = sim.members[0].order.members[0]
    sim.drop_once.append((0, target, "ping"))
    sim.trace = []
    sim.run_until(1000.0 - 1e-3)
    helpers = {int(line.split("->")[1].split()[0]) for line in sim.trace if "ping-req" in line}
    for line in sim.trace:
        if "->" not in line:
            continue
        kind = line.split("ms")[1].split()[0]
        src = int(line.split("->")[0].split()[-1])
        dst = int(line.split("->")[1].split()[0])
        if ("LOST" in line or (kind == "ping-req" and src == 0)
                or (kind == "ping" and src in helpers and dst == target)
                or (kind == "ack" and src == target and dst in helpers)
                or (kind == "ack" and src in helpers and dst == 0)):
            print(line)
    print(f"   -> member 0 got acks through the helpers, so {target} is not suspected")

    print("\n   Member 5 stops the world for 1.5 s: suspected, then it refutes\n")
    sim = Swim(8, seed=4, susp_mult=3)
    sim.run_until(2000.0)
    sim.trace = []
    sim.pause(5, 1500.0)
    sim.run_until(9000.0)
    susp = [line for line in sim.trace if "marks 5 Suspect" in line]
    alive = [line for line in sim.trace if "marks 5 Alive" in line]
    hears = [line for line in sim.trace if "hears" in line]
    for line in [sim.trace[0]] + susp[:2] + ["  ..."] + hears + alive[-2:]:
        print(line)
    print(f"   -> {len(susp)} members suspected 5, all {len(alive)} took the refutation; "
          f"nobody removed it (suspicion timeout {sim.susp_ms / 1000:.0f} s)")

    print("\n3. SWIM scaling: crash one member (random targets, no loss, 20 runs per size)\n")
    print(f"   {'n':>4s} {'first detection':>16s} {'e/(e-1) formula':>16s} "
          f"{'spread to all':>14s} {'ln n':>6s} {'msgs/member/period':>19s}")
    for n in (16, 32, 64, 128):
        rs = [detection_run(n, seed, stop="suspected") for seed in range(20)]
        load = false_positive_run(n, seed=1, loss=0.0, periods=20)["msgs_per_member_period"]
        mean = lambda key: sum(r[key] for r in rs) / len(rs)  # noqa: E731
        print(f"   {n:4d} {mean('first'):16.2f} {first_detection_formula(n):16.2f} "
              f"{mean('spread'):14.2f} {math.log(n):6.2f} {load:19.2f}")

    rs = [detection_run(32, seed) for seed in range(10)]
    print(f"\n   n = 32: a crash is removed by every member after "
          f"{sum(r['removed'] for r in rs) / len(rs):.1f} periods on average "
          f"(suspicion timeout {3 * math.ceil(math.log(33))} periods)")

    print("\n4. False positives under 10% message loss (32 members, 200 periods)\n")
    for susp in (False, True):
        r = false_positive_run(32, seed=1, loss=0.1, suspicion=susp)
        print(f"   suspicion={str(susp):5s}  failed probes {r['failed']}/{r['probes']} "
              f"({r['fail_rate']:.2%}, formula {false_probe_formula(0.1, 3):.2%}), "
              f"live members removed: {r['removed']}, group size at the end: {r['live']}")


if __name__ == "__main__":
    _demo()
