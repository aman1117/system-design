#pragma once
/// @file
/// Whole numbers of any size: just enough arithmetic for the toy RSA in tokens.hpp, whose keys have
/// 1,024 bits while the largest built-in integer has 64.
///
/// A number is a list of digits in base 2^32, lowest digit first, and the methods are the ones you
/// use on paper in base 10: multiply digit by digit and carry; divide by guessing one digit of the
/// quotient at a time. The running time depends on the numbers, so it leaks them: for teaching only.

#include <algorithm>
#include <bit>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "common/random.hpp"

namespace security {

using namespace lab;

class BigInt {
  public:
    BigInt(u64 v = 0) : d_{static_cast<u32>(v), static_cast<u32>(v >> 32)} { trim(); }  // NOLINT: numbers convert

    static BigInt from_bytes(std::string_view big_endian) {
        BigInt x;
        x.d_.assign((big_endian.size() + 3) / 4, 0);
        for (std::size_t k = 0; k < big_endian.size(); ++k)  // k = 0 is the lowest byte, which comes last
            x.d_[k / 4] |= u32{static_cast<u8>(big_endian[big_endian.size() - 1 - k])} << (8 * (k % 4));
        x.trim();
        return x;
    }
    /// The lowest `width` bytes, highest first.
    std::string bytes(std::size_t width) const {
        std::string out(width, '\0');
        for (std::size_t k = 0; k < width; ++k) out[width - 1 - k] = static_cast<char>(digit(k / 4) >> (8 * (k % 4)));
        return out;
    }
    int bit_length() const { return d_.empty() ? 0 : 32 * static_cast<int>(d_.size()) - std::countl_zero(d_.back()); }
    bool bit(int i) const { return (digit(static_cast<std::size_t>(i / 32)) >> (i % 32) & 1) != 0; }
    void set_bit(int i) {
        const auto k = static_cast<std::size_t>(i / 32);
        if (k >= d_.size()) d_.resize(k + 1);
        d_[k] |= u32{1} << (i % 32);
    }

    friend bool operator==(const BigInt&, const BigInt&) = default;
    friend bool operator<(const BigInt& a, const BigInt& b) {
        if (a.d_.size() != b.d_.size()) return a.d_.size() < b.d_.size();
        return std::lexicographical_compare(a.d_.rbegin(), a.d_.rend(), b.d_.rbegin(), b.d_.rend());
    }
    friend BigInt operator+(BigInt a, const BigInt& b) {
        a.d_.resize(std::max(a.d_.size(), b.d_.size()) + 1);
        a.add(b, 0);
        a.trim();
        return a;
    }
    /// Needs a >= b: there are no negative numbers here.
    friend BigInt operator-(BigInt a, const BigInt& b) {
        a.subtract(b, 1, 0);
        a.trim();
        return a;
    }
    friend BigInt operator*(const BigInt& a, const BigInt& b) {
        BigInt product;
        product.d_.assign(a.d_.size() + b.d_.size(), 0);
        for (std::size_t i = 0; i < a.d_.size(); ++i) {
            u64 carry = 0;
            for (std::size_t j = 0; j < b.d_.size(); ++j) {
                carry += u64{a.d_[i]} * b.d_[j] + product.d_[i + j];
                product.d_[i + j] = static_cast<u32>(carry);
                carry >>= 32;
            }
            product.d_[i + b.d_.size()] = static_cast<u32>(carry);
        }
        product.trim();
        return product;
    }
    friend BigInt operator/(const BigInt& a, const BigInt& b) { return divide(a, b).first; }
    friend BigInt operator%(const BigInt& a, const BigInt& b) { return divide(a, b).second; }

  private:
    static std::pair<BigInt, BigInt> divide(const BigInt& a, const BigInt& b);  // quotient and remainder

    u32 digit(std::size_t i) const { return i < d_.size() ? d_[i] : 0; }
    void trim() {
        while (!d_.empty() && d_.back() == 0) d_.pop_back();
    }
    /// *this += b * 2^(32 * place). True if a carry left the top digit.
    bool add(const BigInt& b, std::size_t place) {
        u64 carry = 0;
        for (std::size_t i = place; i < d_.size() && (i < place + b.d_.size() || carry); ++i) {
            carry += u64{d_[i]} + b.digit(i - place);
            d_[i] = static_cast<u32>(carry);
            carry >>= 32;
        }
        return carry != 0;
    }
    /// *this -= b * factor * 2^(32 * place). True if the result fell below zero and wrapped around.
    bool subtract(const BigInt& b, u64 factor, std::size_t place) {
        u64 carry = 0, borrow = 0;
        for (std::size_t i = place; i < d_.size() && (i <= place + b.d_.size() || borrow); ++i) {
            carry += factor * b.digit(i - place);
            const u64 difference = u64{d_[i]} - static_cast<u32>(carry) - borrow;
            d_[i] = static_cast<u32>(difference);
            borrow = difference >> 63;
            carry >>= 32;
        }
        return borrow != 0;
    }

