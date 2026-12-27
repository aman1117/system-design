/// A mock system-design interview against the clock (mock_interview.hpp): a random problem, a budget
/// per phase, probes and follow-ups; afterwards the rubric turns your seven scores into a level.
///
///     ./run principal/mock_interview                         interactive (Enter between phases)
///     ./run principal/mock_interview --seed 7 --no-pause
///     ./run principal/mock_interview --minutes 60 --problem 17
///     ./run principal/mock_interview --upto-week 12          only problems studied so far
///     ./run principal/mock_interview --studied 01,03,05,25   only problems you list
///     ./run principal/mock_interview --grade 3,3,4,3,3,2,3   score yourself afterwards
///     ./run principal/mock_interview --followups             print the 100 follow-ups
///     ./run principal/mock_interview --deep-dive --seed 3    past-project deep dive drill
#include <charconv>
#include <chrono>
#include <ctime>
#include <optional>

#include "common/args.hpp"
#include "common/term.hpp"
#include "principal/mock_interview.hpp"

using namespace principal;

/// Waits for Enter at the end of every phase and says how you stand against the budget.
class Clock {
  public:
    explicit Clock(bool waits) : waits_(waits) {}
    void end_phase(const Slot& s) const {
        if (!waits_) {
            print();
            return;
        }
        pause("  [Enter] when you finish this phase ");
        const std::chrono::duration<double, std::ratio<60>> elapsed = std::chrono::steady_clock::now() - start_;
        print("    elapsed {:.1f} min (budget ended at {} min)\n", elapsed.count(), s.stop);
    }

