/// Draw every figure of api_design/README.md (saved to api_design/images/) from the module's own
/// simulations. Every run draws the same pictures.
///
///     pagination_cost        rows read per page vs depth: offset vs keyset (measured)
///     pagination_anomalies   duplicates and skips per traversal vs mutation rate
///     idempotency_retries    charges per payment vs network loss: no key / key / crashes
///     retry_schedule         webhook retry schedule and delivery delay after an outage
///     webhook_storm          10,000 synchronized retries with and without jitter
///     timing_attack          early-exit vs constant-time signature compare
///     etag_contention        lost updates (blind PUT) and retries (If-Match) vs clients
///     schema_compat          writer x reader compatibility: TLV vs positional encoding
///     graphql_n1             SQL queries per GraphQL request: naive vs DataLoader
///
///     ./run api_design/make_figures
#include "api_design/etag.hpp"
#include "api_design/graphql_n1.hpp"
#include "api_design/idempotency.hpp"
#include "api_design/pagination.hpp"
#include "api_design/schema_evolution.hpp"
#include "api_design/webhooks.hpp"
#include "common/plot.hpp"

using namespace api_design;
using namespace lab::plot;

const std::string BLUE = "#1f77b4", ORANGE = "#e8710a", GREEN = "#2a9134", RED = "#d62728", PURPLE = "#7b52ab",
                  PINK = "#d45fa8", GREY = "#777777";

void save(Figure& fig, const std::string& file) { fig.save("api_design/images/" + file + ".svg"); }

/// Tick labels without powers of ten: 0.1, 1, 1,000, 1M.
std::string plain(double v) {
    if (v >= 1e9) return f("{:g}B", v / 1e9);
    if (v >= 1e6) return f("{:g}M", v / 1e6);
    return v >= 1 ? f("{:,.0f}", v) : f("{:g}", v);
}
/// "40%" for 40. (Adding 0 turns -0 into 0.)
std::string percent(double v) { return f("{:.0f}%", v + 0.0); }

/// fn at every x: the heights of a curve.
template <class F> Vec at_each(const Vec& xs, F fn) {
    Vec ys;
    for (const double x : xs) ys.push_back(fn(x));
    return ys;
}
/// first, first + 1, ...: n numbers.
Vec count_from(double first, std::size_t n) {
    Vec v(n);
    std::iota(v.begin(), v.end(), first);
    return v;
}
Vec rounded(const Vec& v, int decimals) {
    return at_each(v, [&](double x) { return round_to(x, decimals); });
}

// ---------------------------------------------------------------- 1. the cost of a page

