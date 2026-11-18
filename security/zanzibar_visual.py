"""
Step-by-step terminal walkthrough of a Zanzibar Check, driving the real engine in zanzibar.py:

  1. the tuples and the namespace config (userset rewrites) as a relation graph
  2. check(doc:readme#viewer, user:carol): every dispatch as it happens, walking
     doc viewer -> editor -> owner (dead end) -> parent folder -> group:eng -> group:sre -> carol
  3. the same user opens a second doc in that folder: the cache answers the group sub-check
  4. a Leopard index answers "is carol in group:eng?" with one set intersection
  5. carol's team leaves group:eng; a check at a STALE snapshot still says yes, a check at the
     zookie of the content write says no (the new-enemy problem)

Run:
    python security/zanzibar_visual.py              (press Enter between steps)
    python security/zanzibar_visual.py --no-pause
"""
from __future__ import annotations

import sys
from typing import List

from zanzibar import DOCS_CONFIG, LeopardIndex, TupleStore, Zanzibar

PAUSE = sys.stdin.isatty() and "--no-pause" not in sys.argv
W = 92


def pause() -> None:
    if PAUSE:
        input("  [Enter] ")


def title(text: str) -> None:
    print("\n" + "═" * W)
    print(f"  {text}")
    print("═" * W)


def box(lines: List[str]) -> None:
    width = max(len(s) for s in lines) + 2
    print("  ┌" + "─" * width + "┐")
    for s in lines:
        print("  │ " + s.ljust(width - 1) + "│")
    print("  └" + "─" * width + "┘")


def run_check(z: Zanzibar, obj: str, rel: str, user: str, at=None) -> bool:
    steps: List[str] = []
    z.trace = lambda depth, text: steps.append("  " + "│ " * depth + "├─ " + text)
    before = z.dispatches
    result = z.check(obj, rel, user, at=at)
    for s in steps:
        print(s)
    z.trace = None
    print(f"\n  => {'ALLOW' if result else 'DENY'}   ({z.dispatches - before} dispatches, "
          f"{z.cache_hits} cache hits so far)")
    return result


def main() -> None:
    store = TupleStore()
    v1 = store.write(add=[
        "doc:readme#owner@user:alice",
        "doc:readme#parent@folder:handbook",
        "doc:oncall#parent@folder:handbook",
        "folder:handbook#viewer@group:eng#member",
        "group:eng#member@group:sre#member",
        "group:eng#member@user:dave",
        "group:sre#member@user:carol",
    ])
    z = Zanzibar(DOCS_CONFIG, store, cache=True)

    title("1. Tuples and config: the relation graph Check will walk")
    box(["doc:readme#owner  @ user:alice",
         "doc:readme#parent @ folder:handbook          doc:oncall#parent @ folder:handbook",
         "folder:handbook#viewer @ group:eng#member",
         "group:eng#member @ group:sre#member          group:eng#member @ user:dave",
         "group:sre#member @ user:carol"])
    print("""
  namespace doc / folder:
    owner  = this
    editor = this ∪ owner
    viewer = this ∪ editor ∪ (parent -> viewer)      tuple_to_userset: viewers of my parent

     user:carol ──member──▶ group:sre ──member──▶ group:eng ──viewer──▶ folder:handbook
                                                                              ▲ parent
                                                                         doc:readme""")
    print(f"\n  All written in one batch at version {v1} (its zookie).")
    pause()

    title("2. check(doc:readme#viewer, user:carol)")
    print("  Depth-first; each line is one dispatch (an RPC to another server in production;\n"
          "  union branches run in parallel there, so latency ~ the longest chain).\n")
    run_check(z, "doc:readme", "viewer", "user:carol")
    print("\n  carol is never named on the doc: access flows doc -> folder -> eng -> sre -> carol.")
    pause()

    title("3. carol opens doc:oncall, in the same folder: the cache answers the sub-check")
    run_check(z, "doc:oncall", "viewer", "user:carol")
    print("\n  Cache key = (object, relation, user, snapshot). Zanzibar also rounds snapshots to a\n"
          "  coarse granularity so concurrent checks share entries.")
    pause()

    title("4. A Leopard-style index: nested groups flattened offline")
    leo = LeopardIndex(store, store.version)
    print(f"  MEMBER2GROUP(user:carol) = {sorted(leo.member2group['user:carol'])}")
    print(f"  GROUP2GROUP(group:eng)   = {sorted(leo.group2group['group:eng'])}")
    print(f"  intersection non-empty  -> carol ∈ group:eng: {leo.is_member('user:carol', 'group:eng')}"
          "   (1 lookup at any nesting depth)")
    pause()

    title("5. The new-enemy problem: an ACL change, then new content")
    v2 = store.write(remove=["group:eng#member@group:sre#member"])
    print(f"  v{v2}: admin removes group:sre from group:eng (carol loses access).")
    zookie = store.version
    print(f"  Then dave writes the Q3 incident review into doc:readme; the app stores the\n"
          f"  content WITH zookie = v{zookie} (from its content-change check).\n")
    z_stale = Zanzibar(DOCS_CONFIG, store)
    print(f"  A lagging replica evaluates carol's read at its snapshot v{v1}:")
    run_check(z_stale, "doc:readme", "viewer", "user:carol", at=v1)
    print("  ^ carol would see content written AFTER she lost access.\n")
    print(f"  With the zookie, the check must use a snapshot >= v{zookie}:")
    run_check(z_stale, "doc:readme", "viewer", "user:carol", at=zookie)
    print("\n  The zookie is an opaque, client-stored token: 'evaluate at least this fresh'. Most\n"
          "  checks can still be served from slightly stale, well-cached snapshots.")


if __name__ == "__main__":
    main()
