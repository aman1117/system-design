#pragma once
/// @file
/// Google Zanzibar from scratch: authorization from relationships, with relation tuples, userset
/// rewrites, Check and Expand, snapshot reads with zookies, a check cache and a Leopard-style index.
///
/// Access-control lists are stored as rows of the form
///
///     object#relation@user          doc:readme#viewer@user:alice
///                                   doc:readme#viewer@group:eng#member     (a userset: a set of users)
///                                   doc:readme#parent@folder:handbook      (an object, for inheritance)
///
/// plus a CONFIG per namespace ("doc", "folder", "group") that says how relations follow from each
/// other (userset rewrites):
///
///     This()                        the tuples stored for object#relation
///     Computed(r)                   "every editor is a viewer": relation r of the same object
///     TupleToUserset(ts, r)         "viewers of my parent folder are my viewers": follow the objects
///                                   in object#ts and take THEIR relation r
///     Union / Intersection / Exclusion   combine the above
///
/// Check(object#relation, user) walks this graph; Expand returns the tree of usersets. Every question
/// is answered at a SNAPSHOT version. A client that wrote content after an ACL change carries a zookie
/// (the version of that write), and later checks must use a snapshot at least that new: this is how
/// Zanzibar avoids the "new enemy" problem (see new_enemy_simulation).
///
///     ./run security/zanzibar
///     ./run security/zanzibar_visual

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace security {

using namespace lab;

// ---------------------------------------------------------------- userset rewrites

/// How the users of a relation are found. Build one with the functions below.
struct Rewrite {
    enum Kind { This, Computed, TupleToUserset, Union, Intersection, Exclusion } kind = This;
    std::string relation{};           ///< Computed, TupleToUserset: the relation to check
    std::string tupleset{};           ///< TupleToUserset: the relation that leads to the other objects
    std::vector<Rewrite> children{};  ///< Union, Intersection: all parts; Exclusion: {base, subtract}
};
inline Rewrite This() { return {}; }
inline Rewrite Computed(const std::string& relation) { return {Rewrite::Computed, relation}; }
inline Rewrite TupleToUserset(const std::string& tupleset, const std::string& relation) {
    return {Rewrite::TupleToUserset, relation, tupleset};
}
inline Rewrite Union(const std::vector<Rewrite>& parts) { return {Rewrite::Union, "", "", parts}; }
inline Rewrite Intersection(const std::vector<Rewrite>& parts) { return {Rewrite::Intersection, "", "", parts}; }
inline Rewrite Exclusion(const Rewrite& base, const Rewrite& subtract) {
    return {Rewrite::Exclusion, "", "", {base, subtract}};
}

inline std::string kind_name(Rewrite::Kind kind) {
    return kind == Rewrite::Union ? "union" : kind == Rewrite::Intersection ? "intersection" : "exclusion";
}
inline std::string repr(const Rewrite& rw) {
    if (rw.kind == Rewrite::This) return "this";
    if (rw.kind == Rewrite::Computed) return "computed(" + rw.relation + ")";
    if (rw.kind == Rewrite::TupleToUserset) return rw.tupleset + "->" + rw.relation;
    std::vector<std::string> parts;
    for (const Rewrite& child : rw.children) parts.push_back(repr(child));
    return kind_name(rw.kind) + "(" + join(parts, ", ") + ")";
}

using Relations = Dict<std::string, Rewrite>;  ///< relation -> how to find its users
using Config = Dict<std::string, Relations>;   ///< namespace -> its relations

/// The example of the Zanzibar paper.
inline const Relations SHARING = {
    {"owner", This()},
    {"editor", Union({This(), Computed("owner")})},           // owners can edit
    {"viewer", Union({This(), Computed("editor"),             // editors can view
                      TupleToUserset("parent", "viewer")})},  // viewers of my folder too
    {"parent", This()},
};
inline const Config DOCS_CONFIG = {{"doc", SHARING}, {"folder", SHARING}, {"group", {{"member", This()}}}};

// ---------------------------------------------------------------- the tuple store

using Userset = std::pair<std::string, std::string>;  ///< (object, relation)
using Users = std::set<std::string>;

inline std::string namespace_of(const std::string& object) { return object.substr(0, object.find(':')); }
inline bool is_userset(const std::string& subject) { return contains(subject, "#"); }
/// "group:eng#member" -> ("group:eng", "member"). A plain object gives (object, object).
inline Userset parse_userset(const std::string& text) {
    const std::size_t hash = text.find('#');
    return {text.substr(0, hash), text.substr(hash + 1)};
}

/// A tuple store that keeps history: every write batch gets the next version (its zookie). Reads take a
/// version and see the tuples as they were then, like the Spanner snapshot reads of the paper.
class TupleStore {
  public:
    /// Tuples are written as "doc:readme#viewer@user:alice". Returns the new version.
    int write(const std::vector<std::string>& add, const std::vector<std::string>& remove = {}) {
        ++version_;
        for (const std::string& t : add) record(t, true);
        for (const std::string& t : remove) record(t, false);
        return version_;
    }
    int version() const { return version_; }

    /// The subjects (users, usersets or objects) stored for object#relation at version `at`.
    std::vector<std::string> read(const std::string& object, const std::string& relation, int at) const {
        std::vector<std::string> out;
        const auto row = history_.find({object, relation});
        if (row == history_.end()) return out;
        for (const auto& [subject, changes] : row->second) {
            const auto last =
                std::find_if(changes.rbegin(), changes.rend(), [&](const Change& c) { return c.version <= at; });
            if (last != changes.rend() && last->exists) out.push_back(subject);
        }
        return out;
    }
    /// Every object ever named in a tuple, on either side of the "@".
    std::set<std::string> objects() const {
        std::set<std::string> out;
        for (const auto& [userset, subjects] : history_) {
            out.insert(userset.first);
            for (const auto& [subject, changes] : subjects) out.insert(parse_userset(subject).first);
        }
        return out;
    }
    /// Every (object, relation) ever written.
    std::vector<Userset> usersets() const { return history_.keys(); }

  private:
    struct Change {
        int version;
        bool exists;
    };
    void record(const std::string& tuple, bool exists) {
        const std::size_t at = tuple.find('@');
        history_[parse_userset(tuple.substr(0, at))][tuple.substr(at + 1)].push_back({version_, exists});
    }

    int version_ = 0;
    Dict<Userset, Dict<std::string, std::vector<Change>>> history_;  // userset -> subject -> its changes
};

// ---------------------------------------------------------------- Check and Expand

/// The answer of Expand: one level of the rewrite, with user IDs and usersets in the leaves.
struct UsersetTree {
    std::string kind = "leaf";  ///< or "union", "intersection", "exclusion"
    std::vector<std::string> subjects{};
    std::vector<UsersetTree> children{};
};
inline std::string repr(const UsersetTree& t) {
    return "('" + t.kind + "', " + (t.kind == "leaf" ? lab::repr(t.subjects) : lab::repr(t.children)) + ")";
}

/// Check by a depth-first walk of the rewrite graph. Each recursive _check is one "dispatch" (an RPC to
/// another server in the real system). Cycles (group A contains B contains A) are cut by remembering
/// the (object, relation) pairs on the current path. A "no" that comes from a cut is TAINTED: it is
/// true on this path only, so it must never be cached.
class Zanzibar {
  public:
    static constexpr int LATEST = -1;

    /// Both arguments must live at least as long as this object.
    Zanzibar(const Config& config, const TupleStore& store, bool use_cache = false)
        : config_(config), store_(store), use_cache_(use_cache) {}

    /// Is `user` in object#relation, at snapshot version `at`?
    bool check(const std::string& object, const std::string& relation, const std::string& user, int at = LATEST) {
        Query q{user, resolve(at)};
        return _check(object, relation, q, 0).allowed;
    }
    /// One level of the userset tree of object#relation.
    UsersetTree expand(const std::string& object, const std::string& relation, int at = LATEST) const {
        const Rewrite* rw = rewrite_of(object, relation);
        return rw ? _expand(*rw, object, relation, resolve(at)) : UsersetTree{};
    }
    /// All users of object#relation, found the way a client uses Expand: expand every userset within
    /// reach, then evaluate the sets again and again until nothing changes (groups may contain each
    /// other, so one pass is not enough).
    Users expand_users(const std::string& object, const std::string& relation, int at = LATEST) const {
        std::map<Userset, UsersetTree> trees;
        std::vector<Userset> todo = {{object, relation}};
        const std::function<void(const UsersetTree&)> follow = [&](const UsersetTree& tree) {
            for (const std::string& s : tree.subjects)
                if (is_userset(s)) todo.push_back(parse_userset(s));
            for (const UsersetTree& child : tree.children) follow(child);
        };
        while (!todo.empty()) {
            const Userset next = todo.back();
            todo.pop_back();
            if (trees.count(next)) continue;
            trees[next] = expand(next.first, next.second, at);
            follow(trees[next]);
        }
        std::map<Userset, Users> users;
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& [userset, tree] : trees) {
                const Users now = evaluate(tree, users);
                if (now != users[userset]) users[userset] = now, changed = true;
            }
        }
        return users[{object, relation}];
    }

    std::function<void(int depth, const std::string& text)> trace;  ///< called at every step of a check
    int dispatches = 0, cache_hits = 0, max_depth = 0;

  private:
    /// The question of one check() call, shared by the whole walk.
    struct Query {
        std::string user;
        int at;                       // snapshot version
        std::vector<Userset> path{};  // the (object, relation) pairs we are inside of right now
    };
    struct Answer {
        bool allowed = false;
        bool tainted = false;  // a cycle was cut on the way: do not cache
    };

    int resolve(int at) const { return at == LATEST ? store_.version() : at; }
    const Rewrite* rewrite_of(const std::string& object, const std::string& relation) const {
        const auto relations = config_.find(namespace_of(object));
        if (relations == config_.end()) return nullptr;
        const auto rw = relations->second.find(relation);
        return rw == relations->second.end() ? nullptr : &rw->second;
    }
    void log(int depth, const std::string& text) const {
        if (trace) trace(depth, text);
    }

    /// One dispatch: answer from the cache, or evaluate the rewrite of object#relation.
    Answer _check(const std::string& object, const std::string& relation, Query& q, int depth) {
        ++dispatches;
        max_depth = std::max(max_depth, depth);
        const std::string name = object + "#" + relation;
        const auto key = std::tuple(name, q.user, q.at);
        if (const auto hit = cache_.find(key); hit != cache_.end()) {
            ++cache_hits;
            log(depth, f("{} @ {}?  cache hit -> {}", name, q.user, hit->second));
            return {hit->second, false};
        }
        if (std::find(q.path.begin(), q.path.end(), Userset(object, relation)) != q.path.end()) {
            log(depth, name + ": already on this path (cycle) -> cut");
            return {false, true};
        }
        const Rewrite* rw = rewrite_of(object, relation);
        if (!rw) return {false, false};
        log(depth, f("{} @ {}?  rewrite = {}", name, q.user, *rw));
        q.path.emplace_back(object, relation);
        const Answer answer = _eval(*rw, object, relation, q, depth);
        q.path.pop_back();
        if (use_cache_ && !answer.tainted) cache_[key] = answer.allowed;
        log(depth, name + " -> " + (answer.allowed ? "ALLOW" : "deny"));
        return answer;
    }

    /// Evaluate one rewrite `rw` for object#relation and the user of `q` at snapshot `q.at`. Returns
    /// {allowed, tainted}. This: yes if a stored tuple names the user; else _check every stored userset
    /// at depth + 1. Computed: _check rw.relation of the same object. TupleToUserset: _check rw.relation
    /// of every object stored under rw.tupleset. Union, Intersection, Exclusion: _eval the children at
    /// the same depth. Stop as soon as the result is certain. The answer is tainted if any child you
    /// asked was, so a "no" that comes from a cut cycle never reaches the cache. README section 8.
    /// Graded by security_check.cpp section 3: "Check == brute-force least fixpoint ...", "cached
    /// Check returns the same answers ...".
    Answer _eval(const Rewrite& rw, const std::string& object, const std::string& relation, Query& q, int depth) {
        bool tainted = false;
        switch (rw.kind) {
            case Rewrite::This: {
                const std::vector<std::string> subjects = store_.read(object, relation, q.at);
                if (std::find(subjects.begin(), subjects.end(), q.user) != subjects.end()) {
                    log(depth + 1, f("tuple {}#{}@{} exists", object, relation, q.user));
                    return {true, false};
                }
                for (const std::string& s : subjects) {
                    if (!is_userset(s)) continue;
                    const Userset group = parse_userset(s);
                    const Answer a = _check(group.first, group.second, q, depth + 1);
                    tainted |= a.tainted;
                    if (a.allowed) return {true, tainted};
                }
                return {false, tainted};
            }
            case Rewrite::Computed:
                return _check(object, rw.relation, q, depth + 1);
            case Rewrite::TupleToUserset:
                for (const std::string& s : store_.read(object, rw.tupleset, q.at)) {
                    const Answer a = _check(parse_userset(s).first, rw.relation, q, depth + 1);
                    tainted |= a.tainted;
                    if (a.allowed) return {true, tainted};
                }
                return {false, tainted};
            case Rewrite::Union:
                for (const Rewrite& child : rw.children) {
                    const Answer a = _eval(child, object, relation, q, depth);
                    tainted |= a.tainted;
                    if (a.allowed) return {true, tainted};
                }
                return {false, tainted};
            case Rewrite::Intersection:
                for (const Rewrite& child : rw.children) {
                    const Answer a = _eval(child, object, relation, q, depth);
                    tainted |= a.tainted;
                    if (!a.allowed) return {false, tainted};
                }
                return {true, tainted};
            case Rewrite::Exclusion: {
                const Answer base = _eval(rw.children[0], object, relation, q, depth);
                if (!base.allowed) return base;
                const Answer subtract = _eval(rw.children[1], object, relation, q, depth);
                return {!subtract.allowed, base.tainted || subtract.tainted};
            }
        }
        throw std::logic_error("unknown rewrite");
    }

    UsersetTree _expand(const Rewrite& rw, const std::string& object, const std::string& relation, int at) const {
        std::vector<std::string> subjects;
        if (rw.kind == Rewrite::This) {
            subjects = store_.read(object, relation, at);
        } else if (rw.kind == Rewrite::Computed) {
            subjects = {object + "#" + rw.relation};
        } else if (rw.kind == Rewrite::TupleToUserset) {
            for (const std::string& s : store_.read(object, rw.tupleset, at))
                subjects.push_back(parse_userset(s).first + "#" + rw.relation);
        } else {
            UsersetTree tree{kind_name(rw.kind)};
            for (const Rewrite& child : rw.children) tree.children.push_back(_expand(child, object, relation, at));
            return tree;
        }
        std::sort(subjects.begin(), subjects.end());
        return {"leaf", subjects};
    }
    /// The users in a tree, given the users found so far for the usersets in its leaves.
    static Users evaluate(const UsersetTree& tree, const std::map<Userset, Users>& found) {
        Users out;
        for (const std::string& s : tree.subjects) {
            if (!is_userset(s)) {
                if (s.starts_with("user:")) out.insert(s);
            } else if (const auto it = found.find(parse_userset(s)); it != found.end()) {
                out.insert(it->second.begin(), it->second.end());
            }
        }
        for (std::size_t i = 0; i < tree.children.size(); ++i) {
            const Users part = evaluate(tree.children[i], found);
            if (i == 0 || tree.kind == "union") out.insert(part.begin(), part.end());
            else if (tree.kind == "intersection")
                std::erase_if(out, [&](const std::string& u) { return !part.count(u); });
            else std::erase_if(out, [&](const std::string& u) { return part.count(u) != 0; });  // exclusion
        }
        return out;
    }

    const Config& config_;
    const TupleStore& store_;
    bool use_cache_;
    std::unordered_map<std::tuple<std::string, std::string, int>, bool, KeyHash> cache_;  // (object#relation, user, at)
};

