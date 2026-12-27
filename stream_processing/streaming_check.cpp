/// Correctness checks for everything in stream_processing/: every engine is compared with a
/// brute-force or batch reference over many seeded random inputs, and each guarantee has a negative
/// control that shows the test has teeth.
///
///   1. MapReduce == single-threaded reference (word count, inverted index, joins), with and
///      without combiners, under worker deaths and flaky tasks; salting fixes skew; backup tasks cut
///      the straggler tail; a non-deterministic partitioner and a non-atomic commit FAIL
///   2. Windows: event-time windows over out-of-order streams == the batch answer (tumbling,
///      sliding, sessions with late merges and retractions); the side output is exactly the events
///      the watermark + allowed lateness say are too late; firing order invariants;
///      processing-time windows FAIL
///   3. Joins: interval join == nested loops with bounded state; temporal "as of" join == brute
///      force; a processing-time lookup join FAILS
///   4. Checkpoints: crash anywhere, restore, replay => committed output and state identical to a
///      run without crashes (exactly-once); no barrier alignment and a non-transactional sink FAIL
///   5. Backpressure: a bounded buffer never overflows and loses no throughput
///   6. Lakehouse table: concurrent writers on a put-if-absent log never lose a commit; conflicting
///      updates/overwrites are rejected and re-executed; the result equals a serial replay
///      (Serializable: log order; WriteSerializable: blind appends may move later); time travel,
///      checkpoints and mid-run snapshot reads match the reference; vacuum (age-based retention keeps
///      recent versions and in-flight writers' staged files), a schema change fails concurrent
///      writers, compaction, idempotent streaming writes, data skipping and Z-order; skipping
///      conflict checks, a last-writer-wins "latest" pointer and a vacuum retention shorter than a
///      running transaction FAIL
///
///     ./run stream_processing/streaming_check
#include <regex>

#include "common/check.hpp"
#include "stream_processing/checkpoint.hpp"
#include "stream_processing/lakehouse.hpp"
#include "stream_processing/mapreduce.hpp"
#include "stream_processing/stream.hpp"

using namespace stream_processing;

template <class T>
std::vector<T> sorted(std::vector<T> v) {
    std::sort(v.begin(), v.end());
    return v;
}
double share(i64 part, std::size_t whole) { return static_cast<double>(part) / static_cast<double>(whole); }

