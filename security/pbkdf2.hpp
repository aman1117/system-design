#pragma once
/// @file
/// PBKDF2-HMAC-SHA256 at its real price: two SHA-256 compressions per iteration.
///
///     HMAC(key, m) = H(key ^ 5c5c... || H(key ^ 3636... || m))          two hashes, one inside the other
///     U_1 = HMAC(password, salt || 1),  U_i = HMAC(password, U_{i-1}),  result = U_1 ^ U_2 ^ ... ^ U_N
///
/// SHA-256 reads its input in blocks of 64 bytes and updates a state of 8 words: state =
/// compress(state, block). In all N HMACs the first block of both hashes is the same padded key, so
/// we compress it once and start every iteration from the saved states; one more block inside and
/// one outside finish the job. Attackers do this. A server that does not pays more for one login
/// than the attacker pays for one guess.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <string>
#include <string_view>

#include "common/fmt.hpp"
#include "common/hash.hpp"

namespace security {

using namespace lab;

using Sha256State = std::array<u32, 8>;
using Sha256Block = std::array<u32, 16>;  ///< 64 bytes as 16 big-endian words

/// The constants of SHA-256: the first 32 bits after the point of the square roots (start state) and
/// cube roots (one per round) of the first primes. Everybody can recompute them, so nobody can have
/// hidden a weakness in them.
struct Sha256Constants {
    Sha256State start{};
    std::array<u32, 64> round{};

    Sha256Constants() {
        const auto first_bits = [](double root) { return static_cast<u32>((root - std::floor(root)) * 4294967296.0); };
        for (int p = 2, n = 0; n < 64; ++p) {
            bool prime = true;
            for (int k = 2; k * k <= p; ++k) prime = prime && p % k != 0;
            if (!prime) continue;
            if (n < 8) start[n] = first_bits(std::sqrt(p));
            round[n++] = first_bits(std::cbrt(p));
        }
    }
};
inline const Sha256Constants SHA256;

/// Mix one block into the state: 64 rounds of rotations, XORs and additions (FIPS 180-4).
inline Sha256State compress(const Sha256State& state, const Sha256Block& block) {
    std::array<u32, 64> w;
    std::copy(block.begin(), block.end(), w.begin());
    for (int i = 16; i < 64; ++i) {
        const u32 s0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const u32 s1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    auto [a, b, c, d, e, f, g, h] = state;
    for (int i = 0; i < 64; ++i) {
        const u32 t1 =
            h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) + ((e & f) ^ (~e & g)) + SHA256.round[i] + w[i];
        const u32 t2 = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    return {state[0] + a, state[1] + b, state[2] + c, state[3] + d,
            state[4] + e, state[5] + f, state[6] + g, state[7] + h};
}

/// The first 32 bytes of PBKDF2 (RFC 8018), with HMAC-SHA256 as the inner function.
inline std::string pbkdf2_sha256(std::string_view password, std::string_view salt, int iterations) {
    std::string key(password.size() > 64 ? sha256(password) : std::string(password));
    key.resize(64, '\0');
    Sha256Block inner_key, outer_key;
    for (std::size_t i = 0; i < 16; ++i) {
        const u32 word = static_cast<u32>(from_be(std::string_view(key).substr(4 * i, 4)));
        inner_key[i] = word ^ 0x36363636, outer_key[i] = word ^ 0x5c5c5c5c;
    }
    const Sha256State inner = compress(SHA256.start, inner_key), outer = compress(SHA256.start, outer_key);
    // Hash 32 more bytes, starting from a saved state. They fill half a block; the rest is SHA-256's
    // padding: a 1 bit, zeros, and the length of the whole message (64 + 32 bytes) in bits.
    const auto finish = [](const Sha256State& saved, const Sha256State& message) {
        Sha256Block block{};
        std::copy(message.begin(), message.end(), block.begin());
        block[8] = 0x80000000, block[15] = (64 + 32) * 8;
        return compress(saved, block);
    };
    const std::string first = hmac(sha256, password, std::string(salt) + be_bytes(1, 4));
    Sha256State u, result;
    for (std::size_t i = 0; i < 8; ++i) u[i] = static_cast<u32>(from_be(std::string_view(first).substr(4 * i, 4)));
    result = u;
    for (int i = 1; i < iterations; ++i) {
        u = finish(outer, finish(inner, u));
        for (std::size_t k = 0; k < 8; ++k) result[k] ^= u[k];
    }
    std::string out;
    for (const u32 word : result) out += be_bytes(word, 4);
    return out;
}

}  // namespace security
