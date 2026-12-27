#pragma once
/// @file
/// MapReduce from scratch: map, partition, sort-based shuffle, combine, reduce, and fault
/// tolerance by re-execution, all in one process so you can read every step.
///
/// The key idea (Dean & Ghemawat, OSDI 2004): if the user writes two *deterministic*,
/// side-effect-free functions,
///
///     map(key, value)          -> list of (k2, v2)
///     reduce(k2, list of v2)   -> list of output records
///
/// then the framework can split the input into M pieces, run the maps anywhere, route every k2 to
/// one of R reducers with a partitioner (hash(k2) mod R), sort each reducer's input by key, and
/// call reduce once per key. Because the functions are deterministic, *any* failed or slow task can
/// simply be run again: no checkpoints, no distributed transactions. The only thing that must be
/// atomic is the commit of a reducer's output file (a rename).
///
/// This file builds:
///   - run_job()            the engine: M map tasks, R reduce tasks, hash partitioner, map-side
///                          sort, optional combiner, k-way merge on the reduce side, simulated
///                          worker deaths (completed map output lost with the worker's disk),
///                          flaky task attempts, and an atomic (or deliberately non-atomic) commit
///   - word_count / inverted_index / reduce_side_join / broadcast_join / salted_join jobs
///   - simulate_makespan()  a discrete-event model of a cluster with stragglers and backup tasks
///                          (speculative execution), used for the speed-up figure
///
/// mapreduce.cpp runs all of it: ./run stream_processing/mapreduce

#include <algorithm>
#include <functional>
#include <numeric>
#include <queue>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/random.hpp"
#include "common/text.hpp"

namespace stream_processing {

using namespace lab;

// ---------------------------------------------------------------- the engine

/// A hash that is the same in every process and on every machine. std::hash promises less: equal
/// results only within one run of one program (it may be salted, and libraries differ), so two map
/// workers could route the same word to different reducers.
template <class Key>
u32 stable_hash(const Key& key) {
    return crc32(repr(key));
}

template <class Key>
int hash_partitioner(const Key& key, int n_reducers) {
    return static_cast<int>(stable_hash(key) % static_cast<u32>(n_reducers));
}

/// reduce(key, values) -> list of output records.
template <class Mid, class Out>
using Reducer =
    std::function<std::vector<Out>(const typename Mid::first_type&, const std::vector<typename Mid::second_type>&)>;

/// What the user writes. The three types:
///   In    one input record, for example (document id, text)
///   Mid   what the mapper emits: a pair (key, value)
///   Out   what the reducer emits, for example (word, count)
template <class In, class Mid, class Out>
struct Job {
    using Key = typename Mid::first_type;

    std::string name;
    std::function<std::vector<Mid>(const In&)> mapper;
    Reducer<Mid, Out> reducer;
    Reducer<Mid, Mid> combiner = nullptr;
    std::function<int(const Key&, int)> partitioner = hash_partitioner<Key>;
};

struct JobStats {
    int map_attempts = 0, reduce_attempts = 0;
    i64 map_output_records = 0;             ///< records emitted by mappers (before the combiner)
    i64 shuffle_records = 0;                ///< records that crossed the network to reducers
    int reexecuted_maps = 0;                ///< completed maps redone because their worker died
    std::vector<i64> partition_sizes = {};  ///< input records of each reducer

    double mean_partition() const {
        return static_cast<double>(shuffle_records) / static_cast<double>(partition_sizes.size());
    }
    i64 max_partition() const { return *std::max_element(partition_sizes.begin(), partition_sizes.end()); }
    /// The biggest reducer input divided by the average one: 1.0 is perfect balance.
    double skew() const { return static_cast<double>(max_partition()) / mean_partition(); }
};

/// The cluster a job runs on, and what goes wrong during the run.
struct JobOptions {
    int n_map = 4, n_reduce = 3, n_workers = 4;
    std::vector<i64> dead_workers = {};   ///< workers that die after the map phase
    std::vector<i64> flaky_maps = {};     ///< map tasks whose first attempt dies half-way
    std::vector<i64> flaky_reduces = {};  ///< reduce tasks whose first attempt dies half-way
    bool atomic_commit = true;
};

template <class Out>
struct JobRun {
    std::vector<Out> output;
    JobStats stats;
};

/// Contiguous splits, like the 64 MB chunks of a file in GFS. The last ones may be shorter.
template <class In>
std::vector<std::span<const In>> split_input(const std::vector<In>& records, int n_splits) {
    const std::span<const In> all(records);
    const std::size_t n = static_cast<std::size_t>(n_splits), size = (all.size() + n - 1) / n;
    std::vector<std::span<const In>> splits;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t begin = std::min(i * size, all.size());
        splits.push_back(all.subspan(begin, std::min(size, all.size() - begin)));
    }
    return splits;
}

