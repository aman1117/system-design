"""
Step-by-step terminal walkthrough of an idempotency key at work, driving the real PaymentServer
from idempotency.py one message at a time:

  1. POST /v1/payments succeeds on the server, but the response is lost: the client times out
  2. the client retries with the SAME key: the server replays the stored response, no new charge
  3. a double-click: two copies race; one runs, the other gets 409, then a replay
  4. a client bug: the same key with a different amount -> 422
  5. the server crashes after charging but before saving the response: the key stays IN_FLIGHT
     (409) until its lock expires; the retry re-runs the handler, and only the key passed down
     to the processor stops a second charge
  6. the contrast: the same lost response without a key -> the customer is charged twice

Run:
    python api_design/idempotency_visual.py              (press Enter between steps)
    python api_design/idempotency_visual.py --no-pause
"""
from __future__ import annotations

import sys

from idempotency import (IdempotencyStore, PaymentServer, Request, Response, ServerCrash)

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv
W = 92


def pause() -> None:
    if PAUSE:
        input("  [Enter] ")


def title(text: str) -> None:
    print("\n" + "═" * W)
    print(f"  {text}")
    print("═" * W)


def msg(src: str, dst: str, text: str, lost: bool = False) -> None:
    """One arrow in a 3-lane sequence diagram: client | server | processor. The label goes on
    the arrow if it fits, otherwise on its own line just above it."""
    lanes = {"client": 2, "server": 40, "processor": 78}
    a, b = lanes[src], lanes[dst]
    lo, hi = min(a, b), max(a, b)

    def lane_line():
        line = [" "] * W
        for x in lanes.values():
            line[x] = "│"
        return line

    arrow = lane_line()
    for x in range(lo + 1, hi):
        arrow[x] = "─"
    arrow[b - 1 if b > a else b + 1] = "▶" if b > a else "◀"
    label = f" {text} "
    if lost:
        x = b - 5 if b > a else b + 3
        arrow[x:x + 3] = list("╳╳╳")
    if not lost and len(label) <= hi - lo - 4:
        arrow[lo + 2:lo + 2 + len(label)] = list(label)
    else:
        above = lane_line()
        print("".join(above[:lo + 2]).rstrip().ljust(lo + 2) + text + (
            "   (lost in the network)" if lost else ""))
    print("".join(arrow).rstrip())


def lanes_header() -> None:
    print(f"  {'CLIENT':<38}{'SERVER':<38}PROCESSOR")


def state(server: PaymentServer) -> None:
    recs = server.store.records
    rows = []
    for k, r in recs.items():
        resp = f"{r.response.status} {r.response.body.get('id', '')}" if r.response else "-"
        rows.append(f"{k:<10} {r.state:<9} fp={r.fingerprint[:8]}…  locked_at={r.locked_at:<4} "
                    f"runs={r.executions}  response={resp}")
    rows = rows or ["(empty)"]
    ledger = [f"{c['id']}  {c['amount']:>5}¢  {c['customer']}" for c in
              server.processor.charges] or ["(no charges)"]
    w1 = max(max(len(r) for r in rows) + 2, 24)
    w2 = max(max(len(r) for r in ledger) + 2, 26)
    print(f"  ┌─ idempotency store {'─' * (w1 - 20)}┐  ┌─ card network ledger {'─' * (w2 - 22)}┐")
    for i in range(max(len(rows), len(ledger))):
        a = rows[i] if i < len(rows) else ""
        b = ledger[i] if i < len(ledger) else ""
        print(f"  │ {a:<{w1 - 1}}│  │ {b:<{w2 - 1}}│")
    print(f"  └{'─' * w1}┘  └{'─' * w2}┘")


def run(server: PaymentServer, req: Request) -> Response:
    g = server.handle(req)
    try:
        while True:
            next(g)
    except StopIteration as stop:
        return stop.value


def body_str(r: Response) -> str:
    return f"{r.status} " + ", ".join(f"{k}={v}" for k, v in r.body.items()
                                      if not isinstance(v, dict)) if r.status < 400 else \
        f"{r.status} {r.body['error']['code']}"


