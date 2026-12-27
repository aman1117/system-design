/// A queue, event by event: watch customers arrive, wait and get served, see where the waiting
/// comes from, and check Little's law on the spot. Then the hockey stick and pooling in numbers.
///
/// What it shows:
///   1. an M/M/1 queue at 80% utilization, one event per step: who is in service, who waits, the
///      number in system n(t), and the running area under n(t);
///   2. the same customers as a Gantt chart: '.' = waiting, '#' = being served;
///   3. Little's law as accounting: area under n(t) == sum of time-in-system, so L = lambda * W;
///   4. the hockey stick: mean time in system / service time as utilization rises (formula + sim);
///   5. pooling: the same 80% load on 4 separate queues vs one queue in front of 4 servers.
///
///     ./run estimation/queue_visual              (press Enter between steps)
///     ./run estimation/queue_visual --no-pause
#include "common/args.hpp"
#include "common/term.hpp"
#include "common/text.hpp"
#include "estimation/queue_sim.hpp"

using namespace estimation;

void next_step() { pause("  [Enter] "); }

/// "#3 #4 #5", or `nobody` for an empty list.
std::string tags(const std::vector<int>& customers, const std::string& nobody) {
    std::vector<std::string> names;
    for (const int i : customers) names.push_back(f("#{}", i + 1));
    return names.empty() ? nobody : join(names, " ");
}

void walkthrough(const EventLog& run) {
    print("1. An M/M/1 queue at rho = 0.8 (mean service 1.0 time unit, mean gap 1.25)");
    print("   Each line is one event. The server works on one customer; the rest wait in FIFO order.\n");
    print("   step   time   event            in service   waiting            n(t)   area under n(t)");
    int step = 0;
    for (const Step& s : run.trace) {
        const std::string event = f("#{} {}", s.customer + 1, s.arrival ? "arrives" : "departs");
        const std::string crowd = s.in_system ? repeat("#", s.in_system) : "-";
        print("   {:4d}  {:6.2f}   {:<15}  {:<11}  {:<17}  {:<6} {:8.2f}", ++step, s.time, event,
              tags(s.serving, "(idle)"), tags(s.waiting, "-"), crowd, s.area);
        if (step == 3 || step == 8 || step == 14) next_step();
    }
}

void gantt(const Traffic& t, const EventLog& run) {
    print("\n2. The same customers on a time line ('.' waiting, '#' in service, 1 char = 0.25)");
    const auto column = [](double time) { return round_even(time * 4); };
    for (std::size_t i = 0; i < t.arrivals.size(); ++i) {
        const i64 arrive = column(t.arrivals[i]), start = column(run.start[i]), end = column(run.end[i]);
        const std::string waiting = repeat(".", start - arrive), served = repeat("#", std::max<i64>(1, end - start));
        print("   #{:<3} |{:<60}| wait {:5.2f}  service {:4.2f}", i + 1, repeat(" ", arrive) + waiting + served,
              run.start[i] - t.arrivals[i], t.services[i]);
    }
    print("   Waiting happens when someone arrives during a long service: variability, not");
    print("   average load, makes the queue.");
}

void little(const Traffic& t, const EventLog& run) {
    double in_system = 0;  // counted per customer, not per moment
    for (std::size_t i = 0; i < t.arrivals.size(); ++i) in_system += run.end[i] - t.arrivals[i];
    const double n = static_cast<double>(t.arrivals.size()), lam = n / run.T, W = in_system / n;
    print("\n3. Little's law, checked on this run");
    print("   area under n(t) from 0 to {:.2f}           = {:.4f}", run.T, run.area_L);
    print("   sum of every customer's time in system      = {:.4f}   (same thing, counted per customer)", in_system);
    print("   L = area / T = {:.3f};  lambda = n / T = {:.3f};  W = {:.3f};  lambda * W = {:.3f}", run.area_L / run.T,
          lam, W, lam * W);
    print("   It holds for any arrival process, any service distribution, any queue discipline.");
}

void hockey_stick() {
    print("\n4. The hockey stick: time in system / service time = 1 / (1 - rho) for M/M/1");
    print("   rho    formula   simulated (40k customers)");
    for (const double rho : {0.1, 0.3, 0.5, 0.7, 0.8, 0.9, 0.95}) {
        const double exact = mm1(rho, 1.0).W;
        const double sim = fcfs_sim(exponential(1 / rho), exponential(1.0), 1, 40'000, 9).sojourn.mean;
        print("   {:.2f}  {:7.1f}x  {:7.1f}x  {}", rho, exact, sim, repeat("#", round_even(exact * 2)));
    }
    print("   From 50% to 90% busy, latency goes 2x -> 10x the service time.");
}

void pooling() {
    const double separate = mm1(0.8, 1.0).Wq, pooled = mmc_wq(3.2, 1.0, 4);
    print("\n5. Pooling: 4 servers at 80% busy");
    print("   4 separate queues (each M/M/1):   mean wait {:.2f} x service time", separate);
    print("   1 shared queue (M/M/4):           mean wait {:.2f} x service time (P(wait) = Erlang C = {:.2f})", pooled,
          erlang_c(4, 3.2));
    print("   Same hardware, same load, {:.1f}x less waiting: no server idles while another has a line.",
          separate / pooled);
}

int main(int argc, char** argv) {
    Args args(argc, argv, "Watch an M/M/1 queue event by event, then check Little's law on it.");
    if (args.flag("--no-pause", "do not wait for Enter between steps")) no_pause();
    args.done();

    const Traffic t = generate(exponential(1.25), exponential(1.0), 12, 4);
    const EventLog run = event_sim(t, 1, Discipline::Fifo, true);
    walkthrough(run);
    next_step();
    gantt(t, run);
    next_step();
    little(t, run);
    next_step();
    hockey_stick();
    next_step();
    pooling();
}