void check_mapreduce(Checks& checks) {
    checks.section("1. MapReduce: map, sort-based shuffle, combine, reduce, re-execution");
    const std::vector<Doc> docs = make_corpus(300, 60, 4);
    const Dict<std::string, i64> truth = count_words(docs);

    const auto plain = run_job(word_count(false), docs, {.n_map = 10, .n_reduce = 4});
    checks.report("word count == Counter over the whole corpus", same_counts(plain.output, truth),
                  f("{} distinct words, {:,} tokens", truth.size(), plain.stats.map_output_records));
    const auto combined = run_job(word_count(true), docs, {.n_map = 10, .n_reduce = 4});
    const i64 before = plain.stats.shuffle_records, after = combined.stats.shuffle_records;
    checks.report("combiner: same output, far less shuffle", same_counts(combined.output, truth) && after < before / 2,
                  f("shuffled records {:,} -> {:,} ({:.0%} less)", before, after,
                    1 - static_cast<double>(after) / static_cast<double>(before)));

    Random rng(7);
    bool ok = true;
    int extra_attempts = 0, lost_maps = 0;
    for (int trial = 0; trial < 20; ++trial) {
        JobOptions o;
        o.n_map = static_cast<int>(rng.randint(3, 12));
        o.n_reduce = static_cast<int>(rng.randint(1, 6));
        o.n_workers = static_cast<int>(rng.randint(2, 6));
        const bool combiner = rng.random() < 0.5;
        const i64 deaths = rng.randint(0, 1);
        o.dead_workers = rng.sample_indices(o.n_workers, deaths);
        o.flaky_maps = rng.sample_indices(o.n_map, 2);
        o.flaky_reduces = {rng.randrange(o.n_reduce)};
        const auto run = run_job(word_count(combiner), docs, o);
        ok &= same_counts(run.output, truth);
        extra_attempts += run.stats.map_attempts - o.n_map;
        lost_maps += run.stats.reexecuted_maps;
    }
    checks.report("worker deaths + flaky tasks: output unchanged (re-execution is safe)", ok,
                  f("20 random jobs, {} extra map attempts, {} completed maps lost with their worker", extra_attempts,
                    lost_maps));

    std::map<std::string, std::vector<std::string>> index;
    for (const auto& [id, text] : docs)
        for (const std::string& w : split(text))
            if (index[w].empty() || index[w].back() != id) index[w].push_back(id);
    const auto inverted = run_job(inverted_index(), docs, {.n_map = 6, .n_reduce = 5});
    std::size_t longest = 0;
    for (const auto& [word, ids] : inverted.output) longest = std::max(longest, ids.size());
    checks.report("inverted index == brute force",
                  sorted(inverted.output) == std::vector<PostingList>(index.begin(), index.end()),
                  f("{} terms, longest posting list {} docs", inverted.output.size(), longest));

    const JoinTables tables = make_join_tables(1.2);
    const std::vector<Joined> joined = sorted(nested_loop_join(tables));
    const auto skewed = run_job(reduce_side_join(), tag_join_input(tables), {.n_reduce = 8});
    checks.report("reduce-side join == nested-loop join; broadcast join == nested-loop join",
                  sorted(skewed.output) == joined && sorted(broadcast_join(tables)) == joined,
                  f("{:,} joined rows", joined.size()));
    const auto salted =
        run_job(salted_join(), salted_join_input(tables, hottest_users(tables.clicks, 4), 8), {.n_reduce = 8});
    checks.report("salting the 4 hottest keys: same rows, flatter reducers",
                  sorted(salted.output) == joined && salted.stats.skew() < skewed.stats.skew(),
                  f("max/mean reducer input {:.2f} -> {:.2f}", skewed.stats.skew(), salted.stats.skew()));

    ok = true;
    double slow = 0, backed_up = 0, ideal = 0;
    for (i64 seed = 0; seed < 10; ++seed) {
        const double without = simulate_makespan(400, 50, seed, {.slow_frac = 0.05}),
                     with = simulate_makespan(400, 50, seed, {.slow_frac = 0.05, .backup = true});
        ok &= with <= without + 1e-9;
        slow += without / 10;
        backed_up += with / 10;
        ideal += simulate_makespan(400, 50, seed) / 10;
    }
    checks.report("backup tasks cut the straggler tail (400 tasks, 50 workers, 5% 5x-slow)", ok && backed_up < slow,
                  f("mean makespan {:.2f} -> {:.2f} task-times; no stragglers {:.2f}", slow, backed_up, ideal));

    Random salt(3);
    auto inconsistent = word_count();
    inconsistent.partitioner = [&](const std::string&, int n) { return static_cast<int>(salt.randrange(n)); };
    const auto broken = run_job(inconsistent, docs, {.n_map = 10, .n_reduce = 4});
    Dict<std::string, i64> times_emitted;
    for (const auto& [word, n] : broken.output) ++times_emitted[word];
    i64 split_words = 0;
    for (const auto& [word, times] : times_emitted) split_words += times > 1;
    checks.report("negative control: inconsistent partitioner splits keys across reducers",
                  split_words > 0 && !same_counts(broken.output, truth),
                  f("{} words emitted by more than one reducer, with partial counts", split_words));

    const auto non_atomic =
        run_job(word_count(true), docs, {.n_map = 6, .n_reduce = 4, .flaky_reduces = {1}, .atomic_commit = false});
    std::set<std::string> distinct;
    for (const auto& [word, n] : non_atomic.output) distinct.insert(word);
    const std::size_t duplicates = non_atomic.output.size() - distinct.size();
    checks.report("negative control: non-atomic reducer commit publishes duplicates", duplicates > 0,
                  f("{} duplicate rows from the failed attempt's partial file", duplicates));
}

