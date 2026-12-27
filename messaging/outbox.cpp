/// Dual write vs transactional outbox (outbox.hpp): what the database, the event stream and the
/// consumer disagree about after 200 orders with crashes.
///
///     ./run messaging/outbox
#include "messaging/outbox.hpp"

using namespace messaging;

void show(const std::string& label, const OutboxCounts& c) {
    print("  {:26} {:6} {:6} {:7} {:7} {:8} {:13}", label, c.orders, c.events, c.missing_events, c.phantom_events,
          c.duplicate_events, c.wrong_effects);
}

int main() {
    print("200 orders, 10% crash probability at every crash point:");
    print("  {:26} {:>6} {:>6} {:>7} {:>7} {:>8} {:>13}", "mode", "orders", "events", "missing", "phantom", "dup evts",
          "wrong effects");
    show("dual_write", simulate_outbox(Publish::DualWrite, {.seed = 1}));
    show("dual_write_publish_first", simulate_outbox(Publish::DualWritePublishFirst, {.seed = 1}));
    show("outbox_poll", simulate_outbox(Publish::OutboxPoll, {.seed = 1}));
    show("outbox_poll (no inbox)", simulate_outbox(Publish::OutboxPoll, {.consumer_dedupe = false, .seed = 1}));
    show("outbox_cdc", simulate_outbox(Publish::OutboxCdc, {.seed = 1}));
}
