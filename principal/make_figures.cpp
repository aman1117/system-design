/// Draws every picture in principal/README.md from the module's own code.
///
///     ./run principal/make_figures
#include <numbers>

#include "common/plot.hpp"
#include "common/text.hpp"
#include "principal/capacity.hpp"
#include "principal/cost_model.hpp"
#include "principal/mock_interview.hpp"
#include "principal/tradeoff_matrix.hpp"

using namespace principal;
using namespace lab::plot;

const std::vector<std::string> COLORS = {"#4C72B0", "#55A868", "#C44E52", "#8172B2", "#CCB974", "#64B5CD"};

void time_allocation() {
    Figure fig(10.5, 3.1);
    Axes& ax = fig.axes();
    for (const int row : {0, 1}) {
        const std::vector<Slot> slots = schedule(row == 0 ? 60 : 45);
        for (std::size_t i = 0; i < slots.size(); ++i) {
            const Slot& s = slots[i];
            ax.barh(Vec{1.0 * row}, Vec{1.0 * (s.stop - s.start)}, 0.8, base(s.start), color(COLORS[i]), ec("white"),
                    lw(1.5), label(row == 0 ? s.phase : ""));
            ax.text((s.start + s.stop) / 2.0, row, std::to_string(s.stop - s.start), ha("center"), va("center"),
                    color("white"), fontsize(12), bold());
        }
    }
    ax.set_yticks({0, 1}, {"60-min interview", "45-min interview"}, fontsize(11));
    ax.set_xlim(0, 60).set_xlabel("minutes since the interviewer said 'design X'");
    ax.set_title("Where the time goes: one third of the interview is deep dives");
    ax.legend(ncol(3), loc("upper center"), anchor(0.5, -0.29), fontsize(10.5), no_frame());
    fig.save("principal/images/time_allocation.svg");
}

void cost_breakdown() {
    Figure fig(12, 4.4);
    const std::vector<Axes*> panels = fig.subplots(1, 3);
    const std::vector<Architecture> samples = sample_architectures();
    for (std::size_t p = 0; p < panels.size(); ++p) {
        Axes& ax = *panels[p];
        const Bill on_demand = monthly_bill(samples[p]), committed = monthly_bill(samples[p], RESERVED_3Y);
        Vec top = {0, 0};
        for (std::size_t i = 0; i < CATEGORIES.size(); ++i) {
            const Vec part = {on_demand[i] / 1000, committed[i] / 1000};
            ax.bar(std::vector<std::string>{"on-demand", "3-yr commit"}, part, 0.55, base(top), color(COLORS[i]),
                   label(replace_all(CATEGORIES[i], "_az", "-AZ")));
            for (std::size_t b = 0; b < top.size(); ++b) top[b] += part[b];
        }
        for (std::size_t b = 0; b < top.size(); ++b)
            ax.text(static_cast<double>(b), top[b] * 1.01, f("${:,.1f}k", top[b]), ha("center"), va("bottom"), bold());
        ax.set_ylim(0, top[0] * 1.15).set_title(samples[p].name).set_ylabel("$ thousand per month");
    }
    panels[0]->legend(loc("upper right"), fontsize(10));
    fig.suptitle("Monthly bill by category (approximate 2024 us-east-1 list prices, illustrative)", fontsize(13));
    fig.save("principal/images/cost_breakdown.svg");
}

