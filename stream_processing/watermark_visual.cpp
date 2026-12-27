/// A step-by-step terminal walkthrough of event-time windowing, then of checkpoint barriers.
///
/// Part 1 feeds 16 hand-picked click events, one at a time and in ARRIVAL order, into the real
/// WindowOperator of stream.hpp (tumbling 10 s windows, watermark = max event time - 3 s, allowed
/// lateness 5 s). After each event you see where it lands on the event-time axis, where the
/// watermark is, which windows are open / fired / purged, and what the operator emitted: on-time
/// results, late refinements, and a side-output drop.
///
/// Part 2 runs the real pipeline of checkpoint.hpp on a tiny log (2 partitions -> 1 counting
/// operator -> transactional sink) and prints the barrier protocol as it happens: injection,
/// alignment, snapshot, pre-commit, commit, then a crash, a restore and the replay.
///
///     ./run stream_processing/watermark_visual                (press Enter between steps)
///     ./run stream_processing/watermark_visual --no-pause
#include "common/args.hpp"
#include "common/term.hpp"
#include "common/text.hpp"
#include "stream_processing/checkpoint.hpp"
#include "stream_processing/stream.hpp"

using namespace stream_processing;

struct ScriptedClick {
    i64 event_time, arrival;  // ms
    std::string note;
};
const std::vector<ScriptedClick> SCRIPT = {
    {1000, 1300, "in order"},
    {2500, 2900, "in order"},
    {5200, 5600, "in order"},
    {4000, 6500, "out of order, but the watermark is far behind: fine"},
    {7900, 8400, ""},
    {11000, 11400, "first event of [10,20); watermark moves to 8.0 s"},
    {9500, 12100, "out of order, belongs to [0,10), which has not fired yet"},
    {13800, 14000, "watermark passes 10 s: [0,10) fires ON TIME"},
    {8700, 15000, "LATE for [0,10) but within allowed lateness: a late refinement"},
    {16200, 16500, "watermark 13.2 s"},
    {21500, 21900, "watermark 18.5 s >= 10 + 5: [0,10) state is purged"},
    {19000, 22300, "out of order, [10,20) still open: on time"},
    {24000, 24200, "watermark 21.0 s: [10,20) fires"},
    {6000, 25000, "a straggler for [0,10): its state is gone, so: side output"},
    {17000, 26000, "late for [10,20), within lateness (21.0 < 25): refinement"},
    {33000, 33400, "watermark 30.0 s: [20,30) fires, [10,20) purged"},
};

const i64 AXIS_S = 40, COLUMNS_PER_S = 2, WINDOW_S = 10;

double seconds(i64 ms) { return static_cast<double>(ms) / 1000; }
std::string show(const Window& w) { return f("[{},{})", w.start / 1000, w.end / 1000); }
i64 column(i64 ms) { return std::clamp(ms * COLUMNS_PER_S / 1000, i64{0}, AXIS_S * COLUMNS_PER_S); }

/// The events seen so far on the event-time axis, the watermark, and the state of every window.
void draw(const WindowOperator& op, const std::vector<Event>& counted, const Event& current) {
    std::string labels;
    std::vector<std::string> axis(AXIS_S * COLUMNS_PER_S + 1, "·"), marks(axis.size(), " ");
    for (i64 s = 0; s <= AXIS_S; s += WINDOW_S) {
        axis[s * COLUMNS_PER_S] = "|";
        labels += s < AXIS_S ? f("{:<{}}", s, WINDOW_S * COLUMNS_PER_S) : f("{}", s);
    }
    for (const Event& e : counted) marks[column(e.event_time)] = "•";
    for (const Event& e : op.side_output) marks[column(e.event_time)] = "x";
    if (op.side_output.empty() || op.side_output.back() != current) marks[column(current.event_time)] = "◉";
    print("    event time (s)  {}", labels);
    print("                    {}", join(axis, ""));
    print("    events          {}", join(marks, ""));
    print("    watermark       {}▶ W = {:.1f} s{}", repeat("━", column(op.watermark)), seconds(op.watermark),
          op.watermark > 0 ? "" : " (left of the axis)");

    std::vector<std::string> cells;
    for (const Window& w : {Window{0, 10000}, Window{10000, 20000}, Window{20000, 30000}, Window{30000, 40000}}) {
        const auto& open = op.state.at("clicks");
        const auto it = open.find(w);
        if (it != open.end())
            cells.push_back(
                f("{} n={} {}", show(w), it->second.count, op.fired.count({"clicks", w}) ? "FIRED" : "open"));
        else cells.push_back(show(w) + (op.watermark >= w.end + op.lateness ? " purged" : " empty"));
    }
    print("    windows         {}", join(cells, " | "));
}

