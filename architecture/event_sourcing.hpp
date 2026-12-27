#pragma once
/// @file
/// Event sourcing and CQRS from scratch: the log of facts is the database.
///
/// What it builds:
///   - EventStore: an append-only log of immutable events, grouped into streams (one per
///     aggregate). Each stream has a version; append(stream, events, expected_version) is a
///     compare-and-set, so two writers that read the same version cannot both win (optimistic
///     concurrency). Every event also gets a global position for subscribers.
///   - BankAccount: an aggregate. Commands (deposit, withdraw) check invariants against the state
///     rebuilt from the stream, then emit events. State is never stored, only derived.
///   - Repository: load = (latest snapshot) + replay of the tail; save = append with the version you
///     loaded. `events_applied` counts the replay work.
///   - Projections (the "Q" of CQRS): read models built by folding the global log, each with its own
///     checkpoint, rebuildable from position 0 at any time.
///   - Upcasting: old event schemas are converted on read, so the aggregate only knows v2.
///   - Crypto-shredding: personal data is encrypted with a per-person key; deleting the key "forgets"
///     the person without rewriting the immutable log (GDPR right to erasure).
///
/// Key idea: the events are the source of truth; every table you query is a cache that you can throw
/// away and rebuild by replaying the log.
///
/// The program is event_sourcing.cpp: ./run architecture/event_sourcing

#include <algorithm>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/json.hpp"
#include "common/random.hpp"

namespace architecture {

using namespace lab;

/// A writer appended with a stale expected_version.
struct ConcurrencyError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
/// A command would break a business invariant, such as "the balance is never negative".
struct DomainError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Pass this as expected_version to skip the concurrency check: the broken mode of the negative
/// control.
inline constexpr std::nullopt_t ANY_VERSION = std::nullopt;

// ---------------------------------------------------------------- the store

/// What a command wants to append. The payload is JSON, as in real event stores, because its shape
/// may change over the years (see upcast).
struct NewEvent {
    std::string type;
    Json data;
};
struct Event {
    std::string stream;
    int version = 0;   ///< position inside the stream, from 1
    int position = 0;  ///< position in the global log, from 0
    std::string type;
    Json data;
    int schema = 2;  ///< version of the payload's shape
};

/// Append-only, in-memory event store with optimistic concurrency per stream.
class EventStore {
  public:
    int version(const std::string& stream) const {
        const auto it = streams.find(stream);
        return it == streams.end() ? 0 : static_cast<int>(it->second.size());
    }

    /// Append `events` to `stream` and return the stream's new version. Optimistic concurrency: if
    /// expected_version is given and is not the current version, throw ConcurrencyError and change
    /// nothing. Versions stay contiguous 1..n per stream, positions are indices into `log`, and the
    /// subscribers hear about the events only after all of them are written.
    /// README section 5; graded by architecture_check.cpp section 1 ("stale expected_version is
    /// rejected", "versions are contiguous", "300 racing withdrawals, no overdraft").
    int append(const std::string& stream, const std::vector<NewEvent>& events, std::optional<int> expected_version,
               int schema = 2) {
        int current = version(stream);
        if (expected_version && *expected_version != current)
            throw ConcurrencyError(f("{}: expected v{}, store has v{}", stream, *expected_version, current));
        const std::size_t first = log.size();
        std::vector<std::size_t>& positions = streams[stream];
        for (const NewEvent& e : events) {
            const auto position = static_cast<int>(log.size());
            log.push_back({stream, ++current, position, e.type, e.data, schema});
            positions.push_back(position);
        }
        for (std::size_t i = first; i < first + events.size(); ++i) {
            const Event written = log[i];  // a copy: a subscriber may append, which can move the log
            for (const auto& notify : subscribers) notify(written);
        }
        return current;
    }

    std::vector<Event> read_stream(const std::string& stream, int from_version = 1) const {
        std::vector<Event> out;
        for (int v = from_version; v <= version(stream); ++v) out.push_back(log[streams.at(stream)[v - 1]]);
        return out;
    }
    std::vector<Event> read_all(int from_position = 0) const { return {log.begin() + from_position, log.end()}; }