void pagination_cost() {
    Figure fig(13, 5);
    const auto panels = fig.subplots(1, 2);
    Axes &left = *panels[0], &right = *panels[1];

    const std::vector<i64> depths = {1, 10, 30, 100, 300, 1'000, 3'000, 10'000, 30'000, 100'000, 300'000, 999'000};
    const PageCost cost = rows_read_at_depth(1'000'000, 20, depths);
    left.plot(depths, cost.offset, "o-", color(RED), lw(2), label("LIMIT 20 OFFSET d: reads d + 20 rows"));
    left.plot(depths, cost.keyset, "s-", color(GREEN), lw(2), label("WHERE (key, id) > cursor LIMIT 20: reads 20"));
    left.set_ylim(8, 5e6);
    left.set_title("ONE page of 20 at depth d (1,000,000-row table)");
    left.set_xlabel("rows before the page, d (log scale)").set_ylabel("rows read for one page (log scale)");

    const Vec exported = {1'000, 10'000, 100'000, 1'000'000};
    const Vec offset_total = at_each(exported, [](double n) {
        double rows = 0;
        for (double page = 0; page < n / 20; ++page) rows += page * 20 + 20;
        return rows;
    });
    right.plot(exported, offset_total, "o-", color(RED), lw(2), label("offset: about N² / (2 · 20) rows"));
    right.plot(exported, exported, "s-", color(GREEN), lw(2), label("keyset: N rows"));
    for (std::size_t i = 0; i < exported.size(); ++i)
        right.text(exported[i], offset_total[i], f("×{:,.0f}", offset_total[i] / exported[i]), offset(-9, 5),
                   ha("right"), va("bottom"), color(RED), bold(), fontsize(11));
    right.set_xlim(400, 2e6).set_ylim(400, 9e11);
    right.set_title("ALL pages of 20 (an export job, a crawler)");
    right.set_xlabel("rows exported, N (log scale)").set_ylabel("rows read in total (log scale)");

    for (Axes* a : panels) {
        a->set_xscale("log").set_yscale("log").xformat(plain).yformat(plain);
        a->grid().legend(loc("upper left"));
    }
    save(fig, "pagination_cost");
}

// ---------------------------------------------------------------- 2. duplicates and skips

void pagination_anomalies() {
    const Vec ks = {0, 1, 2, 3, 4, 6, 8};
    const int seeds = 6;
    Dict<std::string, Vec> per_1000;  // anomalies per 1,000 stable rows, averaged over the seeds
    for (const double k : ks) {
        const int w = static_cast<int>(k);
        const auto measure = [&](const std::string& series, Paging method, int moves) {
            double duplicates = 0, skips = 0;
            for (int seed = 0; seed < seeds; ++seed) {
                const Anomalies a = anomaly_rate(method, 1'000, 20, {.inserts = w, .deletes = w, .moves = moves}, seed);
                duplicates += 1'000.0 * static_cast<double>(a.duplicates) / static_cast<double>(a.stable) / seeds;
                skips += 1'000.0 * static_cast<double>(a.skips) / static_cast<double>(a.stable) / seeds;
            }
            per_1000[series + " dup"].push_back(duplicates);
            per_1000[series + " skip"].push_back(skips);
        };
        measure("offset", Paging::Offset, 0);
        measure("keyset", Paging::Keyset, 0);
        measure("mutable", Paging::Keyset, w);
    }

    Figure fig(11.5, 5.4);
    Axes& ax = fig.axes();
    const auto draw = [&](const char* series, const char* line, const std::string& c, const char* text) {
        const Vec& y = per_1000.at(series);
        ax.plot(ks, y, line, color(c), lw(2));
        ax.text(8.15, y.back(), text, color(c), va("center"), fontsize(10.5), no_clip());
    };
    draw("offset dup", "o-", RED, "offset: duplicates");
    draw("mutable dup", "^-", PURPLE, "keyset, MUTABLE key: duplicates");
    draw("mutable skip", "^--", PINK, "keyset, MUTABLE key: skipped");
    draw("offset skip", "o--", ORANGE, "offset: skipped");
    draw("keyset dup", "s-", GREEN, "keyset, immutable key:\nno duplicates, no skips");
    ax.set_xlim(-0.15, 8.1).set_ylim(-4, 104).set_xticks(count_from(0, 9)).grid();
    ax.set_title("One client pages through 1,000 rows while others write (mean of 6 seeds)");
    ax.set_xlabel("k = inserts AND deletes between two page fetches, page size 20 "
                  "(MUTABLE: k rows also change their sort key)");
    ax.set_ylabel("anomalies per 1,000 stable rows");
    save(fig, "pagination_anomalies");

    for (auto& [series, values] : per_1000) values = rounded(values, 1);
    print("    anomalies per 1,000 rows (k = 0,1,2,3,4,6,8): {}", per_1000);
}

// ---------------------------------------------------------------- 3. charges per payment

void idempotency_retries() {
    const Vec ps = {0.0, 0.05, 0.1, 0.15, 0.2, 0.25, 0.3, 0.4};
    struct Series {
        Vec charges, twice;  // charges per payment; % of customers charged more than once
    };
    const auto measure = [&](const ServerOptions& options) {
        Series s;
        for (const double p : ps) {
            const PaymentStats r = simulate_payments(2'000, p, static_cast<u64>(p * 1000) + 1, options);
            s.charges.push_back(r.charges_per_payment);
            s.twice.push_back(100.0 * r.double_charged / 2'000);
        }
        return s;
    };
    const Series no_key = measure({.use_keys = false});
    const Series key = measure({});
    const Series key_crashes = measure({.crash_rate = 0.05});
    const Series key_stops = measure({.propagate = false, .crash_rate = 0.05});

    Figure fig(13, 5);
    const auto panels = fig.subplots(1, 2);
    Axes &left = *panels[0], &right = *panels[1];
    const Vec fine = linspace(0, 0.4, 100).vec(), theory = at_each(fine, [](double p) { return 1 / (1 - p); });
    left.plot(fine, theory, "k:", lw(1.8), label("theory, no key: 1 / (1 − p)"));
    left.plot(ps, no_key.charges, "o-", color(RED), lw(2), label("no idempotency key"));
    left.plot(ps, key_stops.charges, "^-", color(ORANGE), lw(2), label("key, 5% crashes, key not passed downstream"));
    left.plot(ps, key.charges, "s-", color(GREEN), lw(2), label("key passed on (with 5% crashes, or without)"));
    left.plot(ps, key_crashes.charges, "s", color(GREEN));
    left.set_ylim(0.95, 1.75).set_ylabel("charges per intended payment");
    left.set_title("2,000 payments, clients retry until they get an answer");
    right.plot(ps, no_key.twice, "o-", color(RED), lw(2), label("no idempotency key"));
    right.plot(ps, key_stops.twice, "^-", color(ORANGE), lw(2), label("key, 5% crashes, key not passed downstream"));
    right.plot(ps, key_crashes.twice, "s-", color(GREEN), lw(2), label("key passed on end to end"));
    right.set_ylim(-2, 48).yformat(percent).set_ylabel("customers charged more than once");
    right.set_title("Who gets a support ticket");
    for (Axes* a : panels) {
        a->set_xlabel("p = probability that a request is lost = probability that a response is lost");
        a->grid().legend(loc("upper left"));
    }
    save(fig, "idempotency_retries");

    print("    charges/payment no key: {}", rounded(no_key.charges, 3));
    print("    charges/payment crash no prop: {}", rounded(key_stops.charges, 3));
    print("    double charged % no key: {}", rounded(no_key.twice, 1));
}

// ---------------------------------------------------------------- 4. when retries happen

/// Hours after the event of attempt 1, 2, 3, ... (the first one is at 0).
Vec attempt_hours(const std::vector<double>& delays) {
    Vec at = {0};
    for (const double d : delays) at.push_back(at.back() + d / 3600);
    return at;
}

void retry_schedule() {
    Figure fig(13, 5.2);
    const auto panels = fig.subplots(1, 2);
    Axes &left = *panels[0], &right = *panels[1];

    const Vec exact = attempt_hours(retry_delays(25)), attempt = count_from(1, exact.size());
    Random rng(0);
    left.plot({}, {}, color(ORANGE), alpha(0.5), lw(1), label("equal jitter (30 samples)"));
    for (int sample = 0; sample < 30; ++sample)
        left.plot(attempt, attempt_hours(retry_delays(25, {}, Jitter::Equal, rng)), color(ORANGE), alpha(0.35), lw(1));
    left.plot(attempt, exact, "o-", color(BLUE), ms(4.5), lw(1.6), label("no jitter: wait min(6 h, 60 s · 2$^k$)"));
    left.axhline(72, color(GREY), ls("--"), label("3 days"));
    left.annotate(f("attempt 20\nat {:.1f} h", exact[19]), {20, exact[19]}, {14.5, 84}, color(BLUE), ha("center"),
                  fontsize(10.5));
    left.set_xlim(0.5, 26.5).set_ylim(-3, 108).set_xticks(Vec{1, 5, 10, 15, 20, 25});
    left.set_xlabel("attempt number (1 = the first delivery)").set_ylabel("hours since the event");
    left.set_title("When each delivery attempt happens");

    std::set<int> minutes;  // 1 to 2,000, evenly spaced on a log scale
    for (const double u : linspace(0, std::log10(2'000), 70)) minutes.insert(static_cast<int>(std::pow(10, u)));
    const Vec outages(minutes.begin(), minutes.end());
    /// Minutes between the end of the outage and the delivery.
    const auto late = [](double outage, Jitter jitter, u64 seed) {
        return simulate_storm(1, outage * 60, 10, jitter, seed).times[0] / 60 - outage;
    };
    const Vec exact_late = at_each(outages, [&](double o) { return late(o, Jitter::None, 0); });
    const Vec jittered_late = at_each(outages, [&](double o) {
        double sum = 0;
        for (u64 seed = 0; seed < 20; ++seed) sum += late(o, Jitter::Equal, seed);
        return sum / 20;
    });
    right.plot(outages, outages, "k:", lw(1.6), label("as late as the outage was long"));
    right.plot(outages, exact_late, color(BLUE), lw(1.8), label("no jitter"));
    right.plot(outages, jittered_late, color(ORANGE), lw(1.8), label("equal jitter (mean of 20)"));
    right.set_xscale("log").set_yscale("symlog", 1).xformat(plain).set_ylim(-0.1, 9'000);  // symlog: 0 has a place
    right.set_xlabel("receiver outage, minutes (log scale)");
    right.set_ylabel("minutes from recovery to delivery (log scale)");
    right.set_title("The price of backoff: up to one interval late");
    for (Axes* a : panels) a->grid().legend(loc("upper left"));
    save(fig, "retry_schedule");
}

// ---------------------------------------------------------------- 5. the retry storm

void webhook_storm() {
    Figure fig(13, 5.2);
    const auto panels = fig.subplots(1, 2);
    Axes &left = *panels[0], &right = *panels[1];
    std::vector<std::string> summary;
    const auto draw = [&](Jitter jitter, const std::string& c) {
        const Storm r = simulate_storm(10'000, 1800, 50, jitter, 1);
        Vec per_minute(361);
        for (const auto& [second, attempts] : r.per_second)
            if (second / 60 <= 360) per_minute[second / 60] += static_cast<double>(attempts);
        left.plot(count_from(0, 361), per_minute, color(c), lw(1.4), label("jitter: " + name(jitter)));

        Vec hours, share;  // every 25th delivery is enough for a smooth curve
        for (std::size_t i = 0; i < r.times.size(); i += 25) {
            hours.push_back(r.times[i] / 3600);
            share.push_back(static_cast<double>(i + 1) / 10'000);
        }
        hours.push_back(r.times.back() / 3600);
        share.push_back(static_cast<double>(r.delivered) / 10'000);
        right.plot(hours, share, color(c), lw(2.2),
                   label(f("jitter: {} ({:,} of 10,000 delivered)", name(jitter), r.delivered)));
        summary.push_back(f("    storm {}: delivered {}, attempts {}, all at {:.0f} min", name(jitter), r.delivered,
                            r.attempts, r.all_delivered_s / 60));
    };
    draw(Jitter::None, RED);
    draw(Jitter::Equal, GREEN);
    draw(Jitter::Full, BLUE);
    left.axhline(50 * 60, color("k"), ls("--"), lw(1.3), label("receiver capacity: 3,000 per minute"));
    left.axvline(30, color(GREY), ls(":"), lw(1.6), label("receiver is back at 30 min"));
    left.set_yscale("symlog", 1).set_ylim(-0.1, 9e5).set_xlim(-5, 365);
    left.grid().legend(loc("upper right"), ncol(2));
    left.set_xlabel("minutes since 10,000 events were created").set_ylabel("delivery attempts per minute (log scale)");
    left.set_title("Attempts hitting the receiver");
    right.set_xscale("log").set_xlim(0.3, 100).xformat(plain);
    right.set_ylim(-0.02, 1.3).set_yticks(Vec{0, 0.25, 0.5, 0.75, 1}).yformat([](double v) { return percent(100 * v); });
    right.grid().legend(loc("upper right"));
    right.set_xlabel("hours since the events were created (log scale)").set_ylabel("share of the events delivered");
    right.set_title("Delivered so far (30 attempts at most)");
    save(fig, "webhook_storm");
    for (const std::string& line : summary) print("{}", line);
}

// ---------------------------------------------------------------- 6. the timing attack

void timing_attack_progress() {
    const std::string target = signature("whsec_test", 1'700'000'000, R"({"id":"evt_1"})");
    Figure fig(13, 5);
    const auto panels = fig.subplots(1, 2);
    Axes &left = *panels[0], &right = *panels[1];

    Vec prefix, leaky, constant;
    for (std::size_t k = 0; k <= 64; k += 4) {
        std::string guess = target;  // right in the first k characters, wrong in all others
        for (std::size_t i = k; i < 64; ++i) guess[i] = target[i] == '0' ? '1' : '0';
        prefix.push_back(static_cast<double>(k));
        leaky.push_back(leaky_equals(guess, target).steps);
        constant.push_back(constant_time_equals(guess, target).steps);
    }
    left.plot(prefix, leaky, "o-", color(RED), lw(2), label("early exit, as == does: leaks"));
    left.plot(prefix, constant, "s-", color(GREEN), lw(2), label("constant-time compare"));
    left.set_xticks(Vec{0, 16, 32, 48, 64}).legend(loc("lower right"));
    left.set_xlabel("correct leading hex characters in the guess").set_ylabel("compare time (character comparisons)");
    left.set_title("What the attacker measures");

    const auto progress = [&](Comparison compare, const std::string& c, const char* text) {
        const std::vector<int> correct = timing_attack(compare, target).correct;
        const Vec guesses = at_each(count_from(1, correct.size()), [](double position) { return 16 * position; });
        right.plot(guesses, correct, color(c), lw(2.2), label(text));
    };
    progress(leaky_equals, RED, "against the early-exit compare");
    progress(constant_time_equals, GREEN, "against the constant-time compare");
    right.set_xticks(Vec{0, 256, 512, 768, 1024}).legend(loc("upper left"));
    right.set_xlabel("guesses sent to the server").set_ylabel("characters of the signature correct");
    right.set_title("Forging a 64-character HMAC, one character at a time");
    for (Axes* a : panels) a->set_ylim(-3, 72).set_yticks(Vec{0, 16, 32, 48, 64}).grid();
    save(fig, "timing_attack");
}

// ---------------------------------------------------------------- 7. lost updates and their price

void etag_contention() {
    const Vec clients = {1, 2, 4, 8, 16, 32};
    Vec lost, requests;
    for (const double n : clients) {
        double lost_share = 0, per_write = 0;
        for (u64 seed = 0; seed < 3; ++seed) {
            const EditRun blind = simulate_edits(static_cast<int>(n), 20, false, seed);
            lost_share += static_cast<double>(blind.lost) / static_cast<double>(blind.expected) / 3;
            per_write += simulate_edits(static_cast<int>(n), 20, true, seed).requests_per_write / 3;
        }
        lost.push_back(100 * lost_share);
        requests.push_back(per_write);
    }
    Figure fig(13, 5);
    const auto panels = fig.subplots(1, 2);
    Axes &left = *panels[0], &right = *panels[1];
    left.plot(clients, at_each(clients, [](double n) { return 100 * (1 - 1 / n); }), "k:", lw(1.8),
              label("1 − 1/n: every round, all n clients read\nthe same version and one write survives"));
    left.plot(clients, lost, "o-", color(RED), lw(2), label("blind PUT, random interleaving"));
    left.set_ylim(-4, 104).yformat(percent).set_ylabel("updates lost").legend(loc("lower right"));
    left.set_title("Blind PUT: last writer wins, silently");
    right.plot(clients, requests, "s-", color(GREEN), lw(2), label("If-Match, retry on 412: nothing lost"));
    right.plot(clients, Vec(clients.size(), 2), "o--", color(RED), lw(2), label("blind PUT: loses updates"));
    right.set_ylim(0, 10.8).set_ylabel("HTTP requests per successful update").legend(loc("upper left"));
    right.set_title("If-Match: correct, pays in retries under contention");
    for (Axes* a : panels) {
        a->set_xscale("log", 2).set_xticks(clients, {"1", "2", "4", "8", "16", "32"}).grid();
        a->set_xlabel("n = concurrent clients doing read-modify-write on one document (log scale)");
    }
    save(fig, "etag_contention");
    print("    etag lost %: {} req/write: {}", rounded(lost, 1), rounded(requests, 2));
}

// ---------------------------------------------------------------- 8. who can read whom

void schema_compat() {
    const std::vector<std::string> names = {"v1", "v2", "v3", "v3′\n(reuses #3)"};
    const Vec at = {0, 1, 2, 3};
    add_cmap("compat", {"#8fd19e", "#fdc086", "#d6257f"}, true);  // ok, error, corrupt
    Figure fig(12.5, 6);
    const auto panels = fig.subplots(1, 2);
    const auto draw = [&](Axes& ax, Encoding encoding, const char* heading) {
        ArrD outcome({4, 4});
        for (int w = 0; w < 4; ++w)
            for (int r = 0; r < 4; ++r) {
                const Compat c = compatibility(VERSIONS[w], VERSIONS[r], encoding, 120);
                outcome(w, r) = static_cast<double>(c);
                ax.text(r, w, name(c), color(c == Compat::Corrupt ? "white" : "#1a1a1a"), ha("center"), va("center"),
                        fontsize(12), bold());
            }
        ax.imshow(outcome, cmap("compat"), vmin(0), vmax(2));
        for (const double edge : {0.5, 1.5, 2.5}) ax.axhline(edge, color("white"), lw(2)).axvline(edge, color("white"), lw(2));
        ax.set_xticks(at, names).set_yticks(at, names);
        ax.set_xlabel("schema of the reader").set_ylabel("schema of the writer").set_title(heading);
    };
    draw(*panels[0], Encoding::Tlv, "tag-length-value (protobuf-style)");
    draw(*panels[1], Encoding::Positional, "positional (columns in order)");
    fig.suptitle("Can this reader decode what that writer wrote? (ok, loud error, SILENT corruption)", fontsize(13));
    save(fig, "schema_compat");
}

// ---------------------------------------------------------------- 9. the N+1 problem

void graphql_queries() {
    const std::vector<i64> ns = {1, 2, 3, 5, 8, 10, 15, 20, 30, 50};
    std::vector<i64> naive, batched, objects, nodes;
    Dict<i64, i64> naive_queries;
    for (const i64 n : ns) {
        const Selection q = page_query(n, n, n);
        DB a, b;
        execute_naive(a, q);
        execute_batched(b, q);
        naive.push_back(a.queries);
        batched.push_back(b.queries);
        objects.push_back(max_objects(q));
        nodes.push_back(max_nodes(q));
        naive_queries[n] = a.queries;
    }
    Figure fig(12, 5.6);
    Axes& ax = fig.axes();
    const auto draw = [&](const std::vector<i64>& y, const char* line, const std::string& c, const char* text) {
        ax.plot(ns, y, line, color(c), lw(2));
        ax.text(51, static_cast<double>(y.back()), text, color(c), va("center"), fontsize(10.5), no_clip());
    };
    ax.axhline(500'000, color(GREY), ls("--"), lw(1.4));
    ax.text(0, 620'000, "GitHub's node limit: 500,000", color(GREY), va("bottom"), fontsize(10.5));
    draw(objects, "^:", PURPLE, "max_objects: all it could load");
    draw(nodes, "v:", BLUE, "max_nodes: GitHub's count of that");
    draw(naive, "o-", RED, "SQL queries, naive (N+1)");
    draw(batched, "s-", GREEN, "SQL queries, DataLoader");
    ax.set_yscale("log").yformat(plain).set_ylim(1.5, 3e6).set_xlim(-0.5, 50.5);
    ax.set_xticks(Vec{1, 10, 20, 30, 40, 50}).grid();
    ax.set_xlabel("n in users(first: n) { posts(first: n) { comments(first: n) { author } } }");
    ax.set_ylabel("count (log scale)");
    ax.set_title("One GraphQL request: queries sent, and what it could have loaded "
                 "(500 users, 0–8 posts each, 0–5 comments)");
    save(fig, "graphql_n1");
    print("    graphql naive queries: {}", naive_queries);
}

int main() {
    print("Drawing figures into api_design/images/");
    pagination_cost();
    pagination_anomalies();
    idempotency_retries();
    retry_schedule();
    webhook_storm();
    timing_attack_progress();
    etag_contention();
    schema_compat();
    graphql_queries();
}