// ---------------------------------------------------------------- brute-force reference

/// The least fixpoint over EVERY (object, relation): start with nobody in any set, apply all rewrite
/// rules, and repeat until nothing changes. It shares no code with Check's walk. Only for rewrites that
/// can never remove a user (no Exclusion): then the sets only grow, so this must end.
inline std::map<Userset, Users> brute_force(const Config& config, const TupleStore& store, int at) {
    std::map<Userset, Users> members;
    for (const std::string& object : store.objects())
        if (const auto relations = config.find(namespace_of(object)); relations != config.end())
            for (const auto& [relation, rw] : relations->second) members[{object, relation}] = {};
    const auto known = [&](const std::string& object, const std::string& relation) {
        const auto it = members.find({object, relation});
        return it == members.end() ? Users{} : it->second;
    };
    const std::function<Users(const Rewrite&, const Userset&)> apply = [&](const Rewrite& rw,
                                                                           const Userset& target) -> Users {
        const auto& [object, relation] = target;
        Users out;
        switch (rw.kind) {
            case Rewrite::This:
                for (const std::string& s : store.read(object, relation, at)) {
                    if (is_userset(s)) out.merge(known(parse_userset(s).first, parse_userset(s).second));
                    else if (s.starts_with("user:")) out.insert(s);
                }
                return out;
            case Rewrite::Computed:
                return known(object, rw.relation);
            case Rewrite::TupleToUserset:
                for (const std::string& s : store.read(object, rw.tupleset, at))
                    out.merge(known(parse_userset(s).first, rw.relation));
                return out;
            case Rewrite::Union:
                for (const Rewrite& child : rw.children) out.merge(apply(child, target));
                return out;
            case Rewrite::Intersection:
                out = apply(rw.children.at(0), target);
                for (const Rewrite& child : rw.children) {
                    const Users part = apply(child, target);
                    std::erase_if(out, [&](const std::string& u) { return !part.count(u); });
                }
                return out;
            case Rewrite::Exclusion:
                break;
        }
        throw std::invalid_argument("brute_force: Exclusion can remove users");
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (auto& [target, users] : members) {
            const Users now = apply(config.at(namespace_of(target.first)).at(target.second), target);
            if (now != users) users = now, changed = true;
        }
    }
    return members;
}

