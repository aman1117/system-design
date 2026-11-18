"""
An orchestrated saga from scratch: a trip booking (flight + hotel + payment) that is
all-or-nothing without a distributed transaction, over an unreliable network, with an
orchestrator that can crash at any point and resume from its durable log.

What it builds:
  - Three services (FlightService, HotelService, PaymentService) with local state and an
    idempotency-key table: a retried request returns the stored result instead of
    executing twice. Reservations are *holds* (a semantic lock: "pending" is visible to
    everyone) that are later confirmed or cancelled.
  - Network: every call can lose the request (nothing happened) or lose the response (it
    DID happen, you just don't know). Both look like a timeout to the caller.
  - Orchestrator: runs the steps in order and writes every decision to a SagaLog *before*
    acting on it. Steps 1-2 are compensatable (cancel the hold), step 3 (charge) is the
    PIVOT: once it succeeds the saga can only go forward; steps 4-5 (confirm) are
    retriable and are retried until they succeed. If a step before the pivot fails, the
    orchestrator runs the compensations of every step it STARTED, in reverse order.
  - Crash recovery: a new Orchestrator rebuilds the saga's state from the log and continues;
    re-sending a step whose outcome is unknown is safe because of the idempotency key.
  - Tombstones: cancelling a reservation that never arrived records the key as cancelled,
    so a delayed reserve with that key is refused instead of leaking a seat.

Key idea: no step is ever "undone"; it is *compensated* by a new, semantically inverse
step. Correctness rests on three things: a durable log, idempotent steps, and a pivot.

Run:
    python architecture/saga.py
"""
from __future__ import annotations

import random
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple


class Timeout(Exception):
    """The caller did not get a response. The request may or may not have executed."""


class BusinessError(Exception):
    """A definitive 'no' from a service (sold out, insufficient funds, cancelled key)."""


class Crash(Exception):
    """The orchestrator process died."""


class GiveUp(Exception):
    """A compensatable step kept timing out: treat its outcome as unknown and compensate."""


# ---------------------------------------------------------------- services

class Service:
    """Base class: an idempotency table in front of the real operations."""

    def __init__(self, name: str, idempotent: bool = True) -> None:
        self.name = name
        self.idempotent = idempotent
        self.seen: Dict[Tuple[str, str], object] = {}
        self.executions = 0

    def handle(self, op: str, key: str, args: dict) -> object:
        if self.idempotent and (op, key) in self.seen:
            stored = self.seen[(op, key)]
            if isinstance(stored, BusinessError):
                raise stored
            return stored
        self.executions += 1
        try:
            result = getattr(self, "op_" + op)(key, **args)
        except BusinessError as e:
            self.seen[(op, key)] = e
            raise
        self.seen[(op, key)] = result
        return result


class InventoryService(Service):
    """Flights or hotel rooms: capacity per item, holds keyed by the saga step's key."""

    def __init__(self, name: str, capacity: Dict[str, int], idempotent: bool = True) -> None:
        super().__init__(name, idempotent)
        self.capacity = dict(capacity)
        self.available = dict(capacity)
        self.holds: Dict[str, List[dict]] = {}   # key -> holds created with that key
        self.tombstones = set()

    def op_reserve(self, key: str, item: str) -> str:
        if key in self.tombstones:
            raise BusinessError("cancelled before it arrived")
        if self.available[item] <= 0:
            raise BusinessError(f"{item} sold out")
        self.available[item] -= 1
        hold = {"item": item, "status": "held"}
        self.holds.setdefault(key, []).append(hold)
        return f"{self.name}-hold-{key}"

    def op_confirm(self, key: str) -> str:
        hold = self.holds[key][-1]
        hold["status"] = "confirmed"
        return "confirmed"

    def op_cancel(self, key: str) -> str:
        if key not in self.holds:
            self.tombstones.add(key)
            return "tombstoned"
        hold = self.holds[key][-1]
        if hold["status"] != "cancelled":
            hold["status"] = "cancelled"
            self.available[hold["item"]] += 1
        return "cancelled"

    def active_holds(self, key: str) -> List[dict]:
        return [h for h in self.holds.get(key, []) if h["status"] != "cancelled"]


