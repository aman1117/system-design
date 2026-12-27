/// Run the stream engine of stream.hpp: an out-of-order stream, four watermark settings against the
/// batch answer, processing-time windows (wrong), sessions, and a burst with and without a bounded
/// buffer.
///
///     ./run stream_processing/stream
#include "stream_processing/stream.hpp"

using namespace stream_processing;

int main() {
    const std::vector<Event> events = make_stream({.seed = 1});
    std::vector<i64> delays;
    for (const Event& e : events) delays.push_back(e.arrival - e.event_time);
    std::sort(delays.begin(), delays.end());
    const i64 out_of_order = count_out_of_order(events);
    print(
        "{} events over {:.0f} s of event time; {} ({:.0%}) arrive after a newer event; delay p50 {} ms, p99 {} ms, "
        "max {} ms",
        events.size(), events.back().event_time / 1000.0, out_of_order,
        static_cast<double>(out_of_order) / static_cast<double>(events.size()), delays[delays.size() / 2],
        delays[delays.size() * 99 / 100], delays.back());

    const TumblingWindows windows(5000);
    const View truth = batch_windows(events, windows);
    for (const auto& [delay, lateness] :
         std::vector<std::pair<i64, i64>>{{500, 0}, {2000, 0}, {2000, 10000}, {20000, 0}}) {
        const WindowOperator op = run_operator(events, windows, delay, lateness);
        const OnTime on_time = on_time_completeness(op, truth);
        print(
            "watermark delay {:>5} ms, lateness {:>5} ms: on-time completeness {:6.1%}, on-time latency {:>6.0f} ms, "
            "side output {:>3}, final == batch: {}, "
            "peak windows {}",
            delay, lateness, on_time.completeness, on_time.latency_ms, op.side_output.size(),
            materialize(op.emits) == truth, op.peak_windows);
    }
    print("processing-time windows: {}/{} windows have the wrong count",
          count_wrong(processing_time_windows(events, windows), truth), truth.size());

    const SessionWindows sessions(400);
    const WindowOperator op = run_operator(events, sessions, 20000);
    const View view = materialize(op.emits);
    print("session windows (gap 400 ms): {} sessions, {} retractions, == batch: {}", view.size(),
          std::count_if(op.emits.begin(), op.emits.end(), [](const Emit& e) { return e.kind == Firing::Retract; }),
          view == batch_windows(events, sessions));

    for (const std::optional<i64> cap : {std::optional<i64>(), std::optional<i64>(1000)}) {
        const Backpressure r = simulate_backpressure(cap);
        print("backpressure cap={}: peak in-memory queue {:,}, peak log lag {:,}, processed {:,}", cap, r.peak_queue(),
              r.peak_lag(), r.processed);
    }
}
