#pragma once
/// @file
/// Stream processing from scratch: event time, windows, watermarks, allowed lateness, triggers,
/// side outputs, retractions, stream-stream and stream-table joins, and backpressure.
///
/// The key idea (the Dataflow model, Akidau et al., VLDB 2015): a streaming result is a function
/// of *when events happened* (event time), not of when they reached you (processing time). Events
/// arrive out of order, so the operator needs a **watermark** W: a heuristic promise that no more
/// events with event time < W will arrive. A window [start, end) fires its "on-time" result when
/// W >= end. Events that still arrive for a fired window are *late*: within the **allowed
/// lateness** they update the result (a "late" firing that refines it); after that the window's
/// state is gone and they go to a **side output**. Every choice trades completeness for latency.
///
/// All times are integer milliseconds, so every comparison is exact.
///
/// This file builds:
///   - Event, make_stream()                 out-of-order streams with a controllable delay tail
///   - TumblingWindows, SlidingWindows, SessionWindows   window assigners
///   - WindowOperator                       the stateful operator: per-key window state, bounded-
///                                          out-of-orderness watermark, on-time / late / early
///                                          firings, session merging with retractions, side output
///   - batch_windows, predict_late, processing_time_windows   references and the wrong way
///   - interval_join, temporal_join         joins whose state is bounded by the watermark
///   - simulate_backpressure                a bounded buffer that pushes slowness back to the log
///
/// stream.cpp runs all of it: ./run stream_processing/stream

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/random.hpp"

namespace stream_processing {

using namespace lab;

/// Before the first and after the last possible time. They leave room in 64 bits, so adding a delay
/// to them cannot overflow.
inline constexpr i64 NEG_INF = -(i64{1} << 60), POS_INF = i64{1} << 60;

// ---------------------------------------------------------------- events

struct Event {
    i64 id;
    std::string key;
    i64 value;
    i64 event_time;  ///< when it happened (the device's clock)
    i64 arrival;     ///< when the operator sees it (processing time)
    bool operator==(const Event&) const = default;
};
inline bool arrives_first(const Event& a, const Event& b) {
    return std::pair(a.arrival, a.id) < std::pair(b.arrival, b.id);
}

struct StreamOptions {
    int n = 3000;
    std::vector<std::string> keys = {"ads", "news", "shop"};
    double mean_gap_ms = 20;                          ///< between two events
    double base_delay_ms = 50, mean_jitter_ms = 200;  ///< of the network and the queues
    // A few events come from a phone that was offline for a while: the stragglers.
    double straggler_p = 0.02, straggler_min_ms = 2000, straggler_max_ms = 15000;
    std::optional<double> max_delay_ms = {};
    i64 seed = 0;
};
/// Events created by a Poisson process (exponential gaps) and delivered after a delay: base +
/// exponential jitter, plus a few stragglers. Returned in *arrival* order, which is what an
/// operator sees.
inline std::vector<Event> make_stream(const StreamOptions& o = {}) {
    Random rng(o.seed);
    std::vector<Event> events;
    double t = 0;
    for (int i = 0; i < o.n; ++i) {
        t += rng.expovariate(1.0 / o.mean_gap_ms);
        double delay = o.base_delay_ms + rng.expovariate(1.0 / o.mean_jitter_ms);
        if (rng.random() < o.straggler_p) delay += rng.uniform(o.straggler_min_ms, o.straggler_max_ms);
        if (o.max_delay_ms) delay = std::min(delay, *o.max_delay_ms);
        const std::string key = rng.choice(o.keys);
        const i64 value = rng.randint(1, 9), event_time = static_cast<i64>(t);
        events.push_back({i, key, value, event_time, event_time + static_cast<i64>(delay)});
    }
    std::sort(events.begin(), events.end(), arrives_first);
    return events;
}

/// How many events arrive after an event with a newer timestamp.
inline i64 count_out_of_order(const std::vector<Event>& events) {
    i64 n = 0, newest = NEG_INF;
    for (const Event& e : events) {
        n += e.event_time < newest;
        newest = std::max(newest, e.event_time);
    }
    return n;
}

// ---------------------------------------------------------------- window assigners

/// The event times [start, end).
struct Window {
    i64 start, end;
    auto operator<=>(const Window&) const = default;
};

/// Which windows does an event belong to? Make one with the three types below.
struct Windows {
    i64 size = 0, slide = 0;  ///< tumbling and sliding windows
    i64 gap = 0;              ///< session windows

