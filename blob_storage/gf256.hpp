#pragma once
/// @file
/// GF(256): the finite field in which every Reed-Solomon storage code (S3, Azure, HDFS, Backblaze,
/// Ceph, ISA-L) does its arithmetic.
///
/// What it builds:
///   - field arithmetic on bytes: add (XOR), and mul/div/inv/power with log/exp tables
///   - mul_slow(): multiplication straight from the definition (multiply without carries, then
///     reduce modulo the polynomial); blob_check compares the fast version with it on all pairs
///   - matrices over GF(256): multiply, Gauss-Jordan inverse, rank, Vandermonde and Cauchy
///   - mul_bytes(), xor_bytes(), dot_shards(): the same arithmetic on whole shards, one table
///     lookup per byte
///
/// Key idea: a byte is a polynomial of degree < 8 whose coefficients are its bits. Adding is XOR
/// (no carries, and every element is its own negative). Multiplying multiplies the polynomials
/// and reduces the result modulo an irreducible polynomial of degree 8, here
/// x^8 + x^4 + x^3 + x^2 + 1 (0x11d). Because 0x11d is also *primitive*, the powers 2^0, 2^1, ...,
/// 2^254 of the element 2 (the polynomial "x") are all 255 non-zero bytes. So every non-zero a is
/// 2^log(a), and a * b = 2^(log a + log b): three table lookups and one addition. Division and
/// inverses follow, and they make it possible to solve a linear system of bytes, which is what
/// decoding an erasure code means.
///
///     ./run blob_storage/gf256

#include <array>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/fmt.hpp"
#include "common/text.hpp"

namespace blob_storage {

/// Raw bytes. A std::string, as everywhere in common/: hashes and random bytes use it too.
using Bytes = std::string;

}  // namespace blob_storage