class PaymentService(Service):
    def __init__(self, balances: Dict[str, int], idempotent: bool = True) -> None:
        super().__init__("payment", idempotent)
        self.balances = dict(balances)
        self.merchant = 0
        self.charges: Dict[str, List[dict]] = {}
        self.tombstones = set()

    def op_charge(self, key: str, account: str, amount: int) -> str:
        if key in self.tombstones:
            raise BusinessError("refunded before it arrived")
        if self.balances[account] < amount:
            raise BusinessError("insufficient funds")
        self.balances[account] -= amount
        self.merchant += amount
        self.charges.setdefault(key, []).append({"account": account, "amount": amount,
                                                  "refunded": False})
        return f"charge-{key}"

    def op_refund(self, key: str) -> str:
        if key not in self.charges:
            self.tombstones.add(key)
            return "tombstoned"
        charge = self.charges[key][-1]
        if not charge["refunded"]:
            charge["refunded"] = True
            self.balances[charge["account"]] += charge["amount"]
            self.merchant -= charge["amount"]
        return "refunded"

    def net_charged(self, key: str) -> int:
        return sum(c["amount"] for c in self.charges.get(key, []) if not c["refunded"])


# ---------------------------------------------------------------- the network and crashes

class Network:
    """Loses a request (p_req: nothing executes) or a response (p_resp: it executed).
    `script` forces faults for the visual: {(service, op, nth call): "req"|"resp"}."""

    def __init__(self, rng: random.Random, p_req: float = 0.0, p_resp: float = 0.0,
                 script: Optional[Dict[Tuple[str, str, int], str]] = None) -> None:
        self.rng, self.p_req, self.p_resp = rng, p_req, p_resp
        self.script = script or {}
        self.counts: Dict[Tuple[str, str], int] = {}
        self.calls = 0
        self.trace: List[str] = []

    def call(self, service: Service, op: str, key: str, **args) -> object:
        self.calls += 1
        n = self.counts[(service.name, op)] = self.counts.get((service.name, op), 0) + 1
        forced = self.script.get((service.name, op, n))
        if forced == "req" or (forced is None and self.rng.random() < self.p_req):
            self.trace.append(f"{service.name}.{op}({key}) -> request lost")
            raise Timeout()
        try:
            result = service.handle(op, key, args)
        except BusinessError as e:
            self.trace.append(f"{service.name}.{op}({key}) -> REFUSED: {e}")
            raise
        if forced == "resp" or (forced is None and self.rng.random() < self.p_resp):
            self.trace.append(f"{service.name}.{op}({key}) -> executed, response lost")
            raise Timeout()
        self.trace.append(f"{service.name}.{op}({key}) -> {result}")
        return result


class CrashInjector:
    """Kills the orchestrator right after a log record is written, with probability p,
    or after the record numbers listed in `at` (for the visual)."""

    def __init__(self, rng: random.Random, p: float = 0.0, at: Optional[set] = None) -> None:
        self.rng, self.p, self.at = rng, p, set(at or ())

    def after_write(self, n_records: int) -> None:
        if n_records in self.at:
            self.at.discard(n_records)
            raise Crash()
        if self.p and self.rng.random() < self.p:
            raise Crash()


class SagaLog:
    """The orchestrator's durable state: an append-only list of records (in a real system
    a table or a workflow engine's history, written before acting)."""

    def __init__(self) -> None:
        self.records: List[dict] = []

    def append(self, crash: CrashInjector, **record) -> None:
        self.records.append(record)
        crash.after_write(len(self.records))

    def for_saga(self, saga_id: str) -> List[dict]:
        return [r for r in self.records if r["saga"] == saga_id]


# ---------------------------------------------------------------- the orchestrator

@dataclass
class Step:
    name: str
    service: str
    op: str
    compensation: Optional[str]   # None after the pivot
    retry_forever: bool           # True for retriable steps (after the pivot)


STEPS = [
    Step("reserve_flight", "flight", "reserve", "cancel", False),
    Step("reserve_hotel", "hotel", "reserve", "cancel", False),
    Step("charge_payment", "payment", "charge", "refund", False),   # the pivot
    Step("confirm_flight", "flight", "confirm", None, True),
    Step("confirm_hotel", "hotel", "confirm", None, True),
]
PIVOT = 2


@dataclass
class SagaState:
    params: dict = field(default_factory=dict)
    started: List[int] = field(default_factory=list)
    done: List[int] = field(default_factory=list)
    compensating: bool = False
    refused: List[int] = field(default_factory=list)
    compensated: List[int] = field(default_factory=list)
    final: Optional[str] = None


def rebuild(records: List[dict]) -> SagaState:
    """Recover a saga's state purely from its log records."""
    s = SagaState()
    for r in records:
        t = r["type"]
        if t == "begin":
            s.params = r["params"]
        elif t == "step_started" and r["step"] not in s.started:
            s.started.append(r["step"])
        elif t == "step_done":
            s.done.append(r["step"])
        elif t == "compensating":
            s.compensating = True
        elif t == "step_failed" and r.get("definitive"):
            s.refused.append(r["step"])
        elif t == "comp_done":
            s.compensated.append(r["step"])
        elif t in ("committed", "compensated"):
            s.final = t
    return s