    /// Session windows of one key merge when they overlap; the others never do.
    bool merging() const { return gap > 0; }
    std::vector<Window> assign(i64 t) const {
        if (merging()) return {{t, t + gap}};
        std::vector<Window> out;
        for (i64 start = t - floormod(t, slide); start > t - size; start -= slide) out.push_back({start, start + size});
        return {out.rbegin(), out.rend()};  // earliest first
    }
};
/// Fixed, non-overlapping windows: [0, size), [size, 2 size), ... (sliding with slide = size).
struct TumblingWindows : Windows {
    explicit TumblingWindows(i64 size) : Windows{size, size, 0} {}
};
/// Hopping windows of length `size` starting every `slide`: each event is in size/slide windows.
struct SlidingWindows : Windows {
    SlidingWindows(i64 size, i64 slide) : Windows{size, slide, 0} {}
};
/// Activity sessions: each event opens a proto-window [t, t + gap); overlapping windows of the same
/// key merge, so a session ends `gap` after its last event.
struct SessionWindows : Windows {
    explicit SessionWindows(i64 gap) : Windows{0, 0, gap} {}
};

// ---------------------------------------------------------------- the windowed operator

/// The accumulator of one window.
struct Acc {
    i64 count = 0, sum = 0;
    bool operator==(const Acc&) const = default;
};
using KeyedWindow = std::pair<std::string, Window>;
/// What a sink's table holds: the current result of every (key, window).
using View = std::map<KeyedWindow, Acc>;

enum class Firing { Early, OnTime, Late, Retract };
inline std::string name(Firing f) {
    static const std::vector<std::string> names = {"early", "on_time", "late", "retract"};
    return names[static_cast<std::size_t>(f)];
}

struct Emit {
    Firing kind;
    std::string key;
    Window window;
    i64 count, sum;
    i64 at;  ///< processing time of the emission
};

/// Keyed, event-time windowed count and sum with a bounded-out-of-orderness watermark
/// W = (max event time seen) - max_delay, like Flink's WatermarkStrategy.forBoundedOutOfOrderness.
/// Results are a changelog of Emit records (accumulating mode: each firing carries the full value
/// so far).
class WindowOperator {
  public:
    WindowOperator(const Windows& windows, i64 max_delay_ms, i64 allowed_lateness_ms = 0,
                   std::optional<i64> early_every_ms = {})
        : windows(windows), max_delay(max_delay_ms), lateness(allowed_lateness_ms), early_every(early_every_ms) {}

    void process(const Event& ev) {
        std::vector<Window> targets = windows.merging() ? _merge_session(ev) : windows.assign(ev.event_time);
        std::erase_if(targets, [&](const Window& w) { return !live(w); });
        if (targets.empty()) side_output.push_back(ev);  // too late: every window it belongs to is gone
        for (const Window& w : targets) {
            Acc& acc = state[ev.key][w];
            acc.count += 1;
            acc.sum += ev.value;
            if (w.end <= watermark) {  // window already complete: late firing
                fired.insert({ev.key, w});
                emit(Firing::Late, ev.key, w, ev.arrival);
            } else if (early_every && ev.arrival - last_emission(ev.key, w) >= *early_every) {
                emit(Firing::Early, ev.key, w, ev.arrival);
            }
        }
        std::size_t open = 0;
        for (const auto& [key, of_key] : state) open += of_key.size();
        peak_windows = std::max(peak_windows, open);
        advance_watermark(ev.event_time - max_delay, ev.arrival);
    }

    /// Move the watermark to `wm` (ignored unless it increases) at processing time `now`. Fires
    /// every window with end <= wm exactly once as OnTime (keys and windows in sorted order), then
    /// deletes the windows with end + allowed lateness <= wm, also from `fired`: state stays bounded,
    /// and later events for them go to the side output.
    /// Graded by streaming_check.cpp section 2 against the batch answer (README sections 9-10).
    void advance_watermark(i64 wm, i64 now) {
        if (wm <= watermark) return;
        watermark = wm;
        for (auto& [key, open] : state) {
            for (const auto& [w, acc] : open)
                if (w.end <= watermark && fired.insert({key, w}).second) emit(Firing::OnTime, key, w, now);
            for (auto it = open.begin(); it != open.end();) {
                if (live(it->first)) {
                    ++it;
                } else {  // no event can update it now
                    fired.erase({key, it->first});
                    it = open.erase(it);
                }
            }
        }
    }