struct RandomWorld {
    TupleStore store;
    std::vector<std::string> users;
};
/// Random tuples over DOCS_CONFIG: direct grants, grants to groups, nested groups (cycles allowed),
/// parent folders (cycles allowed), and then a few removals.
inline RandomWorld random_world(int seed, int n_docs = 6, int n_folders = 4, int n_groups = 5, int n_users = 6,
                                int n_tuples = 40) {
    Random rng(seed);
    const auto names = [](const std::string& prefix, int n) {
        std::vector<std::string> out;
        for (int i = 0; i < n; ++i) out.push_back(prefix + std::to_string(i));
        return out;
    };
    const std::vector<std::string> folders = names("folder:f", n_folders), groups = names("group:g", n_groups);
    std::vector<std::string> documents = names("doc:d", n_docs);
    documents.insert(documents.end(), folders.begin(), folders.end());  // folders are shared like documents
    RandomWorld world{{}, names("user:u", n_users)};
    std::vector<std::string> written;
    for (int i = 0; i < n_tuples; ++i) {
        const double kind = rng.random();
        std::string object, relation = "member", subject;
        if (kind < 0.3) {
            object = rng.choice(documents);
            relation = rng.choice(std::vector<std::string>{"owner", "editor", "viewer"});
            subject = rng.choice(world.users);
        } else if (kind < 0.5) {
            object = rng.choice(documents);
            relation = rng.choice(std::vector<std::string>{"editor", "viewer"});
            subject = rng.choice(groups) + "#member";
        } else if (kind < 0.75) {
            subject = rng.random() < 0.6 ? rng.choice(world.users) : rng.choice(groups) + "#member";
            object = rng.choice(groups);
        } else {
            object = rng.choice(documents);
            relation = "parent";
            subject = rng.choice(folders);
        }
        written.push_back(object + "#" + relation + "@" + subject);
        world.store.write({written.back()});
    }
    for (const std::string& t : rng.sample(written, n_tuples / 8)) world.store.write({}, {t});
    return world;
}

