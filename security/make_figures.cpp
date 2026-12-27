/// Draw every figure of security/README.md (saved to security/images/) from the module's own code. Every
/// run draws the same pictures.
///
///     password_cost         attacker time-to-crack vs work factor, and the defender's CPU bill
///     token_tradeoffs       access-token TTL: revocation exposure vs refresh load; stolen refresh tokens
///                           under three rotation policies
///     zanzibar_fanout       Check dispatches vs group nesting depth: no cache, cache, Leopard
///     new_enemy             stale-snapshot violations vs replica lag, and the cost of zookies
///     envelope_rotation     bytes touched by a key rotation: re-encrypt vs re-wrap
///     credential_stuffing   accounts compromised as defence layers are added, two botnets
///     merkle_proofs         inclusion / consistency proof size vs log size, vs a hash chain
///     security_plane        a JWKS outage under three cache policies; CA outage vs certificate lifetime
///                           (simulated fleet on the closed form)
///
///     ./run security/make_figures
#include "common/plot.hpp"
#include "security/abuse.hpp"
#include "security/audit_log.hpp"
#include "security/degraded.hpp"
#include "security/envelope.hpp"
#include "security/passwords.hpp"
#include "security/tokens.hpp"
#include "security/zanzibar.hpp"

using namespace security;
using namespace lab::plot;

const std::string BLUE = "#1f77b4", ORANGE = "#e8710a", GREEN = "#2a9134", RED = "#d62728", PURPLE = "#7b52ab",
                  GREY = "#777777";

void save(Figure& fig, const std::string& name) { fig.save("security/images/" + name + ".svg"); }

/// fn at every x: the heights of a curve.
template <class X, class F>
Vec at_each(const std::vector<X>& xs, F fn) {
    Vec ys;
    for (const X& x : xs) ys.push_back(fn(x));
    return ys;
}
/// Tick labels without powers of ten: 0.01, 1, 1,000, 1M.
std::string plain(double v) {
    if (v >= 1e6) return f("{:,g}M", v / 1e6);
    return v >= 1 ? f("{:,.0f}", v) : f("{:g}", v + 0.0);  // adding 0 turns -0 into 0
}
std::string percent(double v) { return f("{:.0f}%", v + 0.0); }

// ---------------------------------------------------------------- 1. passwords

/// PBKDF2-HMAC-SHA256 iterations per second of one server core. ./run security/passwords measures yours.
const double ITERATIONS_PER_CORE_S = 1.6e6;