void show_emit(const Emit& e) { print("    EMIT {:8s} {} count = {}", name(e.kind), show(e.window), e.count); }

void part1() {
    print("PART 1. Event time, watermarks, allowed lateness and the side output");
    print("  tumbling 10 s windows, watermark W = max(event time) - 3 s, allowed lateness 5 s");
    print("  a window [s,e) fires when W >= e; its state is purged when W >= e + 5 s\n");
    WindowOperator op(TumblingWindows(WINDOW_S * 1000), 3000, 5000);
    std::vector<Event> counted;
    for (std::size_t i = 0; i < SCRIPT.size(); ++i) {
        const auto& [event_time, arrival, note] = SCRIPT[i];
        const Event ev{static_cast<i64>(i), "clicks", 1, event_time, arrival};
        const std::size_t n_emits = op.emits.size(), n_dropped = op.side_output.size();
        op.process(ev);
        const bool dropped = op.side_output.size() > n_dropped;
        if (!dropped) counted.push_back(ev);
        print("  step {:2d}: arrives at {:4.1f} s, happened at {:4.1f} s (delay {:.1f} s)  {}", i + 1, seconds(arrival),
              seconds(event_time), seconds(arrival - event_time), note);
        draw(op, counted, ev);
        for (std::size_t k = n_emits; k < op.emits.size(); ++k) show_emit(op.emits[k]);
        if (dropped)
            print("    SIDE OUTPUT      event at {:.1f} s: every window it belongs to is gone", seconds(event_time));
        print();
        pause("  [Enter] ");
    }
    const std::size_t n_emits = op.emits.size();
    op.finish(SCRIPT.back().arrival);
    print("  end of input: the watermark jumps to +infinity and the last window fires");
    for (std::size_t k = n_emits; k < op.emits.size(); ++k) show_emit(op.emits[k]);
    print("\n  The changelog, as a sink sees it (accumulating mode):");
    for (const Emit& e : op.emits)
        print("    t={:5.1f} s  {:8s} [{:2d},{:2d}) = {}", seconds(e.at), name(e.kind), e.window.start / 1000,
              e.window.end / 1000, e.count);
    std::vector<double> side_output;
    for (const Event& e : op.side_output) side_output.push_back(seconds(e.event_time));
    print("  side output: {} s", side_output);
    pause("  [Enter] ");
}

void part2() {
    print("\nPART 2. Checkpoint barriers: align, snapshot, commit, crash, restore, replay");
    print("  log: 2 partitions x 6 records -> 1 counting operator -> transactional sink;");
    print("  a checkpoint every 4 records; the job crashes at scheduler step 30\n");
    const Log log = {{{"a", 1}, {"b", 1}, {"a", 1}, {"a", 1}, {"b", 1}, {"a", 1}},
                     {{"b", 1}, {"b", 1}, {"a", 1}, {"b", 1}, {"a", 1}, {"b", 1}}};
    const auto show_step = [](const std::string& line) {
        print("    {}", line);
        if (contains(line, "COMPLETE") || contains(line, "CRASH") || contains(line, "restore")) pause("  [Enter] ");
    };
    const PipelineResult result =
        run_pipeline(log, {.n_ops = 1, .interval = 4, .seed = 5, .crash_at = {30}, .capacity = 2, .trace = show_step});
    std::vector<std::pair<std::string, i64>> rows;
    for (const Output& row : result.committed) rows.emplace_back(row.key, row.count);
    std::sort(rows.begin(), rows.end());
    const auto n_a = std::count_if(rows.begin(), rows.end(), [](const auto& row) { return row.first == "a"; });
    print("\n  committed rows: {}", rows);
    print(
        "  each key counted 1..n exactly once: a=1..{}, b=1..{}; {} log records were read twice, yet no row is "
        "duplicated",
        n_a, static_cast<i64>(rows.size()) - n_a, result.replayed);
}

int main(int argc, char** argv) {
    Args args(argc, argv, "Event-time windows and checkpoint barriers, step by step.");
    if (args.flag("--no-pause", "do not wait for Enter between steps")) no_pause();
    args.done();
    part1();
    part2();
}
