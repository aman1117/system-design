#pragma once
/// @file
/// Password storage from scratch: salted, slow, upgradable hashes and the attacker's arithmetic.
///
/// A password database WILL leak one day (a backup, an SQL injection, an insider). The only question
/// is how expensive each stolen hash is to reverse. Three ideas make it expensive:
///
///     salt          16 random bytes per user, stored next to the hash. Equal passwords get
///                   different hashes and one precomputed table cannot attack every user at once:
///                   the attacker's work is multiplied by the number of users.
///     work factor   the hash is slow on purpose (PBKDF2: N rounds of HMAC-SHA256). The server pays
///                   N once per login; the attacker pays N for every GUESS.
///     memory        Argon2id and scrypt also need megabytes per guess, which limits how many guesses
///                   a GPU can run at the same time. Both are long programs; this file uses
///                   PBKDF2-HMAC-SHA256 (approved by FIPS, built from SHA-256 only) in their place.
///
/// Plus the operational parts: a self-describing format ("pbkdf2_sha256$iterations$salt$hash") so the
/// work factor can be raised later, constant-time comparison, a new hash at login when the old one is
/// too weak, and wrapping old unsalted hashes offline so that nobody waits for users to log in.
///
/// Production: use Argon2id (or scrypt / bcrypt) from a vetted library with the parameters of the
/// current OWASP Password Storage Cheat Sheet. The numbers in this file are approximate: check them
/// again against current guidance and hardware.
///
///     ./run security/passwords

#include <cmath>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/text.hpp"
#include "security/pbkdf2.hpp"
#include "security/random_bytes.hpp"

namespace security {

using namespace lab;

inline const std::string ALGO = "pbkdf2_sha256";
/// OWASP's Password Storage Cheat Sheet (2023 revision) suggests about 600,000 iterations for
/// PBKDF2-HMAC-SHA256. Check the current guidance before you use a number.
constexpr int DEFAULT_ITERATIONS = 600'000;
constexpr std::size_t SALT_BYTES = 16;

/// One high-end GPU computes about 10^10 SHA-256 compressions per second (public hashcat benchmarks
/// of recent consumer GPUs). An order of magnitude, not a specification.
constexpr double GPU_SHA256_PER_S = 1e10;
constexpr double SECONDS_PER_YEAR = 365.25 * 24 * 3600;

// ---------------------------------------------------------------- hash and verify

/// Returns "pbkdf2_sha256$<iterations>$<salt>$<hash>", salt and hash in base64. The parameters travel
/// with the hash, so raising the work factor later never breaks existing users.
inline std::string hash_password(const std::string& password, int iterations = DEFAULT_ITERATIONS,
                                 const std::string& salt = os_random_bytes(SALT_BYTES)) {
    const std::string hash = pbkdf2_sha256(password, salt, iterations);
    const auto text = [](const std::string& bytes) { return rstrip(base64(bytes), "="); };
    return ALGO + "$" + std::to_string(iterations) + "$" + text(salt) + "$" + text(hash);
}

/// The four parts of a stored hash. `salt` and `hash` are raw bytes.
struct StoredHash {
    std::string algo;
    int iterations = 0;
    std::string salt, hash;
};
inline StoredHash parse_hash(const std::string& encoded) {
    const std::vector<std::string> part = split(encoded, "$");
    if (part.size() != 4) throw std::invalid_argument("not a stored password hash: " + encoded);
    const auto bytes = [](const std::string& text) {
        return unbase64(text + std::string((4 - text.size() % 4) % 4, '='));
    };
    return {part[0], std::stoi(part[1]), bytes(part[2]), bytes(part[3])};
}

/// Check `password` against a stored "pbkdf2_sha256$<iterations>$<salt>$<hash>" string.
/// Parse it, return false for any other algorithm, compute PBKDF2-HMAC-SHA256 again with the STORED
/// salt and iteration count, and compare with constant_time_equal: its running time says nothing
/// about how many bytes were right. No side effects. README section 2. Graded by security_check.cpp
/// section 1: "verify accepts the password and rejects near misses" and "upgrade path: wrap legacy
/// offline, ...".
inline bool verify_password(const std::string& password, const std::string& encoded) {
    const StoredHash stored = parse_hash(encoded);
    if (stored.algo != ALGO) return false;
    return constant_time_equal(pbkdf2_sha256(password, stored.salt, stored.iterations), stored.hash);
}

/// Is this hash weaker than today's policy?
inline bool needs_rehash(const std::string& encoded, int iterations = DEFAULT_ITERATIONS) {
    return !encoded.starts_with(ALGO + "$") || parse_hash(encoded).iterations < iterations;
}

// ---------------------------------------------------------------- old hashes and how to upgrade them

inline const std::string LEGACY = "sha1$", WRAPPED = "wrapped_sha1+";

/// What many systems of the 2000s stored: SHA-1 without a salt. It is fast, and equal passwords get
/// equal hashes. Never do this.
inline std::string legacy_sha1(const std::string& password) { return LEGACY + hex(sha1(password)); }

/// Upgrade a stored old hash WITHOUT knowing the password: PBKDF2 over the old hex digest. Every row
/// is protected today, not when (if ever) its user logs in again.
inline std::string wrap_legacy(const std::string& encoded, int iterations,
                               const std::string& salt = os_random_bytes(SALT_BYTES)) {
    return WRAPPED + hash_password(encoded.substr(LEGACY.size()), iterations, salt);
}

/// Verify against any format this table has ever used.
inline bool verify_any(const std::string& password, const std::string& encoded) {
    if (encoded.starts_with(LEGACY)) return constant_time_equal(legacy_sha1(password), encoded);
    if (encoded.starts_with(WRAPPED))
        return verify_password(legacy_sha1(password).substr(LEGACY.size()), encoded.substr(WRAPPED.size()));
    return verify_password(password, encoded);
}

/// Login with silent upgrades: when a password verifies against an old format or a lower work
/// factor, hash it again with the current policy. Login is the only moment we have the plaintext.
class UserStore {
  public:
    explicit UserStore(int iterations = DEFAULT_ITERATIONS, ByteSource salt_source = os_random_bytes)
        : iterations_(iterations), salt_source_(std::move(salt_source)) {}