    std::vector<Event> log;
    Dict<std::string, std::vector<std::size_t>> streams;  ///< stream -> positions of its events in the log
    std::vector<std::function<void(const Event&)>> subscribers;
};

// ---------------------------------------------------------------- upcasting (schema evolution)

/// v1 money events stored dollars as a string ("12.50"); v2 stores integer cents. Converting on read
/// keeps the log immutable and the aggregate free of old schemas.
inline Event upcast(Event e) {
    if (e.schema == 1 && (e.type == "Deposited" || e.type == "Withdrawn")) {
        const std::string amount = e.data["amount"].str();
        const std::size_t dot = std::min(amount.find('.'), amount.size());
        const std::string decimals = amount.substr(std::min(dot + 1, amount.size())) + "00";
        const i64 cents = std::stoll(amount.substr(0, dot)) * 100 + std::stoll(decimals.substr(0, 2));
        e.data = Json::object({{"amount_cents", cents}, {"currency", "USD"}});
        e.schema = 2;
    }
    return e;
}

// ---------------------------------------------------------------- crypto-shredding (toy cipher)

/// One key per person. The cipher is a toy (XOR with a stream of SHA-256 output) and NOT real
/// cryptography; it only shows the mechanism: lose the key and the ciphertext is noise.
class KeyVault {
  public:
    explicit KeyVault(int seed = 0) : rng_(seed) {}

    /// Encrypt with the subject's key, creating the key on first use. Returns hex.
    std::string encrypt(const std::string& subject, const std::string& text) {
        if (!keys_.contains(subject)) keys_[subject] = random_key();
        return hex(apply_stream(keys_.at(subject), text));
    }
    std::string decrypt(const std::string& subject, const std::string& hex_text) const {
        const auto key = keys_.find(subject);
        return key == keys_.end() ? "<erased>" : apply_stream(key->second, unhex(hex_text));
    }
    /// Crypto-shredding: without the key, every ciphertext of this subject is unreadable, also those
    /// in logs and backups that nobody can rewrite.
    void forget(const std::string& subject) { keys_.erase(subject); }

  private:
    std::string random_key() {
        std::string key;
        for (int i = 0; i < 16; ++i) key += static_cast<char>(rng_.getrandbits(8));
        return key;
    }
    /// XOR with a key stream. Applying it twice gives the text back, so it both encrypts and decrypts.
    static std::string apply_stream(const std::string& key, std::string text) {
        std::string block;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (i % 32 == 0) block = sha256(key + be_bytes(i / 32, 4));  // 32 fresh bytes per counter
            text[i] = static_cast<char>(text[i] ^ block[i % 32]);
        }
        return text;
    }

    Random rng_;
    Dict<std::string, std::string> keys_;
};

// ---------------------------------------------------------------- the aggregate

/// Write model. State is a fold over events; commands only *emit* events.
class BankAccount {
  public:
    explicit BankAccount(std::string account_id) : id(std::move(account_id)) {}

    /// Event handler: a pure state transition. It never fails, because an event is a fact.
    void apply(const Event& raw) {
        const Event e = upcast(raw);
        if (e.type == "Opened") state.opened = true, state.owner = e.data["owner"].str();
        else if (e.type == "Deposited") state.balance_cents += e.data["amount_cents"].integer();
        else if (e.type == "Withdrawn") state.balance_cents -= e.data["amount_cents"].integer();
        state.version = e.version;
    }

    // ---- commands: validate against the current state, then record an event
    void open(const std::string& owner_cipher) {
        if (state.opened) throw DomainError("already open");
        emit("Opened", Json::object({{"owner", owner_cipher}}));
    }
    void deposit(i64 cents) {
        if (!state.opened || cents <= 0) throw DomainError("bad deposit");
        emit("Deposited", Json::object({{"amount_cents", cents}, {"currency", "USD"}}));
    }
    void withdraw(i64 cents) {
        if (!state.opened || cents <= 0) throw DomainError("bad withdrawal");
        if (cents > state.balance_cents) throw DomainError("insufficient funds");
        emit("Withdrawn", Json::object({{"amount_cents", cents}, {"currency", "USD"}}));
    }

    /// Everything the events say about the account: exactly what a snapshot stores.
    struct State {
        int version = 0;
        bool opened = false;
        std::string owner;  ///< encrypted
        i64 balance_cents = 0;
        friend bool operator==(const State&, const State&) = default;
    };

    std::string id;
    State state;
    std::vector<NewEvent> pending;  ///< emitted by commands, not yet in the store

