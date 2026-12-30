# Project 02: a key-value store replicated with Raft

A store on 3 or 5 servers that never loses an acknowledged write and never returns an old value, while servers crash and the network
between them breaks.

**The harness is ready. The store is yours.** `raft_server.cpp` starts, listens and refuses every request, so today every run ends with
`UNAVAILABLE`. When it survives the acceptance test below, you have something to show in an interview, and you can explain every line of it.

**Spec:** [`design_doc.md`](design_doc.md) (empty: write it before the code) · **Failures:** [`failure_log.md`](failure_log.md) (yours as well) ·
**Roadmap entry:** [Project 2](../README.md#project-2-raft-replicated-key-value-store)
**Modules used:** [`../../consensus/`](../../consensus/) (the rules and the judge), [`../../storage_engines/`](../../storage_engines/) (a log with `fsync`)

---

## 1. How to run

| Command | What it does | Time |
|---|---|---|
| `./run projects/02-raft-kv/harness_check` | Proves that the harness works: a correct server passes, four planted bugs are caught | 30 s |
| `./run projects/02-raft-kv/run --server one_leader_server` | A demo: 5 runs against the simple test server | 1 min |
| `./run projects/02-raft-kv/run` | The same against **your** server | 1 min |
| `./run projects/02-raft-kv/run --faults kills --seed 7 --runs 1` | One kind of fault (`partitions`, `delays`, `kills`, `none`), one seed | 10 s |
| `./run projects/02-raft-kv/run --load 500 1000 2000` | Latency at three rates, without faults | 35 s |

The report is in `out/report.md`. A bad run also writes `out/seed-N.txt`: the faults and all operations of the broken key, in the order of time.

## 2. The parts

```mermaid
flowchart LR
    C["5 clients<br/>record every operation"] -->|"requests"| S0["server 0"]
    C --> S1["server 1"]
    C --> S2["server 2"]
    S0 <-->|"through proxies"| S1
    S1 <-->|"through proxies"| S2
    S0 <-->|"through proxies"| S2
    N["nemesis"] -->|"kill -9, restart"| S1
    N -->|"cut, slow, break"| P["the proxies"]
    C -->|"history"| J["judge:<br/>linearizable?"]
```

| File | What it is | Whose |
|---|---|---|
| `raft_server.cpp` | One server of the store, with the order in which to build it | **yours** |
| `wire.hpp` | Messages over TCP, and the protocol between client and server | harness |
| `node.hpp` | The options of a server, and how it announces its port | harness |
| `proxy.hpp` | A bad network: holds back, slows down or breaks the connection between two servers | harness |
| `cluster.hpp` | Starts, kills and restarts the servers as real processes | harness |
| `client.hpp` | A client that tries again, and records done, failed or **unknown** | harness |
| `nemesis.hpp` | The schedule of faults, from a seed | harness |
| `experiment.hpp` | One run, from the start of the servers to the verdict | harness |
| `load.hpp` | The open-loop load test | harness |
| `run.cpp` | The program for all of it | harness |
| `one_leader_server.cpp` | A simple correct store with switchable bugs, to test the harness | harness |
| `harness_check.cpp` | Tests the harness; CI runs it | harness |

## 3. What your server must do

- **Clients.** Answer the requests that `wire.hpp` describes. `not_leader` is a promise that the request did not happen and never will. If you
  don't know (you were the leader, appended it, and lost the leadership), close the connection instead.
- **Servers.** Reach server `j` at `127.0.0.1:peers[j]`. Your own messages arrive at the same port as those of the clients. A message can be seconds
  old when it arrives, so look at its term.
- **Disk.** Keep everything in the folder `data`. It is all that is left after a crash.
- **Timers.** Use `sleep_ms` from `wire.hpp`. On macOS `std::this_thread::sleep_for(10ms)` took 80 ms, which is enough to break elections.

## 4. When is it done?

| Promise | Test |
|---|---|
| Every history is linearizable | `./run projects/02-raft-kv/run --runs 200 --seconds 60 --parallel 4` (about 1 hour) |
| The judge catches old reads | `./run projects/02-raft-kv/run --mode local-reads --runs 20 --expect-violation` |
| Writes continue soon after a leader is lost: twice your longest election timeout, here 300 ms | `./run projects/02-raft-kv/run --faults kills --runs 20 --max-recovery 600` |
| It also works with 5 servers | the first test with `--nodes 5` |
| You know its latency | `--load` with 3 and 5 servers, compared with `../../consensus/quorum_latency.hpp` |

Then go through the [checklist for every project](../README.md#2-what-done-means-checklist-for-every-project).

## 5. What the harness can't show

- **A missing `fsync`.** `kill -9` ends the process, but the operating system still writes what the process gave it. Only a power cut loses it. So the
  judge will not find this bug: check it by reading your code.
- **Bugs that need rare luck.** 200 runs without a violation show that fewer than about 1.5% of runs have one, not that there is none.
- **Clocks that are wrong.** All servers share the clock of your computer. If you use leases for reads, they are not tested.
- **The same run twice.** A seed repeats the schedule of faults, not the exact timing of the processes. Repeat a bad seed several times.

## 6. Results

Fill this in when it runs: hardware, the tables from `out/report.md`, the load at which p99 breaks your target and why, the faults with their recovery times, and what
you would do next.