/// The field has its own namespace, so that call sites read gf256::mul(a, b) and gf256::inv(a).
/// An element is an int in 0..255; only whole shards are stored as bytes.
namespace blob_storage::gf256 {

using namespace lab;

inline constexpr int POLY = 0x11D;  // x^8 + x^4 + x^3 + x^2 + 1, primitive over GF(2)

struct Tables {
    std::array<int, 512> exp{};  ///< exp[i] = 2^i; written twice, so exp[log a + log b] needs no "mod 255"
    std::array<int, 256> log{};  ///< log[a] = the i with 2^i = a (log[0] does not exist and is never used)
};
constexpr Tables build_tables() {
    Tables t;
    int x = 1;
    for (int i = 0; i < 255; ++i) {
        t.exp[i] = x;
        t.log[x] = i;
        x <<= 1;                   // multiply by the generator 2, the polynomial "x"
        if (x & 0x100) x ^= POLY;  // an x^8 term appeared: reduce modulo the polynomial
    }
    for (int i = 255; i < 512; ++i) t.exp[i] = t.exp[i - 255];
    return t;
}
inline constexpr Tables TABLES = build_tables();
inline constexpr const std::array<int, 512>& EXP = TABLES.exp;
inline constexpr const std::array<int, 256>& LOG = TABLES.log;

// ---------------------------------------------------------------- field arithmetic

/// Addition and subtraction are the same operation: XOR.
constexpr int add(int a, int b) { return a ^ b; }

constexpr int mul(int a, int b) { return a == 0 || b == 0 ? 0 : EXP[LOG[a] + LOG[b]]; }

/// Reference multiply straight from the definition: shift-and-XOR, reduce on overflow.
constexpr int mul_slow(int a, int b) {
    int result = 0;
    while (b) {
        if (b & 1) result ^= a;
        a <<= 1;
        if (a & 0x100) a ^= POLY;
        b >>= 1;
    }
    return result;
}

constexpr int inv(int a) {
    if (a == 0) throw std::domain_error("0 has no inverse in GF(256)");
    return EXP[255 - LOG[a]];
}

constexpr int div(int a, int b) {
    if (b == 0) throw std::domain_error("division by zero in GF(256)");
    return a == 0 ? 0 : EXP[LOG[a] + 255 - LOG[b]];
}

/// a^n for n >= 0, with 0^0 = 1. The powers of 2 repeat after 255 steps, so exponents count modulo 255.
constexpr int power(int a, int n) {
    if (n == 0) return 1;
    return a == 0 ? 0 : EXP[LOG[a] * n % 255];
}

// ---------------------------------------------------------------- whole shards

using MulTable = std::array<std::array<u8, 256>, 256>;
inline MulTable build_mul_table() {
    MulTable t{};
    for (int c = 0; c < 256; ++c)
        for (int x = 0; x < 256; ++x) t[c][x] = static_cast<u8>(mul(c, x));
    return t;
}
/// MUL_TABLE[c][x] = c * x. To multiply a whole shard by a constant c, take row c (256 bytes, so it
/// stays in the fastest cache) and look up every byte of the shard in it.
inline const MulTable MUL_TABLE = build_mul_table();

/// sum += c * data, byte by byte: the inner loop of encoding, decoding and repair.
inline void add_scaled(Bytes& sum, int c, std::string_view data) {
    if (sum.size() != data.size()) throw std::invalid_argument("add_scaled: the two strings differ in length");
    if (c == 0) return;
    // Local pointers: a write to sum[i] could change the string object itself, so without them the
    // compiler would have to read its address again for every byte.
    char* out = sum.data();
    const char* in = data.data();
    const std::size_t n = data.size();
    if (c == 1) {  // plain XOR, which the CPU does 16 bytes or more at a time
        for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<char>(out[i] ^ in[i]);
        return;
    }
    const auto& times_c = MUL_TABLE[c];
    for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<char>(out[i] ^ times_c[static_cast<u8>(in[i])]);
}

/// Every byte of `data` multiplied by the constant c.
inline Bytes mul_bytes(int c, std::string_view data) {
    Bytes out(data.size(), '\0');
    add_scaled(out, c, data);
    return out;
}

/// Bytewise XOR: the sum of two vectors over GF(256).
inline Bytes xor_bytes(std::string_view a, std::string_view b) {
    Bytes out(a);
    add_scaled(out, 1, b);
    return out;
}

/// sum_j coefs[j] * shards[j]: one row of a matrix times a column of shards. Encoding and decoding
/// are nothing but this, once per shard to compute.
inline Bytes dot_shards(const std::vector<int>& coefs, const std::vector<std::string_view>& shards) {
    Bytes sum(shards.at(0).size(), '\0');
    for (std::size_t j = 0; j < shards.size(); ++j) add_scaled(sum, coefs[j], shards[j]);
    return sum;
}

/// "00 1f a3": the bytes in hexadecimal, for printing.
inline std::string hex_bytes(std::string_view data) {
    std::vector<std::string> parts;
    for (const char c : data) parts.push_back(f("{:02x}", static_cast<u8>(c)));
    return lab::join(parts, " ");
}

// ---------------------------------------------------------------- matrices over GF(256)

using Matrix = std::vector<std::vector<int>>;

inline Matrix identity(int n) {
    Matrix m(n, std::vector<int>(n, 0));
    for (int i = 0; i < n; ++i) m[i][i] = 1;
    return m;
}

inline Matrix mat_mul(const Matrix& a, const Matrix& b) {
    Matrix out(a.size(), std::vector<int>(b.at(0).size(), 0));
    for (std::size_t i = 0; i < a.size(); ++i)
        for (std::size_t t = 0; t < b.size(); ++t)
            for (std::size_t j = 0; j < b[t].size(); ++j) out[i][j] ^= mul(a[i][t], b[t][j]);
    return out;
}

/// Inverse of a square matrix over GF(256) (entries 0..255) by Gauss-Jordan on [M | I]; throws
/// std::invalid_argument if M is singular. Field operations only: add/subtract = XOR, scale with
/// mul/inv. M is not changed. README sections 4-5 (decode = invert k surviving rows); graded by
/// blob_check section 1 ("M * inv(M) == I") and by every RS/LRC decode in section 2.
inline Matrix mat_inv(const Matrix& m) {
    const int n = static_cast<int>(m.size());
    Matrix aug = m;  // the row operations that turn M into I turn I into the inverse of M
    for (int i = 0; i < n; ++i) {
        aug[i].resize(2 * n, 0);
        aug[i][n + i] = 1;
    }
    for (int col = 0; col < n; ++col) {
        int pivot = col;
        while (pivot < n && aug[pivot][col] == 0) ++pivot;
        if (pivot == n) throw std::invalid_argument("singular matrix");
        std::swap(aug[col], aug[pivot]);
        const int scale = inv(aug[col][col]);
        for (int& x : aug[col]) x = mul(scale, x);
        for (int r = 0; r < n; ++r) {
            const int factor = aug[r][col];
            if (r == col || factor == 0) continue;
            for (int j = 0; j < 2 * n; ++j) aug[r][j] ^= mul(factor, aug[col][j]);
        }
    }
    for (auto& row : aug) row.erase(row.begin(), row.begin() + n);
    return aug;
}

/// Row rank by Gaussian elimination (works for any shape): how many of the rows are independent.
inline int rank(Matrix rows) {
    const int n = static_cast<int>(rows.size());
    int r = 0;
    for (std::size_t col = 0; r < n && col < rows[0].size(); ++col) {
        int pivot = r;
        while (pivot < n && rows[pivot][col] == 0) ++pivot;
        if (pivot == n) continue;
        std::swap(rows[r], rows[pivot]);
        const int scale = inv(rows[r][col]);
        for (int& x : rows[r]) x = mul(scale, x);
        for (int i = 0; i < n; ++i) {
            const int factor = rows[i][col];
            if (i == r || factor == 0) continue;
            for (std::size_t j = 0; j < rows[i].size(); ++j) rows[i][j] ^= mul(factor, rows[r][j]);
        }
        ++r;
    }
    return r;
}

/// V[i][j] = i^j over GF(256) (with 0^0 = 1). Any `cols` rows are linearly independent, because
/// the evaluation points 0, 1, ..., rows-1 are distinct field elements.
inline Matrix vandermonde(int rows, int cols) {
    Matrix v(rows, std::vector<int>(cols));
    for (int i = 0; i < rows; ++i)
        for (int j = 0; j < cols; ++j) v[i][j] = power(i, j);
    return v;
}

/// C[i][j] = 1 / (x_i + y_j). All x's and y's must be distinct; then EVERY square submatrix of C
/// is invertible, which is exactly the MDS property an erasure code needs.
inline Matrix cauchy(const std::vector<int>& xs, const std::vector<int>& ys) {
    Matrix c;
    for (const int x : xs) {
        c.emplace_back();
        for (const int y : ys) c.back().push_back(inv(add(x, y)));
    }
    return c;
}

/// The matrix as text, one row per line.
inline std::string show(const Matrix& m) {
    std::vector<std::string> lines;
    for (const auto& row : m) {
        std::vector<std::string> cells;
        for (const int x : row) cells.push_back(f("{:3d}", x));
        lines.push_back(lab::join(cells, " "));
    }
    return lab::join(lines, "\n");
}

}  // namespace blob_storage::gf256
