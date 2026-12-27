#pragma once
/// @file
/// Erasure codes from scratch: systematic Reed-Solomon (any k of n shards rebuild the data) and
/// Azure-style Local Reconstruction Codes (cheap repair of one lost shard).
///
/// What it builds:
///   - LinearCode: the general machinery. A code is an n x k generator matrix G over GF(256);
///     shard i = row i of G times the k data shards. Decoding = pick k surviving rows that are
///     linearly independent, invert that k x k matrix, multiply. recoverable(lost) is a rank test.
///   - ReedSolomon(k, m, kind): G = [I ; P]. "cauchy" uses a Cauchy matrix P (every square
///     submatrix is invertible, so ANY k of the n = k + m shards suffice: the code is MDS).
///     "vandermonde" uses V * inv(V_top), the classic construction. "naive" stacks I on top of raw
///     Vandermonde rows: a famous mistake that is NOT MDS (the check's negative control).
///   - LRC(k, l, r): k data shards in l local groups, one XOR parity per group, r global parities.
///     Losing one shard costs k/l reads instead of k. Azure Storage uses LRC(12, 2, 2).
///   - split()/join(): bytes <-> k equal shards (zero padding; the caller keeps the length).
///   - repair_reads(): how many shards you must read to rebuild one lost shard.
///
/// Key idea: an MDS code with k data and m parity shards survives ANY m losses at storage overhead
/// n/k. RS(10,4) stores 1.4 bytes per byte and survives 4 losses; 3x replication stores 3 bytes per
/// byte and survives 2. The price is repair: rebuilding one lost RS shard reads k shards (10x the
/// lost data) over the network, and this is the cost that LRC attacks.
///
///     ./run blob_storage/reed_solomon

#include <algorithm>
#include <map>
#include <numeric>
#include <optional>

#include "blob_storage/gf256.hpp"

namespace blob_storage {

using namespace lab;
using gf256::Matrix;

/// Too many shards lost (or a bad combination): the data cannot be rebuilt.
struct DecodeError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Surviving shards by index: 0..k-1 are the data shards, k..n-1 the parity shards.
using Shards = std::map<int, Bytes>;

/// A systematic linear code: the first k rows of the generator are the identity.
class LinearCode {
  public:
    LinearCode(std::string name, int k, Matrix generator)
        : name(std::move(name)),
          k(k),
          n(static_cast<int>(generator.size())),
          m(n - k),
          generator(std::move(generator)) {
        if (n < k || !std::equal(this->generator.begin(), this->generator.begin() + k, gf256::identity(k).begin()))
            throw std::invalid_argument("the code must be systematic");
    }
    virtual ~LinearCode() = default;

    double overhead() const { return static_cast<double>(n) / k; }

    // -------------------------------------------------------------- encode
    /// k equal-size data shards -> n shards (the k data shards, then n - k parity shards).
    std::vector<Bytes> encode(const std::vector<Bytes>& data_shards) const {
        if (static_cast<int>(data_shards.size()) != k)
            throw std::invalid_argument("encode needs exactly k data shards");
        for (const Bytes& s : data_shards)
            if (s.size() != data_shards[0].size()) throw std::invalid_argument("shards must have equal size");
        std::vector<Bytes> shards = data_shards;
        const std::vector<std::string_view> data(data_shards.begin(), data_shards.end());
        for (int i = k; i < n; ++i) shards.push_back(gf256::dot_shards(generator[i], data));
        return shards;
    }

    // -------------------------------------------------------------- decode
    /// k linearly independent surviving rows, data rows first (they are identity rows, so a
    /// survivor that is a data shard needs no arithmetic). Nothing if it is impossible.
    std::optional<std::vector<int>> choose_rows(std::vector<int> available) const {
        std::sort(available.begin(), available.end());  // data shards have the lowest indices
        std::vector<int> chosen;
        Matrix rows;
        for (const int i : available) {
            rows.push_back(generator[i]);
            if (gf256::rank(rows) < static_cast<int>(rows.size())) {  // depends on the rows before it
                rows.pop_back();
                continue;
            }
            chosen.push_back(i);
            if (static_cast<int>(chosen.size()) == k) return chosen;
        }
        return std::nullopt;
    }

    bool recoverable(const std::vector<int>& lost) const {
        Matrix surviving_rows;
        for (int i = 0; i < n; ++i)
            if (std::find(lost.begin(), lost.end(), i) == lost.end()) surviving_rows.push_back(generator[i]);
        return gf256::rank(surviving_rows) == k;
    }

