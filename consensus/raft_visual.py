"""
Raft, message by message: a terminal walkthrough of a 5-server cluster (built on raft.py).

  1. an election: one server times out first, asks for votes, becomes leader
  2. a write: the leader appends, replicates, counts a majority, commits, answers
  3. a partition isolates the leader with one follower: its new write can never commit
  4. the majority side times out, elects a new leader in a higher term, commits writes
  5. the partition heals: the old leader sees the higher term and steps down, and its
     uncommitted entry is overwritten (log repair: reject, back up, resend, truncate)

Run:
    python consensus/raft_visual.py              (press Enter between steps)
    python consensus/raft_visual.py --no-pause
"""
from __future__ import annotations

import sys

from raft import (LEADER, AppendEntries, AppendEntriesReply, ClientReply, ClientRequest,
                  Cluster, Probe, RaftConfig, RequestVote, RequestVoteReply)

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv


def pause() -> None:
    if PAUSE:
        input("  [Enter] ")


def show_cmd(e) -> str:
    if e.command is None:
        return "no-op"
    _, _, op, key, a, _ = e.command
    return f"{key}={a}" if op == "put" else f"{op} {key}"


def fmt(msg) -> str:
    if isinstance(msg, RequestVote):
        return (f"RequestVote(term {msg.term}, last log {msg.last_log_index}"
                f"@t{msg.last_log_term})")
    if isinstance(msg, RequestVoteReply):
        return f"vote {'GRANTED' if msg.granted else 'refused'} (term {msg.term})"
    if isinstance(msg, AppendEntries):
        body = ", ".join(show_cmd(e) for e in msg.entries) or "heartbeat"
        return (f"AppendEntries(term {msg.term}, prev {msg.prev_index}@t{msg.prev_term}, "
                f"[{body}], commit {msg.leader_commit})")
    if isinstance(msg, AppendEntriesReply):
        if msg.success:
            return f"ok, match {msg.match} (term {msg.term})"
        return f"REJECT (term {msg.term}), retry from {msg.hint}" if msg.hint else \
            f"REJECT: stale term (my term is {msg.term})"
    if isinstance(msg, ClientRequest):
        return f"client: {msg.op[0]} {msg.op[1]}={msg.op[2]}"
    if isinstance(msg, ClientReply):
        if msg.ok:
            return "reply OK"
        if msg.leader_hint is None:
            return "reply: not leader (leader unknown)"
        return f"reply: not leader (try {msg.leader_hint})"
    return type(msg).__name__


_LAST_WAS_EMPTY = {}   # (leader, follower) -> was the last AppendEntries delivered empty?


def print_trace(cl: Cluster, start: int, quiet_heartbeats: bool, limit=34) -> int:
    lines, hidden = [], 0
    trace = cl.net.trace
    for t, src, dst, msg, event in trace[start:]:
        heartbeat = False
        if isinstance(msg, AppendEntries) and event == "deliver":
            heartbeat = not msg.entries
            _LAST_WAS_EMPTY[(msg.leader, dst)] = heartbeat
        elif isinstance(msg, AppendEntriesReply) and msg.success and event == "deliver":
            heartbeat = _LAST_WAS_EMPTY.get((dst, src), False)
        if quiet_heartbeats and heartbeat:
            hidden += 1
            continue
        mark = {"deliver": "  ", "drop": "✗ ", "lost": "✗ "}[event]
        note = "   (cut by the partition)" if event != "deliver" else ""
        lines.append(f"   {mark}t={t:7.1f} ms  {src:>5s} → {dst:<5s} {fmt(msg)}{note}")
    for line in lines[:limit]:
        print(line)
    if len(lines) > limit:
        print(f"     ... {len(lines) - limit} more messages")
    if hidden:
        print(f"     ({hidden} heartbeat messages not shown)")
    return len(trace)


def draw(cl: Cluster) -> None:
    print()
    for nid, nd in cl.nodes.items():
        role = "CRASHED" if nd.crashed else nd.state
        cells = "".join(f"[{i}|t{nd.term_at(i)} {show_cmd(nd.entry(i)):6s}]"
                        for i in range(1, nd.last_index() + 1))
        print(f"   {nid} {role:9s} term {nd.current_term}  commit {nd.commit_index}  {cells}")
    print()


