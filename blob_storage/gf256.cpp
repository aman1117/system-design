/// GF(256) by hand: the first powers of 2, one product computed two ways, an inverse, and a
/// Vandermonde matrix times its inverse (gf256.hpp explains the field).
///
///     ./run blob_storage/gf256
#include "blob_storage/gf256.hpp"

using namespace blob_storage;
using namespace blob_storage::gf256;

int main() {
    print("GF(256) with polynomial 0x11d, generator 2");
    print("  first powers of 2: {}", std::vector<int>(EXP.begin(), EXP.begin() + 12));
    print("  2^8 = 0x100 reduced by 0x11d -> 0x1d = {}", EXP[8]);
    const int a = 0x57, b = 0x83;
    print("  0x{:02x} * 0x{:02x} = 0x{:02x} (tables) = 0x{:02x} (shift-and-xor)", a, b, mul(a, b), mul_slow(a, b));
    print("  inv(0x{:02x}) = 0x{:02x};  0x{:02x} * inv = {}", a, inv(a), a, mul(a, inv(a)));
    print("  0x{:02x} + 0x{:02x} = {}  (every element is its own negative)", a, a, add(a, a));

    const Matrix v = vandermonde(4, 4);
    print("\nVandermonde 4x4 (rows = points 0..3, columns = powers 0..3):");
    print("{}", show(v));
    print("its inverse:");
    print("{}", show(mat_inv(v)));
    print("V * V^-1 == I: {}", mat_mul(v, mat_inv(v)) == identity(4));

    Bytes shard;
    for (char i = 0; i < 16; ++i) shard += i;
    print("\nmul_bytes(3, 00..0f) = {}", hex_bytes(mul_bytes(3, shard)));
}