/// Call `reduce(key, values)` once per run of neighbours with equal keys, and collect everything it
/// returns. If the pairs are sorted by key, that is exactly once per key.
template <class Mid, class Out>
std::vector<Out> reduce_groups(const std::vector<Mid>& pairs, const Reducer<Mid, Out>& reduce) {
    std::vector<Out> out;
    for (std::size_t i = 0; i < pairs.size();) {
        const auto& key = pairs[i].first;
        std::vector<typename Mid::second_type> values;
        for (; i < pairs.size() && pairs[i].first == key; ++i) values.push_back(pairs[i].second);
        for (Out& record : reduce(key, values)) out.push_back(std::move(record));
    }
    return out;
}

/// One map task: map every record, put each result into the bucket of its reducer, sort each bucket
/// by key (the map-side "spill" sort), then run the combiner on each sorted bucket.
template <class In, class Mid, class Out>
std::vector<std::vector<Mid>> run_map_task(const Job<In, Mid, Out>& job, std::span<const In> split, int n_reducers,
                                           JobStats& stats) {
    std::vector<std::vector<Mid>> buckets(static_cast<std::size_t>(n_reducers));
    for (const In& record : split)
        for (const Mid& kv : job.mapper(record)) {
            buckets[job.partitioner(kv.first, n_reducers)].push_back(kv);
            ++stats.map_output_records;
        }
    for (std::vector<Mid>& bucket : buckets) {
        std::stable_sort(bucket.begin(), bucket.end(), [](const Mid& a, const Mid& b) { return a.first < b.first; });
        if (job.combiner) bucket = reduce_groups(bucket, job.combiner);
    }
    return buckets;
}

/// k-way merge: repeatedly take the smallest head among the sorted runs. A heap finds it in O(log k)
/// steps, and only one record per run has to be in memory. Equal keys come out in run order.
template <class Mid>
std::vector<Mid> merge_runs(const std::vector<std::vector<Mid>>& runs) {
    std::vector<std::size_t> next(runs.size(), 0);  // position of each run's head
    const auto after = [&](std::size_t a, std::size_t b) {
        const auto &x = runs[a][next[a]].first, &y = runs[b][next[b]].first;
        return y < x || (!(x < y) && b < a);
    };
    std::priority_queue<std::size_t, std::vector<std::size_t>, decltype(after)> heads(after);
    for (std::size_t r = 0; r < runs.size(); ++r)
        if (!runs[r].empty()) heads.push(r);
    std::vector<Mid> merged;
    while (!heads.empty()) {
        const std::size_t r = heads.top();
        heads.pop();
        merged.push_back(runs[r][next[r]]);
        if (++next[r] < runs[r].size()) heads.push(r);
    }
    return merged;
}

/// One reduce task: k-way merge of the sorted runs fetched from every map task, then one reduce
/// call per distinct key, in key order.
template <class In, class Mid, class Out>
std::vector<Out> run_reduce_task(const Job<In, Mid, Out>& job, const std::vector<std::vector<Mid>>& runs) {
    return reduce_groups(merge_runs(runs), job.reducer);
}

