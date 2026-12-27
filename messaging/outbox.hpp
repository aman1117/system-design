#pragma once
/// @file
/// The dual-write problem and its fixes, built from scratch: a tiny transactional database (atomic
/// multi-row commits and a write-ahead log you can tail), a broker, and an order service that must
/// both save an order and publish an "OrderPlaced" event. Three ways to do it under random crash
/// injection:
///
///   dual write          save, then publish (or publish, then save): a crash in between leaves
///                       the database and the event stream disagreeing, forever
///   outbox + poller     save the order AND an outbox row in ONE transaction; a relay publishes
///                       unsent outbox rows and marks them sent (a crash in between = a duplicate
///                       event, never a missing one)
///   outbox + CDC        the relay tails the database's write-ahead log instead of polling (what
///                       Debezium does with the MySQL binlog / Postgres logical decoding)
///
/// and a consumer that turns at-least-once delivery into exactly-once *effects* with an inbox
/// (dedupe) table updated in the same transaction as the effect.
///
/// The key idea: you cannot atomically write to two systems without a distributed transaction, so
/// write to ONE system (the database) atomically, and derive the other (the event) from it,
/// asynchronously and retryably. Retries make duplicates; the inbox makes duplicates harmless.
///
///     ./run messaging/outbox

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/json.hpp"
#include "common/random.hpp"
#include "messaging/crash.hpp"

namespace messaging {

using namespace lab;

using Row = Json;                      ///< a JSON object: column name -> value
using Table = Dict<std::string, Row>;  ///< primary key -> row, in insertion order

struct WalEntry {
    std::string table, key;
    Row row;
};

/// Tables of rows plus the write-ahead log (WAL): every committed write, in commit order. The index
/// of an entry is its log sequence number (LSN).
struct Database {
    std::map<std::string, Table> tables;
    std::vector<WalEntry> wal;

    /// nullptr if there is no such row.
    const Row* get(const std::string& table, const std::string& key) {
        const auto it = tables[table].find(key);
        return it == tables[table].end() ? nullptr : &it->second;
    }
};

/// A transaction buffers its writes and applies them all at commit.
class Txn {
  public:
    explicit Txn(Database& db) : db_(db) {}
    void put(const std::string& table, const std::string& key, const Row& row) { writes_.push_back({table, key, row}); }
    void commit() {
        for (const WalEntry& w : writes_) {  // all or nothing: there is no crash point in here
            db_.tables[w.table][w.key] = w.row;
            db_.wal.push_back(w);
        }
    }

  private:
    Database& db_;
    std::vector<WalEntry> writes_;
};

struct Broker {
    std::vector<Row> events;
    void publish(const Row& event) { events.push_back(event); }
};

// ---------------------------------------------------------------- "save the order and tell the world"

inline Row order_placed(const std::string& order_id) {
    return Json::object({{"event_id", "evt-" + order_id}, {"type", "OrderPlaced"}, {"order_id", order_id}});
}

inline void place_order_dual_write(Database& db, Broker& broker, const std::string& order_id, Random& rng,
                                   double p_crash, bool publish_first) {
    const auto save = [&] {
        Txn txn(db);
        txn.put("orders", order_id, Json::object({{"status", "placed"}}));
        txn.commit();
    };
    if (publish_first) {
        broker.publish(order_placed(order_id));
        maybe_crash(rng, p_crash);  // crash here: an event for an order that never was
        save();
    } else {
        save();
        maybe_crash(rng, p_crash);  // crash here: an order nobody will ever hear about
        broker.publish(order_placed(order_id));
    }
}

inline void place_order_outbox(Database& db, const std::string& order_id, Random& rng, double p_crash) {
    maybe_crash(rng, p_crash);  // crash before commit: nothing happened, fine
    Row outbox_row = order_placed(order_id);
    outbox_row["sent"] = false;
    Txn txn(db);
    txn.put("orders", order_id, Json::object({{"status", "placed"}}));
    txn.put("outbox", order_id, outbox_row);
    txn.commit();
}

/// The event that an outbox row stands for: the row without its bookkeeping column.
inline Row event_of(Row outbox_row) {
    outbox_row.erase("sent");
    return outbox_row;
}

/// Publishes unsent outbox rows in insertion order, then marks them sent. A crash between publish
/// and mark = the row is published again on the next run (at-least-once).
class PollingRelay {
  public:
    PollingRelay(Database& db, Broker& broker) : db_(db), broker_(broker) {}
    /// Returns how many rows were sent.
    int run_once(Random& rng, double p_crash) {
        int sent = 0;
        for (const auto& [key, row] : db_.tables["outbox"]) {
            if (row["sent"].boolean()) continue;
            broker_.publish(event_of(row));
            maybe_crash(rng, p_crash);
            Row marked = row;
            marked["sent"] = true;
            Txn txn(db_);
            txn.put("outbox", key, marked);
            txn.commit();
            ++sent;
        }
        return sent;
    }