def header(title: str) -> None:
    print("\n" + "─" * 100)
    print(title)
    print("─" * 100)


def main():
    cfg = RaftConfig(election_timeout=(150.0, 300.0), heartbeat=50.0)
    cl = Cluster(n=5, seed=3, cfg=cfg, delay=(2.0, 8.0)).start()
    probe = Probe(cl, "client")
    cl.net.trace = []
    mark = 0

    header("1. Election. Every server starts as a follower with a random timeout in "
           "[150, 300] ms.")
    cl.run(1000.0, stop=lambda: cl.leader() is not None)
    cl.run(20.0)
    mark = print_trace(cl, mark, quiet_heartbeats=False)
    lead = cl.leader()
    print(f"\n   {lead.id} timed out first, became a candidate for term {lead.current_term}, "
          f"got a majority (3 of 5) and is leader.\n   It appended a no-op to commit "
          f"entries of earlier terms, and its heartbeats stop the others' timers.")
    draw(cl)
    pause()

    header(f"2. A write. The client sends x=1 to the leader {lead.id}.")
    probe.submit(lead.id, ("put", "x", 1, None))
    cl.run(40.0)
    mark = print_trace(cl, mark, quiet_heartbeats=True)
    print(f"\n   Committed once 3 of 5 logs hold it (the leader counts itself); followers "
          f"learn the new commit index\n   on the next AppendEntries and apply it then.")
    draw(cl)
    pause()

    old = lead.id
    buddy = next(i for i in cl.ids if i != old)
    others = [i for i in cl.ids if i not in (old, buddy)]
    header(f"3. Partition: {{{old}, {buddy}}} | {{{', '.join(others)}}}. The client "
           f"(next to {old}) writes x=2 to the old leader.")
    cl.partition([old, buddy, "client"], others)
    probe.submit(old, ("put", "x", 2, None))
    cl.run(60.0)
    mark = print_trace(cl, mark, quiet_heartbeats=True, limit=16)
    print(f"\n   {old} still believes it leads term {cl.nodes[old].current_term}. x=2 reaches "
          f"only 2 of 5 logs: it can never commit,\n   so the client gets no answer "
          f"(a timeout, not an error: it may or may not have happened).")
    draw(cl)
    pause()

    header(f"4. The majority side hears nothing for an election timeout and elects a new "
           f"leader.")
    cl.run(600.0, stop=lambda: any(cl.nodes[i].state == LEADER for i in others))
    cl.run(30.0)
    mark = print_trace(cl, mark, quiet_heartbeats=True)
    new = next(i for i in others if cl.nodes[i].state == LEADER)
    probe2 = Probe(cl, "client2")
    cl.net.partition([old, buddy, "client"], others + ["client2"])
    probe2.submit(new, ("put", "x", 3, None))
    cl.run(40.0)
    mark = print_trace(cl, mark, quiet_heartbeats=True, limit=12)
    print(f"\n   {new} won term {cl.nodes[new].current_term} with 3 votes (the election "
          f"restriction holds: its log has x=1).\n   A second client next to it writes x=3, "
          f"which commits on {', '.join(others)}. Two leaders exist, in different terms;\n"
          f"   only the one in the higher term can commit anything.")
    draw(cl)
    pause()

    header("5. Heal. The old leader learns of the higher term, steps down, and its log is "
           "repaired.")
    cl.heal()
    cl.run(160.0)
    mark = print_trace(cl, mark, quiet_heartbeats=True, limit=40)
    print(f"\n   {old}'s uncommitted x=2 was overwritten by the new leader's entries; no "
          f"acknowledged write was lost.\n   All five logs are identical up to the commit "
          f"index. Safety violations seen by the monitor: {len(cl.monitor.violations)}.")
    draw(cl)
    s = cl.net.stats
    print(f"   messages: {s['sent']} sent, {s['delivered']} delivered, {s['dropped']} lost "
          f"to the partition")


if __name__ == "__main__":
    main()