// ---------------------------------------------------------------- Leopard-style index

/// Membership in nested groups, flattened into two families of sets (as in the Zanzibar paper):
///     member2group[u]   the groups that user u is a DIRECT member of
///     group2group[g]    the groups nested inside g at any depth, and g itself
/// User u is in group g exactly when the two sets share a group: one lookup, whatever the depth.
class LeopardIndex {
  public:
    LeopardIndex(const TupleStore& store, int at, const std::string& ns = "group",
                 const std::string& relation = "member") {
        std::map<std::string, std::vector<std::string>> subgroups;  // direct ones
        for (const Userset& u : store.usersets()) {
            if (namespace_of(u.first) != ns || u.second != relation) continue;
            std::vector<std::string>& below = subgroups[u.first];
            for (const std::string& s : store.read(u.first, u.second, at)) {
                if (is_userset(s)) below.push_back(parse_userset(s).first);
                else member2group[s].insert(u.first);
            }
        }
        for (const auto& [group, below] : subgroups) {
            std::vector<std::string> todo = {group};
            while (!todo.empty()) {
                const std::string next = todo.back();
                todo.pop_back();
                if (!group2group[group].insert(next).second) continue;  // seen: groups may contain each other
                if (const auto it = subgroups.find(next); it != subgroups.end())
                    todo.insert(todo.end(), it->second.begin(), it->second.end());
            }
        }
    }
    bool is_member(const std::string& user, const std::string& group) const {
        const auto direct = member2group.find(user);
        const auto inside = group2group.find(group);
        if (direct == member2group.end() || inside == group2group.end()) return false;
        return std::any_of(direct->second.begin(), direct->second.end(),
                           [&](const std::string& g) { return inside->second.count(g) != 0; });
    }

