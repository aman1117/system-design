#pragma once
/// @file
/// Audit logs that show tampering, from scratch: a hash chain, and an RFC 6962 / RFC 9162 Merkle tree
/// with inclusion and consistency proofs (the structure behind Certificate Transparency).
///
/// An audit log answers "who did what, when" after an incident, so the first thing an intruder (or a
/// careless administrator) does is edit it. Two structures make edits DETECTABLE:
///
///     hash chain    h_i = H(h_{i-1} || entry_i), where || joins two byte strings. Changing, deleting
///                   or reordering any entry changes every later hash, so the head h_n commits to the
///                   whole history. Verifying one entry costs O(n). Cutting off the tail is invisible
///                   unless someone remembers the head (anchor it: publish it, sign it, store it
///                   elsewhere).
///     Merkle tree   leaves H(0x00 || entry), nodes H(0x01 || left || right). The root commits to all
///                   n entries, and two LOGARITHMIC proofs let outsiders audit it:
///                   inclusion   "entry i is in the tree with root R"          about log2(n) hashes
///                   consistency "the tree of size m is a prefix of size n"    about log2(n) hashes
///                   so monitors can check that the log only grows, without downloading it.
///
/// The prefixes 0x00 and 0x01 (domain separation) are not decoration: without them an inner node can
/// be passed off as a leaf (a second-preimage attack), shown here as a negative control.
///
///     ./run security/audit_log

#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/hash.hpp"
#include "common/json.hpp"

namespace security {

using namespace lab;

struct LogEntry {
    i64 seq = 0;
    std::string actor, action;
};
/// The exact bytes that are hashed: JSON with sorted keys and no spaces, so that equal entries give
/// equal bytes on every machine.
inline std::string canonical(const LogEntry& e) {
    return Json::object({{"seq", e.seq}, {"actor", e.actor}, {"action", e.action}}).canonical();
}

// ---------------------------------------------------------------- hash chain

/// h_1 ... h_n. The chain starts from h_0 = 32 zero bytes.
inline std::vector<std::string> chain_heads(const std::vector<LogEntry>& entries) {
    std::vector<std::string> heads;
    std::string h(32, '\0');
    for (const LogEntry& e : entries) {
        h = sha256(h + canonical(e));
        heads.push_back(h);
    }
    return heads;
}

/// Recompute every link. Detects any change, deletion, insertion or reordering of entries covered by
/// the stored hashes, but NOT a missing tail: then both lists are just shorter.
inline bool verify_chain(const std::vector<LogEntry>& entries, const std::vector<std::string>& heads) {
    return chain_heads(entries) == heads;
}

// ---------------------------------------------------------------- Merkle tree

inline std::string leaf_hash(std::string_view data) { return sha256(be_bytes(0, 1) + std::string(data)); }
inline std::string node_hash(std::string_view left, std::string_view right) {
    return sha256(be_bytes(1, 1) + std::string(left) + std::string(right));
}

using Proof = std::vector<std::string>;  ///< the hashes a verifier needs, from the leaves upwards

/// An append-only log with RFC 6962 tree hashes. The hash of every finished subtree is kept, so the
/// roots and proofs of any past size are cheap.
class MerkleLog {
  public:
    using LeafHash = std::string (*)(std::string_view);
    using NodeHash = std::string (*)(std::string_view, std::string_view);
    explicit MerkleLog(LeafHash leaf = leaf_hash, NodeHash node = node_hash) : leaf_(leaf), node_(node) {}

    void append(const std::string& data) { entries_.push_back(data); }
    int size() const { return static_cast<int>(entries_.size()); }

    std::string root() const { return tree_hash(0, size()); }
    /// The root when the log had only its first n entries.
    std::string root(int n) const { return tree_hash(0, n); }

    /// The sibling hashes on the way from leaf m to the root of the first n entries.
    Proof inclusion_proof(int m, int n) const { return path(m, 0, n); }
    /// Proves that the first m entries are a prefix of the first n (RFC 6962, section 2.1.2).
    Proof consistency_proof(int m, int n) const { return m == 0 || m == n ? Proof{} : subproof(m, 0, n, true); }

