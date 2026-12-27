/// Run the MapReduce engine of mapreduce.hpp: word count with and without a combiner, a run with
/// failures, a skewed join and its salted fix, and stragglers with and without backup tasks.
///
///     ./run stream_processing/mapreduce
#include "stream_processing/mapreduce.hpp"

using namespace stream_processing;

int main() {
    const std::vector<Doc> docs = make_corpus();
    const Dict<std::string, i64> truth = count_words(docs);

    for (const bool combiner : {false, true}) {
        const auto [output, st] = run_job(word_count(combiner), docs, {.n_map = 8, .n_reduce = 4});
        print("word count, combiner={:5s}: {} words, map output {:,} records, shuffled {:,}; correct={}", combiner,
              output.size(), st.map_output_records, st.shuffle_records, same_counts(output, truth));
    }
    const auto [output, st] =
        run_job(word_count(true), docs,
                {.n_map = 8, .n_reduce = 4, .dead_workers = {1}, .flaky_maps = {3}, .flaky_reduces = {2}});
    print(
        "with failures: {} map attempts for 8 tasks ({} re-executed after worker death), {} reduce attempts for 4; "
        "correct={}",
        st.map_attempts, st.reexecuted_maps, st.reduce_attempts, same_counts(output, truth));
    std::vector<std::string> top;
    for (const auto& [word, count] : most_common(truth, 5)) top.push_back(f("{}={}", word, count));
    print("top words: {}", join(top, ", "));

    const JoinTables tables = make_join_tables(1.2);
    auto plain = run_job(reduce_side_join(), tag_join_input(tables), {.n_reduce = 8});
    print("skewed join: reducer input sizes {} (max/mean {:.2f})", plain.stats.partition_sizes, plain.stats.skew());
    auto salted =
        run_job(salted_join(), salted_join_input(tables, hottest_users(tables.clicks, 4), 8), {.n_reduce = 8});
    std::sort(plain.output.begin(), plain.output.end());
    std::sort(salted.output.begin(), salted.output.end());
    print("salted join:  reducer input sizes {} (max/mean {:.2f}); same rows={}", salted.stats.partition_sizes,
          salted.stats.skew(), plain.output == salted.output);

    for (const auto& [slow, backup] : std::vector<std::pair<double, bool>>{{0.0, false}, {0.05, false}, {0.05, true}})
        print("400 tasks on 50 workers, {:.0%} stragglers, backup={:5s}: makespan {:.2f} task-times (ideal 8.0)", slow,
              backup, simulate_makespan(400, 50, 3, {.slow_frac = slow, .backup = backup}));
}