void password_cost() {
    const Vec iterations = logspace(0, 7, 50).vec();
    Figure fig(13, 5.4);
    const auto ax = fig.subplots(1, 2);
    Axes &attacker = *ax[0], &defender = *ax[1];

    const auto attack = [&](double bits, const std::string& c, const std::string& name) {
        const auto years = [&](double n) { return years_to_crack(bits, attacker_guesses_per_s(1) / n); };
        attacker.plot(iterations, at_each(iterations, years), color(c), lw(2), label(name));
        attacker.scatter({1}, {years_to_crack(bits, attacker_guesses_per_s(0))}, color(c), marker("x"), ms(8), mew(2));
    };
    attack(77.5, GREEN, "6 diceware words (77 bits)");
    attack(52.6, BLUE, "8 random printable (53 bits)");
    attack(37.6, ORANGE, "8 random lowercase (38 bits)");
    attack(20.0, RED, "top-1M breached password (20 bits)");
    attacker.axvline(600'000, color("k"), ls("--"), lw(1.2));
    attacker.text(7.5e5, 1e-12, "600k\n(OWASP 2023,\nPBKDF2)", fontsize(9.5), va("bottom"));
    const double second = 1 / SECONDS_PER_YEAR;
    attacker.set_xscale("log").set_yscale("log").xformat(plain).set_xlim(0.5, 1.5e8).set_ylim(1e-14, 1e20);
    attacker.set_yticks({1e-6 * second, second, 60 * second, 86400 * second, 1, 1e3, 1e6, 1e9, 1e12},
                        {"1 µs", "1 s", "1 min", "1 day", "1 year", "1,000 years", "1M years", "1B years", "1T years"});
    attacker.set_xlabel("PBKDF2-HMAC-SHA256 iterations (× = one plain SHA-256)");
    attacker.set_ylabel("expected time to crack ONE hash, 1 GPU").grid().legend(loc("upper left"));
    attacker.set_title("Attacker: every iteration multiplies the cost per guess");

    const auto defend = [&](int logins, const std::string& c) {
        const auto cores = [&](double n) { return logins * n / ITERATIONS_PER_CORE_S; };
        const std::string name = f("{:,} logins/s at peak: {:,.0f} cores at 600k", logins, cores(600'000));
        defender.plot(iterations, at_each(iterations, cores), color(c), lw(2), label(name));
        defender.plot({600'000}, {cores(600'000)}, "o", color(c), ms(8));
    };
    defend(10'000, PURPLE);
    defend(1'000, BLUE);
    defend(100, GREEN);
    defender.axvline(600'000, color("k"), ls("--"), lw(1.2));
    defender.axhline(1, color(GREY), ls(":"), lw(1.2));
    defender.set_xscale("log").set_yscale("log").xformat(plain).yformat(plain).set_ylim(3e-5, 3e6);
    defender.set_xlabel("PBKDF2-HMAC-SHA256 iterations").set_ylabel("CPU cores busy hashing passwords");
    defender.set_title("Defender: cores = logins/s × iterations / 1.6 million").grid().legend(loc("upper left"));
    save(fig, "password_cost");
}

// ---------------------------------------------------------------- 2. tokens

void token_tradeoffs() {
    Random rng(1);
    const Vec ttl_min = {1, 5, 15, 30, 60, 240, 720, 1440};
    Vec revocations;
    for (int i = 0; i < 20'000; ++i) revocations.push_back(rng.uniform(0, 1e7));
    const auto exposure = [&](double ttl) { return revocation_exposure(60 * ttl, revocations) / 60; };
    const auto refreshes = [](double ttl) { return 10'000'000 / (60 * ttl); };  // 10 million sessions
    Figure fig(13, 5.2);
    const auto ax = fig.subplots(1, 2);
    Axes &left = *ax[0], &right = *ax[1], &load = left.twinx();
    left.plot(ttl_min, at_each(ttl_min, exposure), "o-", color(RED), lw(2),
              label("mean exposure after a revocation (simulated)"));
    left.plot(ttl_min, ttl_min, ":", color(RED), lw(2), label("worst case = TTL"));
    load.plot(ttl_min, at_each(ttl_min, refreshes), "s--", color(BLUE), lw(2),
              label("refresh calls/s, 10M active sessions"));
    left.set_xscale("log").set_yscale("log").yformat(plain).set_ylim(0.3, 1e5).grid().legend(loc("upper left"));
    left.set_xticks(ttl_min, {"1 min", "5 m", "15 m", "30 m", "1 h", "4 h", "12 h", "24 h"});
    left.set_xlabel("access-token lifetime (TTL)").set_ylabel("minutes a revoked token still works", color(RED));
    left.set_title("Short tokens: less exposure, more refresh traffic");
    load.set_yscale("log").yformat(plain).set_ylim(80, 1e7).set_ylabel("token refreshes per second", color(BLUE));

    int position = 0;
    for (const RefreshPolicy& policy : {STATIC, ROTATE, ROTATE_AND_DETECT}) {
        Vec hours;
        for (int seed = 0; seed < 200; ++seed) hours.push_back(theft_simulation(policy, seed));
        const auto bar = [&](double x, double height, const std::string& c, const std::string& name) {
            if (position == 0) right.bar(Vec{x}, Vec{height}, 0.36, color(c), label(name));
            else right.bar(Vec{x}, Vec{height}, 0.36, color(c));
            right.text(x, height * 1.15, f("{:.1f} h", height), ha("center"), va("bottom"), fontsize(10.5));
        };
        bar(position - 0.19, average(hours), RED, "mean");
        bar(position + 0.19, *std::max_element(hours.begin(), hours.end()), ORANGE, "worst of 200");
        ++position;
    }
    right.set_xticks({0, 1, 2}, {"no rotation", "rotation,\nno reuse detection", "rotation +\nreuse detection"});
    right.set_yscale("log").yformat(plain).set_ylim(0.05, 2'000).grid(true, "y").legend(loc("upper right"));
    right.set_ylabel("hours of attacker access (7-day horizon)");
    right.set_title("A stolen refresh token, 200 simulated thefts");
    save(fig, "token_tradeoffs");
}

// ---------------------------------------------------------------- 3. nested groups

void zanzibar_fanout() {
    const Vec depths = {1, 2, 3, 4, 5, 6};
    std::vector<FanoutResult> results;
    for (const double d : depths) results.push_back(fanout_experiment(static_cast<int>(d)));
    const auto outsider = [](const FanoutResult& r) { return r.no_cache.outsider; };
    const auto member = [](const FanoutResult& r) { return r.no_cache.member; };
    const auto cached = [](const FanoutResult& r) { return r.cache.member; };
    const auto warm = [](const FanoutResult& r) { return r.cache.warm; };
    const auto leopard = [](const FanoutResult& r) { return r.leopard; };
    const auto chain = [](const FanoutResult& r) { return r.no_cache.chain; };

    Figure fig(13, 5.2);
    const auto ax = fig.subplots(1, 2);
    Axes &work = *ax[0], &latency = *ax[1];
    work.plot(depths, at_each(results, outsider), "o-", color(RED), lw(2),
              label("no cache, user NOT in the tree (explores everything)"));
    work.plot(depths, at_each(results, member), "s--", color(ORANGE), lw(2),
              label("no cache, user in the deepest group"));
    work.plot(depths, at_each(results, cached), "^-", color(BLUE), lw(2),
              label("cache, mean over 50 docs (first one cold)"));
    work.plot(depths, at_each(results, warm), "o", color(BLUE), mfc("none"), ms(13), mew(1.6),
              label("cache, warm checks"));
    work.plot(depths, at_each(results, leopard), "D-", color(GREEN), lw(2), label("Leopard index for group#member"));
    work.set_yscale("log").yformat(plain).set_ylim(1.4, 60'000).grid().legend(loc("upper left"));
    work.set_xlabel("group nesting depth d (3 subgroups in every group)");
    work.set_ylabel("dispatches per Check (log scale)");
    work.set_title("Check work vs nesting: 1 + 3 + 9 + ... + $3^d$ groups to search");

    latency.plot(depths, at_each(results, chain), "o-", color(RED), lw(2),
                 label("no index: longest dispatch chain × 1 ms per hop"));
    latency.plot(depths, at_each(results, leopard), "D-", color(GREEN), lw(2),
                 label("Leopard: doc hop + one index lookup"));
    latency.set_ylim(0, 10).grid().legend(loc("upper left"));
    latency.set_xlabel("group nesting depth d").set_ylabel("latency when branches run in parallel (ms)");
    latency.set_title("Latency grows with depth even when fan-out runs in parallel");
    save(fig, "zanzibar_fanout");
}

// ---------------------------------------------------------------- 4. the new enemy

void new_enemy() {
    const Vec lags = {5, 10, 20, 50, 100, 200, 500, 1000, 2000};
    std::vector<NewEnemyResult> stale, safe;
    for (const double lag : lags) {
        stale.push_back(new_enemy_simulation(2000, lag, false, 3));
        safe.push_back(new_enemy_simulation(2000, lag, true, 3));
    }
    const auto leaks = [](const NewEnemyResult& r) { return 100 * r.violation_rate; };
    const auto waits = [](const NewEnemyResult& r) { return 100 * r.waited_rate; };
    const auto extra = [](const NewEnemyResult& r) { return r.mean_extra_ms; };
    const auto formula = [](double lag) { return 100 * new_enemy_formula(lag); };

    Figure fig(13, 5.2);
    const auto ax = fig.subplots(1, 2);
    Axes &left = *ax[0], &right = *ax[1], &latency = right.twinx();
    left.plot(lags, at_each(stale, leaks), "o-", color(RED), lw(2),
              label("no zookie: check at the replica's snapshot"));
    const Vec fine = logspace(std::log10(5.0), std::log10(2000.0), 80).vec();
    left.plot(fine, at_each(fine, formula), "k:", lw(1.8), label("the same, from the formula"));
    left.plot(lags, at_each(safe, leaks), "s-", color(GREEN), lw(2), label("zookie: snapshot ≥ the content's version"));
    left.set_ylabel("reads that show new content to the removed user");
    left.set_title("New-enemy violations (read 0–200 ms after the ACL change)");
    right.plot(lags, at_each(safe, waits), "o-", color(BLUE), lw(2), label("checks that had to wait or be forwarded"));
    right.set_ylabel("checks that wait", color(BLUE));
    right.set_title("The price of zookies: only reads of fresh content wait");
    latency.plot(lags, at_each(safe, extra), "s--", color(PURPLE), lw(2), label("mean extra latency per check"));
    latency.set_ylim(-75, 2700).set_yticks(Vec{0, 500, 1000, 1500, 2000}).yformat(plain);
    latency.set_ylabel("mean extra latency (ms)", color(PURPLE));
    for (Axes* a : ax) {
        a->set_xscale("log").set_xticks(lags, {"5", "10", "20", "50", "100", "200", "500", "1,000", "2,000"});
        a->set_ylim(-4, 135).set_yticks(Vec{0, 20, 40, 60, 80, 100}).yformat(percent).grid();
        a->set_xlabel("mean replica lag (ms, exponential)").legend(loc("upper left"));
    }
    save(fig, "new_enemy");
    print("    mean lag     leak without zookies (formula)   wait with zookies   mean extra latency");
    for (std::size_t i = 0; i < lags.size(); ++i)
        print("    {:5.0f} ms  {:19.1f}% ({:6.1f}%)  {:17.1f}%  {:16.1f} ms", lags[i], leaks(stale[i]),
              formula(lags[i]), waits(safe[i]), extra(safe[i]));
}

// ---------------------------------------------------------------- 5. key rotation

void envelope_rotation() {
    const double object = 1 << 20;               // 1 MiB
    const Vec data = logspace(9, 15, 25).vec();  // 1 GB to 1 PB
    std::vector<RotationCost> costs;
    for (const double bytes : data)
        costs.push_back(rotation_cost(static_cast<i64>(bytes / object), static_cast<i64>(object), 1'000));
    const auto reencrypt = [](const RotationCost& c) { return static_cast<double>(c.reencrypt_data); };
    const auto rewrap_deks = [](const RotationCost& c) { return static_cast<double>(c.rewrap_deks); };
    const auto rewrap_tenants = [](const RotationCost& c) { return static_cast<double>(c.rewrap_tenant_keys); };

    KMS kms(seeded_bytes(1));
    EnvelopeStore store(kms, seeded_bytes(2));
    for (int i = 0; i < 200; ++i) store.put(f("o{}", i), f("t{}", i % 4), std::string(4096, '\0'));
    const auto measured_root = static_cast<double>(store.rotate_root());
    double measured_deks = 0;
    for (int t = 0; t < 4; ++t) measured_deks += static_cast<double>(store.rotate_tenant_key(f("t{}", t)));
    const auto measured_data = static_cast<double>(store.reencrypt_all());
    const double small = 200 * 4096;

    Figure fig(13, 5.6);
    const auto ax = fig.subplots(1, 2);
    Axes &left = *ax[0], &right = *ax[1];
    left.plot(data, at_each(costs, reencrypt), color(RED), lw(2), label("re-encrypt all data"));
    left.plot(data, at_each(costs, rewrap_deks), color(ORANGE), lw(2), label("re-wrap object DEKs"));
    left.plot(data, at_each(costs, rewrap_tenants), color(GREEN), lw(2), label("re-wrap tenant keys"));
    left.scatter({small, small, small}, {measured_data, measured_deks, measured_root}, colors({RED, ORANGE, GREEN}),
                 marker("*"), ms(14));
    left.text(small * 2.2, 500, "stars: measured on EnvelopeStore,\n200 objects of 4 KiB, 4 tenants", fontsize(9.5),
              va("center"), color(GREY));
    left.set_xscale("log").set_yscale("log").set_xlim(small / 3, 3e15).set_ylim(60, 1e19);
    left.set_xticks({1e6, 1e9, 1e12, 1e15}, {"1 MB", "1 GB", "1 TB", "1 PB"});
    left.set_yticks({1e3, 1e6, 1e9, 1e12, 1e15}, {"1 KB", "1 MB", "1 GB", "1 TB", "1 PB"});
    left.set_xlabel("data under the key (1 MiB objects, 1,000 tenants)");
    left.set_ylabel("bytes read + written by one rotation").grid().legend(loc("upper left"));
    left.set_title("Rotation cost: re-wrap keys, not data");

    const double n_objects = 100e12 / object;  // 100 TB
    const Vec seconds = {100e12 / 1e9, 2 * n_objects / 1e3, n_objects / 1e6, 2 * 1'000 / 1e3};
    right.bar(Vec{0, 1, 2, 3}, seconds, 0.76, colors({RED, ORANGE, "#b5a400", GREEN}));
    for (std::size_t i = 0; i < seconds.size(); ++i) {
        const double s = seconds[i];
        const std::string text = s >= 3600 ? f("{:.0f} h", s / 3600)
                                 : s >= 60 ? f("{:.1f} min", s / 60)
                                           : f("{:.0f} s", s);
        right.text(static_cast<double>(i), s * 1.3, text, ha("center"), va("bottom"), bold(), fontsize(11));
    }
    right.set_xticks(
        {0, 1, 2, 3},
        {"re-encrypt\nall data\n(1 GB/s)", "re-wrap every DEK\nin the KMS (2 calls\neach, 1,000 calls/s)",
         "re-wrap DEKs locally\nunder tenant keys\n(1M wraps/s)", "re-wrap 1,000\ntenant keys\nin the KMS"},
        fontsize(9.5));
    right.set_yscale("log").set_ylim(0.5, 3e6).grid(true, "y").set_ylabel("wall-clock time (log scale)");
    right.set_yticks({1, 60, 3600, 86400, 864000}, {"1 s", "1 min", "1 hour", "1 day", "10 days"});
    right.set_title("Rotating the key over 100 TB (1 MiB objects): model");
    save(fig, "envelope_rotation");
}

// ---------------------------------------------------------------- 6. credential stuffing

void stuffing_layers() {
    const Vec at = {0, 1, 2, 3, 4, 5};
    Figure fig(13.5, 5.4);
    const auto ax = fig.subplots(1, 2);
    Axes &left = *ax[0], &right = *ax[1], &users = right.twinx();
    const auto attack = [&](int ips, double shift, const std::string& c) {
        Vec x, compromised, hashes, challenged;
        for (const auto& [name, defences] : LAYERS) {
            const AttackReport r = credential_stuffing(defences, ips);
            x.push_back(at[x.size()] + shift);
            compromised.push_back(r.compromised);
            hashes.push_back(r.hash_computations);
            challenged.push_back(r.legit_challenged);
            left.text(x.back(), r.compromised * 1.12, f("{}", r.compromised), ha("center"), va("bottom"), fontsize(10));
        }
        const std::string name = f("botnet of {:,} IPs", ips);
        left.bar(x, compromised, 0.4, color(c), label(name));
        right.bar(x, hashes, 0.4, color(c), alpha(0.75), label("attempts that reached the hash, " + name));
        return challenged;
    };
    attack(100, -0.2, BLUE);
    const Vec challenged = attack(20'000, 0.2, RED);
    users.plot(at, challenged, "D", color("k"), ms(8), no_clip(),
               label("legit users challenged, botnet of 20,000 IPs"));
    left.set_yscale("log").yformat(plain).set_ylim(0.5, 5'000).set_ylabel("accounts compromised (log scale)");
    left.set_title("60,000 leaked pairs vs 50,000 accounts: layers are cumulative");
    right.set_ylim(0, 100'000).yformat(plain).set_ylabel("password hashes computed for the attacker");
    right.set_title("Server cost and user friction");
    users.set_ylim(0, 2'500).yformat(plain).set_ylabel("legitimate users challenged");
    for (Axes* a : ax) {
        a->set_xticks(
            at,
            {"none", "account\nlockout", "+ per-IP\nlimit", "+ breach\ncheck", "+ challenge", "+ MFA (50%\nenrolled)"},
            fontsize(9.5));
        a->grid(true, "y").legend(loc("upper right"));
    }
    save(fig, "credential_stuffing");
}

// ---------------------------------------------------------------- 7. Merkle proofs

void merkle_proofs() {
    std::set<int> sizes;
    for (int k = 1; k <= 16; ++k) sizes.insert({1 << k, (1 << k) + (1 << k) / 3});
    MerkleLog log;
    for (int i = 0; i < *sizes.rbegin(); ++i) log.append(be_bytes(static_cast<u64>(i), 4));
    Random rng(1);
    Vec inclusion, consistency, bound;  // the longest of 30 proofs for random entries
    for (const int n : sizes) {
        std::size_t longest_i = 0, longest_c = 0;
        for (int i = 0; i < 30; ++i) {
            const int m = static_cast<int>(rng.randrange(n));
            longest_i = std::max(longest_i, log.inclusion_proof(m, n).size());
            longest_c = std::max(longest_c, log.consistency_proof(std::max(1, m), n).size());
        }
        inclusion.push_back(static_cast<double>(longest_i));
        consistency.push_back(static_cast<double>(longest_c));
        bound.push_back(std::ceil(std::log2(n)));
    }
    Figure fig(13, 5.2);
    const auto ax = fig.subplots(1, 2);
    Axes &left = *ax[0], &right = *ax[1];
    left.plot(sizes, consistency, "s-", color(GREEN), lw(2), label("consistency proof (longest of 30)"));
    left.plot(sizes, inclusion, "o-", color(BLUE), lw(2), label("inclusion proof (longest of 30)"));
    left.plot(sizes, bound, "k:", lw(2), zorder(5), label("$\\log_2$ n, rounded up"));
    left.set_xscale("log").xformat(plain).set_yticks(Vec{0, 4, 8, 12, 16, 20}).set_ylim(0, 23);
    left.set_xlabel("entries in the log, n").set_ylabel("hashes in the proof (32 bytes each)");
    left.set_title("Merkle proofs grow with the logarithm of n").grid().legend(loc("upper left"));

    const Vec big = logspace(1, 10, 30).vec();
    const auto whole_chain = [](double n) { return 32 * n; };
    const auto one_path = [](double n) { return 32 * std::ceil(std::log2(n)); };
    const auto in_bytes = [](double hashes) { return 32 * hashes; };
    right.plot(big, at_each(big, whole_chain), color(RED), lw(2),
               label("hash chain: hash everything again (n × 32 B)"));
    right.plot(big, at_each(big, one_path), color(BLUE), lw(2), label("Merkle inclusion proof ($\\log_2$ n × 32 B)"));
    right.plot(sizes, at_each(inclusion, in_bytes), "o", color(BLUE), ms(4), label("measured on MerkleLog"));
    right.set_xscale("log").set_yscale("log").set_ylim(10, 1e15).grid().legend(loc("upper left"));
    right.set_xticks({1, 1e2, 1e4, 1e6, 1e8, 1e10}, {"1", "100", "10,000", "1M", "100M", "10B"});
    right.set_yticks({10, 1e3, 1e6, 1e9, 1e12}, {"10 B", "1 KB", "1 MB", "1 GB", "1 TB"});
    right.set_xlabel("entries in the log, n").set_ylabel("bytes a verifier must fetch");
    right.set_title("Auditing one entry: chain vs tree");
    save(fig, "merkle_proofs");
}

// ---------------------------------------------------------------- 8. the security plane is down

void security_plane() {
    Figure fig(13.5, 5.6);
    const auto ax = fig.subplots(1, 2);
    Axes &left = *ax[0], &right = *ax[1];
    const Vec outages = {0.25, 0.5, 1, 2, 4, 8, 16, 24, 36, 48};  // hours
    const auto rejected = [&](double ttl, double stale, const std::string& c) {
        const auto share = [&](double hours) {
            const VerifierOptions o{.horizon = (hours + 3) * 3600, .rate = 0.2};
            const VerifierReport r = verifier_outage(ttl, stale, false, hours * 3600, o);
            return 100.0 * r.rejected_legit / std::max(1, r.legit_in_outage);
        };
        left.plot(outages, at_each(outages, share), "o-", color(c), lw(2));
    };
    rejected(0, 0, RED);
    rejected(3600, 0, ORANGE);
    rejected(3600, 86400, GREEN);
    left.text(0.25, 104, "no cache: ask for the keys at every request", color(RED), va("bottom"), fontsize(10.5));
    left.text(1.35, 47, "cache, TTL 1 h", color(ORANGE), va("center"), fontsize(10.5));
    left.text(1.2, 4, "cache, TTL 1 h + stale-if-error 24 h", color(GREEN), va("bottom"), fontsize(10.5));
    left.axvline(24.5, color(GREEN), ls(":"), lw(1.5));
    left.text(22, 26, "TTL + stale window\nruns out here", color(GREEN), ha("right"), fontsize(10));
    left.set_xticks({0.25, 0.5, 1, 2, 4, 8, 24, 48}, {"15 min", "30 min", "1 h", "2 h", "4 h", "8 h", "24 h", "48 h"});
    left.set_xlabel("how long the IdP's JWKS endpoint is down (log scale)");
    left.set_ylabel("legitimate requests rejected during the outage");
    left.set_title(
        "Token verification while the IdP is down, failing CLOSED\n"
        "(failing OPEN rejects nothing and accepts every forgery)");

    const Vec grid = logspace(-1, 3.7, 400).vec();
    const auto fleet = [&](double lifetime, const std::string& name, const std::string& c) {
        const auto formula = [&](double hours) { return 100 * cert_expiry_formula(hours, lifetime, 0.5); };
        const auto simulated = [&](double hours) { return 100 * cert_expiry_fraction(hours, lifetime, 0.5, 5000); };
        const Vec points = at_each(Vec{0.4, 0.6, 0.75, 0.9, 1.1}, [&](double part) { return part * lifetime; });
        right.plot(grid, at_each(grid, formula), color(c), lw(2));
        right.plot(points, at_each(points, simulated), "o", color(c), mfc("white"), ms(7), mew(1.6), zorder(5));
        right.text(lifetime / 1.9, 62, name, color(c), ha("right"), va("center"), fontsize(10.5));
    };
    fleet(1, "lifetime 1 h\n(SPIRE default)", RED);
    fleet(24, "lifetime 24 h\n(Istio default)", ORANGE);
    fleet(2160, "lifetime 90 days\n(public web)", BLUE);
    right.set_xticks({0.1, 0.5, 2, 12, 72, 1080}, {"6 min", "30 min", "2 h", "12 h", "3 days", "45 days"});
    right.set_xlabel("how long the certificate authority is down (log scale)");
    right.set_ylabel("fleet with an expired certificate");
    right.set_title(
        "Renew at 50% of lifetime: you survive a CA outage of half\n"
        "a lifetime (lines: formula, circles: simulated fleet)");
    for (Axes* a : ax)
        a->set_xscale("log").set_ylim(-5, 118).set_yticks(Vec{0, 20, 40, 60, 80, 100}).yformat(percent).grid();
    save(fig, "security_plane");
}

int main() {
    password_cost();
    token_tradeoffs();
    zanzibar_fanout();
    new_enemy();
    envelope_rotation();
    stuffing_layers();
    merkle_proofs();
    security_plane();
}
