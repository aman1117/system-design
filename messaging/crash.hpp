#pragma once
/// @file
/// Crash injection, shared by outbox.hpp and transactions.hpp. A simulated process calls
/// maybe_crash() wherever it could die; run_until_done() is the supervisor that restarts it.

#include "common/random.hpp"

namespace messaging {

/// The process died here. Nothing after this line ran.
struct Crash {};

inline void maybe_crash(lab::Random& rng, double p) {
    if (rng.random() < p) throw Crash{};
}

/// Call step() until it completes without crashing (a restarted process). Returns the number of
/// crashes.
template <class F>
int run_until_done(F step) {
    for (int crashes = 0;; ++crashes) {
        try {
            step();
            return crashes;
        } catch (const Crash&) {
        }
    }
}

}  // namespace messaging
