/// Watch Reed-Solomon work byte by byte: encode 4 data shards into 6, lose 2, rebuild them.
///
/// Step by step in your terminal:
///   1. a 23-byte message cut into k = 4 data shards of 6 bytes (the last one is padded)
///   2. the 6 x 4 systematic generator matrix [I ; Cauchy]
///   3. one parity byte computed by hand: products via the log/exp tables, sums via XOR
///   4. the 6 shards on 6 "nodes"
///   5. two nodes die (a data shard and a parity shard)
///   6. pick 4 survivors, take their 4 rows of the generator, invert that 4 x 4 matrix
///   7. rebuild the lost data byte by byte and re-encode the lost parity
///   8. lose a third shard: RS(4,2) refuses cleanly instead of returning garbage
///
///     ./run blob_storage/rs_visual                 (press Enter for the next step)
///     ./run blob_storage/rs_visual --no-pause
///     ./run blob_storage/rs_visual --message "any text you like" --lose 0 5
#include "blob_storage/reed_solomon.hpp"

#include "common/args.hpp"
#include "common/term.hpp"

using namespace blob_storage;
using gf256::hex_bytes;
using Box = std::vector<std::string>;

void step(int n, const std::string& title) {
    const int fill = std::max(0, 60 - static_cast<int>(utf8_len(title)));
    print("\n{}", bold(f("── Step {}: {} ", n, title) + repeat("─", fill)));
}
void wait_for_enter() { pause("  [Enter] "); }

/// The bytes as text; "·" stands for a byte that is not a printable character.
std::string ascii_of(const Bytes& bytes) {
    std::string out;
    for (const char c : bytes) out += c >= 32 && c < 127 ? std::string(1, c) : "·";
    return out;
}

Box shard_box(const std::string& label, const Bytes& shard, bool lost = false) {
    const std::string body = lost ? "  ✗ LOST ✗   " : hex_bytes(shard), text = lost ? "" : ascii_of(shard);
    const std::size_t width = std::max<std::size_t>(utf8_len(body), 17);
    const std::string edge = repeat("─", static_cast<long long>(width) + 2);
    const auto line = [&](const std::string& s) { return "│ " + ljust(s, width) + " │"; };
    return {"┌" + edge + "┐", line(label), line(body), line(text), "└" + edge + "┘"};
}

void print_boxes(const std::vector<Box>& boxes) {
    const std::size_t per_row = boxes.size() > 4 ? 3 : boxes.size();  // keep lines under ~70 columns
    for (std::size_t start = 0; start < boxes.size(); start += per_row)
        for (std::size_t row = 0; row < boxes[0].size(); ++row) {
            std::vector<std::string> parts;
            for (std::size_t b = start; b < std::min(boxes.size(), start + per_row); ++b)
                parts.push_back(boxes[b][row]);
            print("  {}", lab::join(parts, " "));
        }
}

void print_matrix(const Matrix& m, const std::vector<std::string>& labels) {
    for (std::size_t i = 0; i < m.size(); ++i) print("    {:>4} │ {} │", labels[i], gf256::show({m[i]}));
}

/// Print sum_j c_j * v_j with each GF(256) product spelled out via the log tables.
int show_product(const std::vector<int>& coefs, const std::vector<int>& values, const std::vector<std::string>& names) {
    int sum = 0;
    std::vector<std::string> terms;
    for (std::size_t j = 0; j < values.size(); ++j) {
        const int c = coefs[j], v = values[j], product = gf256::mul(c, v);
        const int log_c = gf256::LOG[c], log_v = gf256::LOG[v];
        const std::string how =
            c && v ? f("EXP[LOG[{}] + LOG[{}]] = EXP[{} + {}] = EXP[{}]", c, v, log_c, log_v, log_c + log_v)
                   : "0 (a factor is 0)";
        print("      {:3d} * {}={:3d}  ->  {} = {:3d}", c, names[j], v, how, product);
        terms.push_back(std::to_string(product));
        sum ^= product;
    }
    print("      sum (XOR): {} = {}", lab::join(terms, " ^ "), sum);
    return sum;
}

