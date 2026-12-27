/// Step-by-step terminal walkthrough of what happens when you type https://www.example.com/feed
/// and press Enter: DNS resolution down the hierarchy, the TCP three-way handshake, the TLS 1.3
/// handshake, the HTTP/2 request, TCP slow start delivering a 100 KB response, then the same
/// request over a warm connection, TLS 0-RTT and HTTP/3. Every number comes from
/// request_timeline.hpp; the last step follows the request inside the data center through an L4
/// balancer (Maglev table from lb.hpp) and an L7 proxy choosing a backend with power-of-two-choices.
///
/// Key idea: count round trips. With RTT 100 ms, the cold request costs 670 ms, of which only
/// 30 ms is the server doing work; a warm connection gets the same bytes in 330 ms.
///
///     ./run networking/request_visual              (press Enter between steps)
///     ./run networking/request_visual --no-pause
#include <cstdlib>

#include "common/args.hpp"
#include "common/term.hpp"
#include "common/text.hpp"
#include "networking/lb.hpp"
#include "networking/request_timeline.hpp"

using namespace networking;

const double RTT = 100, RESOLVER_RTT = 20, AUTH_RTT = 40, SERVER_MS = 30;
const i64 SIZE = 100000;

void header(int n, const std::string& title) {
    const std::string rule = repeat("=", 78);
    print("\n{}\n STEP {}. {}\n{}", rule, n, title, rule);
}
void to_server(const std::string& label, double t) {
    print("  client |---{:^44}--->| server   t = {:6.0f} ms", label, t);
}
void to_client(const std::string& label, double t) {
    print("  client |<--{:^44}----| server   t = {:6.0f} ms", label, t);
}

/// A bar whose length is proportional to the time.
std::string time_bar(double ms) { return repeat("#", std::max<i64>(1, round_even(ms * 0.08))); }

/// The walkthrough adds up the time by hand; request_timeline.hpp must agree with it.
void must_equal(double by_hand, double computed) {
    if (std::fabs(by_hand - computed) < 1e-9) return;
    eprint("the walkthrough says {} ms, request_timeline.hpp says {} ms", by_hand, computed);
    std::exit(1);
}

void next_step() { pause("  [Enter] "); }

double step_dns() {
    header(2, "DNS: browser cache -> OS stub resolver -> recursive resolver -> hierarchy");
    struct Hop {
        std::string who;
        double ms;
        std::string result;
    };
    const std::vector<Hop> hops = {
        {"browser cache, then OS cache", 0, "miss"},
        {"recursive resolver (e.g. your ISP's or 1.1.1.1)", RESOLVER_RTT, "miss in its cache, it recurses:"},
        {"  root server: who serves .com?", AUTH_RTT, "-> a.gtld-servers.net (TTL 2 days)"},
        {"  .com TLD server: who serves example.com?", AUTH_RTT, "-> ns1.example.com (TTL 2 days)"},
        {"  example.com authoritative: www?", AUTH_RTT, "-> A 203.0.113.10, TTL 300 s"}};
    double t = 0;
    for (const Hop& h : hops) {
        t += h.ms;
        print("  {:48} +{:4.0f} ms  {}", h.who, h.ms, h.result);
    }
    must_equal(t, dns_ms(Dns::recursive, RESOLVER_RTT, AUTH_RTT));
    print("  DNS done at t = {:.0f} ms. The resolver now caches every answer for its TTL:", t);
    print("  the next lookup of www.example.com from anyone using it costs one resolver RTT ({:.0f} ms),",
          RESOLVER_RTT);
    print("  and the OS caches it too, so your next request costs 0 ms of DNS.");
    next_step();
    return t;
}

double step_handshakes(double t) {
    header(3, "TCP three-way handshake (1 RTT before any data)");
    to_server("SYN  seq=x", t);
    to_client("SYN-ACK  seq=y ack=x+1", t + RTT / 2);
    t += RTT;
    to_server("ACK  (+ first data may ride along)", t);
    print("  Both sides now agree on sequence numbers; the kernel allocated socket buffers.");
    next_step();

    header(4, "TLS 1.3 handshake (1 RTT; TLS 1.2 needed 2)");
    to_server("ClientHello + key_share (ECDHE) + ALPN h2", t);
    to_client("ServerHello, {Cert, CertVerify, Finished}", t + RTT / 2);
    t += RTT;
    to_server("{Finished} + {HTTP request}", t);
    print("  The client guessed the key-exchange group, so keys exist after one round trip;");
    print("  certificate and everything after ServerHello are already encrypted.");
    next_step();
    return t;
}