class Orchestrator:
    def __init__(self, services: Dict[str, Service], net: Network, log: SagaLog,
                 crash: CrashInjector, max_attempts: int = 3) -> None:
        self.services, self.net, self.log, self.crash = services, net, log, crash
        self.max_attempts = max_attempts

    def start(self, saga_id: str, params: dict) -> str:
        self.log.append(self.crash, saga=saga_id, type="begin", params=params)
        return self.resume(saga_id)

    def _args(self, step: Step, saga_id: str, params: dict) -> dict:
        if step.op == "reserve":
            return {"item": params[step.service]}
        if step.op == "charge":
            return {"account": params["account"], "amount": params["amount"]}
        return {}

    def _key(self, saga_id: str, step: Step) -> str:
        # confirm/cancel address the hold created by the reserve step, so they share its key
        base = {"flight": "reserve_flight", "hotel": "reserve_hotel",
                "payment": "charge_payment"}[step.service]
        return f"{saga_id}:{base}"

    def _call(self, step: Step, op: str, saga_id: str, params: dict, forever: bool) -> object:
        attempts = 0
        while True:
            attempts += 1
            try:
                args = self._args(step, saga_id, params) if op == step.op else {}
                return self.net.call(self.services[step.service], op,
                                     self._key(saga_id, step), **args)
            except Timeout:
                if not forever and attempts >= self.max_attempts:
                    raise GiveUp()
                if attempts > 10_000:
                    raise RuntimeError("network never recovers")

    def resume(self, saga_id: str) -> str:
        """Drive saga `saga_id` to "committed" or "compensated" from whatever its durable log
        says (fresh, or after a crash at any record). Log step_started BEFORE each call; a
        BusinessError/GiveUp before the pivot logs step_failed and switches to compensation:
        undo every started, not definitively refused step, newest first, retried forever.
        README section 6; graded by architecture_check.py section 2 ("all-or-nothing + money
        conserved", "crash after EVERY log record ... same outcome")."""
        s = rebuild(self.log.for_saga(saga_id))
        if s.final:
            return s.final
        if not s.compensating:
            for i, step in enumerate(STEPS):
                if i in s.done:
                    continue
                self.log.append(self.crash, saga=saga_id, type="step_started", step=i)
                if i not in s.started:
                    s.started.append(i)
                try:
                    self._call(step, step.op, saga_id, s.params, step.retry_forever)
                except (BusinessError, GiveUp) as e:
                    if i > PIVOT:
                        raise RuntimeError("a retriable step must not fail") from e
                    # A refusal is definitive: thanks to the idempotency key, nothing happened.
                    # Giving up after timeouts is not: the step may have executed.
                    self.log.append(self.crash, saga=saga_id, type="step_failed", step=i,
                                    reason=str(e) or "gave up",
                                    definitive=isinstance(e, BusinessError))
                    self.log.append(self.crash, saga=saga_id, type="compensating")
                    break
                self.log.append(self.crash, saga=saga_id, type="step_done", step=i)
            else:
                self.log.append(self.crash, saga=saga_id, type="committed")
                return "committed"
        # Compensate every step that was STARTED and not definitively refused (its outcome
        # may be unknown), newest first. Compensations are idempotent and retried forever.
        s = rebuild(self.log.for_saga(saga_id))
        for i in sorted(s.started, reverse=True):
            step = STEPS[i]
            if step.compensation is None or i in s.compensated or i in s.refused:
                continue
            self._call(step, step.compensation, saga_id, s.params, forever=True)
            self.log.append(self.crash, saga=saga_id, type="comp_done", step=i)
        self.log.append(self.crash, saga=saga_id, type="compensated")
        return "compensated"


# ---------------------------------------------------------------- simulation + invariants

@dataclass
class World:
    flight: InventoryService
    hotel: InventoryService
    payment: PaymentService
    net: Network
    log: SagaLog
    crash: CrashInjector
    initial_money: int

    @property
    def services(self) -> Dict[str, Service]:
        return {"flight": self.flight, "hotel": self.hotel, "payment": self.payment}