def main() -> None:
    clock = [0]
    server = PaymentServer(IdempotencyStore(lock_timeout=30))
    server.clock = lambda: clock[0]
    pay = Request("POST", "/v1/payments", {"amount": 500, "customer": "cus_ada"}, key="key-A1")

    title("1. The response is lost: did the charge happen?")
    lanes_header()
    msg("client", "server", "POST /v1/payments  Idempotency-Key: key-A1  amount=500")
    print("  server: INSERT key-A1 (IN_FLIGHT) atomically -> started")
    r = run(server, pay)
    msg("server", "processor", "charge 500¢ (key-A1)")
    msg("processor", "server", server.processor.charges[-1]["id"])
    print("  server: store response under key-A1, state DONE")
    msg("server", "client", body_str(r), lost=True)
    print("  client: no answer after 10 s. The charge DID happen, but the client cannot know.")
    state(server)
    pause()

    title("2. Retry with the same key: replay, no second charge")
    lanes_header()
    clock[0] = 12
    msg("client", "server", "POST /v1/payments  Idempotency-Key: key-A1  (same body)")
    r = run(server, pay)
    print(f"  server: {server.log[-1].split(' ', 2)[2]}  (fingerprint matches, state DONE)")
    msg("server", "client", body_str(r))
    print("  The client gets the original 201 byte for byte. Ledger: still one charge.")
    state(server)
    pause()

    title("3. Double-click: two copies of one request race")
    lanes_header()
    clock[0] = 20
    dbl = Request("POST", "/v1/payments", {"amount": 1200, "customer": "cus_bob"}, key="key-B7")
    ga, gb = server.handle(dbl), server.handle(dbl)
    msg("client", "server", "copy 1: POST key-B7 amount=1200")
    next(ga)
    print(f"  server: {server.log[-1].split(' ', 2)[2]}   (atomic insert wins)")
    msg("client", "server", "copy 2: POST key-B7 amount=1200")
    next(gb)
    print(f"  server: {server.log[-1].split(' ', 2)[2]}   (key exists, IN_FLIGHT)")
    try:
        next(gb)
    except StopIteration as stop:
        msg("server", "client", f"copy 2: {body_str(stop.value)}  (retry later)")
    next(ga)
    msg("server", "processor", "charge 1200¢ (key-B7)")
    try:
        next(ga)
    except StopIteration as stop:
        msg("server", "client", f"copy 1: {body_str(stop.value)}")
    clock[0] = 23
    r = run(server, dbl)
    msg("server", "client", f"copy 2 retried: {body_str(r)}  (replay)")
    state(server)
    pause()

    title("4. Client bug: same key, different request")
    lanes_header()
    wrong = Request("POST", "/v1/payments", {"amount": 900, "customer": "cus_ada"}, key="key-A1")
    msg("client", "server", "POST key-A1 amount=900  (key reused for a new payment!)")
    r = run(server, wrong)
    msg("server", "client", body_str(r))
    print("  The fingerprint (hash of method, path, body) differs: refuse loudly instead of")
    print("  replaying a response that belongs to another request.")
    pause()

    title("5. The server crashes between the charge and saving the response")
    lanes_header()
    clock[0] = 40
    crash = Request("POST", "/v1/payments", {"amount": 300, "customer": "cus_cy"}, key="key-C3")
    server.crash_rate = 1.0
    msg("client", "server", "POST key-C3 amount=300")
    try:
        run(server, crash)
    except ServerCrash:
        pass
    msg("server", "processor", "charge 300¢ (key-C3)")
    print("  server: ✖ process dies before `store.complete`. key-C3 stays IN_FLIGHT, no response.")
    server.crash_rate = 0.0
    state(server)
    pause()
    clock[0] = 50
    msg("client", "server", "retry at t=50: POST key-C3")
    r = run(server, crash)
    msg("server", "client", f"{body_str(r)}  (lock held until t=70)")
    clock[0] = 75
    msg("client", "server", "retry at t=75: POST key-C3")
    r = run(server, crash)
    print(f"  server: {server.log[-1].split(' ', 2)[2]}   (lock expired: take over, run again)")
    msg("server", "processor", "charge 300¢ (key-C3)  <- same key, processor dedupes")
    msg("server", "client", body_str(r))
    print("  The handler ran twice, the card was charged once: the key went END TO END.")
    state(server)
    pause()

    title("6. Contrast: the same lost response, no idempotency key")
    lanes_header()
    naive = PaymentServer(use_keys=False)
    nk = Request("POST", "/v1/payments", {"amount": 500, "customer": "cus_dee"})
    r = run(naive, nk)
    msg("client", "server", "POST /v1/payments amount=500 (no key)")
    msg("server", "client", body_str(r), lost=True)
    r = run(naive, nk)
    msg("client", "server", "retry: POST /v1/payments amount=500")
    msg("server", "client", body_str(r))
    state(naive)
    print("\n  Two charges for one click. Every non-idempotent POST that a client, SDK, proxy or")
    print("  load balancer may retry needs a key, or this is your next support ticket.")


if __name__ == "__main__":
    main()