  private:
    bool waits_;
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

/// "[ 5- 9 min] .....####....  Estimate & SLOs": one character per 1/45 of the interview.
void print_slot(const Slot& s, int total_minutes) {
    const auto column = [&](int minute) { return round_even(45.0 * minute / total_minutes); };
    const i64 a = column(s.start), b = column(s.stop);
    print("[{:2d}-{:2d} min] {}{}{}  {}", s.start, s.stop, repeat(".", a), repeat("#", b - a), repeat(".", 45 - b),
          s.phase);
}

void run_interview(i64 seed, int minutes, const Pool& pool, bool waits) {
    const DesignProblem problem = pick_problem(seed, pool);
    print("Mock interview (seed {}, {} min): Design {}", seed, minutes, problem.title);
    print("  reference answer after you finish: interviews/{}\n", problem.file);
    const std::vector<Probe> probes = draw_probes(seed);
    const std::vector<Slot> slots = schedule(minutes);
    const Clock clock(waits);
    for (std::size_t i = 0; i < slots.size(); ++i) {
        const Phase& phase = PHASES[i];
        print_slot(slots[i], minutes);
        print("    goal : {}", phase.goal);
        print("    say  : {}", phase.say);
        print("    trap : {}", phase.trap);
        if (phase.name == "Deep dives") print("    hard parts to choose from: {}", join(problem.hard_parts, "; "));
        for (const Probe& p : probes)
            if (p.phase == phase.name) print("    PROBE: {}", p.question);
        if (phase.name.starts_with("Wrap-up"))
            for (const std::string& q : draw_followups(seed)) print("    FOLLOW-UP: {}", q);
        clock.end_phase(slots[i]);
    }
    print("Self-grade (1-4 per signal), then run with --grade:");
    for (const std::string& s : SIGNALS) print("    {}", s);
    print("  anchors: {}", join(ANCHORS, "; "));
}

void run_deep_dive(i64 seed, bool waits) {
    print("Past-project deep dive drill (seed {}, 45 min). Pick one project you led;", seed);
    print("  fill in templates/project_deep_dive.md first, then talk it through against the clock.\n");
    const std::vector<std::string> probes = draw_deep_dive_probes(seed);
    const std::vector<Slot> slots = deep_dive_schedule();
    const Clock clock(waits);
    for (std::size_t i = 0; i < slots.size(); ++i) {
        print_slot(slots[i], 45);
        print("    leave behind: {}", DEEP_DIVE[i].leave_behind);
        print("    PROBE: {}", probes[i]);
        clock.end_phase(slots[i]);
    }
    print("Grade it with the same 7 signals (--grade): depth = the hard decision, operability &");
    print("cost = impact in numbers, drive = you ran the story without being steered.");
}

void print_followups() {
    int n = 0;
    for (const auto& [theme, questions] : FOLLOW_UPS) {
        print("\n{}", theme);
        for (const std::string& q : questions) print("  {:3d}. {}", ++n, q);
    }
}

void print_grade(const std::vector<int>& scores) {
    const Level &staff = LEVELS[1], &principal_level = LEVELS[2];
    int fours = 0;
    for (std::size_t i = 0; i < SIGNALS.size(); ++i) {
        fours += principal_level.bar[i] < 4 && scores[i] >= 4;
        print("  {:32} {}  (staff bar {}, principal {}){}", SIGNALS[i], scores[i], staff.bar[i], principal_level.bar[i],
              scores[i] < staff.bar[i] ? "  <- work on this" : "");
    }
    const std::string level = level_from_scores(scores);
    print("  level signal: {}", level);
    if (level == "staff")
        print("  for principal: 4 on scope and trade-offs, nothing below 3, and {} more signals at 4 (you have {})",
              principal_level.extra_fours, fours);
    else if (level == "senior")
        print(
            "  for staff: 3 on technical depth and drive, at most {} other signal at 2, and a total of at least {} "
            "(you have {})",
            MAX_SLACKED, sum_of(staff.bar), sum_of(scores));
}

/// "3,3,4" as numbers; nothing if one of the pieces is not a whole number.
std::optional<std::vector<int>> parse_numbers(const std::string& text) {
    std::vector<int> numbers;
    for (const std::string& piece : split(replace_all(text, ",", " "))) {
        int v = 0;
        const auto [end, error] = std::from_chars(piece.data(), piece.data() + piece.size(), v);
        if (error != std::errc() || end != piece.data() + piece.size()) return std::nullopt;
        numbers.push_back(v);
    }
    return numbers;
}

int main(int argc, char** argv) {
    const int n = static_cast<int>(PROBLEMS.size());
    Args args(argc, argv, "A mock system-design interview: a random problem, time-boxed phases, probes and a rubric.");
    const i64 seed =
        args.integer("--seed", std::time(nullptr) % 10'000, "repeats a mock; without it the time of day picks one");
    const int minutes = std::stoi(args.choice("--minutes", "45", {"45", "60"}));
    Pool pool;
    pool.number = static_cast<int>(args.integer("--problem", 0, f("1..{} to pick a specific problem", n)));
    pool.upto_week = static_cast<int>(
        args.integer("--upto-week", 0, "draw only problems scheduled in weeks <= W of the root README's plan"));
    const std::string studied =
        args.str("--studied", "", "comma-separated problem numbers to draw from, e.g. 01,03,25");
    const bool no_pause = args.flag("--no-pause", "do not wait for Enter between phases");
    const std::string grade = args.str("--grade", "", "7 comma-separated scores 1-4");
    const bool followups = args.flag("--followups", "print the 100 follow-ups");
    const bool deep_dive =
        args.flag("--deep-dive", "45-minute past-project deep dive drill instead of a design problem");
    args.done();

    const auto stop = [](const std::string& why) {
        eprint("{}", why);
        return 1;
    };
    if (followups) {
        print_followups();
        return 0;
    }
    if (!grade.empty()) {
        const auto scores = parse_numbers(grade);
        const auto valid = [](int s) { return s >= 1 && s <= 4; };
        if (!scores || scores->size() != SIGNALS.size() || !std::all_of(scores->begin(), scores->end(), valid))
            return stop(f("--grade needs {} comma-separated scores between 1 and 4", SIGNALS.size()));
        print_grade(*scores);
        return 0;
    }
    const bool waits = stdin_is_terminal() && !no_pause;
    if (deep_dive) {
        run_deep_dive(seed, waits);
        return 0;
    }
    const auto numbers = parse_numbers(studied);
    if (!numbers)
        return stop(
            f("--studied takes comma-separated problem numbers 1..{}, e.g. 01,03,25 (got {})", n, repr(studied)));
    if (std::any_of(numbers->begin(), numbers->end(), [&](int k) { return k < 1 || k > n; }))
        return stop(f("--studied takes problem numbers 1..{}", n));
    pool.studied = *numbers;
    try {
        run_interview(seed, minutes, pool, waits);
    } catch (const std::invalid_argument& e) {
        return stop(e.what());
    }
}