/// Per window the changelog must read early* on_time late*, or late+ for a window that was first
/// created by a late event; sessions may end with one retract (merged away).
bool emit_order_ok(const std::vector<Emit>& emits, bool sessions = false) {
    std::map<KeyedWindow, std::string> sequence;
    for (const Emit& e : emits) sequence[{e.key, e.window}] += name(e.kind)[0];  // e, o, l or r
    const std::regex allowed(sessions ? "(e*o|l)l*r?|r" : "(e*o|l)l*");
    return std::all_of(sequence.begin(), sequence.end(),
                       [&](const auto& item) { return std::regex_match(item.second, allowed); });
}
i64 count_kind(const std::vector<Emit>& emits, Firing kind) {
    return std::count_if(emits.begin(), emits.end(), [&](const Emit& e) { return e.kind == kind; });
}

void check_windows(Checks& checks) {
    checks.section("2. Event-time windows, watermarks, lateness and side outputs");
    bool ok = true;
    std::size_t n_windows = 0;
    i64 disorder = 0;
    for (i64 seed = 0; seed < 6; ++seed) {
        const std::vector<Event> events = make_stream({.n = 1500, .max_delay_ms = 3000, .seed = seed});
        disorder += count_out_of_order(events);
        for (const Windows& windows : std::vector<Windows>{TumblingWindows(1000), SlidingWindows(3000, 1000)}) {
            const WindowOperator op = run_operator(events, windows, 3000);
            const View truth = batch_windows(events, windows);
            ok &= materialize(op.emits) == truth && op.side_output.empty();
            n_windows += truth.size();
        }
    }
    checks.report("tumbling + sliding over out-of-order streams == batch (watermark >= max delay)", ok,
                  f("6 streams, {:,} out-of-order arrivals, {:,} windows", disorder, n_windows));

    ok = true;
    std::size_t n_sessions = 0;
    i64 retracted = 0;
    const SessionWindows sessions(400);
    for (i64 seed = 0; seed < 6; ++seed) {
        const std::vector<Event> events = make_stream({.n = 600, .keys = {"a", "b"}, .mean_gap_ms = 150, .seed = seed});
        const View truth = batch_windows(events, sessions);
        const WindowOperator patient = run_operator(events, sessions, 20000),
                             hasty = run_operator(events, sessions, 300, 1'000'000);
        ok &= materialize(patient.emits) == truth && materialize(hasty.emits) == truth &&
              emit_order_ok(hasty.emits, true);
        n_sessions += truth.size();
        retracted += count_kind(hasty.emits, Firing::Retract);
    }
    checks.report("session windows merge == batch sessionization, incl. late merges", ok && retracted > 0,
                  f("{} sessions; with a 300 ms watermark, {} fired sessions were merged by late events and retracted",
                    n_sessions, retracted));

    ok = true;
    bool order_ok = true;
    std::size_t dropped = 0, total = 0;
    i64 early = 0, on_time = 0, late = 0;
    for (i64 seed = 0; seed < 8; ++seed) {
        const std::vector<Event> events = make_stream({.n = 1500, .seed = 100 + seed});
        const i64 delay = seed % 4 * 400, lateness = seed % 3 * 2000;
        for (const Windows& windows : std::vector<Windows>{TumblingWindows(2000), SlidingWindows(4000, 2000)}) {
            const WindowOperator op = run_operator(events, windows, delay, lateness, 500);
            const LateSpec want = predict_late(events, windows, delay, lateness);
            std::vector<i64> side_output;
            for (const Event& e : op.side_output) side_output.push_back(e.id);
            ok &= sorted(side_output) == sorted(want.dropped) && materialize(op.emits) == want.view;
            order_ok &= emit_order_ok(op.emits);
            dropped += want.dropped.size();
            total += events.size();
            early += count_kind(op.emits, Firing::Early);
            on_time += count_kind(op.emits, Firing::OnTime);
            late += count_kind(op.emits, Firing::Late);
        }
    }
    checks.report("side output == exactly the events past watermark + allowed lateness", ok,
                  f("{}/{:,} events dropped; final view == brute-force spec; 16 (watermark, lateness, window) settings",
                    dropped, total));
    checks.report("firing order per window: early* on_time late* (nothing after purge)", order_ok,
                  f("{:,} early, {:,} on-time, {} late firings", early, on_time, late));

    const std::vector<Event> events = make_stream({.n = 3000, .seed = 1});
    const TumblingWindows windows(5000);
    const View truth = batch_windows(events, windows);
    const i64 wrong = count_wrong(processing_time_windows(events, windows), truth);
    checks.report("negative control: processing-time windows miscount under out-of-order arrival",
                  wrong > static_cast<i64>(truth.size() / 2), f("{}/{} windows wrong", wrong, truth.size()));
}

