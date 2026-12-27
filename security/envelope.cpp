/// Seal and tamper with one message, then rotate and shred keys in a small multi-tenant store. The
/// logic is in envelope.hpp.
///
///     ./run security/envelope
#include "security/envelope.hpp"

using namespace security;

int main() {
    print("1. Seal / open with the toy AEAD (EDUCATIONAL: use AES-GCM in production)");
    const std::string key(32, 'k'), nonce(16, 'n'), message = "amount=100;to=alice";
    const std::string sealed = seal(key, nonce, message, "payments/42");
    print("   sealed: {}... ({} bytes = {} + {} tag)", hex(sealed).substr(0, 48), sealed.size(), message.size(),
          TAG_BYTES);
    print("   open:   {}", repr(open_(key, nonce, sealed, "payments/42")));
    std::string tampered = sealed;
    tampered[7] ^= '1' ^ '9';  // byte 7 is the 1 of "100"
    try {
        open_(key, nonce, tampered, "payments/42");
    } catch (const InvalidTag& e) {
        print("   bit-flipped ciphertext: InvalidTag - {}", e.what());
    }
    std::string ciphertext = encrypt_unauthenticated(key, nonce, message);
    ciphertext[7] ^= '1' ^ '9';
    print("   same flip, no MAC:      {}", repr(encrypt_unauthenticated(key, nonce, ciphertext)));

    print("\n2. Envelope store: 3 tenants x 200 objects of 4 KiB");
    KMS kms(seeded_bytes(1));
    EnvelopeStore store(kms, seeded_bytes(2));
    const auto content = [](int i) { return std::string(4096, static_cast<char>(i)); };
    for (int i = 0; i < 600; ++i) store.put(f("obj{}", i), f("tenant{}", i % 3), content(i));
    print("   KMS calls so far: {}", kms.calls());
    const auto before = store.objects;
    print("   rotate root KEK:       {:>10,} bytes re-wrapped", store.rotate_root());
    const int old_version = kms.current() - 1;
    kms.destroy(old_version);
    bool readable = true, unchanged = true;
    for (int i = 0; i < 600; ++i) readable &= store.get(f("obj{}", i)) == content(i);
    for (const auto& [id, record] : before) unchanged &= store.objects.at(id).data.blob == record.data.blob;
    print("   destroyed root v{}; all objects readable: {}", old_version, readable);
    print("   ciphertexts unchanged: {}", unchanged);
    print("   rotate tenant0 key:    {:>10,} bytes re-wrapped", store.rotate_tenant_key("tenant0"));
    print("   re-encrypt everything: {:>10,} bytes processed", store.reencrypt_all());
    const int shredded = store.shred_tenant("tenant1");
    print("   shred tenant1: {} objects now unreadable", shredded);
    try {
        store.get("obj1");
    } catch (const InvalidTag& e) {
        print("   get(obj1): {} (backup copies of its {} ciphertexts: noise)", e.what(), shredded);
    }
}