def make_world(seed: int, p_req: float = 0.05, p_resp: float = 0.05, p_crash: float = 0.02,
               idempotent: bool = True, n_customers: int = 100) -> World:
    rng = random.Random(seed)
    balances = {f"cust-{i}": rng.choice([300, 1000, 2000, 5000]) for i in range(n_customers)}
    flights = {f"FL{i}": rng.randint(40, 70) for i in range(5)}
    hotels = {f"HT{i}": rng.randint(40, 70) for i in range(5)}
    net = Network(random.Random(seed + 1), p_req, p_resp)
    return World(InventoryService("flight", flights, idempotent),
                 InventoryService("hotel", hotels, idempotent),
                 PaymentService(balances, idempotent), net, SagaLog(),
                 CrashInjector(random.Random(seed + 2), p_crash),
                 sum(balances.values()))


def run_one(world: World, saga_id: str, params: dict, durable: bool = True,
            max_attempts: int = 3) -> Tuple[str, int]:
    """Start a saga; on every crash start a fresh orchestrator that resumes from the log.
    With durable=False the in-flight state dies with the process: the saga is abandoned."""
    crashes = 0
    orch = Orchestrator(world.services, world.net, world.log, world.crash, max_attempts)
    try:
        return orch.start(saga_id, params), crashes
    except Crash:
        crashes += 1
    while durable:
        orch = Orchestrator(world.services, world.net, world.log, world.crash, max_attempts)
        try:
            return orch.resume(saga_id), crashes
        except Crash:
            crashes += 1
    return "abandoned", crashes


def check_invariants(world: World, outcomes: Dict[str, str]) -> List[str]:
    """All-or-nothing per saga, money conserved, no seat or room leaked or left pending."""
    bad = []
    for sid, outcome in outcomes.items():
        f = world.flight.active_holds(f"{sid}:reserve_flight")
        h = world.hotel.active_holds(f"{sid}:reserve_hotel")
        paid = world.payment.net_charged(f"{sid}:charge_payment")
        if outcome == "committed":
            ok = (len(f) == 1 and f[0]["status"] == "confirmed" and len(h) == 1
                  and h[0]["status"] == "confirmed" and paid > 0
                  and len(world.payment.charges[f"{sid}:charge_payment"]) == 1)
        else:
            ok = not f and not h and paid == 0
        if not ok:
            bad.append(f"{sid} {outcome}: flight holds {len(f)}, hotel holds {len(h)}, "
                       f"paid {paid}")
    money = sum(world.payment.balances.values()) + world.payment.merchant
    if money != world.initial_money:
        bad.append(f"money not conserved: {money} vs {world.initial_money}")
    for svc in (world.flight, world.hotel):
        held = sum(1 for hs in svc.holds.values() for x in hs if x["status"] != "cancelled")
        used = sum(svc.capacity.values()) - sum(svc.available.values())
        if held != used:
            bad.append(f"{svc.name}: {used} seats used but {held} live holds")
    return bad


def simulate(seed: int, n_sagas: int = 300, p_req: float = 0.05, p_resp: float = 0.05,
             p_crash: float = 0.02, idempotent: bool = True, durable: bool = True) -> dict:
    world = make_world(seed, p_req, p_resp, p_crash, idempotent)
    rng = random.Random(seed + 3)
    outcomes, crashes = {}, 0
    for n in range(n_sagas):
        sid = f"trip-{n:04d}"
        params = {"flight": f"FL{rng.randrange(5)}", "hotel": f"HT{rng.randrange(5)}",
                  "account": f"cust-{rng.randrange(100)}", "amount": rng.choice([200, 400, 900])}
        outcome, c = run_one(world, sid, params, durable)
        outcomes[sid] = outcome
        crashes += c
    violations = check_invariants(world, outcomes)
    counts = {k: sum(1 for o in outcomes.values() if o == k)
              for k in ("committed", "compensated", "abandoned")}
    return {"counts": counts, "crashes": crashes, "violations": violations,
            "calls": world.net.calls, "n": n_sagas, "world": world}


def main() -> None:
    print("Booking sagas: 5% lost requests, 5% lost responses, 2% orchestrator crash per "
          "log write\n")
    configs = [("correct (idempotent + durable log)", True, True),
               ("no idempotency keys", False, True),
               ("no durable log (in-memory saga)", True, False)]
    for label, idem, durable in configs:
        r = simulate(11, idempotent=idem, durable=durable)
        c = r["counts"]
        print(f"{label}:")
        print(f"   committed {c['committed']}, compensated {c['compensated']}, abandoned "
              f"{c['abandoned']}, crashes {r['crashes']}, network calls {r['calls']}")
        print(f"   invariant violations: {len(r['violations'])}"
              + (f"  e.g. {r['violations'][0]}" if r["violations"] else ""))


if __name__ == "__main__":
    main()
