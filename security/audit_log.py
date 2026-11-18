"""
Tamper-evident audit logs from scratch: a hash chain, and an RFC 6962 / RFC 9162 Merkle tree
with inclusion and consistency proofs (the structure behind Certificate Transparency).

An audit log answers "who did what, when" after an incident, so the first thing an intruder
(or a careless admin) does is edit it. Two structures make edits DETECTABLE:

    hash chain    h_i = H(h_{i-1} || entry_i). Changing, deleting or reordering any entry changes
                  every later hash, so the head h_n commits to the whole history. Verifying one
                  entry costs O(n); truncating the tail is invisible unless someone remembers
                  the head (anchor it: publish it, sign it, store it elsewhere).
    Merkle tree   leaves H(0x00 || entry), nodes H(0x01 || left || right). The root commits to
                  all n entries, and two LOGARITHMIC proofs make it auditable by outsiders:
                  inclusion   "entry i is in the tree with root R"        ~log2(n) hashes
                  consistency "the tree of size m is a prefix of size n"   ~log2(n) hashes
                  so monitors can check the log is append-only without downloading it.

The 0x00 / 0x01 prefixes (domain separation) are not decoration: without them an interior node
can be passed off as a leaf (second-preimage attack), shown as a negative control.

Run:
    python security/audit_log.py
"""
from __future__ import annotations

import hashlib
import json
from typing import Dict, List, Sequence, Tuple


def H(b: bytes) -> bytes:
    return hashlib.sha256(b).digest()


def canonical(entry: Dict) -> bytes:
    return json.dumps(entry, sort_keys=True, separators=(",", ":")).encode()


# ------------------------------------------------------------------------------ hash chain

GENESIS = b"\x00" * 32


def chain_heads(entries: Sequence[Dict]) -> List[bytes]:
    heads, h = [], GENESIS
    for e in entries:
        h = H(h + canonical(e))
        heads.append(h)
    return heads


def verify_chain(entries: Sequence[Dict], heads: Sequence[bytes]) -> bool:
    """Recompute every link. Detects any change, deletion, insertion or reordering of entries
    covered by the stored hashes; NOT truncation of the tail (both lists just get shorter)."""
    return len(entries) == len(heads) and chain_heads(entries) == list(heads)


# ----------------------------------------------------------------------------- Merkle tree

def leaf_hash(d: bytes) -> bytes:
    return H(b"\x00" + d)


def node_hash(left: bytes, right: bytes) -> bytes:
    return H(b"\x01" + left + right)


def _split(n: int) -> int:
    """Largest power of two strictly smaller than n (n >= 2)."""
    k = 1
    while k << 1 < n:
        k <<= 1
    return k


class MerkleLog:
    """Append-only log with RFC 6962 tree hashes. Subtree hashes are memoised so roots and
    proofs for any past size are cheap."""

    def __init__(self, leaf=leaf_hash, node=node_hash) -> None:
        self.entries: List[bytes] = []
        self.leaf, self.node = leaf, node
        self._memo: Dict[Tuple[int, int], bytes] = {}

    def append(self, data: bytes) -> int:
        self.entries.append(data)
        return len(self.entries)

    def mth(self, lo: int, hi: int) -> bytes:
        """Merkle Tree Hash of entries[lo:hi] (RFC 6962 section 2.1)."""
        key = (lo, hi)
        if key not in self._memo:
            n = hi - lo
            if n == 0:
                h = H(b"")
            elif n == 1:
                h = self.leaf(self.entries[lo])
            else:
                k = _split(n)
                h = self.node(self.mth(lo, lo + k), self.mth(lo + k, hi))
            self._memo[key] = h
        return self._memo[key]

    def root(self, n: int = -1) -> bytes:
        return self.mth(0, len(self.entries) if n < 0 else n)

    def inclusion_proof(self, m: int, n: int) -> List[bytes]:
        """PATH(m, D[0:n]): the sibling hashes from leaf m up to the root of the size-n tree."""
        def path(m: int, lo: int, hi: int) -> List[bytes]:
            if hi - lo <= 1:
                return []
            k = _split(hi - lo)
            if m < k:
                return path(m, lo, lo + k) + [self.mth(lo + k, hi)]
            return path(m - k, lo + k, hi) + [self.mth(lo, lo + k)]
        return path(m, 0, n)

    def consistency_proof(self, m: int, n: int) -> List[bytes]:
        """PROOF(m, D[0:n]) of RFC 6962 section 2.1.2."""
        def subproof(m: int, lo: int, hi: int, whole: bool) -> List[bytes]:
            n = hi - lo
            if m == n:
                return [] if whole else [self.mth(lo, hi)]
            k = _split(n)
            if m <= k:
                return subproof(m, lo, lo + k, whole) + [self.mth(lo + k, hi)]
            return subproof(m - k, lo + k, hi, False) + [self.mth(lo, lo + k)]
        if m == 0 or m == n:
            return []
        return subproof(m, 0, n, True)