/// Run a job: o.n_map map tasks, the shuffle, o.n_reduce reduce tasks. Returns the output (reducer 0
/// first, sorted by key within each reducer) and the statistics. Map task t runs on worker
/// t mod n_workers, and its output stays on that worker's disk until the reducers fetch it.
///
/// Failures are simulated the way the paper describes them; the output must not change:
///   flaky_maps / flaky_reduces: the first attempt of these tasks dies half-way; the master notices
///       the missing heartbeat and runs the task again on another worker.
///   dead_workers: these workers die after the map phase. Their *completed* map outputs are gone
///       with their disks and must be computed again before the shuffle (count them in
///       reexecuted_maps, but count their map_output_records only once).
///   atomic_commit: a reducer writes to a temporary file and renames it on success. With
///       atomic_commit = false the first half of a failed attempt's output stays visible.
/// Graded by streaming_check.cpp section 1 (README sections 2-3).
template <class In, class Mid, class Out>
JobRun<Out> run_job(const Job<In, Mid, Out>& job, const std::vector<In>& records, const JobOptions& o = {}) {
    const auto has = [](const std::vector<i64>& list, i64 x) {
        return std::find(list.begin(), list.end(), x) != list.end();
    };
    JobRun<Out> run;
    JobStats& stats = run.stats;
    JobStats discarded;  // of attempts that must not be counted twice

    // Map phase. map_out[t][r] is the sorted run that map task t wrote for reducer r.
    const auto splits = split_input(records, o.n_map);
    std::vector<std::vector<std::vector<Mid>>> map_out;
    for (int t = 0; t < o.n_map; ++t) {
        ++stats.map_attempts;
        if (has(o.flaky_maps, t)) {  // the first attempt died; its output is discarded
            run_map_task(job, splits[t].first(splits[t].size() / 2), o.n_reduce, discarded);
            ++stats.map_attempts;
        }
        map_out.push_back(run_map_task(job, splits[t], o.n_reduce, stats));
    }
    for (int t = 0; t < o.n_map; ++t)
        if (has(o.dead_workers, t % o.n_workers)) {  // output lost with the worker's disk: redo it elsewhere
            ++stats.reexecuted_maps;
            ++stats.map_attempts;
            map_out[t] = run_map_task(job, splits[t], o.n_reduce, discarded);
        }

    // Shuffle and reduce.
    for (int r = 0; r < o.n_reduce; ++r) {
        std::vector<std::vector<Mid>> runs;
        i64 fetched = 0;
        for (const auto& task : map_out) {
            runs.push_back(task[r]);
            fetched += static_cast<i64>(task[r].size());
        }
        stats.shuffle_records += fetched;
        stats.partition_sizes.push_back(fetched);

        ++stats.reduce_attempts;
        const std::vector<Out> result = run_reduce_task(job, runs);
        if (has(o.flaky_reduces, r)) {
            ++stats.reduce_attempts;
            if (!o.atomic_commit)  // the dead attempt's partial file was published
                run.output.insert(run.output.end(), result.begin(),
                                  result.begin() + static_cast<i64>(result.size() / 2));
        }
        run.output.insert(run.output.end(), result.begin(), result.end());
    }
    return run;
}

// ---------------------------------------------------------------- jobs: word count, inverted index

using Doc = std::pair<std::string, std::string>;      // (document id, text)
using Count = std::pair<std::string, i64>;            // (word, how often)
using Posting = std::pair<std::string, std::string>;  // (word, document id)
using PostingList = std::pair<std::string, std::vector<std::string>>;

inline const std::vector<std::string>& words() {
    static const std::vector<std::string> list = split(
        "the of and to in a is that for it as was with be by on not he this are or his from at "
        "which but have an they you were her she there been one all we their has would when "
        "if so no will can more other into time only new some could these two may first then "
        "do any like my now over such our man me even most made after also did many before "
        "must through back years where much your way well down should because each just those "
        "people how too little state good very make world still own see men work long get here "
        "between both life being under never day same another know while last might us great "
        "old year off come since against go came right used take three stream batch window");
    return list;
}

/// Documents whose word frequencies follow a Zipf law, like real text: the i-th most common word
/// appears in proportion to 1 / i^zipf_s.
inline std::vector<Doc> make_corpus(int n_docs = 200, int words_per_doc = 60, i64 seed = 0, double zipf_s = 1.1) {
    Random rng(seed);
    std::vector<double> weights;
    for (std::size_t i = 0; i < words().size(); ++i)
        weights.push_back(1.0 / std::pow(static_cast<double>(i + 1), zipf_s));
    std::vector<Doc> docs;
    for (int d = 0; d < n_docs; ++d)
        docs.emplace_back(f("doc{:04d}", d), join(rng.choices(words(), weights, words_per_doc), " "));
    return docs;
}

inline std::vector<Count> wc_map(const Doc& doc) {
    std::vector<Count> out;
    for (const std::string& w : split(doc.second)) out.emplace_back(w, 1);
    return out;
}
inline std::vector<Count> wc_reduce(const std::string& word, const std::vector<i64>& counts) {
    return {{word, std::accumulate(counts.begin(), counts.end(), i64{0})}};
}
/// The combiner is the reducer itself: legal because + is associative and commutative.
inline Job<Doc, Count, Count> word_count(bool combiner = false) {
    return {"word count", wc_map, wc_reduce, combiner ? wc_reduce : nullptr};
}

/// The reference: one counter, one pass over all words.
inline Dict<std::string, i64> count_words(const std::vector<Doc>& docs) {
    Dict<std::string, i64> n;
    for (const auto& [id, text] : docs)
        for (const std::string& w : split(text)) ++n[w];
    return n;
}
/// Does the output list every word exactly once, with the right count?
inline bool same_counts(const std::vector<Count>& output, const Dict<std::string, i64>& truth) {
    Dict<std::string, i64> got;
    for (const auto& [word, n] : output) got[word] = n;
    return got == truth && output.size() == truth.size();
}