  private:
    Database& db_;
    Broker& broker_;
};

/// Tails the WAL from a saved position (like a Debezium connector reading the binlog) and publishes
/// every outbox insert. The position is saved after publishing, so a crash replays from the last
/// saved position: duplicates, never gaps.
class CdcRelay {
  public:
    CdcRelay(Database& db, Broker& broker) : db_(db), broker_(broker) {}
    /// Returns how many events were published.
    int run_once(Random& rng, double p_crash) {
        int published = 0;
        std::size_t next = saved_position_;
        while (next < db_.wal.size()) {
            const WalEntry& w = db_.wal[next];
            if (w.table == "outbox" && !w.row["sent"].boolean()) {
                broker_.publish(event_of(w.row));
                ++published;
                maybe_crash(rng, p_crash);
            }
            ++next;
            if (rng.random() < 0.3) saved_position_ = next;  // saved now and then
        }
        saved_position_ = next;
        return published;
    }

  private:
    Database& db_;
    Broker& broker_;
    std::size_t saved_position_ = 0;  ///< survives a crash (the connector's offset)
};

// ---------------------------------------------------------------- at-least-once delivery, exactly-once effects

/// Applies each event's effect (reserve stock for the order) and records the event id in an inbox
/// table IN THE SAME TRANSACTION. A redelivered event finds its id and is skipped.
class InboxConsumer {
  public:
    explicit InboxConsumer(Database& db, bool dedupe = true) : db_(db), dedupe_(dedupe) {}
    void run(const Broker& broker, Random& rng, double p_crash) {
        while (next_event_ < broker.events.size()) {
            const std::string event_id = broker.events[next_event_]["event_id"].str();
            const std::string order_id = broker.events[next_event_]["order_id"].str();
            if (!dedupe_ || !db_.get("inbox", event_id)) {
                const Row* reserved = db_.get("stock_reserved", order_id);
                const i64 count = reserved ? (*reserved)["count"].integer() : 0;
                Txn txn(db_);
                txn.put("stock_reserved", order_id, Json::object({{"count", count + 1}}));
                if (dedupe_) txn.put("inbox", event_id, Json::object({{"done", true}}));
                txn.commit();
            }
            maybe_crash(rng, p_crash);  // crash before committing the offset: redelivery
            ++next_event_;
        }
    }

  private:
    Database& db_;
    bool dedupe_;
    std::size_t next_event_ = 0;  ///< survives a crash (the committed offset)
};

// ---------------------------------------------------------------- the experiment

enum class Publish { DualWrite, DualWritePublishFirst, OutboxPoll, OutboxCdc };
inline std::string name(Publish p) {
    static const char* const names[] = {"dual_write", "dual_write_publish_first", "outbox_poll", "outbox_cdc"};
    return names[static_cast<int>(p)];
}

struct OutboxOptions {
    int n_orders = 200;
    double p_crash = 0.1;  ///< at every crash point
    bool consumer_dedupe = true;
    int seed = 0;
};
struct OutboxCounts {
    int orders = 0, events = 0;
    int missing_events = 0;    ///< order saved, never announced
    int phantom_events = 0;    ///< announced, never saved
    int duplicate_events = 0;  ///< announced again
    int wrong_effects = 0;     ///< orders whose stock was not reserved exactly once
    int crashes = 0;
};

/// Each order request is attempted once (a crash loses the request in memory, like a pod dying after
/// the client has gone); relays and consumers are restarted until they finish.
inline OutboxCounts simulate_outbox(Publish mode, const OutboxOptions& o = {}) {
    Random rng(o.seed);
    Database db;
    Broker broker;
    PollingRelay poll(db, broker);
    CdcRelay cdc(db, broker);
    const bool outbox = mode == Publish::OutboxPoll || mode == Publish::OutboxCdc;
    const bool publish_first = mode == Publish::DualWritePublishFirst;
    OutboxCounts c;
    const auto relay = [&] {
        if (mode == Publish::OutboxPoll) c.crashes += run_until_done([&] { poll.run_once(rng, o.p_crash); });
        if (mode == Publish::OutboxCdc) c.crashes += run_until_done([&] { cdc.run_once(rng, o.p_crash); });
    };
    for (int i = 0; i < o.n_orders; ++i) {
        const std::string order_id = f("o{:04d}", i);
        try {
            if (outbox) place_order_outbox(db, order_id, rng, o.p_crash);
            else place_order_dual_write(db, broker, order_id, rng, o.p_crash, publish_first);
        } catch (const Crash&) {
            ++c.crashes;
        }
        if (i % 10 == 9) relay();
    }
    relay();
    Database consumer_db;
    InboxConsumer consumer(consumer_db, o.consumer_dedupe);
    c.crashes += run_until_done([&] { consumer.run(broker, rng, o.p_crash); });

    const Table& orders = db.tables["orders"];
    const Table& reserved = consumer_db.tables["stock_reserved"];
    std::set<std::string> announced;
    for (const Row& e : broker.events) announced.insert(e["order_id"].str());
    c.orders = static_cast<int>(orders.size());
    c.events = static_cast<int>(broker.events.size());
    c.duplicate_events = c.events - static_cast<int>(announced.size());
    for (const std::string& id : announced) c.phantom_events += !orders.contains(id);
    for (const auto& [id, order] : orders) {
        c.missing_events += !announced.count(id);
        c.wrong_effects += !reserved.contains(id) || reserved.at(id)["count"].integer() != 1;
    }
    for (const auto& [id, stock] : reserved) c.wrong_effects += !orders.contains(id);
    return c;
}

}  // namespace messaging
