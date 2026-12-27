/// Back-of-the-envelope drill (estimation_drill.hpp): three problems with their answers, then the
/// news-feed numbers of the worked interview. With --quiz you type your answers and get graded.
///
///     ./run principal/estimation_drill                    three problems, answers shown
///     ./run principal/estimation_drill --seed 3 --quiz    type your answers, get graded
#include <iostream>

#include "common/args.hpp"
#include "common/term.hpp"
#include "common/text.hpp"
#include "principal/estimation_drill.hpp"

using namespace principal;

std::string describe(const DrillProblem& p) {
    const std::string actions =
        p.recipients ? f("{:g} messages sent per user per day, each read by {:g} recipients/devices", p.writes_per_user,
                         *p.recipients)
                     : f("{:g} writes and {:g} reads per user per day", p.writes_per_user, p.reads_per_user);
    return f("{}: {:,.0f} {}, {}, {:,} B per write, {:,} B per read, peak x{:g}", p.scenario, p.dau, p.who, actions,
             p.write_bytes, p.read_bytes, p.peak_factor);
}

void show(const DrillProblem& p) {
    const Estimate e = solve(p);
    const double r = e.read_write_ratio;
    print("  {}", describe(p));
    print("    writes {:>12,.0f}/s   reads {:>12,.0f}/s   read:write {}:1", e.write_qps, e.read_qps,
          r >= 10 ? f("{:,.0f}", r) : f("{:.2g}", r));
    print("    peak   {:>12,.0f}/s   storage {:,.1f} TB/yr (x3 replicas)   egress {:,.2f} Gbit/s", e.peak_qps,
          e.storage_tb_year, e.egress_gbps);
    print("    cache (20% of a day's reads) {:,.0f} GB   servers at 60% {:,}\n", e.cache_gb, e.servers);
}

/// "12,000" or "1.2e4" as a number; anything else counts as 0, which is graded "off".
double parse_answer(const std::string& typed) {
    const std::string s = strip(replace_all(typed, ",", ""));
    char* end = nullptr;
    const double x = std::strtod(s.c_str(), &end);
    return *end ? 0.0 : x;
}

void quiz(i64 seed) {
    const DrillProblem p = make_problem(seed);
    const Estimate e = solve(p);
    print("  {}, 3 replicas, {:,} QPS per server at 60%", describe(p), p.server_qps);
    const std::vector<std::pair<std::string, double>> questions = {{"requests/s at peak", e.peak_qps},
                                                                   {"TB per year", e.storage_tb_year},
                                                                   {"Gbit/s of read egress", e.egress_gbps},
                                                                   {"servers", static_cast<double>(e.servers)}};
    for (const auto& [unit, reference] : questions) {
        out("  your {}: ", unit);
        std::fflush(stdout);
        std::string typed;
        if (!std::getline(std::cin, typed)) return;
        print("    reference {:,.1f} -> {}", reference, grade(parse_answer(typed), reference));
    }
}

void print_newsfeed() {
    const NewsFeed n = newsfeed();
    print("News feed numbers used in the worked interview (same assumptions as interviews/05, 500M DAU):");
    print("  posts {:,.0f}/s avg, {:,.0f}/s peak; feed loads {:,.0f}/s avg, {:,.0f}/s peak; read:write {:.0f}:1",
          n.post_qps, n.post_qps_peak, n.load_qps, n.load_qps_peak, n.read_write);
    print("  fan-out on write {:,.0f} timeline inserts/s avg, {:,.0f}/s peak", n.fanout_qps, n.fanout_qps_peak);
    print("  timeline cache {:,.0f} GB raw, {:,.0f} GB with 2 copies; posts {:,.0f} TB/yr with 3 replicas",
          n.timeline_gb, n.timeline_gb_two_copies, n.post_tb_year);

    const double capacity = n.fanout_qps_peak;
    print("  celebrity threshold = share of peak fan-out capacity x time window:");
    print("    {:52} -> {:>9,.0f} followers", "freshness budget: 10% of the fleet for the 5 s SLO",
          celebrity_threshold(capacity, 0.10, 5));
    print("    {:52} -> {:>9,.0f} followers", "isolation budget: 1% of the fleet for 1 s",
          celebrity_threshold(capacity, 0.01, 1));
    print("  one 100M-follower post pushed = {:.0f} s of the whole fleet's peak budget", 100e6 / capacity);
}

int main(int argc, char** argv) {
    Args args(argc, argv, "Back-of-the-envelope estimation drill.");
    const i64 seed = args.integer("--seed", 1, "which problem (the drill shows this one and the next two)");
    const bool graded = args.flag("--quiz", "type your answers and get graded");
    args.done();
    if (graded && stdin_is_terminal()) {
        quiz(seed);
        return 0;
    }
    print("Estimation drill (answers shown; use --quiz to be graded)\n");
    for (i64 s = seed; s < seed + 3; ++s) show(make_problem(s));
    print_newsfeed();
    print("\n  rounding check: 1 day = 86,400 s; using 1e5 s is {:.0f}% off - fine for every decision above",
          100 * (1e5 / SECONDS_PER_DAY - 1));
}
