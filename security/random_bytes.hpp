#pragma once
/// @file
/// Where salts, keys, nonces and request IDs come from. A secret must be impossible to predict, so
/// the programs ask the operating system by default. The checks and demos pass a seeded source
/// instead, so that every run prints the same numbers.

#include <functional>
#include <memory>
#include <random>
#include <string>

#include "common/random.hpp"

namespace security {

using namespace lab;

/// A function that returns n random bytes.
using ByteSource = std::function<std::string(std::size_t n)>;

/// From the operating system's generator: the one to use for real secrets.
inline std::string os_random_bytes(std::size_t n) {
    static thread_local std::random_device device;
    std::string out;
    for (std::size_t i = 0; i < n; ++i) out += static_cast<char>(device() & 0xFF);
    return out;
}

/// Repeatable bytes, for tests only: whoever knows the seed knows every key. Copies of the returned
/// source continue the same stream, so no two callers ever get the same bytes.
inline ByteSource seeded_bytes(int seed) {
    return [rng = std::make_shared<Random>(seed)](std::size_t n) {
        std::string out(n, '\0');
        for (char& c : out) c = static_cast<char>(rng->getrandbits(8));
        return out;
    };
}

}  // namespace security