    std::vector<u32> d_;  // digits in base 2^32, lowest first, no zeros at the top
};

/// Long division (Knuth, The Art of Computer Programming, volume 2, algorithm D). Each digit of the
/// quotient is guessed from the leading digits: on paper, for 6217 / 74 you try 62 / 7 = 8. Doubling
/// both numbers until the divisor's top bit is 1 keeps every guess at most 2 too large.
inline std::pair<BigInt, BigInt> BigInt::divide(const BigInt& a, const BigInt& b) {
    if (a < b) return {0, a};
    BigInt quotient;
    if (b.d_.size() == 1) {  // one digit: no guessing needed
        quotient.d_.resize(a.d_.size());
        u64 rest = 0;
        for (std::size_t i = a.d_.size(); i-- > 0;) {
            rest = rest << 32 | a.d_[i];
            quotient.d_[i] = static_cast<u32>(rest / b.d_[0]);
            rest %= b.d_[0];
        }
        quotient.trim();
        return {quotient, rest};
    }
    const BigInt scale = u64{1} << std::countl_zero(b.d_.back());
    const BigInt divisor = b * scale;
    BigInt rest = a * scale;
    rest.d_.resize(a.d_.size() + 1);
    const std::size_t n = divisor.d_.size();
    quotient.d_.resize(rest.d_.size() - n);
    for (std::size_t i = quotient.d_.size(); i-- > 0;) {
        const u64 leading = u64{rest.d_[i + n]} << 32 | rest.d_[i + n - 1];
        u64 guess = std::min<u64>(leading / divisor.d_.back(), 0xFFFFFFFF);
        // Too large a guess makes the difference wrap around below zero. Add the divisor back until
        // it wraps around again, upwards.
        for (bool negative = rest.subtract(divisor, guess, i); negative; --guess) negative = !rest.add(divisor, i);
        quotient.d_[i] = static_cast<u32>(guess);
    }
    quotient.trim();
    rest.trim();
    return {quotient, rest / scale};
}

/// base^exponent mod m by repeated squaring: x^13 = x^8 * x^4 * x^1, one squaring per bit of the
/// exponent instead of one multiplication per unit.
inline BigInt pow_mod(BigInt base, const BigInt& exponent, const BigInt& m) {
    BigInt result = 1;
    for (int i = 0; i < exponent.bit_length(); ++i) {
        if (exponent.bit(i)) result = result * base % m;
        base = base * base % m;
    }
    return result;
}

/// The x with a * x = 1 (mod m), by Euclid's algorithm. Every remainder r it produces is a multiple
/// of a, up to multiples of m; we carry the factor t with r = a * t (mod m) until r is 1.
inline BigInt inverse_mod(const BigInt& a, const BigInt& m) {
    BigInt r0 = m, r1 = a % m, t0 = 0, t1 = 1;
    while (!(r1 == 0)) {
        const BigInt q = r0 / r1;
        const BigInt r2 = r0 - q * r1, t2 = (t0 + (m - q * t1 % m)) % m;  // t0 - q t1, kept positive
        r0 = r1, r1 = r2, t0 = t1, t1 = t2;
    }
    return t0;
}

inline BigInt random_bits(Random& rng, int bits) {
    std::string bytes;
    for (; bits > 0; bits -= 32) bytes = be_bytes(rng.getrandbits(std::min(bits, 32)), 4) + bytes;  // lowest word first
    return BigInt::from_bytes(bytes);
}
/// Uniform in [0, n): draw as many bits as n has, and draw again if the number is too large.
inline BigInt random_below(Random& rng, const BigInt& n) {
    BigInt x = random_bits(rng, n.bit_length());
    while (!(x < n)) x = random_bits(rng, n.bit_length());
    return x;
}

/// Miller-Rabin primality test. If n is prime, then x^(n-1) = 1 (mod n) for every x, and the only square roots
/// of 1 are 1 and -1. Write n - 1 = d * 2^s, start from x^d and square: a composite n breaks one of
/// the two rules for at least 3 of 4 values of x, so 24 rounds miss it with probability < 4^-24.
inline bool is_probable_prime(const BigInt& n, Random& rng, int rounds = 24) {
    if (n < 2) return false;
    for (const u64 p : {2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37})
        if (n % p == 0) return n == p;
    const BigInt minus_one = n - 1;
    BigInt d = minus_one;
    int s = 0;
    for (; !d.bit(0); ++s) d = d / 2;
    for (int round = 0; round < rounds; ++round) {
        BigInt x = pow_mod(random_below(rng, n - 3) + 2, d, n);
        if (x == 1) continue;
        for (int i = 1; i < s && !(x == minus_one); ++i) x = x * x % n;
        if (!(x == minus_one)) return false;
    }
    return true;
}

}  // namespace security