int main(int argc, char** argv) {
    Args args(argc, argv, "Watch RS(4,2) encode a message, lose two shards and rebuild them.");
    if (args.flag("--no-pause", "do not wait for Enter between the steps")) no_pause();
    const std::string message = args.str("--message", "Erasure codes save $$$!", "the text to store");
    const std::vector<i64> lose = args.integers("--lose", {1, 4}, "the two shards to lose: 0-3 data, 4-5 parity");
    args.done();
    const int k = 4, m = 2;
    std::vector<int> lost(lose.begin(), lose.end());
    std::sort(lost.begin(), lost.end());
    if (lost.size() != 2 || lost[0] == lost[1] || lost[0] < 0 || lost[1] >= k + m) {
        eprint("--lose needs two different shard numbers from 0 to {}", k + m - 1);
        return 2;
    }
    const auto is_lost = [&](int i) { return i == lost[0] || i == lost[1]; };

    const ReedSolomon code(k, m);
    const std::vector<Bytes> data = split(message, k);
    const std::size_t size = data[0].size();
    const std::vector<std::string> names = {"D0", "D1", "D2", "D3", "P0", "P1"};
    const auto byte_0 = [](const std::vector<Bytes>& shards) {  // the first byte of each shard
        std::vector<int> column;
        for (const Bytes& s : shards) column.push_back(static_cast<u8>(s[0]));
        return column;
    };

    step(1, f("cut the {}-byte message into k = {} data shards", message.size(), k));
    print("  message: {}", repr(message));
    std::vector<Box> boxes;
    for (int i = 0; i < k; ++i) boxes.push_back(shard_box(f("{} ({} bytes)", names[i], size), data[i]));
    print_boxes(boxes);
    print("  RS(4,2) will add m = 2 parity shards: 6 shards, any 4 of which rebuild everything.");
    print("  Storage overhead 6/4 = {:.2f}x (3x replication: 3.00x for 2 losses).", code.overhead());
    wait_for_enter();

    step(2, "the generator matrix G = [ I ; Cauchy ] (6 x 4)");
    print("  shard_i = sum_j G[i][j] * D_j   (in GF(256): * is a table lookup, + is XOR)");
    print_matrix(code.generator, names);
    print("  Top 4 rows = identity: the data shards are stored as-is (a 'systematic' code),");
    print("  so healthy reads never decode. Bottom rows: 1 / (x_i + y_j), Cauchy. Every square");
    print("  submatrix of a Cauchy matrix is invertible, hence ANY 4 rows of G are invertible.");
    wait_for_enter();

    const std::vector<Bytes> shards = code.encode(data);
    step(3, "compute parity byte P0[0] by hand");
    const std::vector<int> column = byte_0(data);
    print("  byte 0 of each data shard: {}  ({})", column, repr(ascii_of(Bytes(column.begin(), column.end()))));
    print("  P0[0] = G[4] · column = {} · {}", code.generator[k], column);
    const int by_hand = show_product(code.generator[k], column, {"D0[0]", "D1[0]", "D2[0]", "D3[0]"});
    if (by_hand != static_cast<u8>(shards[k][0])) throw std::logic_error("the encoder computed a different byte");
    print("  The encoder does exactly this for every byte column, {} bytes x 2 parity rows. It keeps", size);
    print("  all products c * x in MUL_TABLE, so each product costs one lookup instead of three.");
    wait_for_enter();

    step(4, "six shards on six nodes (different racks / zones in real life)");
    enum class Fate { Alive, Dead, Rebuilt };  // of the two shards that get lost
    const auto print_nodes = [&](const std::vector<Bytes>& all, Fate fate) {
        std::vector<Box> nodes;
        for (int i = 0; i < code.n; ++i) {
            const Fate here = is_lost(i) ? fate : Fate::Alive;
            nodes.push_back(shard_box(f("node {}: {}{}", i, names[i], here == Fate::Rebuilt ? " (new)" : ""), all[i],
                                      here == Fate::Dead));
        }
        print_boxes(nodes);
    };
    print_nodes(shards, Fate::Alive);
    wait_for_enter();

    step(5, f("nodes {} and {} die: {} and {} are gone", lost[0], lost[1], names[lost[0]], names[lost[1]]));
    print_nodes(shards, Fate::Dead);
    wait_for_enter();

    const Shards left = survivors(shards, lost);
    std::vector<int> available;
    for (const auto& [i, shard] : left) available.push_back(i);
    const std::vector<int> rows = code.choose_rows(available).value();
    Matrix sub;
    std::vector<std::string> row_names;
    std::vector<Bytes> inputs;
    for (const int i : rows) {
        sub.push_back(code.generator[i]);
        row_names.push_back(names[i]);
        inputs.push_back(left.at(i));
    }
    const Matrix inverse = gf256::mat_inv(sub);
    step(6, "take 4 surviving rows of G and invert that 4 x 4 matrix");
    print("  survivors used: {}  (data rows first: they cost nothing)", row_names);
    print("  G restricted to those rows (survivors = G_sub · data):");
    print_matrix(sub, row_names);
    print("  Gauss-Jordan over GF(256) gives G_sub^-1 (so data = G_sub^-1 · survivors):");
    print_matrix(inverse, names);
    print("  check: G_sub · G_sub^-1 == I -> {}", gf256::mat_mul(sub, inverse) == gf256::identity(k));
    wait_for_enter();

    step(7, "rebuild the lost shards");
    for (const int j : lost) {
        if (j >= k) continue;
        const std::vector<int> survivor_bytes = byte_0(inputs);
        print("  {}[0] = row {} of G_sub^-1 · byte 0 of {} = {} · {}", names[j], names[j], row_names, inverse[j],
              survivor_bytes);
        std::vector<std::string> labels;
        for (const std::string& name : row_names) labels.push_back(name + "[0]");
        show_product(inverse[j], survivor_bytes, labels);
        const Bytes rebuilt = gf256::dot_shards(inverse[j], {inputs.begin(), inputs.end()});
        print("  all {} bytes of {}: {}  ({})  original: {}  match: {}", size, names[j], hex_bytes(rebuilt),
              repr(ascii_of(rebuilt)), hex_bytes(shards[j]), rebuilt == shards[j]);
    }
    const std::vector<Bytes> full = code.reconstruct(left);
    for (const int i : lost)
        if (i >= k)
            print("  {} is re-encoded from the (now complete) data: {}  match: {}", names[i], hex_bytes(full[i]),
                  full[i] == shards[i]);
    print_nodes(full, Fate::Rebuilt);
    print("  message: {}", repr(join({full.begin(), full.begin() + k}, message.size())));
    print("  Repair read {} shards ({} bytes) to rebuild {} ({} bytes): the k-fold repair read that LRC reduces.", k,
          k * size, lost.size(), lost.size() * size);
    wait_for_enter();

    step(8, "lose a third shard: more than m = 2 losses");
    int third = 0;
    while (is_lost(third)) ++third;
    try {
        code.decode(survivors(shards, {lost[0], lost[1], third}));
        print("  decoded (should not happen)");
    } catch (const DecodeError& e) {
        print("  also lose {}: DecodeError: {}", names[third], e.what());
    }
    print("  3 equations, 4 unknowns: no field arithmetic can recover the data. RS(4,2)");
    print("  survives ANY 2 losses and NO 3-loss pattern: an MDS code is all-or-nothing.");
}
