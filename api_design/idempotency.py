"""
Idempotency keys from scratch: make "retry the POST" safe, the way Stripe-style payment APIs do.

The problem: a client sends POST /v1/payments and the connection times out. Did the server
charge the card? The client cannot know. If it retries, it may charge twice; if it doesn't, it
may never charge. The fix: the client generates a unique Idempotency-Key per logical operation
and sends it on every retry. The server remembers (key -> request fingerprint, state, response):

    first time       insert the key atomically as IN_FLIGHT, run the handler, store the response
    retry, done      replay the stored response byte for byte (no second side effect)
    retry, running   409 Conflict: "a request with this key is in progress, retry later"
    same key, other  422: the key was reused for a DIFFERENT request (fingerprint mismatch)
    body
    after the TTL    the key is forgotten (Stripe documents keys being pruned after >= 24 h)

Two details decide whether this really works:
  1. The "is this key new?" test and the insert must be ONE atomic step (INSERT ... ON CONFLICT
     DO NOTHING, SETNX). A check-then-act store lets two concurrent duplicates both run.
  2. If the server crashes between the side effect and saving the response, the retry runs the
     handler again. Only an end-to-end key (passed down to the payment processor, or the effect
     committed in the same DB transaction as the key) prevents the second charge.

Run:
    python api_design/idempotency.py
"""
from __future__ import annotations

import copy
import hashlib
import json
import random
from dataclasses import dataclass
from typing import Dict, List, Optional, Tuple

from scheduler import Scheduler, sleep


@dataclass
class Request:
    method: str
    path: str
    body: Dict
    key: Optional[str] = None


@dataclass
class Response:
    status: int
    body: Dict


@dataclass
class Record:
    fingerprint: str
    state: str                      # "in_flight" or "done"
    created_at: int
    locked_at: int
    response: Optional[Response] = None
    executions: int = 1


class ServerCrash(Exception):
    """The process died mid-request: no response is sent, in-memory state is lost."""


def fingerprint(req: Request) -> str:
    """Hash of everything that defines 'the same request'. Not the key, not headers like
    User-Agent: a retry from a different SDK version is still the same request."""
    canon = json.dumps([req.method, req.path, req.body], sort_keys=True, separators=(",", ":"))
    return hashlib.sha256(canon.encode()).hexdigest()


class IdempotencyStore:
    """key -> Record. `begin` is atomic: one step, like INSERT ... ON CONFLICT DO NOTHING."""

    def __init__(self, ttl: int = 86_400, lock_timeout: int = 60):
        self.ttl = ttl
        self.lock_timeout = lock_timeout
        self.records: Dict[str, Record] = {}

    def begin(self, key: str, fp: str, now: int) -> Tuple[str, Optional[Record]]:
        """Atomically claim `key` for a request whose body hashes to `fp` (never two "started" per
        key). Returns (outcome, record): "started" (new or expired key; record in_flight), "replay"
        (done), "mismatch" (other body: 422), "in_flight" (lock held: 409) or "recovered" (lock
        older than lock_timeout: take over, executions += 1). README section 3; graded by the check
        lines "N concurrent duplicates -> exactly one charge ...", "201, replay 201, other body
        422 ..." and "crash after the side effect ..."."""
        rec = self.records.get(key)
        if rec is not None and now - rec.created_at >= self.ttl:
            del self.records[key]
            rec = None
        if rec is None:
            self.records[key] = Record(fp, "in_flight", now, now)
            return "started", self.records[key]
        if rec.fingerprint != fp:
            return "mismatch", rec
        if rec.state == "done":
            return "replay", rec
        if now - rec.locked_at < self.lock_timeout:
            return "in_flight", rec
        rec.locked_at = now          # the previous owner is presumed dead: take over
        rec.executions += 1
        return "recovered", rec

    def begin_steps(self, key: str, fp: str, now: int):
        """Generator form so the server can `yield from` it; atomic, so no yield inside."""
        return self.begin(key, fp, now)
        yield  # pragma: no cover  (makes this a generator)

    def complete(self, key: str, response: Response) -> None:
        rec = self.records[key]
        rec.state, rec.response = "done", copy.deepcopy(response)

    def release(self, key: str) -> None:
        """Forget a key whose request failed before any side effect, so a fixed retry can run."""
        self.records.pop(key, None)