void step_response(double t, const std::vector<Step>& steps) {
    header(5, "HTTP/2 request, server work, response under TCP slow start");
    to_server("HEADERS :method GET :path /feed", t);
    t += RTT / 2 + SERVER_MS;
    print("           server works {:.0f} ms (the only part your code controls)", SERVER_MS);
    const int rounds = slow_start_rounds(SIZE);
    i64 left = SIZE;
    for (int r = 0, cwnd = INITCWND; r < rounds; ++r, cwnd *= 2) {
        if (r > 0) {
            print("           ...wait for ACKs: one more RTT before the window can grow");
            t += RTT;
        }
        const i64 chunk = std::min<i64>(cwnd * MSS, left);
        left -= chunk;
        to_client(f("DATA {:,} B (cwnd {} segments)", chunk, cwnd), t);
    }
    t += RTT / 2;
    must_equal(t, total_ms(steps));
    print("  Last byte at t = {:.0f} ms. Initial window {} x {} B = {:,} B, then doubling: {} rounds for {:,} B.", t,
          INITCWND, MSS, INITCWND * MSS, rounds, SIZE);
    next_step();
}

void step_summary(const std::vector<Step>& steps) {
    header(6, "Where did the time go?");
    for (const Step& s : steps) print("  {:46} {:5.0f} ms  {}", s.name, s.ms, time_bar(s.ms));
    print("  {:46} {:5.0f} ms", "total", total_ms(steps));
    print("  Server work is {:.0f}% of the total. The rest is round trips: move closer (CDN/edge),",
          100 * SERVER_MS / total_ms(steps));
    print("  or remove round trips (keep-alive, TLS 1.3, 0-RTT, QUIC).");
    next_step();
}

void step_other_protocols() {
    header(7, "The same request over other protocols (DNS cached from now on)");
    const auto row = [](const std::string& label, double ms) {
        print("  {:32} {:5.0f} ms  {}", label, ms, time_bar(ms));
    };
    RequestOptions request{.response_bytes = SIZE, .server_ms = SERVER_MS};
    for (const char* key : {"h1-tls12", "h2-tls13", "h2-tls13-0rtt", "h3", "h3-0rtt", "warm"})
        row(PROTOCOLS.at(key).label, total_ms(timeline(key, RTT, request)));
    request.warm_cwnd_segments = 80;
    row("warm, cwnd already grown to 80", total_ms(timeline("warm", RTT, request)));
    print("  0-RTT early data can be replayed by an attacker: only for idempotent requests.");
    next_step();
}

void step_data_center() {
    header(8, "Inside the data center: anycast edge -> L4 balancer -> L7 proxy -> backend");
    const std::vector<std::string> proxies = numbered("l7-proxy-", 6);
    const std::vector<int> table = maglev_table(proxies, 251);
    const std::string flow = "198.51.100.7:51515->203.0.113.10:443/tcp";
    const std::string proxy = proxies[table[h64(flow) % table.size()]];
    print("  Router ECMP spreads packets over L4 balancers; each hashes the 5-tuple");
    print("  {} into its Maglev table (251 entries) -> {}.", flow, proxy);
    print("  Every L4 balancer has the same table, so every packet of this connection reaches");
    print("  the same proxy even if ECMP sends it through a different balancer.");
    PowerOfTwoChoices p2c(8, 3);
    p2c.outstanding = {3, 0, 7, 2, 5, 1, 4, 6};
    print("\n  {} terminates TLS, reads ':path /feed', routes to the feed service.", proxy);
    print("  In-flight requests per feed backend: {}", p2c.outstanding);
    print("  P2C samples two backends at random and picks the less loaded -> backend {}", p2c.pick());
}

int main(int argc, char** argv) {
    Args args(argc, argv, "What happens when you type a URL and press Enter, step by step.");
    if (args.flag("--no-pause", "do not wait for Enter between steps")) no_pause();
    args.done();

    print("What happens when you type https://www.example.com/feed and press Enter?");
    print("Assumptions: RTT client<->server {:.0f} ms, client<->resolver {:.0f} ms,", RTT, RESOLVER_RTT);
    print("resolver<->each name server {:.0f} ms, response {:,} B, server work {:.0f} ms.", AUTH_RTT, SIZE, SERVER_MS);
    next_step();

    header(1, "Parse the URL");
    print("  scheme https -> TLS over TCP port 443 (or QUIC over UDP 443 if the server");
    print("                  advertised HTTP/3 with an Alt-Svc header or an HTTPS DNS record)");
    print("  host   www.example.com -> needs an IP address: DNS");
    print("  path   /feed -> goes inside the encrypted HTTP request; the network never sees it");
    next_step();

    const std::vector<Step> steps =
        timeline("h2-tls13", RTT, {.dns = Dns::recursive, .response_bytes = SIZE, .server_ms = SERVER_MS});
    const double resolved = step_dns();
    const double connected = step_handshakes(resolved);
    step_response(connected, steps);
    step_summary(steps);
    step_other_protocols();
    step_data_center();
    print("\nDone. Next: ./run networking/lb_sim to see why that last choice matters.");
}