void check_joins(Checks& checks) {
    checks.section("3. Stream-stream and stream-table joins");
    bool ok = true;
    std::size_t pairs = 0, peak = 0, total = 0;
    for (i64 seed = 0; seed < 4; ++seed) {
        const std::vector<Event> impressions =
            make_stream({.n = 700, .mean_gap_ms = 40, .max_delay_ms = 2000, .seed = seed});
        std::vector<Event> clicks;  // every third impression is clicked 0 to 1,470 ms later
        for (const Event& e : impressions)
            if (e.id % 3 == 0)
                clicks.push_back(
                    {10000 + e.id, e.key, e.value, e.event_time + 30 * (e.id % 50), e.arrival + 30 * (e.id % 50)});
        std::sort(clicks.begin(), clicks.end(), arrives_first);
        const IntervalJoin got = interval_join(impressions, clicks, 0, 1000, 2000);
        const auto want = brute_interval_join(impressions, clicks, 0, 1000);
        ok &= sorted(got.pairs) == sorted(want);
        pairs += want.size();
        peak = std::max(peak, got.peak_buffered);
        total = impressions.size() + clicks.size();
    }
    checks.report("interval join (click within 1 s after impression) == nested loops", ok,
                  f("{:,} pairs over 4 streams; peak buffered {} of {} events", pairs, peak, total));

    const std::vector<Event> orders = make_stream({.n = 1500, .mean_gap_ms = 40, .max_delay_ms = 800, .seed = 9}),
                             rates = make_rate_updates();
    const TemporalJoin got = temporal_join(orders, rates, 800);
    const std::map<i64, i64> want = brute_temporal_join(orders, rates);
    checks.report(
        "temporal (as-of event time) join == brute force", got.value_of == want,
        f("{:,} orders, {} rate updates, peak {} versions kept", orders.size(), rates.size(), got.peak_versions));
    std::map<i64, i64> naive = lookup_join_now(orders, rates);
    i64 wrong = 0;
    for (const auto& [order, rate] : want) wrong += naive[order] != rate;
    checks.report(
        "negative control: lookup of the current value at arrival is wrong", wrong > 0,
        f("{}/{} orders priced with the wrong version ({:.1%})", wrong, orders.size(), share(wrong, orders.size())));
}