    void add_user(const std::string& user, const std::string& password) {
        rows[user] = hash_password(password, iterations_, salt_source_(SALT_BYTES));
    }
    bool login(const std::string& user, const std::string& password) {
        if (!rows.contains(user)) {
            // Do the same work for unknown users, so that timing does not reveal who has an account.
            hash_password(password, iterations_, std::string(SALT_BYTES, '\0'));
            return false;
        }
        if (!verify_any(password, rows[user])) return false;
        if (needs_rehash(rows[user], iterations_)) {
            add_user(user, password);
            ++upgrades;
        }
        return true;
    }
    /// Protect every old row now, without its password. Returns how many there were.
    int wrap_all_legacy() {
        int n = 0;
        for (auto& [user, encoded] : rows)
            if (encoded.starts_with(LEGACY)) encoded = wrap_legacy(encoded, iterations_, salt_source_(SALT_BYTES)), ++n;
        return n;
    }

    Dict<std::string, std::string> rows;  ///< user -> stored hash
    int upgrades = 0;                     ///< hashes replaced at login

  private:
    int iterations_;
    ByteSource salt_source_;
};

// ---------------------------------------------------------------- the attacker's view

struct CrackResult {
    Dict<std::string, std::string> cracked;  ///< user -> password
    i64 work = 0;                            ///< hashes computed
};
/// Dictionary attack on a stolen table. Unsalted hashes: hash each word ONCE and look it up among all
/// users' hashes. Salted: every (user, word) pair costs one hash.
inline CrackResult crack(const Dict<std::string, std::string>& rows, const std::vector<std::string>& wordlist) {
    CrackResult r;
    std::unordered_map<std::string, std::vector<std::string>> users_by_hash;
    for (const auto& [user, encoded] : rows)
        if (encoded.starts_with(LEGACY)) users_by_hash[encoded].push_back(user);
    if (!users_by_hash.empty())
        for (const std::string& word : wordlist) {
            ++r.work;
            if (const auto it = users_by_hash.find(legacy_sha1(word)); it != users_by_hash.end())
                for (const std::string& user : it->second) r.cracked[user] = word;
        }
    for (const auto& [user, encoded] : rows) {
        if (!encoded.starts_with(ALGO + "$")) continue;
        for (const std::string& word : wordlist) {
            ++r.work;
            if (verify_password(word, encoded)) {
                r.cracked[user] = word;
                break;
            }
        }
    }
    return r;
}

/// Guesses per second against a plain SHA-256 hash (iterations = 0) or PBKDF2-HMAC-SHA256. One
/// PBKDF2 iteration costs 2 SHA-256 compressions (see pbkdf2.hpp), so the rate falls as 1 / (2 N).
inline double attacker_guesses_per_s(int iterations, int gpus = 1) {
    return GPU_SHA256_PER_S * gpus / (iterations == 0 ? 1.0 : 2.0 * iterations);
}

/// Expected time to find a password drawn uniformly from 2^bits: on average the attacker finds it
/// halfway through the list, after 2^(bits - 1) guesses.
inline double years_to_crack(double entropy_bits, double guesses_per_s) {
    return std::pow(2.0, entropy_bits - 1) / guesses_per_s / SECONDS_PER_YEAR;
}

inline std::string human_duration(double years) {
    const double s = years * SECONDS_PER_YEAR;
    const std::vector<std::pair<std::string, double>> units = {{"years", SECONDS_PER_YEAR},
                                                               {"days", 86400.0},
                                                               {"hours", 3600.0},
                                                               {"min", 60.0},
                                                               {"s", 1.0},
                                                               {"ms", 1e-3},
                                                               {"us", 1e-6},
                                                               {"ns", 1e-9}};
    for (const auto& [unit, size] : units)
        if (s >= size) return s / size < 1e6 ? f("{:,.0f} {}", s / size, unit) : f("{:.1e} {}", s / size, unit);
    return f("{:.2g} ns", s * 1e9);
}

/// Entropy in bits = log2(number of equally likely passwords): 8 letters give log2(26^8) = 8 log2(26).
struct PasswordKind {
    std::string name;
    double bits;
};
inline const std::vector<PasswordKind> ENTROPY_EXAMPLES = {
    {"top-1M breached password", 20.0},
    {"8 random lowercase", 8 * std::log2(26)},
    {"8 random printable ASCII", 8 * std::log2(95)},
    {"4 random diceware words", 4 * std::log2(7776)},
    {"12 random printable ASCII", 12 * std::log2(95)},
    {"6 random diceware words", 6 * std::log2(7776)},
};

}  // namespace security
