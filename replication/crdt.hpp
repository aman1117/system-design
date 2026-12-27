#pragma once
/// @file
/// CRDTs: data types whose replicas always converge, without coordination, built from scratch.
///
/// A conflict-free replicated data type lets every replica accept writes locally (no leader, no
/// quorum, works offline) and still guarantees that replicas which have seen the same updates are in
/// the same state. Two flavours:
///
///   state-based (CvRDT)  replicas ship their whole state; merge() must be commutative, associative
///                        and idempotent (a join-semilattice), so duplicated, reordered or re-sent
///                        states are harmless
///   op-based (CmRDT)     replicas ship operations; delivery must be exactly-once (or ops made
///                        idempotent by id) and causal, and concurrent ops must commute
///
/// Built here:
///
///   GCounter      grow-only counter: one slot per replica, merge = slot-wise max
///   PNCounter     two GCounters (increments, decrements)
///   LWWRegister   last-writer-wins register: keeps the largest (timestamp, replica)
///   MVRegister    multi-value register: keeps every concurrent value (Dynamo's "siblings")
///   ORSet         observed-remove set, add-wins: remove only deletes the add-tags it has seen
///   RGA           replicated growable array: an op-based sequence CRDT for collaborative text
///   ot_transform  operational transformation for insert/delete, for comparison (Google Docs-style)
///   gossip_rounds how many push-gossip rounds a grow-only set needs to reach every replica
///
/// The five state-based types are plain values: every operation returns the new state and leaves the
/// old one alone, and two replicas have converged when their states are equal (==).
///
///     ./run replication/crdt

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"
#include "replication/clocks.hpp"

namespace replication {

using namespace lab;

// ---------------------------------------------------------------- state-based CRDTs

struct GCounter {
    std::map<std::string, i64> counts;  ///< per replica; only that replica raises its own slot

    GCounter increment(const std::string& replica, i64 n = 1) const {
        GCounter out = *this;
        out.counts[replica] += n;
        return out;
    }
    GCounter merge(const GCounter& other) const {
        GCounter out = *this;
        for (const auto& [replica, n] : other.counts) out.counts[replica] = std::max(out.counts[replica], n);
        return out;
    }
    i64 value() const {
        i64 sum = 0;
        for (const auto& [replica, n] : counts) sum += n;
        return sum;
    }
    bool operator==(const GCounter&) const = default;
};

struct PNCounter {
    GCounter p, n;  ///< all increments, all decrements

    PNCounter increment(const std::string& replica, i64 k = 1) const { return {p.increment(replica, k), n}; }
    PNCounter decrement(const std::string& replica, i64 k = 1) const { return {p, n.increment(replica, k)}; }
    PNCounter merge(const PNCounter& other) const { return {p.merge(other.p), n.merge(other.n)}; }
    i64 value() const { return p.value() - n.value(); }
    bool operator==(const PNCounter&) const = default;
};

/// Keeps the value with the largest (timestamp, replica). Correct as a CRDT (it converges), but
/// "last" is decided by timestamps: with skewed clocks it silently drops writes that happened later
/// in real time (lww_lost_writes in clocks.hpp).
struct LWWRegister {
    std::string value;
    std::pair<i64, std::string> stamp;  ///< (timestamp, replica): the replica breaks ties

    LWWRegister assign(const std::string& v, i64 timestamp, const std::string& replica) const {
        return merge({v, {timestamp, replica}});
    }
    LWWRegister merge(const LWWRegister& other) const { return other.stamp > stamp ? other : *this; }
    bool operator==(const LWWRegister&) const = default;
};

/// Multi-value register: assign replaces every value this replica has seen; values assigned
/// concurrently on different replicas survive side by side as siblings.
struct MVRegister {
    using Entry = std::pair<std::string, VectorClock>;  ///< a value and its version vector
    std::set<Entry> entries;

    MVRegister assign(const std::string& replica, const std::string& value) const {
        VectorClock seen;
        for (const Entry& e : entries) seen = vc_merge(seen, e.second);
        return {{Entry{value, vc_increment(seen, replica)}}};
    }
    MVRegister merge(const MVRegister& other) const {
        std::set<Entry> both = entries;
        both.insert(other.entries.begin(), other.entries.end());
        MVRegister out;
        for (const Entry& e : both) {
            const auto replaces_e = [&](const Entry& o) { return vc_compare(e.second, o.second) == Order::Before; };
            if (std::none_of(both.begin(), both.end(), replaces_e)) out.entries.insert(e);
        }
        return out;
    }
    std::vector<std::string> values() const {
        std::vector<std::string> out;
        for (const Entry& e : entries) out.push_back(e.first);
        return out;
    }
    bool operator==(const MVRegister&) const = default;
};

/// Observed-remove set (add-wins). Each add gets a unique tag; remove(e) puts a tombstone on the
/// tags of e that this replica has observed. An add concurrent with a remove has a tag the remove
/// never saw, so the element survives. (Production versions such as Riak's compact the tombstones
/// with version vectors; this one keeps them for clarity.)
struct ORSet {
    using Tag = std::pair<std::string, i64>;  ///< unique per add: (replica, counter)
    std::map<std::string, std::set<Tag>> adds;
    std::set<Tag> removed;

