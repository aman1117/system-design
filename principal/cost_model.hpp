#pragma once
/// @file
/// A small total-cost-of-ownership (TCO) calculator for cloud architectures.
///
/// What it builds: a price table (approximate 2024 us-east-1 list prices, illustrative only), tiered
/// egress pricing, compute pricing under on-demand vs 1-year vs 3-year commitments, a monthly bill
/// for three sample architectures, the commitment break-even utilization, and a build-vs-buy
/// cumulative cost comparison.
///
/// Key idea: in an interview, "cost" is not a vibe, it is four multiplications. Compute is
/// instance-hours x rate, storage is GB-months x rate, transfer is GB x a *tiered* rate, and requests
/// are count x rate per thousand. Once you write the four lines down, the dominant term jumps out,
/// and it is very often egress or cross-AZ transfer, not the servers you spent 20 minutes drawing.
///
/// PRICES ARE ILLUSTRATIVE. They approximate public 2024 us-east-1 list prices so the *proportions*
/// are realistic; real bills depend on region, negotiated discounts, free tiers and the month you
/// read this. Re-check current pricing before quoting a number at work.
///
/// cost_model.cpp prints the bills; principal_check.cpp (section 1) checks every function here.

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

#include "common/fmt.hpp"

namespace principal {

using namespace lab;

// ---------------------------------------------------------------- prices

inline constexpr double HOURS_PER_MONTH = 730;    // 8,760 h / 12
inline constexpr double ENGINEER_YEAR = 250'000;  // fully loaded cost of one engineer-year: an assumption

/// Approximate 2024 us-east-1 list prices (USD). Illustrative: re-check before you rely on them.
struct Prices {
    double general_hr = 0.192;      ///< 4 vCPU / 16 GiB general-purpose VM (m6i.xlarge class)
    double memory_hr = 0.252;       ///< 4 vCPU / 32 GiB memory-optimized VM (r6i.xlarge class)
    double block_gb_month = 0.08;   ///< network block storage (gp3 class)
    double get_per_1k = 0.0004;     ///< object GET requests
    double put_per_1k = 0.005;      ///< object PUT requests
    double cross_az_gb = 0.02;      ///< inter-AZ transfer: 0.01 out + 0.01 in
    double cdn_req_per_10k = 0.01;  ///< CDN HTTPS requests
};
inline constexpr Prices PRICES{};

/// One step of a tiered price list. Sizes use decimal units (1 TB = 1,000 GB): close enough here.
struct Tier {
    std::optional<double> size_gb;  ///< empty in the last tier, which takes all the rest
    double price;                   ///< $ per GB
};
using Tiers = std::vector<Tier>;
inline constexpr std::nullopt_t THE_REST = std::nullopt;
inline const Tiers INTERNET_EGRESS_TIERS = {{10'000, 0.09}, {40'000, 0.085}, {100'000, 0.07}, {THE_REST, 0.05}};
inline const Tiers CDN_EGRESS_TIERS = {{10'000, 0.085},  {40'000, 0.080},    {100'000, 0.060}, {350'000, 0.040},
                                       {524'000, 0.030}, {4'000'000, 0.025}, {THE_REST, 0.020}};
inline const Tiers OBJECT_STORAGE_TIERS = {{50'000, 0.023}, {450'000, 0.022}, {THE_REST, 0.021}};  // $/GB-month

/// Total $ for `gb` under a tiered price list.
/// Marginal, like a tax bracket: each GB pays the price of the tier it falls in, so the bill is
/// continuous and never decreases with usage (it is not "the whole volume at one rate").
/// Graded by principal_check.cpp section 1: "tiered egress == GB-by-GB brute force", "== clamp
/// formulation", "1 PB egress" and "more usage never lowers the bill". Explained in README section 10.
inline double tiered_cost(double gb, const Tiers& tiers) {
    double cost = 0, remaining = gb;
    for (const Tier& t : tiers) {
        const double chunk = t.size_gb ? std::min(remaining, *t.size_gb) : remaining;
        cost += chunk * t.price;
        remaining -= chunk;
        if (remaining <= 0) break;
    }
    return cost;
}

// ---------------------------------------------------------------- compute: on demand or committed

/// A way to pay for compute. A commitment lowers the hourly rate but bills every hour of its term.
struct Commitment {
    std::string name;
    double factor;  ///< hourly rate as a fraction of on-demand (typical no-upfront terms)
    bool only_used_hours = false;
};
inline const Commitment ON_DEMAND{"on_demand", 1.0, true};
inline const Commitment RESERVED_1Y{"reserved_1y", 0.62};
inline const Commitment RESERVED_3Y{"reserved_3y", 0.40};

/// How many VMs of each kind run all month.
struct Instances {
    int general = 0, memory = 0;
};
/// Commitments discount compute only.
inline double compute_cost(const Instances& n, const Commitment& c = ON_DEMAND, double hours = HOURS_PER_MONTH) {
    return (PRICES.general_hr * n.general + PRICES.memory_hr * n.memory) * hours * c.factor;
}

/// Monthly cost of one instance slot that is needed for a fraction `utilization` of the month.
inline double cost_at_utilization(double rate_hr, double utilization, const Commitment& c) {
    return rate_hr * HOURS_PER_MONTH * (c.only_used_hours ? utilization : c.factor);
}
/// The utilization u above which the commitment is cheaper. On demand costs u * rate, the commitment
/// factor * rate whatever you use, so they are equal at u = factor.
inline double commitment_breakeven(const Commitment& c) { return c.factor; }

// ---------------------------------------------------------------- the monthly bill

struct Architecture {
    std::string name;
    Instances instances = {};
    double block_gb = 0;
    double object_gb = 0;
    double object_gets = 0;
    double object_puts = 0;
    double internet_egress_gb = 0;
    double cdn_egress_gb = 0;
    double cdn_requests = 0;
    double cross_az_gb = 0;
    std::string note = "";
};

/// The lines of the bill are what you would say out loud, in this order.
inline const std::array<std::string, 5> CATEGORIES = {"compute", "storage", "requests", "egress", "cross_az"};
/// $ per month for each of the CATEGORIES.
using Bill = std::array<double, 5>;

inline Bill monthly_bill(const Architecture& a, const Commitment& c = ON_DEMAND) {
    return {compute_cost(a.instances, c),
            a.block_gb * PRICES.block_gb_month + tiered_cost(a.object_gb, OBJECT_STORAGE_TIERS),
            a.object_gets / 1'000 * PRICES.get_per_1k + a.object_puts / 1'000 * PRICES.put_per_1k +
                a.cdn_requests / 10'000 * PRICES.cdn_req_per_10k,
            tiered_cost(a.internet_egress_gb, INTERNET_EGRESS_TIERS) + tiered_cost(a.cdn_egress_gb, CDN_EGRESS_TIERS),
            a.cross_az_gb * PRICES.cross_az_gb};
}

/// 10B redirects/month (~3,800/s average); a few TB of link data.
inline Architecture url_shortener() {
    const double redirects = 10e9;
    return {.name = "URL shortener",
            .instances = {.general = 12, .memory = 6},           // app tier + cache + 3-node DB
            .block_gb = 3 * 2'000,                               // 2 TB DB, 3 replicas
            .internet_egress_gb = redirects * 500 / 1e9,         // ~500 B per 301 response
            .cross_az_gb = redirects * (2.0 / 3) * 1'000 / 1e9,  // 2/3 of cache/DB calls cross an AZ
            .note = "egress is tiny: a redirect is ~500 bytes; compute dominates"};
}

/// 10M DAU, each views ~100 photos/day at ~200 KB via a CDN; 500 TB of originals.
inline Architecture photo_sharing() {
    const double views = 10e6 * 100 * 30;
    return {.name = "Photo sharing",
            .instances = {.general = 40, .memory = 10},
            .block_gb = 3 * 5'000,
            .object_gb = 500'000,
            .object_gets = views * 0.05,       // 5% CDN miss goes to origin
            .object_puts = 10e6 * 2 * 30 * 3,  // 2 uploads/user/day, 3 sizes each
            .cdn_egress_gb = views * 200e3 / 1e9,
            .cdn_requests = views,
            .cross_az_gb = 50'000,
            .note = "CDN egress dominates; per-request CDN fees are second"};
}

/// A Kafka-like log: 200 MB/s ingest, replication factor 3 over 3 AZs, 2 consumer groups, 7-day
/// retention on block storage.
inline Architecture event_pipeline() {
    const double ingest_gb = 0.2 * 86'400 * 30;  // per month
    // A random one of the 3 AZs is another one 2 times out of 3. So producer -> leader crosses an AZ
    // 2/3 of the time and so does each consumer group; leader -> 2 followers always does.
    const double crossings = 2.0 / 3 + 2 + 2 * (2.0 / 3);
    return {.name = "Event pipeline",
            .instances = {.memory = 24},
            .block_gb = 0.2 * 86'400 * 7 * 3,
            .cross_az_gb = ingest_gb * crossings,
            .note = "cross-AZ replication and consumer traffic is the surprise line"};
}

inline std::vector<Architecture> sample_architectures() { return {url_shortener(), photo_sharing(), event_pipeline()}; }

// ---------------------------------------------------------------- build vs buy

struct BuildOrBuy {
    double build_eng_years;    ///< work until the first version ships
    double run_fte;            ///< engineers who then keep it running, forever
    double build_infra_month;  ///< $ of infrastructure per month once it ships
    double buy_month;          ///< $ of subscription per month
    int team = 3;              ///< engineers who build it
    /// The product needs the capability now, so the build path ALSO pays the vendor until the build
    /// ships: the usual case, and a much later break-even.
    bool vendor_during_build = false;
};
struct CostCurves {
    std::vector<double> build, buy;  ///< cumulative $ after month 1, 2, ...
    std::optional<int> breakeven;    ///< first month after shipping in which building is no dearer
};

/// Cumulative cost of both paths. Building costs a team until the engineer-years are spent, then the
/// run team plus infrastructure forever; buying costs a subscription from month 1.
inline CostCurves build_vs_buy(const BuildOrBuy& o, int months) {
    const int build_months = std::max(1, static_cast<int>(std::ceil(12 * o.build_eng_years / o.team)));
    const double engineer_month = ENGINEER_YEAR / 12;
    CostCurves c;
    double build = 0, buy = 0;
    for (int m = 1; m <= months; ++m) {
        build += m <= build_months ? o.team * engineer_month + (o.vendor_during_build ? o.buy_month : 0)
                                   : o.run_fte * engineer_month + o.build_infra_month;
        buy += o.buy_month;
        c.build.push_back(build);
        c.buy.push_back(buy);
        if (!c.breakeven && m > build_months && build <= buy) c.breakeven = m;
    }
    return c;
}

inline std::string usd(double x) { return f("${:,.0f}", x); }

}  // namespace principal
