/// An event store at work, in four scenes (event_sourcing.hpp explains the code):
///   1. two writers race for one account: the second append is refused, and its retry too
///   2. 300 races with and without the version check
///   3. a projection rebuilt from the log, and what snapshots save when an account is loaded
///   4. crypto-shredding: forget a person without touching the log
///
///     ./run architecture/event_sourcing
#include "architecture/event_sourcing.hpp"

using namespace architecture;

int main() {
    print("1. Optimistic concurrency on a stream");
    {
        EventStore store;
        Repository repo(store);
        execute(repo, "acct-1", [](BankAccount& a) { a.open("cipher"); });
        execute(repo, "acct-1", [](BankAccount& a) { a.deposit(10'000); });
        BankAccount alice = repo.load("acct-1"), bob = repo.load("acct-1");
        alice.withdraw(8'000);
        bob.withdraw(8'000);
        repo.save(alice);
        try {
            repo.save(bob);
        } catch (const ConcurrencyError& e) {
            print("   second writer rejected: {}", e.what());
        }
        print("   retry after reload: {}", execute(repo, "acct-1", [](BankAccount& a) { a.withdraw(8'000); }));
        for (const Event& e : store.read_stream("acct-1")) print("   v{} pos {} {:9} {}", e.version, e.position, e.type, e.data.dump());
    }

    print("\n2. Lost updates without the version check (300 races)");
    for (const bool check : {true, false}) {
        const RaceStats s = concurrent_withdrawals(1, check);
        print("   check_version={:5}: conflicts {:3d}, overdrafts {:3d}", check ? "True" : "False", s.conflicts, s.overdrafts);
    }

    print("\n3. Projections, snapshots and replay cost (20 accounts, 5,000 commands)");
    {
        EventStore store;
        BalanceProjection live, rebuilt;
        store.subscribers.push_back([&](const Event& e) { live.handle(e); });
        random_workload(store, 7, {.commands = 5000, .snapshot_every = 50});
        const int n = rebuilt.catch_up(store);
        print("   {:,} events; projection rebuilt from {:,} events equals the live projection: {}", store.log.size(), n, rebuilt.state == live.state);
        for (const int every : {0, 10, 50, 200}) {
            const ReplayCost c = replay_cost(5000, every);
            print("   snapshot every {:4d}: avg events replayed per load {:8.1f}, snapshots stored {}", every, c.events_per_load, c.snapshots);
        }
    }

    print("\n4. Crypto-shredding");
    {
        KeyVault vault(3);
        EventStore store;
        OwnerDirectory owners(vault);
        store.subscribers.push_back([&](const Event& e) { owners.handle(e); });
        Repository repo(store);
        execute(repo, "acct-9", [&](BankAccount& a) { a.open(vault.encrypt("acct-9", "Ada Lovelace")); });
        print("   stored owner field: {}...", store.log[0].data["owner"].str().substr(0, 24));
        print("   owner before forget: {}", owners.owner("acct-9"));
        vault.forget("acct-9");
        print("   owner after forget:  {}", owners.owner("acct-9"));
    }
}