  private:
    void emit(const std::string& type, const Json& data) {
        pending.push_back({type, data});
        apply({id, state.version + 1, -1, type, data, 2});
    }
};

/// Loads accounts from (snapshot + tail) and saves them with optimistic concurrency.
class Repository {
  public:
    /// snapshot_every = 0 takes no snapshots; check_version = false is the broken negative control.
    explicit Repository(EventStore& event_store, int snapshot_every = 0, bool check_version = true)
        : store(event_store), snapshot_every_(snapshot_every), check_version_(check_version) {}

    BankAccount load(const std::string& id) {
        BankAccount account(id);
        account.state = snapshots_.get(id);  // no snapshot: a fresh account at version 0
        const std::vector<Event> tail = store.read_stream(id, account.state.version + 1);
        for (const Event& e : tail) account.apply(e);
        events_applied += static_cast<i64>(tail.size());
        return account;
    }

    void save(BankAccount& account) {
        if (account.pending.empty()) return;
        const int loaded = account.state.version - static_cast<int>(account.pending.size());
        const std::optional<int> expected = check_version_ ? std::optional<int>(loaded) : ANY_VERSION;
        const int version = store.append(account.id, account.pending, expected);
        account.pending.clear();
        // Snapshot whenever the version crosses a multiple of snapshot_every. This is only valid
        // because the append succeeded at exactly `loaded`: the account's state is the stream's.
        if (snapshot_every_ > 0 && check_version_ && version / snapshot_every_ > loaded / snapshot_every_)
            snapshots_[account.id] = account.state;
    }

    /// Replay the whole stream and ignore the snapshots.
    BankAccount load_full(const std::string& id) const {
        BankAccount account(id);
        for (const Event& e : store.read_stream(id)) account.apply(e);
        return account;
    }

    EventStore& store;
    i64 events_applied = 0;

  private:
    int snapshot_every_;
    bool check_version_;
    Dict<std::string, BankAccount::State> snapshots_;
};

using Command = std::function<void(BankAccount&)>;

/// Load, decide, append. On a version conflict, reload and decide again; never blindly append the
/// old events again, because the decision may no longer be valid.
/// Returns "ok", "rejected: <why>" or "gave up".
inline std::string execute(Repository& repo, const std::string& id, const Command& command, int max_retries = 5) {
    for (int attempt = 0; attempt <= max_retries; ++attempt) {
        BankAccount account = repo.load(id);
        try {
            command(account);
        } catch (const DomainError& e) {
            return std::string("rejected: ") + e.what();
        }
        try {
            repo.save(account);
            return "ok";
        } catch (const ConcurrencyError&) {
            // someone else appended first: go around again
        }
    }
    return "gave up";
}

// ---------------------------------------------------------------- projections (read models)

/// Read model: account -> balance, plus the total of all accounts. The checkpoint is the global
/// position up to which it has read the log.
class BalanceProjection {
  public:
    void handle(const Event& raw) {
        const Event e = upcast(raw);
        if (e.type == "Opened") {
            state.balances[e.stream] = 0;
        } else if (e.type == "Deposited" || e.type == "Withdrawn") {
            const i64 cents = (e.type == "Deposited" ? 1 : -1) * e.data["amount_cents"].integer();
            state.balances[e.stream] += cents;
            state.total_cents += cents;
            ++state.transactions;
        }
        checkpoint = e.position + 1;
    }
    /// Read everything after the checkpoint; returns how many events that was.
    int catch_up(const EventStore& store) {
        const std::vector<Event> events = store.read_all(checkpoint);
        for (const Event& e : events) handle(e);
        return static_cast<int>(events.size());
    }

    struct State {
        Dict<std::string, i64> balances;
        i64 total_cents = 0;
        int transactions = 0;
        friend bool operator==(const State&, const State&) = default;
    };
    State state;
    int checkpoint = 0;
};

/// A second read model over the same log: account -> owner's name, decrypted when it is read.
class OwnerDirectory {
  public:
    explicit OwnerDirectory(const KeyVault& vault) : vault_(vault) {}
    void handle(const Event& e) {
        if (e.type == "Opened") cipher_[e.stream] = e.data["owner"].str();
    }
    std::string owner(const std::string& id) const { return vault_.decrypt(id, cipher_.at(id)); }

  private:
    const KeyVault& vault_;
    Dict<std::string, std::string> cipher_;
};