void cost_decisions() {
    Figure fig(12, 4.5);
    const std::vector<Axes*> panels = fig.subplots(1, 2);
    Axes &left = *panels[0], &right = *panels[1];

    const Vec used = {0, 1};  // three straight lines
    const auto monthly = [&](const Commitment& c) {
        Vec cost;
        for (const double u : used) cost.push_back(cost_at_utilization(PRICES.general_hr, u, c));
        return cost;
    };
    left.plot(Vec{0, 100}, monthly(ON_DEMAND), color(COLORS[0]), lw(2), label("on-demand (pay per hour used)"));
    const std::vector<std::pair<Commitment, std::string>> commitments = {{RESERVED_1Y, "1-year commitment"},
                                                                         {RESERVED_3Y, "3-year commitment"}};
    for (std::size_t i = 0; i < commitments.size(); ++i) {
        const auto& [c, name] = commitments[i];
        const std::string col = COLORS[1 + i];
        const double percent = 100 * commitment_breakeven(c);
        left.plot(Vec{0, 100}, monthly(c), color(col), lw(2), label(name));
        left.vline(percent, 0, cost_at_utilization(PRICES.general_hr, 0, c), color(col), ls(":"), lw(1.4));
        left.text(percent + 1.5, 14, f("break-even\n{:.0f}%", percent), color(col), fontsize(10.5));
    }
    left.set_ylim(0, 160).set_xlabel("share of the month the instance is needed (%)");
    left.set_ylabel("$ per month for one 4-vCPU instance")
        .set_title("Commit only for the baseline you will surely use");
    left.legend(loc("upper left"), fontsize(10));

    const int horizon = 156;
    BuildOrBuy choice{.build_eng_years = 3, .run_fte = 1.5, .build_infra_month = 8'000, .buy_month = 45'000};
    const CostCurves waits = build_vs_buy(choice, horizon);
    choice.vendor_during_build = true;
    const CostCurves pays_both = build_vs_buy(choice, horizon);
    const auto millions = [](Vec v) {
        for (double& x : v) x /= 1e6;
        return v;
    };
    const ArrD months = arange(1.0, horizon + 1.0);
    right.plot(months, millions(waits.build), color(COLORS[3]), lw(2),
               label("build (3 eng-years, then 1.5 FTE + infra)"));
    right.plot(months, millions(pays_both.build), "--", color(COLORS[3]), lw(2),
               label("build, paying the vendor until it ships (month 12)"));
    right.plot(months, millions(waits.buy), color("#b8963e"), lw(2), label("buy ($45k/month vendor)"));
    const int first = waits.breakeven.value(), second = pays_both.breakeven.value();
    for (const int month : {first, second})
        right.vline(month, 0, waits.buy[month - 1] / 1e6, color("#777777"), ls(":"), lw(1.4));
    right.text(first + 2, 0.25, f("break-even\nmonth {}", first), fontsize(10.5));
    right.text(second - 2, 0.25, f("break-even\nmonth {}", second), ha("right"), fontsize(10.5));
    right.set_ylim(0, 9).set_xlabel("months from decision").set_ylabel("cumulative cost ($ million)");
    right.set_title("Build vs buy: month 49, or 143 if the vendor runs meanwhile");
    right.legend(loc("upper left"), fontsize(10));
    fig.save("principal/images/cost_decisions.svg");
}