    /// End of a bounded stream: the watermark jumps to +infinity and everything fires.
    void finish(i64 now) {
        closed_watermark = watermark;
        advance_watermark(POS_INF, now);
    }

    // The configuration.
    Windows windows;
    i64 max_delay, lateness;
    std::optional<i64> early_every;
    // The state. std::map keeps keys and windows sorted, so firings come out in a fixed order.
    i64 watermark = NEG_INF;
    std::map<std::string, std::map<Window, Acc>> state;
    std::set<KeyedWindow> fired;
    std::map<KeyedWindow, i64> last_emit;
    // The results.
    std::vector<Emit> emits;
    std::vector<Event> side_output;
    std::size_t peak_windows = 0;
    i64 closed_watermark = NEG_INF;  ///< last real watermark before the end-of-stream flush

  private:
    bool live(const Window& w) const { return w.end + lateness > watermark; }

    void emit(Firing kind, const std::string& key, const Window& w, i64 now) {
        const Acc& acc = state[key][w];
        emits.push_back({kind, key, w, acc.count, acc.sum, now});
        last_emit[{key, w}] = now;
    }
    i64 last_emission(const std::string& key, const Window& w) const {
        const auto it = last_emit.find({key, w});
        return it == last_emit.end() ? NEG_INF : it->second;
    }