inline std::vector<Posting> ii_map(const Doc& doc) {
    const std::vector<std::string> all = split(doc.second);
    std::vector<Posting> out;
    for (const std::string& w : std::set<std::string>(all.begin(), all.end())) out.emplace_back(w, doc.first);
    return out;
}
inline std::vector<PostingList> ii_reduce(const std::string& word, const std::vector<std::string>& doc_ids) {
    const std::set<std::string> sorted(doc_ids.begin(), doc_ids.end());
    return {{word, {sorted.begin(), sorted.end()}}};
}
inline Job<Doc, Posting, PostingList> inverted_index() { return {"inverted index", ii_map, ii_reduce}; }

// ---------------------------------------------------------------- jobs: joins

struct User {
    i64 id;
    std::string country;
};
struct Click {
    i64 id, user;
};
/// One row of the answer: a click with the country of the user who made it.
struct Joined {
    i64 click, user;
    std::string country;
    auto operator<=>(const Joined&) const = default;
};

struct JoinTables {
    std::vector<User> users;
    std::vector<Click> clicks;
};
/// zipf_s > 0 makes a few users produce most clicks (a bot, a celebrity): the skew that breaks hash
/// partitioning.
inline JoinTables make_join_tables(double zipf_s = 0.0, int n_users = 300, int n_clicks = 6000, i64 seed = 1) {
    static const std::vector<std::string> countries = {"US", "IN", "BR", "DE", "JP", "NG", "FR", "ID"};
    Random rng(seed);
    JoinTables t;
    std::vector<i64> ids;
    std::vector<double> weights;
    for (int u = 0; u < n_users; ++u) {
        t.users.push_back({u, rng.choice(countries)});
        ids.push_back(u);
        weights.push_back(1.0 / std::pow(u + 1.0, zipf_s));
    }
    for (const i64 user : rng.choices(ids, weights, n_clicks))
        t.clicks.push_back({static_cast<i64>(t.clicks.size()), user});
    return t;
}

/// A reduce-side join reads both tables as one input: each record knows which side it came from.
using JoinRow = std::variant<User, Click>;
inline std::vector<JoinRow> tag_join_input(const JoinTables& t) {
    std::vector<JoinRow> rows(t.users.begin(), t.users.end());
    rows.insert(rows.end(), t.clicks.begin(), t.clicks.end());
    return rows;
}
/// The user a row belongs to: the join key.
inline i64 user_of(const JoinRow& row) {
    const User* u = std::get_if<User>(&row);
    return u ? u->id : std::get<Click>(row).user;
}
inline std::vector<std::pair<i64, JoinRow>> join_map(const JoinRow& row) { return {{user_of(row), row}}; }

/// All rows of one user meet here: pair every click with every matching user row.
inline std::vector<Joined> join_reduce(i64 user_id, const std::vector<JoinRow>& rows) {
    std::vector<std::string> countries;
    for (const JoinRow& row : rows)
        if (const User* u = std::get_if<User>(&row)) countries.push_back(u->country);
    std::vector<Joined> out;
    for (const JoinRow& row : rows)
        if (const Click* c = std::get_if<Click>(&row))
            for (const std::string& country : countries) out.push_back({c->id, user_id, country});
    return out;
}
inline Job<JoinRow, std::pair<i64, JoinRow>, Joined> reduce_side_join() {
    return {"reduce-side join", join_map, join_reduce};
}

/// Map-side (broadcast hash) join: ship the small table to every mapper as a hash map, stream the
/// big table through. No shuffle of the big side at all.
inline std::vector<Joined> broadcast_join(const JoinTables& t, int n_map = 4) {
    std::unordered_map<i64, std::string> country;
    for (const User& u : t.users) country[u.id] = u.country;
    std::vector<Joined> out;
    for (const std::span<const Click> split : split_input(t.clicks, n_map))
        for (const Click& c : split)
            if (const auto it = country.find(c.user); it != country.end()) out.push_back({c.id, c.user, it->second});
    return out;
}

/// The k users with the most clicks.
inline std::vector<i64> hottest_users(const std::vector<Click>& clicks, std::size_t k) {
    Dict<i64, i64> n;
    for (const Click& c : clicks) ++n[c.user];
    std::vector<i64> hot;
    for (const auto& [user, count] : most_common(n, k)) hot.push_back(user);
    return hot;
}

