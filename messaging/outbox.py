"""
The dual-write problem and its fixes, built from scratch: a tiny transactional database (atomic
multi-row commits and a write-ahead log you can tail), a broker, and an order service that must
both save an order and publish an "OrderPlaced" event. Three ways to do it under random crash
injection:

  dual write          save, then publish (or publish, then save): a crash in between leaves
                      the database and the event stream disagreeing, forever
  outbox + poller     save the order AND an outbox row in ONE transaction; a relay publishes
                      unsent outbox rows and marks them sent (a crash in between = a duplicate
                      event, never a missing one)
  outbox + CDC        the relay tails the database's write-ahead log instead of polling (what
                      Debezium does with the MySQL binlog / Postgres logical decoding)

and a consumer that turns at-least-once delivery into exactly-once *effects* with an inbox
(dedupe) table updated in the same transaction as the effect.

The key idea: you cannot atomically write to two systems without a distributed transaction, so
write to ONE system (the database) atomically, and derive the other (the event) from it,
asynchronously and retryably. Retries make duplicates; the inbox makes duplicates harmless.

Run:
    python messaging/outbox.py
"""
from __future__ import annotations

import random
from typing import Dict, List, Optional, Tuple


class Crash(Exception):
    """The process died here. Nothing after this line ran."""


class Database:
    """Tables of rows; a transaction buffers writes and applies them all at commit, then appends
    them to the write-ahead log (WAL) with a log sequence number (LSN)."""

    def __init__(self):
        self.tables: Dict[str, Dict[str, dict]] = {}
        self.wal: List[Tuple[int, str, str, dict]] = []      # (lsn, table, key, row)

    def begin(self) -> "Txn":
        return Txn(self)

    def get(self, table: str, key: str) -> Optional[dict]:
        return self.tables.get(table, {}).get(key)

    def rows(self, table: str) -> Dict[str, dict]:
        return self.tables.get(table, {})


class Txn:
    def __init__(self, db: Database):
        self.db = db
        self.writes: List[Tuple[str, str, dict]] = []

    def put(self, table: str, key: str, row: dict) -> None:
        self.writes.append((table, key, dict(row)))

    def commit(self) -> None:
        for table, key, row in self.writes:                  # all or nothing: no crash points
            self.db.tables.setdefault(table, {})[key] = row
            self.db.wal.append((len(self.db.wal), table, key, row))


class Broker:
    def __init__(self):
        self.events: List[dict] = []

    def publish(self, event: dict) -> None:
        self.events.append(dict(event))


def maybe_crash(rng: random.Random, p: float) -> None:
    if rng.random() < p:
        raise Crash()


# --------------------------------------------------------------------------------------------
# Producer side: three ways to "save the order and tell the world"
# --------------------------------------------------------------------------------------------

def place_order_dual_write(db: Database, broker: Broker, order_id: str, rng: random.Random,
                           p_crash: float, publish_first: bool = False) -> None:
    event = {"event_id": f"evt-{order_id}", "type": "OrderPlaced", "order_id": order_id}
    if publish_first:
        broker.publish(event)
        maybe_crash(rng, p_crash)              # crash here: an event for an order that never was
        txn = db.begin()
        txn.put("orders", order_id, {"status": "placed"})
        txn.commit()
    else:
        txn = db.begin()
        txn.put("orders", order_id, {"status": "placed"})
        txn.commit()
        maybe_crash(rng, p_crash)              # crash here: an order nobody will ever hear about
        broker.publish(event)


def place_order_outbox(db: Database, order_id: str, rng: random.Random, p_crash: float) -> None:
    maybe_crash(rng, p_crash)                  # crash before commit: nothing happened, fine
    txn = db.begin()
    txn.put("orders", order_id, {"status": "placed"})
    txn.put("outbox", order_id, {"event_id": f"evt-{order_id}", "type": "OrderPlaced",
                                 "order_id": order_id, "sent": False})
    txn.commit()


class PollingRelay:
    """Publishes unsent outbox rows in insertion order, then marks them sent. A crash between
    publish and mark = the row is published again on the next run (at-least-once)."""

    def __init__(self, db: Database, broker: Broker):
        self.db, self.broker = db, broker

    def run_once(self, rng: random.Random, p_crash: float) -> int:
        sent = 0
        for key, row in list(self.db.rows("outbox").items()):
            if row["sent"]:
                continue
            self.broker.publish({k: v for k, v in row.items() if k != "sent"})
            maybe_crash(rng, p_crash)
            txn = self.db.begin()
            txn.put("outbox", key, dict(row, sent=True))
            txn.commit()
            sent += 1
        return sent