    /// Add the event's proto-window [t, t + gap) to the sessions of its key: merge it with every
    /// session it overlaps into one window that holds their counts and sums (the event itself is
    /// added by process()). Returns that window, or nothing if it is already past its lateness
    /// horizon: then the event is dropped and the sessions stay as they are. A merged session that
    /// had already fired is wrong now, so it is retracted (a Retract record with zeros), unless the
    /// merged window is exactly the old one.
    /// Graded by streaming_check.cpp section 2 against batch sessionization (README section 8).
    std::vector<Window> _merge_session(const Event& ev) {
        std::map<Window, Acc>& sessions = state[ev.key];
        const Window proto{ev.event_time, ev.event_time + windows.gap};
        std::vector<Window> overlapping;
        Window merged = proto;
        for (const auto& [w, acc] : sessions)
            if (proto.start < w.end && w.start < proto.end) {
                overlapping.push_back(w);
                merged = {std::min(merged.start, w.start), std::max(merged.end, w.end)};
            }
        if (!live(merged)) return {};
        Acc total;
        for (const Window& w : overlapping) {
            total.count += sessions[w].count;
            total.sum += sessions[w].sum;
            sessions.erase(w);
            if (fired.erase({ev.key, w}) && w != merged)
                emits.push_back({Firing::Retract, ev.key, w, 0, 0, ev.arrival});
        }
        sessions[merged] = total;
        return {merged};
    }
};

inline WindowOperator run_operator(const std::vector<Event>& events, const Windows& windows, i64 max_delay_ms,
                                   i64 allowed_lateness_ms = 0, std::optional<i64> early_every_ms = {}) {
    WindowOperator op(windows, max_delay_ms, allowed_lateness_ms, early_every_ms);
    for (const Event& ev : events) op.process(ev);
    op.finish(events.empty() ? 0 : events.back().arrival);
    return op;
}

/// Apply a changelog to a table (what a sink like an upserting key-value store does).
inline View materialize(const std::vector<Emit>& emits) {
    View view;
    for (const Emit& e : emits) {
        if (e.kind == Firing::Retract) view.erase({e.key, e.window});
        else view[{e.key, e.window}] = {e.count, e.sum};
    }
    return view;
}

// ---------------------------------------------------------------- references

/// The batch answer: all events known, sorted, grouped. Sessions are cut where the gap between
/// consecutive events of a key is >= gap. `time` is the clock to group by.
inline View batch_windows(const std::vector<Event>& events, const Windows& windows,
                          i64 Event::* time = &Event::event_time) {
    View out;
    const auto add = [&](const Event& e, const Window& w) {
        Acc& acc = out[{e.key, w}];
        acc.count += 1;
        acc.sum += e.value;
    };
    if (!windows.merging()) {
        for (const Event& e : events)
            for (const Window& w : windows.assign(e.*time)) add(e, w);
        return out;
    }
    std::map<std::string, std::vector<Event>> by_key;
    for (const Event& e : events) by_key[e.key].push_back(e);
    for (auto& [key, evs] : by_key) {
        std::stable_sort(evs.begin(), evs.end(), [&](const Event& a, const Event& b) { return a.*time < b.*time; });
        for (std::size_t first = 0; first < evs.size();) {
            std::size_t last = first;
            while (last + 1 < evs.size() && evs[last + 1].*time - evs[last].*time < windows.gap) ++last;
            const Window session{evs[first].*time, evs[last].*time + windows.gap};
            for (; first <= last; ++first) add(evs[first], session);
        }
    }
    return out;
}

struct LateSpec {
    std::vector<i64> dropped;  ///< ids of the events that must go to the side output
    View view;                 ///< the final results
};
/// Brute-force spec of lateness for non-merging windows: walk the arrivals, keep the watermark, and
/// decide per (event, window) pair whether the window was still alive.
inline LateSpec predict_late(const std::vector<Event>& events, const Windows& windows, i64 max_delay_ms,
                             i64 allowed_lateness_ms) {
    LateSpec spec;
    i64 wm = NEG_INF;
    for (const Event& e : events) {
        bool kept = false;
        for (const Window& w : windows.assign(e.event_time))
            if (w.end + allowed_lateness_ms > wm) {
                Acc& acc = spec.view[{e.key, w}];
                acc.count += 1;
                acc.sum += e.value;
                kept = true;
            }
        if (!kept) spec.dropped.push_back(e.id);
        wm = std::max(wm, e.event_time - max_delay_ms);
    }
    return spec;
}

/// The tempting shortcut: bucket by arrival time. Simple, no watermark, no lateness, and wrong
/// whenever delay varies (a backlog replay puts an hour of events in one window).
inline View processing_time_windows(const std::vector<Event>& events, const Windows& windows) {
    return batch_windows(events, windows, &Event::arrival);
}
/// Windows of `truth` that are missing from `view` or have another result there.
inline i64 count_wrong(const View& view, const View& truth) {
    i64 bad = 0;
    for (const auto& [k, acc] : truth) {
        const auto it = view.find(k);
        bad += it == view.end() || it->second != acc;
    }
    return bad;
}

struct OnTime {
    double completeness;  ///< share of the events that their window's on-time firing counted
    double latency_ms;    ///< mean of (processing time of that firing - window end)
};
/// Over the windows closed by a real watermark, not by the end-of-stream flush.
inline OnTime on_time_completeness(const WindowOperator& op, const View& truth) {
    std::map<KeyedWindow, Emit> first;
    double latency = 0;
    for (const Emit& e : op.emits)
        if (e.kind == Firing::OnTime && e.window.end <= op.closed_watermark &&
            first.insert({{e.key, e.window}, e}).second)
            latency += static_cast<double>(e.at - e.window.end);
    i64 counted = 0, total = 0;
    for (const auto& [k, acc] : truth) {
        if (const auto it = first.find(k); it != first.end()) counted += it->second.count;
        if (k.second.end <= op.closed_watermark) total += acc.count;
    }
    return {static_cast<double>(counted) / static_cast<double>(total),
            latency / static_cast<double>(std::max<std::size_t>(1, first.size()))};
}

// ---------------------------------------------------------------- joins

/// Two inputs as one sequence in arrival order. `side` is 0 for the left input, 1 for the right.
struct Arrival {
    int side;
    Event event;
};
inline std::vector<Arrival> merge_inputs(const std::vector<Event>& left, const std::vector<Event>& right) {
    std::vector<Arrival> all;
    for (const Event& e : left) all.push_back({0, e});
    for (const Event& e : right) all.push_back({1, e});
    std::sort(all.begin(), all.end(), [](const Arrival& a, const Arrival& b) {
        return std::tuple(a.event.arrival, a.side, a.event.id) < std::tuple(b.event.arrival, b.side, b.event.id);
    });
    return all;
}

struct IntervalJoin {
    std::vector<std::pair<i64, i64>> pairs;  ///< (left id, right id)
    std::size_t peak_buffered = 0;
};
/// Stream-stream join: pair l and r with the same key and
/// l.event_time + lower <= r.event_time <= l.event_time + upper (e.g. a click within 10 min after
/// an impression). Each side buffers its events; the operator's watermark is the MIN of the two
/// input watermarks, and a buffered event is dropped once no future event of the other side could
/// match it.
inline IntervalJoin interval_join(const std::vector<Event>& left, const std::vector<Event>& right, i64 lower, i64 upper,
                                  i64 max_delay_ms) {
    IntervalJoin join;
    std::array<std::map<std::string, std::vector<Event>>, 2> buffer;
    std::array<i64, 2> max_seen = {NEG_INF, NEG_INF};
    for (const auto& [side, e] : merge_inputs(left, right)) {
        for (const Event& other : buffer[1 - side][e.key]) {
            const Event &l = side == 0 ? e : other, &r = side == 0 ? other : e;
            if (l.event_time + lower <= r.event_time && r.event_time <= l.event_time + upper)
                join.pairs.emplace_back(l.id, r.id);
        }
        buffer[side][e.key].push_back(e);
        max_seen[side] = std::max(max_seen[side], e.event_time);
        const i64 wm = std::min(max_seen[0], max_seen[1]) - max_delay_ms;
        // A left l can still match a future right r (its time is >= wm) while l.t + upper >= wm.
        for (auto& [key, ls] : buffer[0]) std::erase_if(ls, [&](const Event& l) { return l.event_time + upper < wm; });
        // A right r can still match a future left l (its time is >= wm) while r.t - lower >= wm.
        for (auto& [key, rs] : buffer[1]) std::erase_if(rs, [&](const Event& r) { return r.event_time - lower < wm; });
        std::size_t buffered = 0;
        for (const auto& input : buffer)
            for (const auto& [key, events] : input) buffered += events.size();
        join.peak_buffered = std::max(join.peak_buffered, buffered);
    }
    return join;
}

inline std::vector<std::pair<i64, i64>> brute_interval_join(const std::vector<Event>& left,
                                                            const std::vector<Event>& right, i64 lower, i64 upper) {
    std::vector<std::pair<i64, i64>> out;
    for (const Event& l : left)
        for (const Event& r : right)
            if (l.key == r.key && l.event_time + lower <= r.event_time && r.event_time <= l.event_time + upper)
                out.emplace_back(l.id, r.id);
    return out;
}

/// One version of a table row: valid from `time` until the next version of the same key.
struct Version {
    i64 time, id, value;
    auto operator<=>(const Version&) const = default;
};
struct TemporalJoin {
    std::map<i64, i64> value_of;  ///< order id -> the table value it was joined with (0 = none)
    std::size_t peak_versions = 0;
};
/// Stream-table ("as of") join: enrich each order with the table value (e.g. an exchange rate, a
/// price) that was valid at the order's EVENT time. Orders wait in a buffer until the combined
/// watermark passes their time, so every update with time <= order time has arrived. Old table
/// versions are deleted below the watermark.
inline TemporalJoin temporal_join(const std::vector<Event>& orders, const std::vector<Event>& updates,
                                  i64 max_delay_ms) {
    TemporalJoin join;
    std::map<std::string, std::vector<Version>> versions;  // per key, oldest first
    const auto later = [](const Event& a, const Event& b) {
        return std::pair(a.event_time, a.id) > std::pair(b.event_time, b.id);
    };
    std::priority_queue<Event, std::vector<Event>, decltype(later)> waiting(later);  // earliest order on top
    std::array<i64, 2> max_seen = {NEG_INF, NEG_INF};

    const auto lookup = [&](const Event& order) {  // binary search: the last version with time <= order time
        const std::vector<Version>& vs = versions[order.key];
        const auto it = std::upper_bound(vs.begin(), vs.end(), Version{order.event_time, POS_INF, 0});
        join.value_of[order.id] = it == vs.begin() ? 0 : std::prev(it)->value;
    };
    for (const auto& [side, e] : merge_inputs(orders, updates)) {
        if (side == 0) {
            waiting.push(e);
        } else {
            std::vector<Version>& vs = versions[e.key];
            const Version v{e.event_time, e.id, e.value};
            vs.insert(std::upper_bound(vs.begin(), vs.end(), v), v);
        }
        max_seen[side] = std::max(max_seen[side], e.event_time);
        const i64 wm = std::min(max_seen[0], max_seen[1]) - max_delay_ms;
        for (; !waiting.empty() && waiting.top().event_time < wm; waiting.pop()) lookup(waiting.top());
        std::size_t kept = 0;
        for (auto& [key, vs] : versions) {  // keep the newest version below wm, drop the older ones
            const auto it = std::lower_bound(vs.begin(), vs.end(), Version{wm, -1, 0});
            if (it != vs.begin()) vs.erase(vs.begin(), std::prev(it));
            kept += vs.size();
        }
        join.peak_versions = std::max(join.peak_versions, kept);
    }
    for (; !waiting.empty(); waiting.pop()) lookup(waiting.top());
    return join;
}

inline std::map<i64, i64> brute_temporal_join(const std::vector<Event>& orders, const std::vector<Event>& updates) {
    std::map<i64, i64> out;
    for (const Event& o : orders) {
        Version newest{NEG_INF, 0, 0};
        for (const Event& u : updates)
            if (u.key == o.key && u.event_time <= o.event_time)
                newest = std::max(newest, {u.event_time, u.id, u.value});
        out[o.id] = newest.value;
    }
    return out;
}

/// The wrong way: look up the table's *current* value when the order arrives.
inline std::map<i64, i64> lookup_join_now(const std::vector<Event>& orders, const std::vector<Event>& updates) {
    std::map<i64, i64> out;
    std::map<std::string, i64> current;
    for (const auto& [side, e] : merge_inputs(orders, updates)) {
        if (side == 1) current[e.key] = e.value;
        else out[e.id] = current[e.key];
    }
    return out;
}

/// A slowly changing table (exchange rates) as a stream of updates.
inline std::vector<Event> make_rate_updates(int n = 150, double mean_gap_ms = 400, i64 max_delay_ms = 800,
                                            i64 seed = 7) {
    const std::vector<std::string> keys = {"ads", "news", "shop"};
    Random rng(seed);
    std::vector<Event> out;
    double t = 0;
    for (int i = 0; i < n; ++i) {
        t += rng.expovariate(1.0 / mean_gap_ms);
        const std::string key = rng.choice(keys);
        const i64 rate = rng.randint(90, 110), event_time = static_cast<i64>(t);
        out.push_back({100000 + i, key, rate, event_time, event_time + rng.randint(0, max_delay_ms)});
    }
    std::sort(out.begin(), out.end(), arrives_first);
    return out;
}

// ---------------------------------------------------------------- backpressure

struct Backpressure {
    std::vector<double> t;   ///< seconds
    std::vector<i64> queue;  ///< events waiting in the operator's memory
    std::vector<i64> lag;    ///< events waiting in the durable log
    i64 processed = 0;
    i64 peak_queue() const { return *std::max_element(queue.begin(), queue.end()); }
    i64 peak_lag() const { return *std::max_element(lag.begin(), lag.end()); }
};
/// A source reads a durable log and pushes to a slower operator through a buffer: 800 events/s
/// arrive, 1,500 during a burst from second 10 to 30, and the operator serves 1,000.
/// Without a cap the source reads as fast as data arrives and the in-memory queue absorbs the
/// overload (until the process runs out of memory). With a cap (credit-based flow control, as in
/// Flink's network stack) the source stops reading when the buffer is full: the backlog stays in
/// the log as consumer lag, where it is durable and visible.
inline Backpressure simulate_backpressure(std::optional<i64> buffer_cap, int seconds = 60) {
    const i64 base_rate = 800, burst_rate = 1500, service_rate = 1000, step_ms = 100;
    Backpressure r;
    i64 log_lag = 0, queue = 0;
    for (i64 i = 0; i < seconds * 1000 / step_ms; ++i) {
        const double t = static_cast<double>(i * step_ms) / 1000;
        const i64 rate = 10 <= t && t < 30 ? burst_rate : base_rate;
        log_lag += rate * step_ms / 1000;
        const i64 read = buffer_cap ? std::min(log_lag, *buffer_cap - queue) : log_lag;
        log_lag -= read;
        queue += read;
        const i64 served = std::min(queue, service_rate * step_ms / 1000);
        queue -= served;
        r.processed += served;
        r.t.push_back(t);
        r.queue.push_back(queue);
        r.lag.push_back(log_lag);
    }
    return r;
}

}  // namespace stream_processing
