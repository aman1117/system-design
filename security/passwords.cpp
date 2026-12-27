/// Password storage in numbers: a stored hash, what one login costs this machine, what one guess costs
/// an attacker, and what a salt does to a dictionary attack. The logic is in passwords.hpp.
///
///     ./run security/passwords
#include "security/passwords.hpp"

#include "common/check.hpp"

using namespace security;

int main() {
    print("1. A stored hash (fixed salt so the output is reproducible)");
    const std::string encoded = hash_password("correct horse battery staple", 600'000, "saltsaltsaltsalt");
    print("   {}", encoded);
    print("   verify right password: {}", verify_password("correct horse battery staple", encoded));
    print("   verify wrong password: {}", verify_password("correct horse battery stapler", encoded));

    print("\n2. Server cost of one login on THIS machine (wall clock, varies by CPU)");
    for (const int n : {10'000, 100'000, 600'000}) {
        const double start = now();
        hash_password("x", n, std::string(SALT_BYTES, 's'));
        print("   {:>9,} iterations: {:7.1f} ms", n, 1000 * (now() - start));
    }

    print("\n3. Attacker with one GPU (~1e10 SHA-256/s): expected time to crack one hash");
    const std::vector<std::pair<std::string, int>> schemes = {
        {"unsalted SHA-256", 0}, {"PBKDF2 1,000", 1'000}, {"PBKDF2 600,000", 600'000}};
    std::string line = "   " + ljust("password", 28);
    for (const auto& [name, iterations] : schemes) line += rjust(name, 20);
    print("{}", line);
    for (const auto& [name, bits] : ENTROPY_EXAMPLES) {
        line = f("   {:28}", f("{} ({:.0f} b)", name, bits));
        for (const auto& [scheme, iterations] : schemes)
            line += rjust(human_duration(years_to_crack(bits, attacker_guesses_per_s(iterations))), 20);
        print("{}", line);
    }

    print("\n4. Salt: dictionary attack on 200 users, 300-word list (fast hashes for the demo)");
    std::vector<std::string> words;
    for (int i = 0; i < 300; ++i) words.push_back(f("word{}", i));
    Dict<std::string, std::string> unsalted, salted;
    for (int i = 0; i < 200; ++i) {
        unsalted[f("u{}", i)] = legacy_sha1(words[i]);
        salted[f("u{}", i)] = hash_password(words[i], 1, std::string(SALT_BYTES, static_cast<char>(i)));
    }
    for (const auto& [name, rows] : {std::pair{"unsalted", &unsalted}, std::pair{"salted", &salted}}) {
        const CrackResult r = crack(*rows, words);
        print("   {:9} cracked {:3} users with {:6,} hash computations", name, r.cracked.size(), r.work);
    }
}