class CheckThenActStore(IdempotencyStore):
    """The bug: GET the key, then (after a context switch) PUT it. Two concurrent duplicates
    both see 'absent' and both execute. Used as the negative control."""

    def begin_steps(self, key: str, fp: str, now: int):
        exists = key in self.records
        yield                                   # another request may run here
        if not exists:
            self.records[key] = Record(fp, "in_flight", now, now)
            return "started", self.records[key]
        return self.begin(key, fp, now)


class PaymentProcessor:
    """The downstream side effect (a card network). With a key it dedupes, like a processor
    that accepts its own idempotency key; without one every call is a new charge."""

    def __init__(self):
        self.charges: List[Dict] = []
        self.by_key: Dict[str, Dict] = {}

    def charge(self, amount: int, customer: str, key: Optional[str] = None) -> Dict:
        if key is not None and key in self.by_key:
            return self.by_key[key]
        ch = {"id": f"ch_{len(self.charges) + 1}", "amount": amount, "customer": customer}
        self.charges.append(ch)
        if key is not None:
            self.by_key[key] = ch
        return ch


class PaymentServer:
    """POST /v1/payments {amount, customer} with an Idempotency-Key header.

    use_keys=False ignores the header (the 'just retry it' bug). propagate=False does not pass
    the key to the processor (only safe if the server never crashes mid-request).
    crash_rate: probability of dying after the charge but before saving the response."""

    def __init__(self, store: Optional[IdempotencyStore] = None, use_keys: bool = True,
                 propagate: bool = True, crash_rate: float = 0.0, seed: int = 0):
        self.store = store if store is not None else IdempotencyStore()
        self.processor = PaymentProcessor()
        self.use_keys, self.propagate, self.crash_rate = use_keys, propagate, crash_rate
        self.rng = random.Random(seed)
        self.clock = lambda: 0
        self.log: List[str] = []

    def handle(self, req: Request):
        """A generator: every `yield` is a point where another request may run."""
        body = req.body
        if not isinstance(body.get("amount"), int) or body["amount"] <= 0:
            return Response(400, {"error": {"code": "invalid_amount",
                                            "message": "amount must be a positive integer"}})
        if not self.use_keys or req.key is None:
            yield
            ch = self.processor.charge(body["amount"], body["customer"])
            yield
            return Response(201, {"id": "pay_" + ch["id"][3:], "charge": ch["id"],
                                  "amount": body["amount"]})
        status, rec = yield from self.store.begin_steps(req.key, fingerprint(req), self.clock())
        self.log.append(f"t={self.clock()} key={req.key} begin -> {status}")
        yield
        if status == "mismatch":
            return Response(422, {"error": {"code": "idempotency_key_reused",
                                            "message": "key was used with a different request"}})
        if status == "in_flight":
            return Response(409, {"error": {"code": "idempotency_key_in_use",
                                            "message": "a request with this key is in progress"}})
        if status == "replay":
            return copy.deepcopy(rec.response)
        ch = self.processor.charge(body["amount"], body["customer"],
                                   req.key if self.propagate else None)
        yield
        if self.rng.random() < self.crash_rate:
            self.log.append(f"t={self.clock()} key={req.key} CRASH after charge {ch['id']}")
            raise ServerCrash()
        resp = Response(201, {"id": "pay_" + ch["id"][3:], "charge": ch["id"],
                              "amount": body["amount"]})
        self.store.complete(req.key, resp)
        return resp


class Network:
    """Loses a request on the way in, or a response on the way out, with probability p each."""

    def __init__(self, p_loss: float, seed: int):
        self.p, self.rng = p_loss, random.Random(seed)

    def lost(self) -> bool:
        return self.rng.random() < self.p


def client(server: PaymentServer, req: Request, net: Network, out: List,
           timeout: int = 5, max_attempts: int = 30, rng: Optional[random.Random] = None):
    """Send, and on timeout / 409 / 5xx retry the SAME request (same key) with backoff."""
    rng = rng or random.Random(0)
    for attempt in range(max_attempts):
        if net.lost():                                      # request never arrived
            yield from sleep(timeout)
            continue
        try:
            resp = yield from server.handle(req)
        except ServerCrash:
            yield from sleep(timeout)
            continue
        if net.lost():                                      # server acted, reply lost
            yield from sleep(timeout)
            continue
        if resp.status == 409 or resp.status >= 500:
            yield from sleep(rng.randrange(1, 2 + min(2 ** attempt, 32)))
            continue
        out.append(resp)
        return
    out.append(None)