void check_checkpoints(Checks& checks) {
    checks.section("4. Checkpoint barriers, crash, restore, replay");
    const Log log = make_log(3, 120, 2);
    const PipelineResult base = run_pipeline(log);
    checks.report("no crash: committed output == batch answer", exactly_once(base, log),
                  f("{} rows, {} checkpoints", base.committed.size(), base.checkpoints));

    struct Variant {
        std::string label;
        bool align;
        Sink sink;
    };
    for (const auto& [label, align, sink] :
         std::vector<Variant>{{"aligned barriers + transactional sink", true, Sink::Transactional},
                              {"aligned barriers + idempotent sink", true, Sink::Idempotent},
                              {"NO alignment + transactional sink", false, Sink::Transactional},
                              {"aligned barriers + direct (non-transactional) sink", true, Sink::Direct}}) {
        int bad = 0, restores = 0;
        i64 replayed = 0;
        for (i64 trial = 0; trial < 15; ++trial) {
            Random rng(trial);
            std::vector<i64> crashes = rng.sample_indices(1000, rng.randint(1, 2));
            for (i64& step : crashes) step += 100;
            const PipelineResult r =
                run_pipeline(log, {.align = align, .sink = sink, .seed = trial, .crash_at = crashes});
            bad += !exactly_once(r, log);
            replayed += r.replayed;
            restores += r.restores;
        }
        const bool should_pass = align && sink != Sink::Direct;
        checks.report(f("{}{}: {} after crashes", should_pass ? "" : "negative control: ", label,
                        should_pass ? "exactly-once" : "breaks"),
                      should_pass ? bad == 0 : bad > 0,
                      f("{}/15 runs wrong, {} restores, {:.0f} records replayed per run", bad, restores,
                        static_cast<double>(replayed) / 15));
    }
}

void check_backpressure(Checks& checks) {
    checks.section("5. Backpressure");
    const Backpressure free = simulate_backpressure({}), capped = simulate_backpressure(1000);
    checks.report("bounded buffer never overflows; the backlog moves to the durable log",
                  capped.peak_queue() <= 1000 && capped.processed == free.processed,
                  f("peak in-memory queue {:,} -> {:,}; peak log lag {:,}; processed {:,} both ways", free.peak_queue(),
                    capped.peak_queue(), capped.peak_lag(), capped.processed));
}

