/// Correctness checks for everything in principal/: every calculator is compared with a hand
/// computation, a brute-force search or a simulation, over many seeded random cases.
///
///   1. cost model: tiered egress == per-GB brute force; hand-computed bills; commitment break-even
///      found by scanning; bills monotone in usage; build-vs-buy break-even closed form (with and
///      without paying the vendor during the build)
///   2. capacity: plan() == smallest fleet found by brute force and respects headroom, N+spares and
///      zone loss (policy B); policy A == its brute force and the estimation module's 128 / 170;
///      growth fit recovers the truth; binomial overload formula == simulation; sizing on the average
///      overloads (negative control)
///   3. decision matrix: closed-form flip points == brute-force weight scans; invariances; Monte Carlo
///      determinism; a sign-flipped formula is caught (negative control)
///   4. mock interview: the 43 problems are well-formed (and match ../interviews/ when it exists);
///      every problem is scheduled in exactly one study week, as in the root README's plan;
///      --upto-week/--studied filters; phase budgets add up; the level rubric is monotone over all 4^7
///      score vectors; the principal bar's examples; the past-project deep dive drill's budget and
///      probes
///   5. estimation drill: the chain == an independent recomputation; the grader's tolerances; the
///      news-feed numbers and the celebrity threshold; chat reads derived from writes (negative
///      control: independently drawn reads make chat look write-heavy)
///
///     ./run principal/principal_check
#include <numbers>
#include <regex>

#include "common/check.hpp"
#include "principal/capacity.hpp"
#include "principal/cost_model.hpp"
#include "principal/estimation_drill.hpp"
#include "principal/mock_interview.hpp"
#include "principal/tradeoff_matrix.hpp"

using namespace principal;

const double INF = std::numeric_limits<double>::infinity();

// ---------------------------------------------------------------- 1. cost

/// Brute force: walk GB by GB and charge each one the price of the tier it lands in.
double egress_per_gb(int gb, const Tiers& tiers) {
    double cost = 0, end = tiers[0].size_gb.value_or(INF);
    std::size_t tier = 0;
    for (int g = 0; g < gb; ++g) {
        while (g >= end) end += tiers[++tier].size_gb.value_or(INF);
        cost += tiers[tier].price;
    }
    return cost;
}
/// Independent formulation: sum over tiers of price * clamp(gb - tier_start, 0, size).
double egress_clamp(double gb, const Tiers& tiers) {
    double cost = 0, start = 0;
    for (const Tier& t : tiers) {
        const double width = t.size_gb.value_or(INF);
        cost += t.price * std::min(std::max(gb - start, 0.0), width);
        start += width;
    }
    return cost;
}

/// The break-even month without adding up the months. After shipping, building costs
/// built + (m - shipped) * run and buying m * buy_month, so solve for m and round up.
std::optional<int> breakeven_closed_form(const BuildOrBuy& o, int horizon) {
    const int shipped = std::max(1, static_cast<int>(std::ceil(12 * o.build_eng_years / o.team)));
    const double engineer = ENGINEER_YEAR / 12, run = o.run_fte * engineer + o.build_infra_month;
    const double built = (o.team * engineer + (o.vendor_during_build ? o.buy_month : 0)) * shipped;
    if (built + run <= (shipped + 1) * o.buy_month + 1e-6) return shipped + 1;
    if (o.buy_month <= run) return std::nullopt;
    const int month = static_cast<int>(std::ceil((built - shipped * run) / (o.buy_month - run) - 1e-9));
    return month <= horizon ? std::optional(month) : std::nullopt;
}