  private:
    /// The largest power of two smaller than n: the left subtree is always full, so it never changes.
    static int split_point(int n) {
        int k = 1;
        while (2 * k < n) k *= 2;
        return k;
    }
    /// Merkle Tree Hash of entries [lo, hi) (RFC 6962, section 2.1).
    std::string tree_hash(int lo, int hi) const {
        if (const auto it = known_.find({lo, hi}); it != known_.end()) return it->second;
        std::string h;
        if (hi == lo) h = sha256("");
        else if (hi - lo == 1) h = leaf_(entries_[static_cast<std::size_t>(lo)]);
        else {
            const int k = split_point(hi - lo);
            h = node_(tree_hash(lo, lo + k), tree_hash(lo + k, hi));
        }
        known_[{lo, hi}] = h;
        return h;
    }
    Proof path(int m, int lo, int hi) const {
        if (hi - lo <= 1) return {};
        const int k = split_point(hi - lo);
        Proof p = m < k ? path(m, lo, lo + k) : path(m - k, lo + k, hi);
        p.push_back(m < k ? tree_hash(lo + k, hi) : tree_hash(lo, lo + k));  // the half we did not enter
        return p;
    }
    /// `whole`: the old tree is exactly this subtree, so its root is known to the verifier already.
    Proof subproof(int m, int lo, int hi, bool whole) const {
        if (m == hi - lo) return whole ? Proof{} : Proof{tree_hash(lo, hi)};
        const int k = split_point(hi - lo);
        Proof p = m <= k ? subproof(m, lo, lo + k, whole) : subproof(m - k, lo + k, hi, false);
        p.push_back(m <= k ? tree_hash(lo + k, hi) : tree_hash(lo, lo + k));
        return p;
    }

    std::vector<std::string> entries_;
    LeafHash leaf_;
    NodeHash node_;
    mutable std::map<std::pair<int, int>, std::string> known_;  // [lo, hi) -> its tree hash
};

/// Does `leaf` (already leaf_hash(entry)) sit at `index` in the tree of `size` entries with this
/// `root`? Walk the path of RFC 9162, section 2.1.3.2: fold each proof hash in on the left or on the
/// right, as the bits of (index, size - 1) say, and skip the levels where the node has no right
/// sibling. Return true only if the proof is used up exactly (sn == 0) and the result equals root.
/// Pure function. README section 16. Graded by security_check.cpp section 5: "Merkle roots ==
/// RFC 6962 reference; inclusion proofs verify for every (m, n)".
inline bool verify_inclusion(const std::string& leaf, int index, int size, const Proof& proof,
                             const std::string& root) {
    if (index >= size) return false;
    int fn = index, sn = size - 1;  // our node and the last node, numbered from 0 on the current level
    std::string r = leaf;
    for (const std::string& p : proof) {
        if (sn == 0) return false;  // already at the root, but the proof goes on
        if (fn % 2 == 1 || fn == sn) {
            r = node_hash(p, r);                              // the sibling is on the left
            while (fn % 2 == 0 && fn != 0) fn /= 2, sn /= 2;  // levels on which this node was alone
        } else {
            r = node_hash(r, p);
        }
        fn /= 2, sn /= 2;
    }
    return sn == 0 && r == root;
}

/// Does the tree of size n extend the tree of size m (RFC 9162, section 2.1.4.2)? The proof rebuilds
/// BOTH roots from the same hashes: the old root shows that they are the old entries, the new root
/// that these entries are still there.
inline bool verify_consistency(int m, int n, const std::string& root_m, const std::string& root_n, Proof proof) {
    if (m == n) return root_m == root_n && proof.empty();
    if (m == 0 || m > n || proof.empty()) return m == 0 && proof.empty();
    if ((m & (m - 1)) == 0) proof.insert(proof.begin(), root_m);  // a power of two: the old root is itself a subtree
    int fn = m - 1, sn = n - 1;
    while (fn % 2 == 1) fn /= 2, sn /= 2;
    std::string old_root = proof[0], new_root = proof[0];
    for (std::size_t i = 1; i < proof.size(); ++i) {
        if (sn == 0) return false;
        if (fn % 2 == 1 || fn == sn) {
            old_root = node_hash(proof[i], old_root);
            new_root = node_hash(proof[i], new_root);
            while (fn % 2 == 0 && fn != 0) fn /= 2, sn /= 2;
        } else {
            new_root = node_hash(new_root, proof[i]);  // right of the old tree: only the new root needs it
        }
        fn /= 2, sn /= 2;
    }
    return old_root == root_m && new_root == root_n && sn == 0;
}

// ---------------------------------------------------------------- negative control: no prefixes

inline std::string naive_leaf(std::string_view data) { return sha256(data); }
inline std::string naive_node(std::string_view left, std::string_view right) {
    return sha256(std::string(left) + std::string(right));
}

/// A log of 4 entries, and a fake log of 2: its first "entry" is the hashes of entries 1 and 2 put
/// together, its second those of 3 and 4. Returns whether both logs have the same root. Without
/// prefixes they do, so an attacker can prove the inclusion of a 64-byte entry nobody ever logged.
inline bool second_preimage_demo(MerkleLog::LeafHash leaf, MerkleLog::NodeHash node) {
    MerkleLog real(leaf, node), fake(leaf, node);
    for (const char* e : {"alice:login", "bob:login", "carol:export", "dave:delete"}) real.append(e);
    fake.append(leaf("alice:login") + leaf("bob:login"));
    fake.append(leaf("carol:export") + leaf("dave:delete"));
    return real.root() == fake.root();
}

}  // namespace security