    /// Surviving shards {index: bytes} (equal lengths) -> the k data shards, in order.
    /// Pick k independent rows with choose_rows (data rows first, so healthy reads never decode),
    /// invert that k x k submatrix of the generator and rebuild only the missing data shards.
    /// Throws DecodeError when the survivors have rank < k: it never returns garbage.
    /// README section 5; graded by blob_check section 2 ("every k-subset of shards rebuilds the
    /// data", "every 4-loss pattern raises DecodeError") and the node-loss checks of section 4.
    std::vector<Bytes> decode(const Shards& shards) const {
        std::vector<int> available;
        for (const auto& [i, shard] : shards) available.push_back(i);
        const auto rows = choose_rows(available);
        if (!rows)
            throw DecodeError(f("{} shards lost, survivors have rank < {}", n - static_cast<int>(shards.size()), k));

        std::vector<Bytes> data(k);
        std::vector<int> missing;
        for (int j = 0; j < k; ++j) {
            if (const auto it = shards.find(j); it != shards.end()) data[j] = it->second;
            else missing.push_back(j);
        }
        if (missing.empty()) return data;

        Matrix surviving_rows;
        std::vector<std::string_view> inputs;
        for (const int i : *rows) {
            surviving_rows.push_back(generator[i]);
            inputs.push_back(shards.at(i));
        }
        const Matrix decode_matrix = gf256::mat_inv(surviving_rows);
        for (const int j : missing) data[j] = gf256::dot_shards(decode_matrix[j], inputs);
        return data;
    }

    /// Rebuild ALL n shards (what a repair job does after a disk dies). Survivors are kept as they are.
    std::vector<Bytes> reconstruct(const Shards& shards) const {
        std::vector<Bytes> full = encode(decode(shards));
        for (const auto& [i, shard] : shards) full[i] = shard;
        return full;
    }

    // -------------------------------------------------------------- repair cost
    /// Shards read to rebuild one lost shard when everything else is healthy.
    virtual int repair_reads(int /*lost_index*/) const { return k; }

    std::string name;
    int k, n, m;
    Matrix generator;
};

/// Every k-element subset of 0..n-1 in lexicographic order: {0,1}, {0,2}, ..., {n-2,n-1}.
inline std::vector<std::vector<int>> combinations(int n, int k) {
    std::vector<std::vector<int>> out;
    if (k > n) return out;
    std::vector<int> c(k);
    std::iota(c.begin(), c.end(), 0);
    for (;;) {
        out.push_back(c);
        int i = k - 1;
        while (i >= 0 && c[i] == n - k + i) --i;  // the rightmost element that can still grow
        if (i < 0) return out;
        ++c[i];
        for (int j = i + 1; j < k; ++j) c[j] = c[j - 1] + 1;
    }
}

// ------------------------------------------------------------------ Reed-Solomon

/// The generator matrix of RS(k, m): k rows of identity, then m parity rows.
inline Matrix rs_generator(int k, int m, const std::string& kind = "cauchy") {
    const int n = k + m;
    if (n > 256) throw std::invalid_argument("GF(256) supports at most 256 shards");
    Matrix g = gf256::identity(k);
    if (kind == "cauchy") {
        // The x's of the parity rows and the y's of the data columns must all be distinct.
        std::vector<int> xs(m), ys(k);
        std::iota(xs.begin(), xs.end(), k);
        std::iota(ys.begin(), ys.end(), 0);
        const Matrix parity = gf256::cauchy(xs, ys);
        g.insert(g.end(), parity.begin(), parity.end());
    } else if (kind == "vandermonde") {
        // G = V * inv(V_top). Multiplying by an invertible matrix on the right keeps "any k rows are
        // independent" and turns the top k rows into the identity (systematic).
        const Matrix v = gf256::vandermonde(n, k);
        g = gf256::mat_mul(v, gf256::mat_inv(Matrix(v.begin(), v.begin() + k)));
    } else if (kind == "naive") {
        // The bug: identity on top of raw Vandermonde rows. Some k-subsets are singular.
        const Matrix v = gf256::vandermonde(n, k);
        g.insert(g.end(), v.begin() + k, v.end());
    } else {
        throw std::invalid_argument("unknown kind of Reed-Solomon code: " + kind);
    }
    return g;
}

class ReedSolomon : public LinearCode {
  public:
    ReedSolomon(int k, int m, const std::string& kind = "cauchy")
        : LinearCode(f("RS({},{})", k, m), k, rs_generator(k, m, kind)), kind(kind) {}