void capacity_forecast() {
    const std::vector<double> history = sample_history();
    const Growth fit = fit_growth(history);
    const int past = static_cast<int>(history.size());
    const std::vector<double> future = forecast(fit.base_peak * std::pow(1 + fit.monthly, past), fit.monthly, 24);
    const std::vector<int> bought = procurement(future, 1'000, 3);
    std::vector<int> just_in_time;
    for (const double v : future) just_in_time.push_back(plan(v, 1'000).total);
    const auto thousands = [](Vec v) {
        for (double& x : v) x /= 1000;
        return v;
    };
    // One server handles 1,000 QPS, so n servers handle n thousand: 0.6 n at the target utilization.
    const auto usable = [](const std::vector<int>& servers, double utilization) {
        Vec out;
        for (const int n : servers) out.push_back(n * utilization);
        return out;
    };

    Figure fig(12, 4.9);
    Axes& ax = fig.axes();
    const ArrD before = arange(0.0, past), after = arange(1.0 * past, past + 24.0);
    ax.plot(before, thousands(history), "o", color(COLORS[0]), ms(4.5), label("history: monthly peak QPS"));
    ax.plot(before, thousands(forecast(fit.base_peak, fit.monthly, past, fit.seasonal)), color(COLORS[0]), lw(1.2),
            label(f("fit: {:.1f}%/month growth x seasonality", 100 * fit.monthly)));
    ax.plot(after, thousands(future), color(COLORS[2]), lw(2.4), label("forecast peak QPS"));
    ax.step(after, usable(bought, 0.6), where("post"), color(COLORS[1]), lw(2.4),
            label("usable capacity at 60% (quarterly orders, 3-month lead)"));
    ax.step(after, usable(just_in_time, 0.6), where("post"), color(COLORS[1]), lw(1.2), ls("--"),
            label("usable capacity if you could buy just in time"));
    ax.step(after, usable(bought, 1.0), where("post"), color("#777777"), lw(1.3), ls(":"),
            label("raw capacity (100% of every server)"));
    ax.axvline(past - 0.5, color("black"), lw(0.9)).text(past, 470, "today", fontsize(11));
    ax.set_ylim(0, 520).set_xlabel("month").set_ylabel("thousand requests per second");
    ax.set_title("Capacity plan: forecast with growth + seasonality, then buy ahead of the peak");
    ax.legend(loc("upper left"), fontsize(10));
    fig.save("principal/images/capacity_forecast.svg");
}

void headroom_tax() {
    Figure fig(12, 4.7);
    const std::vector<Axes*> panels = fig.subplots(1, 2);
    Axes &left = *panels[0], &right = *panels[1];

    struct Config {
        std::string name, color, style;
        PlanOptions options;
    };
    const std::vector<Config> configs = {
        {"N+0, 1 zone", COLORS[0], "-", {.spares = 0, .zones = 1}},
        {"N+2, 1 zone", COLORS[1], "-", {.zones = 1}},
        {"N+2, 3 zones, policy B: survive a zone at 85%", COLORS[2], "-", {}},
        {"N+2, 2 zones, policy B: survive a zone at 85%", COLORS[3], "-", {.zones = 2}},
        {"N+2, 3 zones, policy A: stay at the target", COLORS[2], "--", {.policy = Policy::A}}};
    for (Config c : configs) {
        Vec percent, servers;
        for (int u = 40; u <= 95; ++u) {
            c.options.target_util = u / 100.0;
            percent.push_back(u);
            servers.push_back(plan(50'000, 1'000, c.options).total);
        }
        left.plot(percent, servers, color(c.color), ls(c.style), lw(1.9), label(c.name));
    }
    left.axhline(50, color("black"), ls(":"), lw(1.1))
        .text(40, 47, "50 servers = 100% busy at peak", va("top"), fontsize(10));
    left.set_ylim(38, 215).set_xlabel("target utilization at peak (%)").set_ylabel("servers for 50k QPS (1k QPS each)");
    left.set_title("The headroom tax").legend(loc("upper right"), fontsize(10));

    const std::vector<int> spares = {1, 2, 3, 5};
    for (std::size_t i = 0; i < spares.size(); ++i) {
        Vec fleet, hours;
        for (int n = 5; n <= 400; n += 5) {
            const double h = overload_probability(n, spares[i], 0.01) * 8760;
            if (h < 1e-3) continue;  // below the axis
            fleet.push_back(n);
            hours.push_back(h);
        }
        right.plot(fleet, hours, color(COLORS[i]), lw(1.9), label(f("N+{}", spares[i])));
    }
    right.axhline(8.76, color("#777777"), ls(":"), lw(1.1))
        .text(400, 6.5, "0.1% of hours", ha("right"), va("top"), fontsize(10));
    right.set_yscale("log").set_ylim(1e-3, 1e4).set_xlim(0, 410);
    right.set_xlabel("fleet size (servers), each down 1% of hours").set_ylabel("hours/year below planned headroom");
    right.set_title("A fixed N+2 does not scale with the fleet").legend(loc("lower right"), fontsize(10));
    fig.save("principal/images/headroom_tax.svg");
}

void decision_tornado() {
    const Decision d = ledger_decision();
    struct Row {
        Swing swing;
        std::string note;
    };
    std::vector<Row> rows;
    const std::vector<Swing> swings = tornado(d);
    for (std::size_t k = 0; k < swings.size(); ++k) {
        const FlipInterval r = flip_interval(d, static_cast<int>(k));
        std::vector<std::string> flips;
        if (r.lo_winner) flips.push_back(f("w < {:.2f}", r.lo));
        if (r.hi_winner) flips.push_back(f("w > {:.2f}", r.hi));
        rows.push_back({swings[k], f("w = {:.0f}: {}", d.weights[k],
                                     flips.empty() ? "never flips" : "flips if " + join(flips, " or "))});
    }
    const auto length = [](const Row& r) { return std::fabs(r.swing.high - r.swing.low); };
    std::stable_sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) { return length(a) < length(b); });

    Figure fig(12.5, 4.7);
    const std::vector<Axes*> panels = fig.subplots(1, 2, {.width_ratios = {1.5, 1}, .height_ratios = {}});
    Axes &left = *panels[0], &right = *panels[1];
    Vec at;
    std::vector<std::string> names;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const double y = static_cast<double>(i);
        left.barh(Vec{y + 0.18}, Vec{rows[i].swing.high}, 0.36, color(COLORS[2]), label(i == 0 ? "weight +50%" : ""));
        left.barh(Vec{y - 0.18}, Vec{rows[i].swing.low}, 0.36, color(COLORS[0]), label(i == 0 ? "weight -50%" : ""));
        left.text(0.74, y, rows[i].note, va("center"), fontsize(10.5));
        at.push_back(y);
        names.push_back(rows[i].swing.criterion);
    }
    left.set_yticks(at, names, fontsize(10.5)).set_xticks({0, 0.2, 0.4, 0.6}).set_xlim(0, 1.13).set_ylim(-1.15, 5.5);
    left.set_xlabel("Postgres's lead over the runner-up (weighted score points)");
    left.set_title("Tornado: which weight could change the decision?");
    left.legend(loc("lower right"), ncol(2), fontsize(10));

    const Vec weights_only = win_probability(d), scores_too = win_probability(d, {.score_noise = 0.75});
    Vec x, before, after;
    std::vector<std::string> options;
    for (std::size_t i = 0; i < d.options.size(); ++i) {
        x.push_back(static_cast<double>(i));
        before.push_back(100 * weights_only[i]);
        after.push_back(100 * scores_too[i]);
        options.push_back(d.options[i]);
        options.back().replace(options.back().find(' '), 1, "\n");
        right.text(x[i] - 0.2, before[i] + 1, f("{:.0f}%", before[i]), ha("center"), va("bottom"), fontsize(10.5));
        right.text(x[i] + 0.2, after[i] + 1, f("{:.0f}%", after[i]), ha("center"), va("bottom"), fontsize(10.5));
    }
    const auto shifted = [&](double dx) {
        Vec out = x;
        for (double& v : out) v += dx;
        return out;
    };
    right.bar(shifted(-0.2), before, 0.4, color(COLORS[1]), label("weights uncertain (about ±35%)"));
    right.bar(shifted(0.2), after, 0.4, color(COLORS[3]), label("+ scores uncertain (sd 0.75)"));
    right.set_xticks(x, options, fontsize(10.5)).set_ylim(0, 112).set_yticks({0, 20, 40, 60, 80, 100});
    right.set_ylabel("% of 20,000 trials won").set_title("How confident is the decision?");
    right.legend(loc("upper right"), fontsize(10));
    fig.save("principal/images/decision_tornado.svg");
}