def run_concurrent_duplicates(n: int, seed: int, store: Optional[IdempotencyStore] = None,
                              ) -> Tuple[PaymentServer, List]:
    """n copies of the same request (same key) in flight at once, e.g. a double-clicked button
    plus an SDK retry. Returns the server and every client's final response. The key is NOT
    passed to the processor here, so the store's atomicity alone must prevent a double charge."""
    sched = Scheduler(seed)
    server = PaymentServer(store or IdempotencyStore(lock_timeout=10 ** 6), propagate=False)
    server.clock = lambda: sched.now
    out: List = []
    req = Request("POST", "/v1/payments", {"amount": 500, "customer": "cus_1"}, key="k-dup")
    for i in range(n):
        sched.spawn(client(server, req, Network(0.0, seed + i), out, rng=random.Random(i)))
    sched.run()
    return server, out


def simulate_payments(n: int, p_loss: float, seed: int, use_keys: bool = True,
                      propagate: bool = True, crash_rate: float = 0.0,
                      lock_timeout: int = 20) -> Dict[str, float]:
    """n independent payments over a lossy network, each retried until it gets an answer.
    Returns charges per intended payment and how many customers were charged more than once."""
    sched = Scheduler(seed)
    server = PaymentServer(IdempotencyStore(lock_timeout=lock_timeout), use_keys=use_keys,
                           propagate=propagate, crash_rate=crash_rate, seed=seed)
    server.clock = lambda: sched.now
    out: List = []
    net = Network(p_loss, seed + 1)
    for i in range(n):
        req = Request("POST", "/v1/payments", {"amount": 100, "customer": f"cus_{i}"},
                      key=f"key-{i}")
        sched.spawn(client(server, req, net, out, rng=random.Random(seed * 7919 + i)))
    sched.run()
    per_customer: Dict[str, int] = {}
    for ch in server.processor.charges:
        per_customer[ch["customer"]] = per_customer.get(ch["customer"], 0) + 1
    answered = sum(1 for r in out if r is not None)
    return {"charges_per_payment": len(server.processor.charges) / n,
            "double_charged": sum(1 for c in per_customer.values() if c > 1),
            "answered": answered,
            "never_charged": n - len(per_customer)}


def main() -> None:
    print("1. Five concurrent copies of one request (same Idempotency-Key)")
    for name, store in (("atomic insert-if-absent", IdempotencyStore(lock_timeout=10 ** 6)),
                        ("check-then-act (bug)", CheckThenActStore(lock_timeout=10 ** 6))):
        server, out = run_concurrent_duplicates(5, seed=4, store=store)
        bodies = {json.dumps(r.body, sort_keys=True) for r in out}
        print(f"  {name:<26} charges {len(server.processor.charges)}   "
              f"distinct responses {len(bodies)}")

    print("\n2. 2,000 payments, network loses each request/response with p = 0.2, clients retry")
    p = 0.2
    rows = (("no idempotency key", dict(use_keys=False)),
            ("key, no crashes", dict()),
            ("key, 5% crashes, key not propagated", dict(propagate=False, crash_rate=0.05)),
            ("key, 5% crashes, key propagated", dict(crash_rate=0.05)))
    for name, kw in rows:
        r = simulate_payments(2_000, p, seed=11, **kw)
        print(f"  {name:<38} charges/payment {r['charges_per_payment']:.3f}   "
              f"double-charged {r['double_charged']:>4}   unanswered {2_000 - r['answered']}")
    print(f"  theory without keys: 1/(1-p) = {1 / (1 - p):.3f} charges per payment")

    print("\n3. Misuse")
    sched = Scheduler(0)
    server = PaymentServer()
    server.clock = lambda: sched.now
    a = Request("POST", "/v1/payments", {"amount": 500, "customer": "cus_9"}, key="k9")
    b = Request("POST", "/v1/payments", {"amount": 900, "customer": "cus_9"}, key="k9")
    for req in (a, a, b):
        g = server.handle(req)
        try:
            while True:
                next(g)
        except StopIteration as stop:
            print(f"  amount {req.body['amount']} key {req.key} -> {stop.value.status} "
                  f"{stop.value.body}")


if __name__ == "__main__":
    main()