    std::map<std::string, std::set<std::string>> member2group, group2group;
};

// ---------------------------------------------------------------- experiments for the README

struct GroupTree {
    TupleStore store;
    std::string deepest_user;
};
/// 50 documents that group:root can view. root contains `fanout` groups, each of those `fanout` more,
/// `depth` levels down, with two users in every group.
inline GroupTree nested_groups(int depth, int fanout = 3, int users_per_group = 2) {
    std::vector<std::string> tuples, level = {"group:root"};
    std::string last_user;
    int n_users = 0;
    for (int d = 0; d <= depth; ++d) {
        std::vector<std::string> next;
        for (const std::string& group : level) {
            for (int i = 0; i < users_per_group; ++i) {
                last_user = f("user:u{}", n_users++);
                tuples.push_back(group + "#member@" + last_user);
            }
            for (int i = 0; d < depth && i < fanout; ++i) {
                next.push_back(f("group:x{}_{}", d + 1, next.size()));
                tuples.push_back(group + "#member@" + next.back() + "#member");
            }
        }
        level = next;
    }
    for (int k = 0; k < 50; ++k) tuples.push_back(f("doc:d{}#viewer@group:root#member", k));
    GroupTree tree{{}, last_user};
    tree.store.write(tuples);
    return tree;
}

