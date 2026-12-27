/// Step-by-step terminal walkthrough of rate limiting, request by request.
///
///   Step 1  a token bucket (5 tokens, refills 5/s) absorbs a burst, runs dry, then refills
///   Step 2  GCRA on the same trace: one timestamp (TAT) instead of (tokens, last) - same decisions
///   Step 3  the window-boundary attack: fixed window vs sliding window counter vs sliding log, with
///           the counter's weighted estimate prev * (1 - f) + curr shown for every request
///
/// The key idea: watch the state each algorithm keeps and the exact arithmetic of every decision.
///
///     ./run reliability/limiter_visual             (press Enter between steps)
///     ./run reliability/limiter_visual --no-pause
#include "common/args.hpp"
#include "common/term.hpp"
#include "common/text.hpp"
#include "reliability/rate_limiters.hpp"

using namespace reliability;

const std::vector<double> BURST_TRACE = {0.00, 0.01, 0.02, 0.03, 0.04, 0.05, 0.06, 0.07, 0.30,
                                         0.45, 0.50, 1.20, 1.21, 1.22, 1.23, 1.24, 1.25};

std::string verdict(bool allowed) { return allowed ? "ALLOW" : "reject"; }
std::string token_bar(double tokens, double burst, int width = 10) {
    const i64 filled = round_even(width * tokens / burst);
    return "[" + repeat("#", filled) + repeat(".", width - filled) + "]";
}
void box(const std::string& title) {
    const std::string line = repeat("─", static_cast<i64>(utf8_len(title)) + 2);
    print("\n┌{}┐\n│ {} │\n└{}┘", line, title, line);
}

void step_token_bucket() {
    box("Step 1. Token bucket: rate 5 tokens/s, burst 5");
    print("  tokens(t) = min(burst, tokens + (t - last) * rate); allow if tokens >= 1, then -1\n");
    TokenBucket<> bucket(5, 5);
    print("  {:>6}  {:>7}  {:<22}{:<10}tokens after", "t (s)", "refill", "tokens before", "decision");
    for (const double t : BURST_TRACE) {
        const double left = bucket.tokens;
        const double before = bucket.last ? std::min(bucket.burst, left + (t - *bucket.last) * bucket.rate) : left;
        const bool ok = bucket.allow(t);
        print("  {:>6.2f}  {:>+7.2f}  {} {:>5.2f}     {:<10}{:.2f}", t, before - left, token_bar(before, bucket.burst),
              before, verdict(ok), bucket.tokens);
    }
    print("\n  The first 5 requests drain the bucket; the 6th..8th arrive 10 ms apart and only");
    print("  0.05 tokens drip in between, so they are rejected. 0.70 s of quiet refills 3.5");
    print("  tokens - but never more than 5: the burst size caps how much quiet time you bank.");
    pause("  [Enter] ");
}

void step_gcra() {
    box("Step 2. GCRA: the same policy with one stored number");
    print("  interval T = 1/rate = 0.2 s, limit = burst * T = 1.0 s");
    print("  new_tat = max(tat, t) + T; allow if new_tat - t <= limit, then tat = new_tat\n");
    GCRA<> gcra(5, 5);
    TokenBucket<> bucket(5, 5);
    print("  {:>6}  {:>10}  {:>11}  {:<9}{:<13}", "t (s)", "tat before", "new_tat - t", "decision", "token bucket");
    for (const double t : BURST_TRACE) {
        const std::string before = gcra.tat ? f("{:.2f}", *gcra.tat) : "-";
        const double ahead = std::max(gcra.tat.value_or(t), t) + gcra.interval - t;
        const bool ok = gcra.allow(t);
        print("  {:>6.2f}  {:>10}  {:>11.2f}  {:<9}{}", t, before, ahead, verdict(ok),
              ok == bucket.allow(t) ? "same" : "DIFFERENT");
    }
    print("\n  tat - t = how far in the future the bucket will be full again = (burst - tokens)*T.");
    print("  One timestamp per key is why GCRA is the favourite of Redis-based limiters: a single");
    print("  GET + compare + SET (atomic in a Lua script), 8 bytes of state.");
    pause("  [Enter] ");
}

void step_windows() {
    box("Step 3. Window boundary attack: limit 5 per 1-s window");
    FixedWindow fixed(5, 1.0);
    SlidingWindowCounter counter(5, 1.0);
    SlidingLog log(5, 1.0);
    print("  sliding counter estimate = prev * (1 - f) + curr, f = fraction of window elapsed\n");
    print("  {:>6}  {:<14}{:>5}{:>5}{:>6}{:>9}  {:<16}{:<20}", "t (s)", "fixed window", "prev", "curr", "f", "estimate",
          "sliding counter", "sliding log (exact)");
    int by_fixed = 0, by_counter = 0, by_log = 0;
    for (const double t : {0.95, 0.96, 0.97, 0.98, 0.99, 1.00, 1.01, 1.02, 1.03, 1.04, 1.50, 1.80, 1.95, 2.10}) {
        const bool a = fixed.allow(t);
        const double estimate = counter.estimate(t);
        const int prev = counter.prev, curr = counter.curr;
        const bool b = counter.allow(t), c = log.allow(t);
        by_fixed += a, by_counter += b, by_log += c;
        print("  {:>6.2f}  {:<14}{:>5}{:>5}{:>6.2f}{:>9.2f}  {:<16}{:<20}", t, verdict(a), prev, curr,
              t - std::floor(t), estimate, verdict(b), verdict(c));
    }
    print("\n  admitted: fixed window {}, sliding counter {}, sliding log {}", by_fixed, by_counter, by_log);
    print("  The fixed window let 10 requests through in 90 ms (2x the limit) because its counter");
    print("  reset at t=1.00. The sliding counter remembers the previous window, weighted by how");
    print("  much of it still overlaps the last second, and blocks the second half of the burst.");
    print("  But look at t=1.50 and t=1.80: the counter assumes the 5 earlier requests were spread");
    print("  evenly over [0, 1), while they all sat in [0.95, 1.00), still inside the last second.");
    print("  It admits 2 requests the exact sliding log rejects: 7 in (0.80, 1.80], not 5.");
    print("  Cost of exactness: the log stores every timestamp; the counter stores two integers.");
    pause("  [Enter] ");
}

int main(int argc, char** argv) {
    Args args(argc, argv, "Rate limiting, request by request, in three steps.");
    if (args.flag("--no-pause", "do not wait for Enter between the steps")) no_pause();
    args.done();
    step_token_bucket();
    step_gcra();
    step_windows();
    print("\nDone. Next: ./run reliability/reliability_check");
}
