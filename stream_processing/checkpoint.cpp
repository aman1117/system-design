/// Crash the pipeline of checkpoint.hpp 30 times per setting and count the runs whose output is not
/// exactly-once: with and without barrier alignment, with three kinds of sink. Then vary the
/// checkpoint interval and count the records replayed.
///
///     ./run stream_processing/checkpoint
#include "stream_processing/checkpoint.hpp"

using namespace stream_processing;

int main() {
    const Log log = make_log();
    std::size_t total = 0;
    for (const auto& partition : log) total += partition.size();
    const PipelineResult base = run_pipeline(log, {.seed = 1});
    print("no crash: {} rows committed for {} records, {} checkpoints, exactly-once: {}", base.committed.size(), total,
          base.checkpoints, exactly_once(base, log));

    const auto crash_step = [](i64 trial) { return Random(trial).randint(200, 1400); };
    for (const auto& [align, sink] : std::vector<std::pair<bool, Sink>>{{true, Sink::Transactional},
                                                                        {true, Sink::Idempotent},
                                                                        {false, Sink::Transactional},
                                                                        {true, Sink::Direct}}) {
        int bad = 0;
        i64 replayed = 0;
        for (i64 trial = 0; trial < 30; ++trial) {
            const PipelineResult r =
                run_pipeline(log, {.align = align, .sink = sink, .seed = trial, .crash_at = {crash_step(trial)}});
            bad += !exactly_once(r, log);
            replayed += r.replayed;
        }
        print("align={:5s} sink={:13}: {:2}/30 crashed runs NOT exactly-once, mean replayed {:.0f} records", align,
              name(sink), bad, replayed / 30.0);
    }
    for (const int interval : {10, 40, 160}) {
        i64 checkpoints = 0, replayed = 0;
        for (i64 trial = 0; trial < 30; ++trial) {
            const PipelineResult r =
                run_pipeline(log, {.interval = interval, .seed = trial, .crash_at = {crash_step(trial)}});
            checkpoints += r.checkpoints;
            replayed += r.replayed;
        }
        print("checkpoint every {:>3} records: {:5.1f} checkpoints per run, {:6.1f} records replayed", interval,
              checkpoints / 30.0, replayed / 30.0);
    }
}