    std::string kind;
};

// ------------------------------------------------------------------ Local Reconstruction Codes

/// Rows of the l local parities: parity g is the XOR of the data shards of group g.
inline Matrix lrc_local_rows(int k, int group) {
    Matrix rows(k / group, std::vector<int>(k, 0));
    for (int j = 0; j < k; ++j) rows[j / group][j] = 1;
    return rows;
}

/// Can the code with these global rows rebuild the data after every loss of 3 shards?
inline bool survives_any_3_losses(int k, int group, const Matrix& global_rows) {
    Matrix g = gf256::identity(k);
    for (const Matrix& rows : {lrc_local_rows(k, group), global_rows}) g.insert(g.end(), rows.begin(), rows.end());
    const LinearCode code("candidate", k, g);
    for (const auto& lost : combinations(code.n, 3))
        if (!code.recoverable(lost)) return false;
    return true;
}

/// Global parity rows. Parity t gives data shard j the coefficient alpha_j^(t+1).
///
/// Azure's trick (Huang et al. 2012) for two groups: draw the alphas of group 0 from bytes that use
/// only the low 4 bits (1, 2, 3, ...) and those of group 1 from bytes that use only the high 4 bits
/// (16, 32, 48, ...). Then a sum of two alphas of one group can never equal a sum from the other
/// group, which is exactly what makes "2 lost in each group" decodable: the code becomes maximally
/// recoverable (every loss pattern that can be decoded at all is decoded).
/// Other shapes fall back to a search for coefficients that survive every 3-loss pattern.
inline Matrix lrc_global_rows(int k, int group, int r) {
    const auto rows_for = [&](const std::vector<int>& alphas) {
        Matrix rows(r);
        for (int t = 0; t < r; ++t)
            for (const int a : alphas) rows[t].push_back(gf256::power(a, t + 1));
        return rows;
    };
    if (r == 2 && k / group == 2 && group <= 15) {
        std::vector<int> alphas;
        for (int a = 1; a <= group; ++a) alphas.push_back(a);
        for (int a = 1; a <= group; ++a) alphas.push_back(16 * a);
        const Matrix rows = rows_for(alphas);
        if (!survives_any_3_losses(k, group, rows))
            throw std::logic_error("these alphas must survive every 3-loss pattern");
        return rows;
    }
    for (int start = 1; start < 200; ++start) {
        std::vector<int> alphas;
        for (int j = 0; j < k; ++j) alphas.push_back(gf256::EXP[(start + 7 * j) % 255]);
        const Matrix rows = rows_for(alphas);
        if (survives_any_3_losses(k, group, rows)) return rows;
    }
    throw std::runtime_error("no global coefficients found");
}

/// Local Reconstruction Code LRC(k, l, r): l local XOR parities + r global parities.
class LRC : public LinearCode {
  public:
    LRC(int k, int l, int r)
        : LinearCode(f("LRC({},{},{})", k, l, r), k, lrc_generator(k, l, r)), l(l), r(r), group(k / l) {}

    /// The local group of shard i; nothing for a global parity, which belongs to no group.
    std::optional<int> group_of(int i) const {
        if (i < k) return i / group;
        if (i < k + l) return i - k;
        return std::nullopt;
    }
    std::vector<int> group_members(int g) const {
        std::vector<int> members(group);
        std::iota(members.begin(), members.end(), g * group);
        members.push_back(k + g);
        return members;
    }
    int repair_reads(int lost_index) const override { return group_of(lost_index) ? group : k; }

    /// Rebuild one data or local-parity shard: the XOR of the rest of its group.
    Bytes local_repair(int lost_index, const Shards& shards) const {
        const auto g = group_of(lost_index);
        if (!g) throw std::invalid_argument("global parities have no local group");
        std::vector<int> others = group_members(*g);
        std::erase(others, lost_index);
        Bytes sum = shards.at(others[0]);
        for (std::size_t j = 1; j < others.size(); ++j) sum = gf256::xor_bytes(sum, shards.at(others[j]));
        return sum;
    }

    int l, r, group;

  private:
    static Matrix lrc_generator(int k, int l, int r) {
        if (k % l) throw std::invalid_argument("k must be divisible by l");
        Matrix g = gf256::identity(k);
        for (const Matrix& rows : {lrc_local_rows(k, k / l), lrc_global_rows(k, k / l, r)})
            g.insert(g.end(), rows.begin(), rows.end());
        return g;
    }
};

// ------------------------------------------------------------------ bytes <-> shards

/// Cut data into k equal shards; the last ones are padded with zeros. join() needs the original
/// length to drop the padding again.
inline std::vector<Bytes> split(const Bytes& data, int k) {
    const std::size_t size = std::max<std::size_t>(1, (data.size() + k - 1) / k);
    Bytes padded = data;
    padded.resize(size * k, '\0');
    std::vector<Bytes> shards;
    for (int i = 0; i < k; ++i) shards.push_back(padded.substr(i * size, size));
    return shards;
}

inline Bytes join(const std::vector<Bytes>& shards, std::size_t length) {
    Bytes data;
    for (const Bytes& s : shards) data += s;
    return data.substr(0, length);
}

/// What is left of `shards` after losing the ones numbered in `lost`.
inline Shards survivors(const std::vector<Bytes>& shards, const std::vector<int>& lost) {
    Shards left;
    for (int i = 0; i < static_cast<int>(shards.size()); ++i)
        if (std::find(lost.begin(), lost.end(), i) == lost.end()) left[i] = shards[i];
    return left;
}

// ------------------------------------------------------------------ analysis helpers

struct PatternCount {
    int ok = 0, total = 0;
    double fraction() const { return static_cast<double>(ok) / total; }
};
/// How many of all the sets of `losses` lost shards the code can rebuild.
inline PatternCount recoverable_fraction(const LinearCode& code, int losses) {
    PatternCount c;
    for (const auto& lost : combinations(code.n, losses)) {
        ++c.total;
        c.ok += code.recoverable(lost);
    }
    return c;
}

/// Shards read to rebuild one lost shard, averaged over which shard was lost.
inline double mean_repair_reads(const LinearCode& code) {
    double reads = 0;
    for (int i = 0; i < code.n; ++i) reads += code.repair_reads(i);
    return reads / code.n;
}

}  // namespace blob_storage