void check_cost(Checks& checks) {
    checks.section("1. Cost model (approximate 2024 list prices; the arithmetic is what is checked)");
    Random rng(1);
    std::vector<int> volumes;
    for (int i = 0; i < 8; ++i) volumes.push_back(static_cast<int>(rng.randint(1, 160'000)));
    for (const int edge : {10'000, 50'000, 150'000}) volumes.push_back(edge);
    double worst = 0;
    for (const int v : volumes)
        worst =
            std::max(worst, std::fabs(tiered_cost(v, INTERNET_EGRESS_TIERS) - egress_per_gb(v, INTERNET_EGRESS_TIERS)));
    checks.report("tiered egress == GB-by-GB brute force", worst < 1e-6,
                  f("{} volumes up to 160 TB incl. tier edges, max diff ${:.2e}", volumes.size(), worst));
    worst = 0;
    for (int i = 0; i < 500; ++i) {
        const double v = rng.uniform(0, 1e7);
        for (const Tiers* tiers : {&INTERNET_EGRESS_TIERS, &CDN_EGRESS_TIERS, &OBJECT_STORAGE_TIERS})
            worst = std::max(worst, std::fabs(tiered_cost(v, *tiers) - egress_clamp(v, *tiers)));
    }
    checks.report("tiered cost == clamp formulation (3 price lists)", worst < 1e-6,
                  f("1,500 cases up to 10 PB, max diff ${:.2e}", worst));

    const double pb = tiered_cost(1'000'000, INTERNET_EGRESS_TIERS);
    const double hand = 10'000 * 0.09 + 40'000 * 0.085 + 100'000 * 0.07 + 850'000 * 0.05;
    const double compute = monthly_bill(url_shortener())[0], hand_compute = (12 * 0.192 + 6 * 0.252) * 730;
    checks.report("hand-computed: 1 PB egress and the URL shortener's compute",
                  std::fabs(pb - hand) < 1e-6 && std::fabs(compute - hand_compute) < 1e-6,
                  f("${:,.0f} == ${:,.0f}; ${:,.2f} == ${:,.2f}", pb, hand, compute, hand_compute));

    bool ok = true;
    std::vector<std::string> found;
    for (const Commitment& c : {RESERVED_1Y, RESERVED_3Y}) {
        int tenths = 0;  // of a percent: the first utilization at which on-demand is no longer cheaper
        while (cost_at_utilization(1, tenths / 1000.0, ON_DEMAND) < cost_at_utilization(1, 0, c) - 1e-9) ++tenths;
        ok &= std::fabs(tenths / 1000.0 - commitment_breakeven(c)) <= 1e-3;
        found.push_back(f("{} {:.1f}%", c.name, tenths / 10.0));
    }
    checks.report("commitment break-even utilization == scan", ok, join(found, ", "));

    const std::vector<double Architecture::*> usages = {&Architecture::block_gb,           &Architecture::object_gb,
                                                        &Architecture::object_gets,        &Architecture::object_puts,
                                                        &Architecture::internet_egress_gb, &Architecture::cdn_egress_gb,
                                                        &Architecture::cdn_requests,       &Architecture::cross_az_gb};
    const std::vector<Commitment> commitments = {ON_DEMAND, RESERVED_1Y, RESERVED_3Y};
    int bad = 0;
    for (int i = 0; i < 300; ++i) {
        Architecture a{.name = "random"};
        a.instances.general = static_cast<int>(rng.randint(0, 50));
        a.instances.memory = static_cast<int>(rng.randint(0, 50));
        for (const auto usage : usages) a.*usage = rng.uniform(0, 2e6);
        const Commitment& c = rng.choice(commitments);
        const double before = total(monthly_bill(a, c));
        const auto grown = rng.choice(usages);
        a.*grown *= rng.uniform(1.0, 3.0);
        bad += total(monthly_bill(a, c)) < before - 1e-9;
    }
    checks.report("more usage never lowers the bill", bad == 0, f("300 random architectures, {} violations", bad));

    ok = true;
    for (int i = 0; i < 200; ++i) {
        BuildOrBuy o{};
        o.build_eng_years = rng.uniform(1, 6);
        o.run_fte = rng.uniform(0.5, 3);
        o.build_infra_month = rng.uniform(0, 20'000);
        o.buy_month = rng.uniform(20'000, 120'000);
        o.vendor_during_build = rng.random() < 0.5;
        ok &= build_vs_buy(o, 240).breakeven == breakeven_closed_form(o, 240);
    }
    BuildOrBuy readme{.build_eng_years = 3, .run_fte = 1.5, .build_infra_month = 8'000, .buy_month = 45'000};
    const int waits = build_vs_buy(readme, 240).breakeven.value_or(-1);
    readme.vendor_during_build = true;
    const int pays_both = build_vs_buy(readme, 240).breakeven.value_or(-1);
    checks.report("build-vs-buy break-even month == closed form, with and without paying the vendor during the build",
                  ok && waits == 49 && pays_both == 143,
                  f("200 random cases, 20-year horizon; README example: month {}, or {} if the vendor is paid for the "
                    "12 build months",
                    waits, pays_both));

    const double flat = 1'000'000 * 0.09;
    checks.report("negative control: flat-rate egress fails the brute-force comparison", std::fabs(flat - pb) > 1,
                  f("flat ${:,.0f} vs tiered ${:,.0f}: +{:.0f}%", flat, pb, 100 * (flat / pb - 1)));
}

// ---------------------------------------------------------------- 2. capacity

/// Servers per zone, found by counting up from 1 until the fleet keeps every promise.
int smallest_per_zone(double peak, double per_server, const PlanOptions& o) {
    for (int k = 1;; ++k) {
        const bool headroom = (k * o.zones - o.spares) * per_server * o.target_util >= peak - 1e-9;
        const bool survives = (o.zones - 1) * k * per_server * o.emergency_util >= peak - 1e-9;
        if (headroom && (survives || !o.survive_zone_loss || o.zones == 1)) return k;
    }
}

void check_capacity(Checks& checks) {
    checks.section("2. Capacity planning");
    Random rng(2);
    const std::vector<double> server_sizes = {250, 500, 1000, 4000};
    int mismatches = 0;
    for (int i = 0; i < 2000; ++i) {
        PlanOptions o;
        o.target_util = rng.choice(std::vector{0.5, 0.6, 0.7, 0.8});
        o.spares = static_cast<int>(rng.randint(0, 3));
        o.zones = static_cast<int>(rng.randint(1, 4));
        o.survive_zone_loss = rng.random() < 0.7;
        o.emergency_util = rng.choice(std::vector{0.8, 0.85, 0.9});
        const double peak = rng.uniform(100, 200'000), per_server = rng.choice(server_sizes);
        mismatches += plan(peak, per_server, o).per_zone != smallest_per_zone(peak, per_server, o);
    }
    checks.report("plan() == smallest fleet by brute force (headroom, N+spares, zone loss)", mismatches == 0,
                  f("2,000 random cases, {} mismatches", mismatches));

    mismatches = 0;
    for (int i = 0; i < 1000; ++i) {
        PlanOptions o{.policy = Policy::A};
        o.target_util = rng.choice(std::vector{0.5, 0.6, 0.7});
        o.spares = static_cast<int>(rng.randint(0, 3));
        o.zones = static_cast<int>(rng.randint(2, 4));
        const double peak = rng.uniform(100, 200'000), per_server = rng.choice(server_sizes);
        int k = 1;
        while ((o.zones - 1) * k * per_server * o.target_util < peak - 1e-6) ++k;  // the survivors stay at the target
        mismatches += plan(peak, per_server, o).total != o.zones * k + o.spares;
    }
    const Plan a3 = plan(50'000, 1'000, {.policy = Policy::A}),
               a2 = plan(50'000, 1'000, {.zones = 2, .policy = Policy::A});
    checks.report("policy A (keep 60% after a zone loss) == brute force; 128 and 170 as in estimation",
                  mismatches == 0 && a3.total == 128 && a2.total == 170,
                  f("1,000 random cases, {} mismatches; 50k QPS: 3 zones {} ({:.0f}% after a zone loss), 2 zones {}",
                    mismatches, a3.total, 100 * a3.util_zone_loss, a2.total));

    const Plan p = plan(50'000, 1'000);
    checks.report("default plan survives losing a zone at <= 85% and runs <= 60% normally",
                  p.util_zone_loss <= 0.85 + 1e-9 && p.util_normal <= 0.6,
                  f("{} servers, {:.0f}% normal, {:.0f}% after zone loss, binding: {}", p.total, 100 * p.util_normal,
                    100 * p.util_zone_loss, p.binding));

    const Growth fit = fit_growth(sample_history());
    double worst = 0;
    for (std::size_t m = 0; m < 12; ++m)
        worst = std::max(worst, std::fabs(fit.seasonal[m] / (SEASONAL[m] / average(SEASONAL)) - 1));
    checks.report("growth fit recovers g and seasonality from 36 noisy months",
                  std::fabs(fit.monthly - 0.04) < 0.003 && worst < 0.04,
                  f("g = {:.2f}% (true 4.00%), worst seasonal error {:.1f}%", 100 * fit.monthly, 100 * worst));

    const std::vector<double> peaks = forecast(80'000, 0.04, 24);
    const std::vector<int> bought = procurement(peaks, 1'000, 3);
    int short_months = 0;
    for (std::size_t m = 0; m < peaks.size(); ++m) short_months += bought[m] < plan(peaks[m], 1'000).total;
    checks.report("quarterly procurement never falls below each month's plan", short_months == 0,
                  f("24 months, {} short months, {} -> {} servers", short_months, bought.front(), bought.back()));

    double worst_z = 0;  // distance between formula and simulation, in standard deviations of the simulation
    for (int spares = 0; spares <= 3; ++spares) {
        const double formula = overload_probability(60, spares, 0.02);
        const double simulated = simulate_overload(60, spares, 0.02, 20'000, spares);
        worst_z = std::max(worst_z, std::fabs(simulated - formula) / std::sqrt(formula * (1 - formula) / 20'000));
    }
    checks.report("P(more than spares down): binomial formula == simulation", worst_z < 4,
                  f("n=60, p=2%, N+0..N+3, 20,000 h each, worst |z| = {:.2f}", worst_z));

    std::vector<double> day;  // 10,000 QPS on average, 60% more at noon and 60% less at midnight
    for (int h = 0; h < 24; ++h) day.push_back(10'000 * (1 + 0.6 * std::sin(2 * std::numbers::pi * (h - 6) / 24)));
    const int for_average = round_up(average(day) / 1'000);
    const int for_peak = plan(*std::max_element(day.begin(), day.end()), 1'000, {.zones = 1}).total;
    int over_average = 0, over_peak = 0;
    for (const double demand : day) {
        over_average += demand > for_average * 1'000;
        over_peak += demand > (for_peak - 2) * 1'000 * 0.6;
    }
    checks.report(
        "negative control: fleet sized on average QPS overloads; sized on peak does not",
        over_average > 0 && over_peak == 0,
        f("{} servers overloaded {}/24 h; {} servers {}/24 h", for_average, over_average, for_peak, over_peak));
}

// ---------------------------------------------------------------- 3. decision matrix

Decision random_decision(Random& rng) {
    const auto options = static_cast<std::size_t>(rng.randint(2, 4)),
               criteria = static_cast<std::size_t>(rng.randint(2, 6));
    Decision d{
        "random", std::vector<std::string>(options, "option"), std::vector<std::string>(criteria, "criterion"), {}, {}};
    const auto draw_row = [&] {
        std::vector<double> row;
        for (std::size_t k = 0; k < criteria; ++k) row.push_back(static_cast<double>(rng.randint(1, 5)));
        return row;
    };
    d.weights = draw_row();
    for (std::size_t o = 0; o < options; ++o) d.scores.push_back(draw_row());
    return d;
}

void check_matrix(Checks& checks) {
    checks.section("3. Decision matrix and sensitivity");
    Random rng(3);
    const Decision ledger = ledger_decision();
    std::vector<Decision> decisions = {ledger};
    for (int i = 0; i < 60; ++i) decisions.push_back(random_decision(rng));

    const auto same = [](std::optional<double> scan, std::optional<double> formula) {
        return scan.has_value() == formula.has_value() && (!scan || std::fabs(*scan - *formula) <= 1e-5);
    };
    int compared = 0, bad = 0;
    for (const Decision& d : decisions) {
        std::vector<double> best = d.totals();
        std::sort(best.rbegin(), best.rend());
        if (best[0] - best[1] < 1e-9) continue;  // exact tie today: no unique winner to defend
        for (int k = 0; k < static_cast<int>(d.criteria.size()); ++k) {
            const FlipInterval r = flip_interval(d, k);
            const FlipPoints scan = brute_flip(d, k);
            const bool in_reach = r.hi_winner && r.hi < 20;  // the scan stops at 20
            ++compared;
            bad += !(same(scan.up, in_reach ? std::optional(r.hi) : std::nullopt) &&
                     same(scan.down, r.lo_winner ? std::optional(r.lo) : std::nullopt));
        }
    }
    checks.report("closed-form flip points == brute-force weight scan", bad == 0,
                  f("{} criteria in {} decisions, {} mismatches; ledger scale-weight flip at {:.3f} (17/3)", compared,
                    decisions.size(), bad, flip_interval(ledger, 2).hi));

    bool ok = true;
    for (std::size_t i = 0; i < 30; ++i) {
        const Decision& d = decisions[i];
        std::vector<double> scaled = d.weights;
        for (double& w : scaled) w *= 7.3;
        Decision shifted = d;
        const i64 k = rng.randrange(static_cast<i64>(d.criteria.size()));
        for (auto& row : shifted.scores) row[k] += 2;
        ok &= d.ranking(scaled) == d.ranking() && shifted.ranking() == d.ranking();
    }
    checks.report("ranking invariant to weight scale and to shifting one criterion's scores", ok, "30 decisions");

    const std::vector<double> p1 = win_probability(ledger, {.trials = 3'000, .seed = 5});
    const std::vector<double> p2 = win_probability(ledger, {.trials = 3'000, .seed = 5});
    const std::vector<double> p0 = win_probability(ledger, {.sigma = 1e-9, .trials = 500, .seed = 5});
    checks.report("Monte Carlo is seeded; zero uncertainty -> the winner always wins",
                  p1 == p2 && p0[ledger.winner()] == 1,
                  f("Postgres wins {:.1f}% at sigma 0.35, {:.0f}% at sigma 0", 100 * p1[0], 100 * p0[0]));

    bool agree = true;
    const std::vector<Swing> swings = tornado(ledger);
    for (std::size_t k = 0; k < swings.size(); ++k) {
        const FlipInterval r = flip_interval(ledger, static_cast<int>(k));
        const auto keeps = [&](double factor) {
            return r.lo < ledger.weights[k] * factor && ledger.weights[k] * factor < r.hi;
        };
        agree &= (swings[k].low > 0) == keeps(0.5) && (swings[k].high > 0) == keeps(1.5);
    }
    checks.report("tornado margins agree with flip intervals", agree, f("{} criteria", swings.size()));

    const std::size_t k = 2;
    double lead = 0;  // Postgres over NewSQL on the other criteria
    for (std::size_t i = 0; i < ledger.weights.size(); ++i)
        if (i != k) lead += ledger.weights[i] * (ledger.scores[0][i] - ledger.scores[2][i]);
    const double wrong = lead / (ledger.scores[0][k] - ledger.scores[2][k]);  // sign error
    const double scan = brute_flip(ledger, k).up.value_or(INF);
    checks.report("negative control: a sign-flipped flip formula disagrees with the scan", std::fabs(wrong - scan) > 1,
                  f("broken formula says {:.2f}, scan finds {:.3f}", wrong, scan));
}

// ---------------------------------------------------------------- 4. mock interview

std::vector<int> minutes_of(const std::vector<Slot>& slots) {
    std::vector<int> out;
    for (const Slot& s : slots) out.push_back(s.stop - s.start);
    return out;
}
std::vector<int> numbers_of(const std::vector<DesignProblem>& problems) {
    std::vector<int> out;
    for (const DesignProblem& p : problems) out.push_back(p.number());
    return out;
}

void check_mock_problems(Checks& checks) {
    const int n = static_cast<int>(PROBLEMS.size());
    std::vector<int> one_to_n(PROBLEMS.size());
    std::iota(one_to_n.begin(), one_to_n.end(), 1);
    std::vector<std::string> names;
    bool well = n == 43 && numbers_of(PROBLEMS) == one_to_n;
    for (const DesignProblem& p : PROBLEMS) {
        names.push_back(p.file);
        well &= std::regex_match(p.file, std::regex(R"(\d\d-[a-z0-9-]+\.md)")) && p.hard_parts.size() >= 2;
    }
    const std::size_t unique = std::set<std::string>(names.begin(), names.end()).size();
    well &= unique == names.size();
    checks.report(f("{} problems: unique, numbered 01..{}, valid file names, >= 2 hard parts each", n, n), well,
                  f("{} unique", unique));

    const std::vector<std::string> present = interview_problems_present();
    if (present.empty()) {
        checks.report("../interviews/ not written yet: hard-coded list verified on its own", well,
                      "re-run once interviews/ exists");
    } else {
        std::vector<std::string> unknown, missing;  // both lists are sorted
        std::set_difference(present.begin(), present.end(), names.begin(), names.end(), std::back_inserter(unknown));
        std::set_difference(names.begin(), names.end(), present.begin(), present.end(), std::back_inserter(missing));
        const bool ok = unknown.empty() && (present.size() < names.size() || missing.empty());
        if (unknown.size() > 3) unknown.resize(3);
        checks.report("every numbered file in ../interviews/ is in the list (and vice versa when complete)", ok,
                      f("{} present, unknown {}, missing {}", present.size(), unknown, missing.size()));
    }

    std::vector<int> scheduled;
    for (const auto& [week, problems] : SCHEDULE) scheduled.insert(scheduled.end(), problems.begin(), problems.end());
    const std::size_t entries = scheduled.size();
    std::sort(scheduled.begin(), scheduled.end());
    const std::vector<int> by_12 = numbers_of(eligible_problems({.upto_week = 12}));
    bool filters = numbers_of(eligible_problems({.upto_week = 7})) == std::vector{1} &&
                   numbers_of(eligible_problems({.upto_week = 24})) == one_to_n &&
                   numbers_of(eligible_problems({.upto_week = 7, .studied = {3}})) == std::vector{1, 3};
    for (int seed = 0; seed < 200; ++seed)
        filters &= std::count(by_12.begin(), by_12.end(), pick_problem(seed, {.upto_week = 12}).number()) == 1;
    std::set<int> picked;
    for (int seed = 0; seed < 50; ++seed) picked.insert(pick_problem(seed, {.studied = {3, 25}}).number());
    filters &= picked == std::set{3, 25};
    const bool as_planned = SCHEDULE == schedule_in_readme();
    checks.report(
        "study schedule: every problem in exactly one week (7..24); --upto-week and --studied draw only from their "
        "pools",
        scheduled == one_to_n && SCHEDULE.begin()->first == 7 && SCHEDULE.rbegin()->first == 24 && filters &&
            as_planned,
        as_planned ? f("{} entries for {} problems; weeks <= 12: {} problems", entries, n, by_12.size())
                   : "SCHEDULE differs from the plan table in the root README.md");
}

void check_mock_rubric(Checks& checks) {
    int vectors = 1, bad = 0;
    for (std::size_t i = 0; i < SIGNALS.size(); ++i) vectors *= 4;
    for (int code = 0; code < vectors; ++code) {
        std::vector<int> scores;  // the base-4 digits of `code`, plus 1
        for (int rest = code; scores.size() < SIGNALS.size(); rest /= 4) scores.push_back(1 + rest % 4);
        const int rank = level_rank(scores);
        for (int& s : scores) {
            if (s == 4) continue;
            ++s;
            bad += level_rank(scores) < rank;
            --s;
        }
    }
    bool own = true;
    for (const Level& level : LEVELS) own &= level_from_scores(bar_example(level)) == level.name;
    checks.report("rubric is monotone (raising a score never lowers the level); bars map to themselves",
                  bad == 0 && own, f("4^7 = {:,} vectors x 7 raises, {} violations", vectors, bad));

    const std::vector<std::pair<std::vector<int>, std::string>> cases = {
        {{4, 3, 4, 3, 4, 3, 4}, "principal"},  // scope + trade-offs + two others at 4
        {{4, 3, 4, 3, 4, 3, 3}, "staff"},      // only one extra 4
        {{3, 4, 4, 4, 4, 4, 4}, "staff"},      // six 4s but scope at 3
        {{4, 4, 4, 2, 4, 4, 4}, "senior"},     // depth cannot be bought back, even at staff
        {{3, 2, 3, 3, 4, 3, 3}, "staff"},      // one 2 off depth/drive, total made up
        {{3, 3, 3, 3, 4, 2, 3}, "senior"},     // drive at 2 is not staff
        {{4, 2, 4, 2, 4, 2, 4}, "senior"},     // three 2s (incl. depth) despite four 4s
        {{4, 2, 4, 3, 4, 3, 2}, "senior"},     // slack on two signals at once
        {{3, 2, 2, 3, 3, 2, 2}, "senior"},     // exactly the senior bar
        {{2, 2, 2, 2, 2, 2, 2}, "below senior"}};
    bool ok = true;
    std::vector<std::string> shown;
    for (const auto& [vector, want] : cases) {
        const std::string got = level_from_scores(vector);
        ok &= got == want;
        std::string digits;
        for (const int s : vector) digits += std::to_string(s);
        shown.push_back(digits + "->" + got);
    }
    checks.report(
        "level bars: principal 4 on scope and trade-offs + two others, nothing below 3; staff slack on one signal "
        "only, never depth or drive",
        ok, join(shown, ", "));
}

void check_mock(Checks& checks) {
    checks.section("4. Mock interview");
    check_mock_problems(checks);

    std::set<std::string> distinct;
    bool ten_each = FOLLOW_UPS.size() == 10;
    for (const auto& [theme, questions] : FOLLOW_UPS) {
        ten_each &= questions.size() == 10;
        distinct.insert(questions.begin(), questions.end());
    }
    checks.report("100 follow-up questions: 10 themes x 10, all distinct", ten_each && distinct.size() == 100,
                  f("{} themes, {} distinct", FOLLOW_UPS.size(), distinct.size()));

    const std::vector<int> m45 = minutes_of(schedule(45)), m60 = minutes_of(schedule(60));
    checks.report("phase budgets add up; deep dives get a third of a 45-minute interview",
                  sum_of(m45) == 45 && sum_of(m60) == 60 && PHASES[4].name == "Deep dives" && m45[4] == 15,
                  f("45: {}, 60: {}", m45, m60));

    std::set<int> covered;
    bool same = true;
    for (int seed = 0; seed < 500; ++seed) covered.insert(pick_problem(seed).number());
    for (int seed = 0; seed < 50; ++seed)
        same &= pick_problem(seed).number() == pick_problem(seed).number() && draw_probes(seed) == draw_probes(seed);
    checks.report("seeded picks are reproducible and cover every problem", same && covered.size() == PROBLEMS.size(),
                  f("500 seeds cover {}/{}", covered.size(), PROBLEMS.size()));

    check_mock_rubric(checks);

    const std::vector<int> minutes = minutes_of(deep_dive_schedule());
    bool probed = true;
    for (const DeepDivePhase& p : DEEP_DIVE) probed &= p.probes.size() >= 2;
    for (int seed = 0; seed < 20; ++seed) probed &= draw_deep_dive_probes(seed) == draw_deep_dive_probes(seed);
    checks.report("deep-dive drill: 45-minute budget, >= 2 probes per phase, seeded probes",
                  sum_of(minutes) == 45 && probed, f("{} phases: {}", minutes.size(), minutes));
}

// ---------------------------------------------------------------- 5. estimation drill

void check_drill(Checks& checks) {
    checks.section("5. Estimation drill");
    double worst = 0;
    for (int seed = 0; seed < 300; ++seed) {
        const DrillProblem p = make_problem(seed);
        const Estimate e = solve(p);
        const double writes = p.dau * p.writes_per_user / 86'400, reads = p.dau * p.reads_per_user / 86'400;
        const auto compare = [&](double chain, double again) { worst = std::max(worst, std::fabs(chain / again - 1)); };
        compare(e.peak_qps, (writes + reads) * p.peak_factor);
        compare(e.storage_tb_year, writes * p.write_bytes * 3 * 31'536'000 / 1e12);  // seconds in a year
        compare(e.egress_gbps, reads * p.read_bytes / 125e6);                        // 1 Gbit = 125 MB
    }
    checks.report("estimation chain == per-second recomputation", worst < 1e-9,
                  f("300 seeded problems, worst relative diff {:.1e}", worst));

    struct Graded {
        double answer, reference;
        std::string want;
    };
    const std::vector<Graded> cases = {{100, 100, "on target"},
                                       {190, 100, "on target"},
                                       {100, 190, "on target"},
                                       {500, 100, "right order of magnitude"},
                                       {20, 100, "right order of magnitude"},
                                       {2'000, 100, "off"},
                                       {0, 100, "off"}};
    checks.report(
        "grader: <= 2x on target, <= 10x order of magnitude, else off",
        std::all_of(cases.begin(), cases.end(), [](const Graded& g) { return grade(g.answer, g.reference) == g.want; }),
        f("{} cases incl. both directions", cases.size()));

    const NewsFeed feed = newsfeed();
    checks.report("news-feed numbers are self-consistent (same assumptions as interviews/05)",
                  std::fabs(feed.fanout_qps - feed.post_qps * 200) < 1e-6 && std::fabs(feed.read_write - 25) < 1e-9 &&
                      std::fabs(feed.timeline_gb - 6'400) < 1e-6,
                  f("{:,.0f} posts/s x 200 = {:,.0f} inserts/s, read:write {:.0f}:1, timelines {:,.0f} GB",
                    feed.post_qps, feed.fanout_qps, feed.read_write, feed.timeline_gb));

    const double capacity = feed.fanout_qps_peak, tick = 0.001;
    const auto seconds_to_push = [&](double followers, double share) {  // in 1 ms ticks at the allowed share
        double pushed = 0, t = 0;
        while (pushed < followers - 1e-6) pushed += share * capacity * tick, t += tick;
        return t;
    };
    const double loose = celebrity_threshold(capacity, 0.10, 5), strict = celebrity_threshold(capacity, 0.01, 1);
    worst = std::max(std::fabs(seconds_to_push(loose, 0.10) - 5), std::fabs(seconds_to_push(strict, 0.01) - 1));
    checks.report("celebrity threshold = share x capacity x window (tick simulation)", worst < 2 * tick,
                  f("10% for 5 s -> {:,.0f} followers, 1% for 1 s -> {:,.0f}; a 50x budget gap", loose, strict));

    std::vector<double> ratios, independent;
    for (int seed = 0; seed < 400; ++seed)
        if (const DrillProblem p = make_problem(seed); p.scenario == "chat")
            ratios.push_back(solve(p).read_write_ratio);
    Random rng(5);
    for (std::size_t i = 0; i < ratios.size(); ++i) {
        const double reads = rng.uniform(20, 80), writes = rng.uniform(20, 80);
        independent.push_back(reads / writes);
    }
    const auto [least, most] = std::minmax_element(ratios.begin(), ratios.end());
    const auto write_heavy = std::count_if(independent.begin(), independent.end(), [](double r) { return r < 1; });
    checks.report(
        "chat reads = writes x recipients (read:write in [1.2, 5]); negative control: independent draws give "
        "write-heavy chat",
        *least >= 1.2 - 1e-9 && *most <= 5 + 1e-9 && write_heavy > static_cast<i64>(independent.size()) / 4,
        f("{} chat problems, ratio {:.2f}-{:.2f}:1; independent draws < 1:1 in {}/{}", ratios.size(), *least, *most,
          write_heavy, independent.size()));
}

int main() {
    Checks checks("Principal");
    check_cost(checks);
    check_capacity(checks);
    check_matrix(checks);
    check_mock(checks);
    check_drill(checks);
    return checks.finish();
}
