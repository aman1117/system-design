"""
Watch a booking saga run, fail, compensate, crash and resume, one message at a time.

Part 1, a saga that must be COMPENSATED: the flight is reserved, the hotel reservation's
response is lost (the orchestrator retries with the same idempotency key and gets the same
hold back, not a second room), then the payment is refused for insufficient funds. The
orchestrator logs the failure and runs the compensations in reverse order: cancel the
hotel, cancel the flight. Nothing leaks.

Part 2, a saga that COMMITS through a crash: the orchestrator dies right after logging that
the payment (the pivot) succeeded. A brand-new orchestrator reads the saga log, sees that
steps 1-3 are done, and continues with the retriable confirmations; one confirmation
request is lost and simply retried.

You see each log record as it is written (the log is written BEFORE acting), each network
message, and the state of the three services after every step.

Run:
    python architecture/saga_visual.py            (press Enter for the next step)
    python architecture/saga_visual.py --no-pause
"""
from __future__ import annotations

import random
import sys

from saga import (STEPS, BusinessError, Crash, CrashInjector, InventoryService, Network,
                  Orchestrator, PaymentService, SagaLog, Timeout)

PAUSE = "--no-pause" not in sys.argv and sys.stdin.isatty()
TTY = sys.stdout.isatty()


def color(code: str, s: str) -> str:
    return f"\033[{code}m{s}\033[0m" if TTY else s


def pause() -> None:
    if PAUSE:
        try:
            input("  [Enter] ")
        except EOFError:
            print()


class LoudLog(SagaLog):
    def append(self, crash, **record) -> None:
        extra = ""
        if "step" in record:
            extra = f" step {record['step'] + 1} ({STEPS[record['step']].name})"
        if "reason" in record:
            extra += f" reason={record['reason']!r}"
        print(color("33", f"  LOG #{len(self.records) + 1:<2d} {record['type']}{extra}"))
        super().append(crash, **record)


class LoudNetwork(Network):
    def __init__(self, world_view, **kw) -> None:
        super().__init__(random.Random(0), **kw)
        self.world_view = world_view

    def call(self, service, op, key, **args):
        arrow = f"  orchestrator ──{op}({key})──▶ {service.name}"
        try:
            result = super().call(service, op, key, **args)
            print(f"{arrow}\n      {color('32', '✓ ' + str(result))}")
            return result
        except Timeout:
            print(f"{arrow}\n      {color('31', '✗ timeout: ' + self.trace[-1].split('-> ')[1])}"
                  f"  (outcome unknown to the orchestrator)")
            raise
        except BusinessError as e:
            print(f"{arrow}\n      {color('31', '✗ refused: ' + str(e))}")
            raise
        finally:
            self.world_view()
            pause()


def make_services(balance: int):
    flight = InventoryService("flight", {"FL1": 2})
    hotel = InventoryService("hotel", {"HT1": 2})
    payment = PaymentService({"alice": balance})
    return {"flight": flight, "hotel": hotel, "payment": payment}


def show(services) -> None:
    f, h, p = services["flight"], services["hotel"], services["payment"]

    def holds(svc):
        items = [f"{k.split(':')[0]}={x['status']}" for k, hs in svc.holds.items() for x in hs]
        return ", ".join(items) or "none"

    lines = [f"flight FL1: {f.available['FL1']}/{f.capacity['FL1']} seats free; holds: "
             f"{holds(f)}",
             f"hotel  HT1: {h.available['HT1']}/{h.capacity['HT1']} rooms free; holds: "
             f"{holds(h)}",
             f"payment   : alice ${p.balances['alice']}, merchant ${p.merchant}; "
             f"executions {p.executions}"]
    width = max(len(s) for s in lines) + 2
    print("      ┌" + "─" * width + "┐")
    for s in lines:
        print("      │ " + s.ljust(width - 1) + "│")
    print("      └" + "─" * width + "┘")


def part1() -> None:
    print("=" * 78)
    print("PART 1: trip-A for alice ($300 in her account, the trip costs $900)")
    print("        the hotel's first response is lost; the payment is refused")
    print("=" * 78)
    services = make_services(300)
    net = LoudNetwork(lambda: show(services), script={("hotel", "reserve", 1): "resp"})
    log = LoudLog()
    orch = Orchestrator(services, net, log, CrashInjector(random.Random(0)))
    outcome = orch.start("trip-A", {"flight": "FL1", "hotel": "HT1", "account": "alice",
                                     "amount": 900})
    print(f"\n  outcome: {color('36', outcome.upper())}. The hotel received 3 messages but "
          f"executed {services['hotel'].executions} operations (one reserve, one cancel); "
          f"the refused charge needed no refund; every seat and room is back; alice still "
          f"has ${services['payment'].balances['alice']}.")
    pause()


def part2() -> None:
    print("=" * 78)
    print("PART 2: trip-B for alice ($2,000): the orchestrator crashes right after logging")
    print("        that the payment (the pivot) succeeded; a new process resumes the saga")
    print("=" * 78)
    services = make_services(2000)
    net = LoudNetwork(lambda: show(services), script={("flight", "confirm", 1): "req"})
    log = LoudLog()
    crash = CrashInjector(random.Random(0), at={7})
    try:
        Orchestrator(services, net, log, crash).start(
            "trip-B", {"flight": "FL1", "hotel": "HT1", "account": "alice", "amount": 900})
    except Crash:
        print(color("31", "\n  ✗✗ ORCHESTRATOR CRASHED after LOG #7. Its memory is gone; "
                          "the log is not.\n"))
        pause()
    print("  A new orchestrator starts and replays the saga log:")
    for i, r in enumerate(log.records, 1):
        step = f" step {r['step'] + 1}" if "step" in r else ""
        print(f"    #{i} {r['type']}{step}")
    print("  -> steps 1-3 done, past the pivot: only forward from here.\n")
    pause()
    outcome = Orchestrator(services, net, log, crash).resume("trip-B")
    p = services["payment"]
    print(f"\n  outcome: {color('36', outcome.upper())}. alice was charged exactly once "
          f"(payment executions={p.executions}), both holds confirmed, "
          f"{len(log.records)} log records in total.")


def main() -> None:
    part1()
    part2()


if __name__ == "__main__":
    main()