/// A radar chart: signal i is the direction i/7 of a full turn clockwise from the top, and a score is
/// the distance from the centre.
void level_radar() {
    const auto place = [](double i, double r) {
        const double angle = 2 * std::numbers::pi * i / static_cast<double>(SIGNALS.size());
        return Point{r * std::sin(angle), r * std::cos(angle)};
    };
    Figure fig(8.6, 7);
    Axes& ax = fig.axes();
    ax.axis_off().set_aspect_equal().set_xlim(-5.6, 5.6).set_ylim(-4.6, 4.9);
    const std::vector<std::string> rings = {"1 rescue", "2 prompted", "3 solid", "4 reframes"};
    for (std::size_t r = 1; r <= rings.size(); ++r) {
        ax.circle(0, 0, static_cast<double>(r), ec(r == 4 ? "#777777" : "#cccccc"), lw(1));
        ax.text(0, -static_cast<double>(r), rings[r - 1], ha("center"), va("center"), fontsize(10), color("#555555"),
                bbox("white", "none", 0.15), zorder(4));
    }
    for (std::size_t i = 0; i < SIGNALS.size(); ++i) {
        const auto [x, y] = place(static_cast<double>(i), 4);
        const auto [tx, ty] = place(static_cast<double>(i), 4.25);
        ax.plot({0, x}, {0, y}, color("#cccccc"), lw(0.9));
        const std::string name = replace_all(replace_all(SIGNALS[i], " / ", " /\n"), " & ", " &\n");
        const std::string side = std::fabs(tx) < 0.1 ? "center" : tx > 0 ? "left" : "right";
        const std::string edge = ty > 3.5 ? "bottom" : ty < -3 ? "top" : "center";
        ax.text(tx, ty, name, ha(side), va(edge), fontsize(12));
    }
    const auto outline = [&](const std::vector<int>& scores) {
        std::vector<Point> corners;
        for (std::size_t i = 0; i < scores.size(); ++i) corners.push_back(place(static_cast<double>(i), scores[i]));
        return corners;
    };
    // The bars share edges, so the first ones get wider lines that stay visible under the next.
    std::vector<Handle> key;
    for (std::size_t i = 0; i < LEVELS.size(); ++i) {
        const double width = std::array{6.5, 4.2, 1.8}[i];
        ax.polygon(outline(LEVELS[i].bar), fc("none"), ec(COLORS[i]), lw(width),
                   zorder(2 + 0.1 * static_cast<double>(i)));
        key.push_back(line_handle(LEVELS[i].name + " (minimum per signal)", color(COLORS[i]), lw(width)));
    }
    ax.polygon(outline(bar_example(LEVELS[2])), fc("none"), ec(COLORS[2]), lw(1.6), ls("--"));
    key.push_back(line_handle("principal example: + any two more 4s", color(COLORS[2]), lw(1.6), ls("--")));
    ax.set_title("The bar per level on 7 signals (rubric in mock_interview.hpp)");
    ax.legend(key, ncol(2), loc("upper center"), anchor(0.5, 0.0), fontsize(11), no_frame());
    fig.save("principal/images/level_radar.svg");
}

int main() {
    print("Drawing principal/ figures");
    time_allocation();
    cost_breakdown();
    cost_decisions();
    capacity_forecast();
    headroom_tax();
    decision_tornado();
    level_radar();
}
