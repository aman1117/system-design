/// Tamper with a hash chain and with a Merkle log, and see which edits are caught. The logic is in
/// audit_log.hpp.
///
///     ./run security/audit_log
#include "security/audit_log.hpp"

using namespace security;

int main() {
    std::vector<LogEntry> entries;
    for (const char* action :
         {"login", "read:invoice/7", "grant:admin", "export:all", "delete:audit-policy", "logout"}) {
        const auto i = static_cast<i64>(entries.size());
        entries.push_back({i, f("user{}", i % 3), action});
    }
    const std::vector<std::string> heads = chain_heads(entries);
    print("1. Hash chain: head = {} ...", hex(heads.back()).substr(0, 16));
    std::vector<LogEntry> edited = entries;
    edited[2].action = "grant:viewer";
    print("   edit entry 2:     verify -> {}", verify_chain(edited, heads));
    std::vector<LogEntry> deleted = entries;
    std::vector<std::string> deleted_heads = heads;
    deleted.erase(deleted.begin() + 3);
    deleted_heads.erase(deleted_heads.begin() + 3);
    print("   delete entry 3:   verify -> {}", verify_chain(deleted, deleted_heads));
    print("   truncate to 4:    verify -> {}  <- passes! vs the published head: {}",
          verify_chain({entries.begin(), entries.begin() + 4}, {heads.begin(), heads.begin() + 4}),
          heads[3] == heads.back());

    MerkleLog log, forked;
    for (int i = 0; i < 1000; ++i) {
        log.append(f("cert-{}", i));
        forked.append(i == 123 ? "cert-123-rewritten" : f("cert-{}", i));
    }
    const Proof p = log.inclusion_proof(417, 1000);
    print("\n2. Merkle log of 1,000 entries: inclusion proof for #417 has {} hashes ({} bytes)", p.size(),
          32 * p.size());
    print("   verifies: {}   wrong entry: {}", verify_inclusion(leaf_hash("cert-417"), 417, 1000, p, log.root()),
          verify_inclusion(leaf_hash("cert-999"), 417, 1000, p, log.root()));
    const Proof c = log.consistency_proof(600, 1000);
    print("   consistency 600 -> 1000: {} hashes, verifies: {}", c.size(),
          verify_consistency(600, 1000, log.root(600), log.root(), c));
    print("   history rewritten at #123: old root consistent with new root? {}",
          verify_consistency(600, 1000, log.root(600), forked.root(), forked.consistency_proof(600, 1000)));
    print("\n3. Second preimage: fake 2-leaf tree has the same root? no prefixes: {}, RFC 6962 prefixes: {}",
          second_preimage_demo(naive_leaf, naive_node), second_preimage_demo(leaf_hash, node_hash));
}