    ORSet add(const std::string& element, const Tag& tag) const {
        ORSet out = *this;
        out.adds[element].insert(tag);
        return out;
    }
    ORSet remove(const std::string& element) const {
        ORSet out = *this;
        const auto seen = adds.find(element);
        if (seen != adds.end()) out.removed.insert(seen->second.begin(), seen->second.end());
        return out;
    }
    ORSet merge(const ORSet& other) const {
        ORSet out = *this;
        for (const auto& [element, tags] : other.adds) out.adds[element].insert(tags.begin(), tags.end());
        out.removed.insert(other.removed.begin(), other.removed.end());
        return out;
    }
    /// The elements with at least one add that no remove has seen, sorted.
    std::vector<std::string> values() const {
        std::vector<std::string> out;
        const auto alive = [&](const Tag& t) { return !removed.count(t); };
        for (const auto& [element, tags] : adds)
            if (std::any_of(tags.begin(), tags.end(), alive)) out.push_back(element);
        return out;
    }
    bool operator==(const ORSet&) const = default;
};

// ---------------------------------------------------------------- RGA: sequence CRDT

/// Replicated Growable Array (Roh et al. 2011). Every character has a unique id. An insert names the
/// id of the character it goes after. Concurrent inserts after the same character are ordered by
/// descending id: _integrate() skips every element with a larger id. A delete leaves a tombstone, so
/// that later inserts can still refer to the deleted character. An operation that arrives twice is
/// applied once, and one that arrives too early waits in `pending` for the character it refers to
/// (causal readiness).
class RGA {
  public:
    /// The Lamport counter and the name of the replica that typed the character, compared in this
    /// order. The default id is the start of the text, before every character.
    struct Id {
        i64 counter = 0;
        std::string replica;
        auto operator<=>(const Id&) const = default;
    };
    struct Op {
        enum Kind { Insert, Delete } kind = Insert;
        Id id;     ///< the character to insert or to delete
        Id after;  ///< Insert: the character on its left
        char ch = 0;
        bool operator==(const Op&) const = default;
    };

    explicit RGA(std::string replica) : replica_(std::move(replica)) {}

    /// Type `ch` at visible position pos (0 = front). Returns the operation to broadcast.
    Op insert(i64 pos, char ch) {
        return local({Op::Insert, {clock_ + 1, replica_}, pos == 0 ? Id{} : visible(pos - 1), ch});
    }
    Op remove(i64 pos) { return local({Op::Delete, visible(pos), {}, 0}); }

    /// Take in an operation of any replica, in any order, any number of times.
    void apply(const Op& op) {
        const bool waiting = std::find(pending.begin(), pending.end(), op) != pending.end();
        if (waiting || applied_.count({op.kind, op.id})) return;
        pending.push_back(op);
        for (bool progress = true; progress;) {  // one arrival can make several waiting operations ready
            progress = false;
            for (std::size_t i = 0; i < pending.size();) {
                const Op next = pending[i];
                if (!index_of(next.kind == Op::Insert ? next.after : next.id)) {
                    ++i;
                    continue;
                }
                pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(i));
                _integrate(next);
                progress = true;
            }
        }
    }
    std::string text() const {
        std::string out;
        for (const Element& e : elements_)
            if (!e.deleted) out += e.ch;
        return out;
    }

    std::vector<Op> pending;

  private:
    struct Element {
        Id id;
        char ch;
        bool deleted;
    };

    Op local(const Op& op) {
        apply(op);
        return op;
    }
    /// Position in elements_, tombstones included; -1 for the start; nothing if it has not arrived.
    std::optional<i64> index_of(const Id& id) const {
        if (id == Id{}) return -1;
        for (std::size_t i = 0; i < elements_.size(); ++i)
            if (elements_[i].id == id) return static_cast<i64>(i);
        return std::nullopt;
    }
    const Id& visible(i64 pos) const {
        for (const Element& e : elements_)
            if (!e.deleted && pos-- == 0) return e.id;
        throw std::out_of_range("RGA: no such position");
    }