// ---------------------------------------------------------------- workloads used by checks and figures

struct RandomWorkload {
    int accounts = 20;
    int commands = 2000;
    int snapshot_every = 0;
    double legacy_fraction = 0;  ///< share of the money events written with the old v1 schema
};

/// Fill `store`: open the accounts, then run random deposits (60%) and withdrawals. Some money events
/// use the legacy v1 schema (dollars as a string), so upcasting is exercised too.
inline Repository random_workload(EventStore& store, int seed, const RandomWorkload& w = {}) {
    Random rng(seed);
    Repository repo(store, w.snapshot_every);
    std::vector<std::string> ids;
    for (int i = 0; i < w.accounts; ++i) ids.push_back(f("acct-{:03d}", i));
    for (const std::string& id : ids) execute(repo, id, [&](BankAccount& a) { a.open("cipher-" + id); });
    for (int i = 0; i < w.commands; ++i) {
        const std::string id = rng.choice(ids);
        const i64 cents = rng.randint(1, 500) * 25;
        const bool legacy = rng.random() < w.legacy_fraction;
        const bool deposit = rng.random() < 0.6;
        if (legacy) {
            const BankAccount account = repo.load(id);
            const std::string type = deposit || account.state.balance_cents < cents ? "Deposited" : "Withdrawn";
            const Json dollars = Json::object({{"amount", f("{}.{:02d}", cents / 100, cents % 100)}});
            store.append(id, {{type, dollars}}, account.state.version, 1);
        } else {
            execute(repo, id, [&](BankAccount& a) { deposit ? a.deposit(cents) : a.withdraw(cents); });
        }
    }
    return repo;
}

struct RaceStats {
    int conflicts = 0;   ///< second writer rejected by the version check
    int rejected = 0;    ///< ... whose retry was refused, because the money was gone
    int overdrafts = 0;  ///< accounts that ended below zero
};
/// Two clients load the same account version and both try to withdraw 70-90% of the balance. With
/// optimistic concurrency the second append is rejected, retried and then refused by the invariant;
/// without it both succeed: a lost update (an overdraft).
inline RaceStats concurrent_withdrawals(int seed, bool check_version, int rounds = 300) {
    Random rng(seed);
    EventStore store;
    Repository repo(store, 0, check_version);
    RaceStats stats;
    for (int r = 0; r < rounds; ++r) {
        const std::string id = f("acct-{}", r);
        execute(repo, id, [](BankAccount& a) { a.open("x"); });
        execute(repo, id, [](BankAccount& a) { a.deposit(10'000); });
        const i64 amount = 7'000 + rng.randint(0, 2'000);
        BankAccount first = repo.load(id), second = repo.load(id);
        first.withdraw(amount);
        second.withdraw(amount);
        if (rng.random() >= 0.5) std::swap(first, second);  // who appends first is up to the network
        repo.save(first);
        try {
            repo.save(second);
        } catch (const ConcurrencyError&) {
            ++stats.conflicts;
            stats.rejected += execute(repo, id, [&](BankAccount& a) { a.withdraw(amount); }).starts_with("rejected");
        }
        stats.overdrafts += repo.load_full(id).state.balance_cents < 0;
    }
    return stats;
}

struct ReplayCost {
    double events_per_load = 0;
    int snapshots = 0;
};
/// Average events applied to load an aggregate whose stream has k events, over k = 1 .. n, with a
/// snapshot every `every` events (0 = never), and the number of snapshots stored. This is the closed
/// form of what Repository::load does: k events without snapshots, k mod `every` with them.
inline ReplayCost replay_cost(int n, int every) {
    i64 applied = 0;
    for (int k = 1; k <= n; ++k) applied += every > 0 ? k % every : k;
    return {static_cast<double>(applied) / n, every > 0 ? n / every : 0};
}

/// The same average, measured: run n commands against one stream through the Repository. Each command
/// loads the aggregate while the stream holds k = 1 .. n events.
inline double measured_replay_cost(int n, int every) {
    EventStore store;
    Repository repo(store, every);
    execute(repo, "a", [](BankAccount& a) { a.open("x"); });
    const i64 before = repo.events_applied;
    for (int i = 0; i < n; ++i) execute(repo, "a", [](BankAccount& a) { a.deposit(100); });
    return static_cast<double>(repo.events_applied - before) / n;
}

}  // namespace architecture
