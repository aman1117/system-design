/// Price a video call: bandwidth per topology, simulcast, cascaded SFUs, jitter buffers, congestion
/// control and TURN relays (rtc.hpp).
///
///     ./run networking/rtc
#include "networking/rtc.hpp"

using namespace networking;

int main() {
    print("1. Bandwidth per participant, everyone on camera at 1.5 Mb/s (720p)");
    print("   n   mesh up/down (Mb/s)   SFU up/down     SFU egress   MCU up/down   MCU egress");
    for (const int n : {2, 4, 10, 25, 50}) {
        const CallLoad mesh = topology_load(n, Topology::mesh, 1.5);
        const CallLoad sfu = topology_load(n, Topology::sfu, 1.5);
        const CallLoad mcu = topology_load(n, Topology::mcu, 1.5);
        print("  {:3d}   {:6.1f} / {:6.1f}      {:4.1f} / {:5.1f}   {:8.1f}    {:4.1f} / {:3.1f}   {:8.1f}", n,
              mesh.client_up, mesh.client_down, sfu.client_up, sfu.client_down, sfu.server_out, mcu.client_up,
              mcu.client_down, mcu.server_out);
    }
    const CallLoad gallery = topology_load(50, Topology::sfu, ladder_kbps(), LAYERS[0].kbps);
    out("   50-person gallery with simulcast ({:.0f} kb/s up, 180p tiles down): ", ladder_kbps());
    print("client down {:.1f} Mb/s, SFU egress {:.0f} Mb/s", gallery.client_down / 1000, gallery.server_out / 1000);

    print("\n2. Simulcast: 2,000 receivers, downlinks lognormal with median 1.2 Mb/s, one speaker");
    const SimulcastResult s = simulcast_experiment(2000, 1);
    for (const PolicyResult* r : {&s.simulcast, &s.forward_top, &s.lowest_common})
        print("   {:<14} sender uploads {:5.0f} kb/s   smooth video {:5.0f} kb/s per receiver   {:5.1%} overloaded",
              r->name, r->uplink_kbps, r->smooth_kbps, r->overloaded);

    print("\n3. Cascaded SFUs: 30 participants in 3 regions (20 / 5 / 5), 1.5 Mb/s each");
    for (const bool cascaded : {false, true})
        print("   {:18}: {:6.1f} Mb/s across regions", cascaded ? "one SFU per region" : "one central SFU",
              cascade_cross_region({20, 5, 5}, 1.5, cascaded));

    print("\n4. Jitter buffer: 90 s of 20 ms packets, jitter mean 5 ms, then 25 ms, then 5 ms");
    const std::vector<double> jitter = jitter_trace(2);
    for (const int d : {10, 30, 60, 100})
        print("   fixed {:3d} ms: {:6.2%} of packets late (concealed or dropped)", d, fixed_buffer(jitter, d));
    const AdaptiveBuffer adaptive = adaptive_buffer(jitter);
    print("   adaptive (p95 of last 5 s): {:6.2%} late, mean playout delay {:.1f} ms", adaptive.late,
          adaptive.mean_delay_ms);

    print("\n5. Congestion control: 2 Mb/s -> 0.8 Mb/s at 20 s -> 2.5 Mb/s at 40 s, 1 s buffer");
    for (const Controller c : {Controller::delay, Controller::loss}) {
        const CcSummary r = cc_summary(cc_sim(c));
        print("   {:<12} utilization {:5.1%}   queueing delay p50 {:5.0f} ms  p95 {:5.0f} ms  max {:5.0f} ms",
              c == Controller::delay ? "delay-based" : "loss-based", r.util, r.p50_ms, r.p95_ms, r.max_ms);
    }

    print("\n6. TURN relay cost: 1 M meeting-minutes/day, 4 participants, 1 Mb/s, $0.05/GB egress");
    print("   (a relayed participant's relay carries 1 upload + 3 downloads = 4 streams)");
    for (const double relayed : {0.05, 0.2}) {
        const double third_party = turn_cost_per_month(1e6, 4, 1000, relayed, 0.05, Relay::third_party);
        const double colocated = turn_cost_per_month(1e6, 4, 1000, relayed, 0.05, Relay::colocated);
        out("   {:.0%} relayed: third-party TURN billed per relayed GB ${:,.0f}/month; ", relayed, third_party);
        print("TURN co-located with the SFU ${:,.0f} extra egress", colocated);
    }
    const double p2p = turn_cost_per_month(1e6, 2, 1000, 0.2, 0.05, Relay::colocated);
    print("   P2P 1:1 calls, 20% relayed, any deployment: ${:,.0f}/month (2 streams, no SFU egress to replace)", p2p);
}