using Salted = std::pair<i64, JoinRow>;  // (salt, row)
using SaltedKey = std::pair<i64, i64>;   // (user id, salt)
/// Skew fix: give each click of a hot user a salt 0..salts-1 (round robin), and replicate that
/// user's row once per salt. The join key becomes (user id, salt), so one hot key is spread over up
/// to `salts` reducers. Cold keys keep salt 0 and are not replicated.
inline std::vector<Salted> salted_join_input(const JoinTables& t, const std::vector<i64>& hot_users, int salts) {
    const std::set<i64> hot(hot_users.begin(), hot_users.end());
    std::vector<Salted> rows;
    for (const User& u : t.users)
        for (int s = 0; s < (hot.count(u.id) ? salts : 1); ++s) rows.emplace_back(s, u);
    for (const Click& c : t.clicks) rows.emplace_back(hot.count(c.user) ? c.id % salts : 0, c);
    return rows;
}
inline Job<Salted, std::pair<SaltedKey, JoinRow>, Joined> salted_join() {
    using Pairs = std::vector<std::pair<SaltedKey, JoinRow>>;
    return {"salted join", [](const Salted& r) { return Pairs{{{user_of(r.second), r.first}, r.second}}; },
            [](const SaltedKey& key, const std::vector<JoinRow>& rows) { return join_reduce(key.first, rows); }};
}

/// The reference: compare every click with every user.
inline std::vector<Joined> nested_loop_join(const JoinTables& t) {
    std::vector<Joined> out;
    for (const Click& c : t.clicks)
        for (const User& u : t.users)
            if (u.id == c.user) out.push_back({c.id, u.id, u.country});
    return out;
}

// ---------------------------------------------------------------- stragglers

struct ClusterOptions {
    double slow_frac = 0.0;  ///< share of the machines that are slow (bad disk, noisy neighbour)
    bool backup = false;     ///< run backup copies of the last tasks
    double slowdown = 5.0;   ///< how many times slower they are
    double task_time = 1.0;
};

/// Job completion time on a cluster with stragglers. Greedy list scheduling: an idle worker takes
/// the next task. With backup = true, once no unstarted task remains, idle workers launch a backup
/// copy of the in-progress task that will finish last; a task is done when its first copy finishes
/// (the paper's "backup tasks").
inline double simulate_makespan(int n_tasks, int n_workers, i64 seed = 0, const ClusterOptions& o = {}) {
    Random rng(seed);
    std::vector<double> speed, duration;
    for (int w = 0; w < n_workers; ++w) speed.push_back(rng.random() < o.slow_frac ? 1.0 / o.slowdown : 1.0);
    for (int k = 0; k < n_tasks; ++k) duration.push_back(o.task_time * rng.uniform(0.9, 1.1));

    struct Copy {  // one attempt of a task on one worker
        double finish;
        int worker, task;
        auto operator<=>(const Copy&) const = default;
    };
    std::priority_queue<Copy, std::vector<Copy>, std::greater<>> running;  // the next one to finish on top
    std::vector<int> copies(duration.size(), 0);
    std::vector<double> first_finish(duration.size(), 0.0);
    std::vector<bool> done(duration.size(), false);
    std::vector<int> idle(speed.size());
    std::iota(idle.begin(), idle.end(), 0);
    int next_task = 0;

    const auto start = [&](int task, double t) {  // on the first idle worker
        const int worker = idle.front();
        idle.erase(idle.begin());
        const double finish = t + duration[task] / speed[worker];
        if (copies[task]++ == 0) first_finish[task] = finish;
        running.push({finish, worker, task});
    };
    const auto assign = [&](double t) {
        while (!idle.empty()) {
            if (next_task < n_tasks) {
                start(next_task++, t);
                continue;
            }
            if (!o.backup) return;
            int worst = -1;  // the task without a backup that will finish last
            for (int k = 0; k < n_tasks; ++k)
                if (!done[k] && copies[k] == 1 && (worst < 0 || first_finish[k] > first_finish[worst])) worst = k;
            if (worst < 0 || first_finish[worst] <= t + duration[worst] / speed[idle.front()])
                return;  // a backup could not finish earlier
            start(worst, t);
        }
    };

    assign(0.0);
    double makespan = 0;
    for (int left = n_tasks; left > 0;) {
        const Copy c = running.top();
        running.pop();
        if (!done[c.task]) {
            done[c.task] = true;
            makespan = c.finish;
            --left;
        }
        idle.push_back(c.worker);
        std::stable_sort(idle.begin(), idle.end(),
                         [&](int a, int b) { return speed[a] > speed[b]; });  // healthy machines first
        assign(c.finish);
    }
    return makespan;
}

}  // namespace stream_processing