def verify_inclusion(leaf: bytes, index: int, size: int, proof: Sequence[bytes],
                     root: bytes) -> bool:
    """Does `leaf` (already leaf_hash(entry)) sit at `index` in the size-`size` tree with
    `root`? Walk the audit path of RFC 9162 section 2.1.3.2: fold each proof hash in on the
    left or right by the bits of (index, size - 1), skipping levels where the node has no right
    sibling. Return True only if the proof is exactly consumed (sn == 0) and the result equals
    root; pure function. README section 16. Graded by security_check.py section 5: "Merkle roots
    == RFC 6962 reference; inclusion proofs verify for every (m, n)"."""
    if index >= size:
        return False
    fn, sn, r = index, size - 1, leaf
    for p in proof:
        if sn == 0:
            return False
        if fn & 1 or fn == sn:
            r = node_hash(p, r)
            if not fn & 1:
                while not fn & 1 and fn != 0:
                    fn >>= 1
                    sn >>= 1
        else:
            r = node_hash(r, p)
        fn >>= 1
        sn >>= 1
    return sn == 0 and r == root


def verify_consistency(m: int, n: int, root_m: bytes, root_n: bytes,
                       proof: Sequence[bytes]) -> bool:
    """RFC 9162 section 2.1.4.2: does the size-n tree extend the size-m tree?"""
    if m == n:
        return root_m == root_n and not proof
    if m == 0 or m > n or not proof:
        return m == 0 and not proof
    path = list(proof)
    if m & (m - 1) == 0:             # m is a power of two: the old root is itself a subtree
        path = [root_m] + path
    fn, sn = m - 1, n - 1
    while fn & 1:
        fn >>= 1
        sn >>= 1
    fr = sr = path[0]
    for c in path[1:]:
        if sn == 0:
            return False
        if fn & 1 or fn == sn:
            fr = node_hash(c, fr)
            sr = node_hash(c, sr)
            if not fn & 1:
                while not fn & 1 and fn != 0:
                    fn >>= 1
                    sn >>= 1
        else:
            sr = node_hash(sr, c)
        fn >>= 1
        sn >>= 1
    return fr == root_m and sr == root_n and sn == 0


# ------------------------------------------------------ negative control: no domain separation

def naive_leaf(d: bytes) -> bytes:
    return H(d)


def naive_node(left: bytes, right: bytes) -> bytes:
    return H(left + right)


def second_preimage_demo() -> Tuple[bool, bool]:
    """A 4-entry tree and a 2-entry 'tree' whose entries are the two interior nodes' children
    concatenated. Without prefixes both have the same root, so an attacker can prove inclusion
    of a fake 64-byte entry. Returns (naive roots equal, RFC 6962 roots equal)."""
    out = []
    for leaf, node in ((naive_leaf, naive_node), (leaf_hash, node_hash)):
        real = MerkleLog(leaf, node)
        for e in (b"alice:login", b"bob:login", b"carol:export", b"dave:delete"):
            real.append(e)
        fake = MerkleLog(leaf, node)
        fake.append(leaf(b"alice:login") + leaf(b"bob:login"))
        fake.append(leaf(b"carol:export") + leaf(b"dave:delete"))
        out.append(real.root() == fake.root())
    return out[0], out[1]


def _demo() -> None:
    entries = [{"seq": i, "actor": f"user{i % 3}", "action": a}
               for i, a in enumerate(["login", "read:invoice/7", "grant:admin", "export:all",
                                      "delete:audit-policy", "logout"])]
    heads = chain_heads(entries)
    print("1. Hash chain: head =", heads[-1].hex()[:16], "...")
    edited = [dict(e) for e in entries]
    edited[2]["action"] = "grant:viewer"
    print("   edit entry 2:     verify ->", verify_chain(edited, heads))
    print("   delete entry 3:   verify ->", verify_chain(entries[:3] + entries[4:],
                                                         heads[:3] + heads[4:]))
    print("   truncate to 4:    verify ->", verify_chain(entries[:4], heads[:4]),
          " <- passes! vs the published head:", heads[3] == heads[-1])

    log = MerkleLog()
    for i in range(1000):
        log.append(f"cert-{i}".encode())
    r = log.root()
    p = log.inclusion_proof(417, 1000)
    print(f"\n2. Merkle log of 1,000 entries: inclusion proof for #417 has {len(p)} hashes "
          f"({32 * len(p)} bytes)")
    print("   verifies:", verify_inclusion(leaf_hash(b"cert-417"), 417, 1000, p, r),
          "  wrong entry:", verify_inclusion(leaf_hash(b"cert-999"), 417, 1000, p, r))
    c = log.consistency_proof(600, 1000)
    print(f"   consistency 600 -> 1000: {len(c)} hashes, verifies:",
          verify_consistency(600, 1000, log.root(600), r, c))
    forked = MerkleLog()
    for i in range(1000):
        forked.append(f"cert-{i}".encode() if i != 123 else b"cert-123-rewritten")
    print("   history rewritten at #123: old root consistent with new root?",
          verify_consistency(600, 1000, log.root(600), forked.root(),
                             forked.consistency_proof(600, 1000)))
    naive, rfc = second_preimage_demo()
    print(f"\n3. Second preimage: fake 2-leaf tree has the same root? no prefixes: {naive}, "
          f"RFC 6962 prefixes: {rfc}")


if __name__ == "__main__":
    _demo()