void check_concurrent_writers(Checks& checks) {
    bool ok = true;
    i64 lost_races = 0;
    for (i64 seed = 0; seed < 8; ++seed) {
        ConcurrentRun run =
            run_concurrent({.n_writers = 8, .ops_per_writer = 5, .seed = seed, .mix = {{OpKind::Append, 1.0}}});
        std::vector<Op> all;
        for (const auto& [id, op] : run.ops) all.push_back(op);
        ok &= table_rows(run.table) == replay_ops(all);
        ok &= run.table.history().size() == 41 && run.stats.committed == 40 && run.stats.reexecutions == 0;
        lost_races += run.stats.log_writes - run.stats.committed;
    }
    checks.report(
        "8 concurrent blind appenders: no commit lost, versions 0..40 contiguous", ok,
        f("8 runs x 40 appends; {} lost put-if-absent races, each rebased without rewriting data", lost_races));

    bool final_ok = true, travel_ok = true, checkpoint_ok = true, reads_ok = true;
    i64 committed = 0, n_versions = 0;
    std::size_t n_reads = 0;
    std::map<std::string, i64> conflicts;
    for (i64 seed = 0; seed < 10; ++seed) {
        ConcurrentRun run = run_concurrent({.seed = seed, .n_readers = 2});
        committed += run.stats.committed;
        for (const auto& [conflict, n] : run.stats.conflicts) conflicts[conflict] += n;
        const std::vector<Op> order = log_order(run);
        std::set<i64> ids;
        for (const Op& op : order) ids.insert(op.id);
        final_ok &= table_rows(run.table) == replay_ops(order) && ids.size() == order.size();
        const auto prefix = [&](i64 v) { return replay_ops({order.begin(), order.begin() + v}); };
        for (i64 v = 0; v <= run.table.latest_version(); ++v, ++n_versions) {
            const std::vector<Row> rows = table_rows(run.table, v);
            travel_ok &= rows == prefix(v);
            checkpoint_ok &= rows == table_rows(run.table, v, false);
        }
        for (const ConcurrentRun::Read& read : run.reads) reads_ok &= read.rows == prefix(read.version);
        n_reads += run.reads.size();
    }
    std::vector<std::string> rejected;
    for (const auto& [conflict, n] : conflicts) rejected.push_back(f("{} {}", conflict, n));
    checks.report("Serializable: append/update/overwrite/compact == serial replay in log order",
                  final_ok && !conflicts.empty(),
                  f("10 runs, {} commits; conflicts rejected and re-executed: {}", committed, join(rejected, ", ")));
    checks.report("time travel: every version == serial replay of its log prefix", travel_ok,
                  f("{} versions", n_versions));
    checks.report("checkpoint every 10 commits + log tail == full log replay", checkpoint_ok,
                  f("{} versions reconstructed both ways", n_versions));
    checks.report("snapshot reads stay consistent while writers commit and compact", reads_ok,
                  f("{} readers reading file by file mid-run saw exactly their version", n_reads));

    ok = true;
    int moved = 0, differ = 0;
    for (i64 seed = 0; seed < 10; ++seed) {
        ConcurrentRun run = run_concurrent({.seed = seed, .isolation = Isolation::WriteSerializable});
        const SerialOrder order = write_serializable_order(run);
        const std::vector<Row> rows = table_rows(run.table);
        ok &= rows == replay_ops(order.ops);
        moved += order.moved;
        differ += rows != replay_ops(log_order(run));
    }
    checks.report(
        "WriteSerializable: == serial replay with unseen blind appends moved later", ok && moved > 0,
        f("{} appends serialized after a writer that committed later; {}/10 final tables differ from log-order replay",
          moved, differ));

    int bad = 0;
    std::size_t duplicates = 0;
    for (i64 seed = 0; seed < 10; ++seed) {
        ConcurrentRun run = run_concurrent({.seed = seed, .check_conflicts = false});
        const std::vector<Row> rows = table_rows(run.table);
        std::set<i64> ids;
        for (const Row& r : rows) ids.insert(r.id);
        duplicates += rows.size() - ids.size();
        bad += rows != replay_ops(log_order(run));
    }
    checks.report("negative control: rebasing without conflict checks corrupts the table", bad > 0,
                  f("{}/10 runs wrong, {} duplicated rows (lost updates and overwrites)", bad, duplicates));

    const auto five_races = [](bool compare_and_swap) {
        PointerRace total{0, 0};
        for (i64 seed = 0; seed < 5; ++seed) {
            const PointerRace r = pointer_race(compare_and_swap, seed);
            total.survive += r.survive;
            total.expected += r.expected;
            total.retries += r.retries;
        }
        return total;
    };
    const PointerRace swap = five_races(true), put = five_races(false);
    checks.report("Iceberg-style pointer with compare-and-swap keeps every append", swap.survive == swap.expected,
                  f("{}/{} appends, {} CAS retries", swap.survive, swap.expected, swap.retries));
    checks.report("negative control: last-writer-wins PUT of the 'latest' pointer loses commits",
                  put.survive < put.expected, f("{}/{} appends survive", put.survive, put.expected));

    const i64 want = 60, with_txn = stream_sink(true), without = stream_sink(false);
    checks.report("idempotent streaming sink: replayed epochs commit once (txn appId/version)",
                  with_txn == want && without > want,
                  f("{}/{} rows with txn ids; {} duplicate rows without", with_txn, want, without - want));
}