/// Dispatches per check when one user opens 50 documents that are shared through nested groups.
struct FanoutCost {
    double member = 0;    ///< mean over the 50 checks, for a user in the deepest group
    double warm = 0;      ///< the same without the first check, which fills the cache
    double outsider = 0;  ///< mean for a user in no group: every path must be tried
    int chain = 0;        ///< dispatches on the longest path: the latency when branches run in parallel
};
struct FanoutResult {
    FanoutCost no_cache, cache;
    double leopard = 2;  ///< one dispatch for doc#viewer + one index lookup
};
inline FanoutResult fanout_experiment(int depth, int fanout = 3) {
    const GroupTree tree = nested_groups(depth, fanout);
    const auto expect = [](bool ok) {
        if (!ok) throw std::logic_error("fanout_experiment: wrong answer");
    };
    const auto measure = [&](bool use_cache) {
        Zanzibar member(DOCS_CONFIG, tree.store, use_cache), outsider(DOCS_CONFIG, tree.store, use_cache);
        int first = 0;
        for (int k = 0; k < 50; ++k) {
            expect(member.check(f("doc:d{}", k), "viewer", tree.deepest_user));
            expect(!outsider.check(f("doc:d{}", k), "viewer", "user:nobody"));
            if (k == 0) first = member.dispatches;
        }
        return FanoutCost{member.dispatches / 50.0, (member.dispatches - first) / 49.0, outsider.dispatches / 50.0,
                          member.max_depth + 1};
    };
    const LeopardIndex index(tree.store, tree.store.version());
    expect(index.is_member(tree.deepest_user, "group:root") && !index.is_member("user:nobody", "group:root"));
    return {measure(false), measure(true)};
}