class CdcRelay:
    """Tails the WAL from a saved position (like a Debezium connector reading the binlog) and
    publishes every outbox insert. The position is saved after publishing, so a crash replays
    from the last saved position: duplicates, never gaps."""

    def __init__(self, db: Database, broker: Broker):
        self.db, self.broker = db, broker
        self.position = 0                       # persisted connector offset

    def run_once(self, rng: random.Random, p_crash: float) -> int:
        published = 0
        pos = self.position
        while pos < len(self.db.wal):
            _, table, _, row = self.db.wal[pos]
            if table == "outbox" and not row["sent"]:
                self.broker.publish({k: v for k, v in row.items() if k != "sent"})
                published += 1
                maybe_crash(rng, p_crash)
            pos += 1
            self.position = pos if rng.random() < 0.3 else self.position   # saved now and then
        self.position = pos
        return published


# --------------------------------------------------------------------------------------------
# Consumer side: at-least-once delivery, exactly-once effects
# --------------------------------------------------------------------------------------------

class InboxConsumer:
    """Applies each event's effect (reserve stock for the order) and records the event id in
    an inbox table IN THE SAME TRANSACTION. A redelivered event finds its id and is skipped."""

    def __init__(self, db: Database, dedupe: bool = True):
        self.db, self.dedupe = db, dedupe
        self.position = 0                       # offset into the broker's event list

    def run(self, broker: Broker, rng: random.Random, p_crash: float) -> None:
        while self.position < len(broker.events):
            event = broker.events[self.position]
            if not (self.dedupe and self.db.get("inbox", event["event_id"])):
                txn = self.db.begin()
                current = self.db.get("stock_reserved", event["order_id"]) or {"count": 0}
                txn.put("stock_reserved", event["order_id"], {"count": current["count"] + 1})
                if self.dedupe:
                    txn.put("inbox", event["event_id"], {"done": True})
                txn.commit()
            maybe_crash(rng, p_crash)           # crash before committing the offset: redelivery
            self.position += 1


def run_until_done(fn, *args) -> int:
    """Call fn(*args) until it completes without crashing (a restarted process). Returns the
    number of crashes."""
    crashes = 0
    while True:
        try:
            fn(*args)
            return crashes
        except Crash:
            crashes += 1


def simulate(mode: str, n_orders: int = 200, p_crash: float = 0.1,
             consumer_dedupe: bool = True, seed: int = 0) -> Dict[str, int]:
    """mode: 'dual_write', 'dual_write_publish_first', 'outbox_poll', 'outbox_cdc'.
    Each order request is attempted once (a crash loses the in-memory request, like a pod dying
    after the client has gone); relays and consumers are restarted until they finish."""
    rng = random.Random(seed)
    db, broker = Database(), Broker()
    poll, cdc = PollingRelay(db, broker), CdcRelay(db, broker)
    crashes = 0
    for i in range(n_orders):
        oid = f"o{i:04d}"
        try:
            if mode == "dual_write":
                place_order_dual_write(db, broker, oid, rng, p_crash)
            elif mode == "dual_write_publish_first":
                place_order_dual_write(db, broker, oid, rng, p_crash, publish_first=True)
            else:
                place_order_outbox(db, oid, rng, p_crash)
        except Crash:
            crashes += 1
        if mode == "outbox_poll" and i % 10 == 9:
            crashes += run_until_done(poll.run_once, rng, p_crash)
        if mode == "outbox_cdc" and i % 10 == 9:
            crashes += run_until_done(cdc.run_once, rng, p_crash)
    if mode == "outbox_poll":
        crashes += run_until_done(poll.run_once, rng, p_crash)
    if mode == "outbox_cdc":
        crashes += run_until_done(cdc.run_once, rng, p_crash)

    consumer_db = Database()
    consumer = InboxConsumer(consumer_db, dedupe=consumer_dedupe)
    crashes += run_until_done(consumer.run, broker, rng, p_crash)

    orders = set(db.rows("orders"))
    event_orders = [e["order_id"] for e in broker.events]
    effects = consumer_db.rows("stock_reserved")
    return {
        "orders": len(orders),
        "events": len(event_orders),
        "missing_events": len(orders - set(event_orders)),       # order saved, never announced
        "phantom_events": len(set(event_orders) - orders),       # announced, never saved
        "duplicate_events": len(event_orders) - len(set(event_orders)),
        "wrong_effects": sum(1 for o in orders if effects.get(o, {"count": 0})["count"] != 1)
                         + sum(1 for o in effects if o not in orders),
        "crashes": crashes,
    }


def main() -> None:
    print("200 orders, 10% crash probability at every crash point:")
    print(f"  {'mode':26s} {'orders':>6s} {'events':>6s} {'missing':>7s} {'phantom':>7s} "
          f"{'dup evts':>8s} {'wrong effects':>13s}")
    for mode in ("dual_write", "dual_write_publish_first", "outbox_poll", "outbox_cdc"):
        for dedupe in ((True, False) if mode == "outbox_poll" else (True,)):
            r = simulate(mode, consumer_dedupe=dedupe, seed=1)
            label = mode + ("" if dedupe else " (no inbox)")
            print(f"  {label:26s} {r['orders']:6d} {r['events']:6d} {r['missing_events']:7d} "
                  f"{r['phantom_events']:7d} {r['duplicate_events']:8d} "
                  f"{r['wrong_effects']:13d}")


if __name__ == "__main__":
    main()