    /// Apply one ready operation exactly once and record it in applied_. Insert: place the new
    /// character right after op.after, but skip every following character with a larger id, so that
    /// concurrent inserts at one spot end in descending-id order on every replica; also advance the
    /// Lamport clock to op.id.counter if it is behind. Delete: set the character's tombstone flag.
    /// README section 12; graded by check section 3 (the RGA lines).
    void _integrate(const Op& op) {
        if (op.kind == Op::Insert) {
            clock_ = std::max(clock_, op.id.counter);
            i64 i = *index_of(op.after) + 1;
            // Skip concurrent inserts with larger ids, and everything that was typed after them.
            while (i < static_cast<i64>(elements_.size()) && elements_[i].id > op.id) ++i;
            elements_.insert(elements_.begin() + i, {op.id, op.ch, false});
        } else {
            elements_[*index_of(op.id)].deleted = true;
        }
        applied_.insert({op.kind, op.id});
    }

    std::string replica_;
    i64 clock_ = 0;
    std::vector<Element> elements_;
    std::set<std::pair<Op::Kind, Id>> applied_;
};

// ---------------------------------------------------------------- OT, for comparison

/// An edit that names a position instead of a character.
struct TextOp {
    enum Kind { Insert, Delete, Noop } kind = Noop;
    i64 pos = 0;
    char ch = 0;   ///< Insert only
    int site = 0;  ///< Insert only: breaks the tie between two inserts at one position
};

/// A position after the end means the end for an insert, and nothing for a delete.
inline std::string ot_apply(std::string s, const TextOp& op) {
    const auto pos = std::min(static_cast<std::size_t>(op.pos), s.size());
    if (op.kind == TextOp::Insert) s.insert(pos, 1, op.ch);
    if (op.kind == TextOp::Delete) s.erase(pos, 1);
    return s;
}

/// Rewrite operation a so that it keeps its meaning when it runs after the concurrent operation b.
/// An insert left of a's position moves a one to the right and a delete left of it moves a one to
/// the left; two inserts at the same position are ordered by site id; if both delete the same
/// character, nothing is left to do (Noop). No side effects.
/// Contract (TP1): for concurrent a and b on the same text s, applying a and then ot_transform(b, a)
/// gives the same text as applying b and then ot_transform(a, b).
/// README section 12; graded by check section 3 (the TP1 line; the TP2 line shows its limit).
inline TextOp ot_transform(const TextOp& a, const TextOp& b) {
    const auto moved = [&](i64 by) { return TextOp{a.kind, a.pos + by, a.ch, a.site}; };
    if (a.kind == TextOp::Noop || b.kind == TextOp::Noop) return a;
    if (a.kind == TextOp::Insert && b.kind == TextOp::Insert)
        return a.pos < b.pos || (a.pos == b.pos && a.site < b.site) ? a : moved(+1);
    if (a.kind == TextOp::Insert) return a.pos <= b.pos ? a : moved(-1);
    if (b.kind == TextOp::Insert) return a.pos < b.pos ? a : moved(+1);
    if (a.pos == b.pos) return {TextOp::Noop};
    return a.pos < b.pos ? a : moved(-1);
}

/// Negative control: apply operations as received, with no transformation.
inline std::string naive_index_apply(const std::string& s, const TextOp& op) { return ot_apply(s, op); }

// ---------------------------------------------------------------- gossip

/// Every replica starts with one update of its own (a grow-only set, one bit per update, merge = OR:
/// a CRDT). In each round every replica pushes its state to `fanout` random peers; each message is
/// lost with probability `loss`. Returns the number of rounds until all replicas hold all n updates.
inline int gossip_rounds(int n, int fanout, int seed, double loss = 0.0, int max_rounds = 200) {
    using Bits = std::vector<u64>;
    Random rng(seed);
    std::vector<Bits> state(static_cast<std::size_t>(n), Bits(static_cast<std::size_t>(n + 63) / 64, 0));
    Bits full = state[0];
    for (int i = 0; i < n; ++i) {
        state[i][i / 64] |= u64{1} << i % 64;
        full[i / 64] |= u64{1} << i % 64;
    }
    for (int round = 1; round <= max_rounds; ++round) {
        std::vector<Bits> next = state;
        for (int i = 0; i < n; ++i)
            for (int k = 0; k < fanout; ++k) {
                i64 to = rng.randrange(n - 1);
                if (to >= i) ++to;  // anyone but myself
                if (rng.random() < loss) continue;
                for (std::size_t w = 0; w < full.size(); ++w) next[to][w] |= state[i][w];
            }
        state = std::move(next);
        if (std::all_of(state.begin(), state.end(), [&](const Bits& s) { return s == full; })) return round;
    }
    return max_rounds;
}

}  // namespace replication
