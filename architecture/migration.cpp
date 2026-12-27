/// Move 2,000 live keys to a new store twice, once naively and once with CDC, and count the keys on
/// which the two stores disagree (migration.hpp explains both strategies).
///
///     ./run architecture/migration
#include "architecture/migration.hpp"

using namespace architecture;

int main() {
    const MigrationConfig cfg;
    print("{:,} keys, {} writes/tick ({:.0%} deletes, {:.0%} to the hottest {:.0%} of keys), migration starts at tick {}, cutover at tick {}, new-store write failure rate {:.0%}\n",
          cfg.keys, cfg.writes_per_tick, cfg.delete_fraction, cfg.hot_share(), cfg.hot_keys, cfg.start, cfg.cutover, cfg.p_fail);
    for (const auto run : {run_naive, run_cdc}) {
        const MigrationResult r = run(cfg, 5);
        print("{}:", r.strategy);
        print("   backfill finished at tick {}; divergent keys at ticks 20/60/72/89/119 (CDC consumer down {}-{}): {}/{}/{}/{}/{}", r.backfill_done_tick,
              cfg.cdc_pause.first, cfg.cdc_pause.second - 1, r.timeline[20], r.timeline[60], r.timeline[72], r.timeline[89], r.timeline[119]);
        print("   lost dual writes {}, stale backfill overwrites {} (resurrected deletes {}), CDC retries {}, max CDC lag {}", r.lost_writes,
              r.stale_overwrites, r.resurrected, r.cdc_retries, r.max_lag);
        const double rate = static_cast<double>(r.shadow_mismatches) / std::max(1, r.shadow_reads);
        print("   shadow reads {:,}: unexplained mismatches {} ({:.2%}), explained by CDC lag {}; verification repaired {}; final divergence {}\n",
              r.shadow_reads, r.shadow_mismatches, rate, r.shadow_lagging, r.repaired, r.final_divergence);
    }
}