struct NewEnemyResult {
    double violation_rate = 0;  ///< reads in which the removed user saw the new content
    double waited_rate = 0;     ///< checks that had to wait for their replica
    double mean_extra_ms = 0;   ///< waiting time, averaged over all checks
};
/// Alice removes Bob from doc:plan (version v1, at the leader). Shortly after, Charlie saves new content
/// into the document, in the APPLICATION's storage. Then Bob opens it. The app asks Zanzibar "may Bob
/// view doc:plan?", and a random replica answers at the snapshot it has reached. Without zookies a
/// lagging replica says yes, and Bob reads content written after he lost access (the new-enemy
/// problem). With zookies the content was stored together with the zookie of a check made after v1, and
/// Bob's check must use a snapshot >= that zookie (wait, or ask another replica).
inline NewEnemyResult new_enemy_simulation(int trials, double mean_lag_ms, bool use_zookies, int seed = 0) {
    Random rng(seed);
    NewEnemyResult r;
    for (int i = 0; i < trials; ++i) {
        TupleStore store;
        const int v0 = store.write({"doc:plan#viewer@user:bob", "doc:plan#owner@user:alice"});
        const int v1 = store.write({}, {"doc:plan#viewer@user:bob"});
        const double replica_lag = rng.expovariate(1 / mean_lag_ms);  // when this replica applies v1, in ms
        const double content_saved = rng.uniform(0, 100);             // Charlie, in ms after v1
        const int zookie = store.version();                           // of the content-change check
        const double opened = content_saved + rng.uniform(0, 100);    // Bob
        int at = opened >= replica_lag ? v1 : v0;
        if (use_zookies && at < zookie) {
            ++r.waited_rate;
            r.mean_extra_ms += replica_lag - opened;
            at = zookie;
        }
        r.violation_rate += Zanzibar(DOCS_CONFIG, store).check("doc:plan", "viewer", "user:bob", at);
    }
    r.violation_rate /= trials, r.waited_rate /= trials, r.mean_extra_ms /= trials;
    return r;
}

/// The violation rate in closed form. An exponential lag is longer than t with chance e^(-t / mean), and
/// Bob opens the document after two waits, each uniform on 0-100 ms. Averaged over one wait, the chance is
/// (mean / 100) (1 - e^(-100 / mean)); the waits are independent, so the two averages multiply.
inline double new_enemy_formula(double mean_lag_ms) {
    const double one_wait = mean_lag_ms / 100 * (1 - std::exp(-100 / mean_lag_ms));
    return one_wait * one_wait;
}

}  // namespace security