void check_table_maintenance(Checks& checks) {
    DeltaTable t = hourly_updates(200);
    const i64 latest = t.latest_version();
    std::vector<std::vector<Row>> before;
    for (i64 v = 0; v <= latest; ++v) before.push_back(table_rows(t, v));
    bool refused = false;
    try {
        vacuum(t, 24);
    } catch (const std::invalid_argument&) {
        refused = true;
    }
    const int deleted = vacuum(t);  // 168 h at hour 200: the cutoff is hour 32
    bool kept = true;
    int unreadable = 0;
    for (i64 v = 0; v <= latest; ++v) {
        const bool recent = v >= 32;
        try {
            const bool same = table_rows(t, v) == before[v];
            if (recent) kept &= same;
        } catch (const FileNotFound&) {
            if (recent) kept = false;
            else ++unreadable;
        }
    }
    checks.report("vacuum (168 h): versions of the last 7 days intact; older time travel fails loudly",
                  kept && unreadable > 0 && refused,
                  f("{} files deleted at hour 200; versions 32-{} readable, {} older raise FileNotFound; a 24 h "
                    "retention is refused without the override",
                    deleted, latest, unreadable));
    const VacuumRace safe = vacuum_during_write(168), unsafe = vacuum_during_write(1);
    checks.report("vacuum never deletes a running writer's staged file (age < retention)",
                  safe.status == "committed" && safe.readable, "3 h transaction, vacuum at hour 2");
    checks.report("negative control: 1 h retention deletes the staged file; the commit is unreadable",
                  unsafe.status == "committed" && !unsafe.readable,
                  "the log commits a file that no longer exists: FileNotFound on every read");

    DeltaTable schema("schema");
    Transaction alter = schema.begin("ALTER", 1, "d0"), append = schema.begin("WRITE", 2, "d0");
    std::vector<std::string> columns = COLUMNS;
    columns.push_back("country");
    alter.set_schema(columns);
    append.write_file({{"d0", 1, 2, 3, 0}});
    alter.commit().finish();
    append.commit().finish();
    checks.report("a concurrent schema change fails even a blind append (MetadataChanged)",
                  alter.status == "committed" && append.status == "MetadataChanged",
                  f("ALTER {}, append {}", alter.status, append.status));

    bool ok = true;
    for (i64 seed = 0; seed < 3; ++seed) {
        ConcurrentRun run = run_concurrent({.seed = seed, .mix = {{OpKind::Append, 1.0}}});
        const std::vector<Row> rows = table_rows(run.table);
        for (const char* day : {"d0", "d1"}) optimize(run.table, day, 50);
        ok &= table_rows(run.table) == rows;
    }
    const i64 small = small_files().back(), compacted = small_files(10).back();
    checks.report("compaction (OPTIMIZE) keeps the rows, shrinks the files a scan opens", ok && compacted < small,
                  f("60 streaming commits x 8 files: {} files -> {} with OPTIMIZE every 10 commits", small, compacted));

    Random rng(5);
    std::vector<Row> rows;
    for (i64 id = 0; id < 5000; ++id) {
        const i64 x = rng.randrange(1024), y = rng.randrange(1024);
        rows.push_back({"d0", id, x, y, 0});
    }
    ok = true;
    for (const Layout layout : LAYOUTS) {
        DeltaTable table = write_layout(rows, layout);
        for (int q = 0; q < 20; ++q) {
            const std::string column = rng.choice(std::vector<std::string>{"x", "y"});
            const i64 lo = rng.randrange(1000);
            ok &= scan(table, column, lo, lo + 24).rows == scan(table, column, lo, lo + 24, false).rows;
        }
    }
    checks.report("data skipping with min/max stats never changes a query's result", ok,
                  "60 range queries over 3 layouts == full scan");
    const auto read = skipping_table();
    const FilesRead random = read.at(Layout::Random), by_x = read.at(Layout::SortedByX),
                    zorder = read.at(Layout::ZOrder);
    checks.report(
        "Z-order: both columns skip files; a linear sort helps only its own column",
        zorder.y < by_x.y && by_x.x < zorder.x && zorder.x < random.x,
        f("files read for x / y predicates: random {:.0%} / {:.0%}, sort by x {:.0%} / {:.0%}, Z-order {:.0%} / {:.0%}",
          random.x, random.y, by_x.x, by_x.y, zorder.x, zorder.y));
}

int main() {
    Checks checks("Stream processing");
    check_mapreduce(checks);
    check_windows(checks);
    check_joins(checks);
    check_checkpoints(checks);
    check_backpressure(checks);
    checks.section("6. Lakehouse table: transaction log, optimistic concurrency, snapshots");
    check_concurrent_writers(checks);
    check_table_maintenance(checks);
    return checks.finish();
}
