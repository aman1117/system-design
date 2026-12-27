#pragma once
/// @file
/// Envelope encryption from scratch: one data key per object, wrapped by a master key that never
/// leaves the KMS; key rotation that re-wraps keys instead of re-encrypting data; crypto-shredding
/// for deletion.
///
///     plaintext --(DEK, AEAD)--> ciphertext          stored with the object
///     DEK       --(KEK in KMS)--> wrapped DEK        stored next to the ciphertext
///     KEK                                            never leaves the KMS / HSM
///
///     DEK = data encryption key, KEK = key encryption key, AEAD = encryption that also detects changes
///
/// Why: the KMS is a slow, rate-limited, audited service that should see 32-byte keys, not your
/// terabytes. We encrypt the data locally with a fresh DEK and ask the KMS only to wrap or unwrap the
/// DEK, so the heavy work stays local and the master keys stay in one guarded place. Rotating the KEK
/// means re-wrapping DEKs (about 100 bytes each), not re-encrypting every byte. Deleting a key erases
/// all data encrypted under it everywhere, including backups you cannot edit: crypto-shredding.
///
/// This file adds one more level, as multi-tenant systems do: KMS root key -> tenant key -> object
/// DEK. Rotating the root re-wraps one key per TENANT; shredding a tenant deletes one wrapped key.
///
/// !!! THE CIPHER HERE IS A TOY FOR TEACHING ONLY !!!
/// It is a stream cipher made of HMAC-SHA256 in counter mode, plus an HMAC tag over (aad, nonce,
/// ciphertext): encrypt-then-MAC. It shows the STRUCTURE of an AEAD and the ways it fails (no MAC:
/// anyone can edit the plaintext; a nonce used twice: the XOR of two plaintexts leaks). In production
/// use AES-256-GCM or ChaCha20-Poly1305 from a vetted library, and a real KMS or HSM for the KEKs.
///
///     ./run security/envelope

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/hash.hpp"
#include "security/random_bytes.hpp"

namespace security {

using namespace lab;

constexpr std::size_t TAG_BYTES = 32, NONCE_BYTES = 16, KEY_BYTES = 32;

/// The ciphertext was changed, or the key, nonce or context is not the one it was sealed with.
struct InvalidTag : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---------------------------------------------------------------- the toy AEAD

/// Two independent keys from one, so that encryption and authentication never share a key.
struct Subkeys {
    std::string enc, mac;
    explicit Subkeys(const std::string& key)
        : enc(hmac(sha256, key, "toy-aead enc")), mac(hmac(sha256, key, "toy-aead mac")) {}
};

/// n bytes that look random to anyone without the key: HMAC(key, nonce || 0), HMAC(key, nonce || 1), ...
inline std::string keystream(const std::string& enc_key, const std::string& nonce, std::size_t n) {
    std::string out;
    for (u64 counter = 0; out.size() < n; ++counter) out += hmac(sha256, enc_key, nonce + be_bytes(counter, 8));
    out.resize(n);
    return out;
}

/// Bitwise XOR. (a ^ b) ^ b == a, so the same operation encrypts and decrypts.
inline std::string xor_bytes(std::string a, std::string_view b) {
    a.resize(std::min(a.size(), b.size()));
    for (std::size_t i = 0; i < a.size(); ++i) a[i] = static_cast<char>(a[i] ^ b[i]);
    return a;
}

/// The two lengths fix where aad ends and the ciphertext begins: no byte can move between them unnoticed.
inline std::string auth_tag(const std::string& mac_key, const std::string& aad, const std::string& nonce,
                            const std::string& ciphertext) {
    return hmac(sha256, mac_key, be_bytes(aad.size(), 8) + aad + nonce + ciphertext + be_bytes(ciphertext.size(), 8));
}

/// Encrypt, then MAC: returns ciphertext || tag. `aad` is authenticated but not encrypted: use it to
/// tie the ciphertext to its context (object id, tenant, key version), so blobs cannot be swapped.
inline std::string seal(const std::string& key, const std::string& nonce, const std::string& plaintext,
                        const std::string& aad = "") {
    const Subkeys k(key);
    const std::string ciphertext = xor_bytes(plaintext, keystream(k.enc, nonce, plaintext.size()));
    return ciphertext + auth_tag(k.mac, aad, nonce, ciphertext);
}

/// Inverse of seal: `sealed` = ciphertext || 32-byte tag; returns the plaintext bytes. Split, derive
/// the two subkeys, verify the tag over (aad, nonce, ciphertext) with constant_time_equal FIRST and
/// throw InvalidTag on any mismatch or if the input is too short; only then decrypt with the
/// keystream. Never hand out plaintext that was not authenticated. README section 12. Graded by
/// security_check.cpp section 4: "open(seal(x)) == x ...", "every single-bit flip ...".
inline std::string open_(const std::string& key, const std::string& nonce, const std::string& sealed,
                         const std::string& aad = "") {
    if (sealed.size() < TAG_BYTES) throw InvalidTag("too short");
    const std::string ciphertext = sealed.substr(0, sealed.size() - TAG_BYTES), tag = sealed.substr(ciphertext.size());
    const Subkeys k(key);
    if (!constant_time_equal(tag, auth_tag(k.mac, aad, nonce, ciphertext))) throw InvalidTag("authentication failed");
    return xor_bytes(ciphertext, keystream(k.enc, nonce, ciphertext.size()));
}

/// Negative control: the same stream cipher without a MAC (like AES-CTR alone). Decryption is the
/// same function: XOR with the same keystream.
inline std::string encrypt_unauthenticated(const std::string& key, const std::string& nonce,
                                           const std::string& plaintext) {
    return xor_bytes(plaintext, keystream(Subkeys(key).enc, nonce, plaintext.size()));
}

// ---------------------------------------------------------------- the KMS

/// A sealed blob with the nonce that opens it.
struct Sealed {
    std::string nonce, blob;
};
/// A key sealed by the KMS, with the version of the root key that sealed it.
struct WrappedKey {
    int version = 0;
    Sealed key;
};

/// Holds the root keys (KEKs) by version. Callers never see one: they send a key to wrap, or a
/// wrapped key to unwrap. Every call is counted, as a real KMS is rate-limited and audited.
class KMS {
  public:
    explicit KMS(ByteSource random_bytes = os_random_bytes) : random_bytes_(std::move(random_bytes)) { rotate(); }

    /// Start a new version. Old versions stay, to unwrap what they wrapped, until destroy().
    int rotate() {
        versions_[++current_] = random_bytes_(KEY_BYTES);
        return current_;
    }
    void destroy(int version) { versions_.erase(version); }
    int current() const { return current_; }
    int calls() const { return calls_; }

    WrappedKey wrap(const std::string& key, const std::string& context) {
        ++calls_;
        const std::string nonce = random_bytes_(NONCE_BYTES);
        return {current_, {nonce, seal(versions_.at(current_), nonce, key, context)}};
    }
    std::string unwrap(const WrappedKey& w, const std::string& context) {
        ++calls_;
        if (!versions_.contains(w.version)) throw InvalidTag(f("KEK version {} destroyed", w.version));
        return open_(versions_.at(w.version), w.key.nonce, w.key.blob, context);
    }

  private:
    ByteSource random_bytes_;
    Dict<int, std::string> versions_;
    int current_ = 0, calls_ = 0;
};

// ---------------------------------------------------------------- the envelope store

/// Root KEK (in the KMS) -> tenant key (stored wrapped) -> object DEK (stored wrapped by the tenant
/// key) -> object ciphertext. Every maintenance operation returns the bytes it had to touch.
class EnvelopeStore {
  public:
    struct Record {
        std::string tenant;
        Sealed dek, data;
    };

    explicit EnvelopeStore(KMS& kms, ByteSource random_bytes = os_random_bytes)
        : kms_(kms), random_bytes_(std::move(random_bytes)) {}

    void put(const std::string& id, const std::string& tenant, const std::string& data) {
        const std::string tenant_key = unwrapped_tenant_key(tenant), dek = random_bytes_(KEY_BYTES);
        const std::string dek_nonce = random_bytes_(NONCE_BYTES), data_nonce = random_bytes_(NONCE_BYTES);
        const std::string context = tenant + "/" + id;
        objects[id] = {tenant,
                       {dek_nonce, seal(tenant_key, dek_nonce, dek, context)},
                       {data_nonce, seal(dek, data_nonce, data, context)}};
    }
    std::string get(const std::string& id) {
        const Record& r = objects.at(id);
        if (!tenant_keys.contains(r.tenant)) throw InvalidTag("tenant " + r.tenant + " was crypto-shredded");
        const std::string context = r.tenant + "/" + id;
        const std::string dek = open_(unwrapped_tenant_key(r.tenant), r.dek.nonce, r.dek.blob, context);
        return open_(dek, r.data.nonce, r.data.blob, context);
    }

    /// A new root key: re-wrap every tenant key (one KMS unwrap + wrap each). No object is read.
    /// Afterwards the old root version can be destroyed.
    i64 rotate_root() {
        kms_.rotate();
        i64 touched = 0;
        for (auto& [tenant, wrapped] : tenant_keys) {
            wrapped = kms_.wrap(kms_.unwrap(wrapped, tenant), tenant);
            touched += static_cast<i64>(wrapped.key.blob.size());
        }
        return touched;
    }
    /// A new tenant key: re-wrap the DEKs of that tenant's objects. Ciphertexts stay as they are.
    i64 rotate_tenant_key(const std::string& tenant) {
        const std::string old_key = unwrapped_tenant_key(tenant), new_key = random_bytes_(KEY_BYTES);
        i64 touched = 0;
        for (auto& [id, r] : objects) {
            if (r.tenant != tenant) continue;
            const std::string context = tenant + "/" + id, dek = open_(old_key, r.dek.nonce, r.dek.blob, context);
            const std::string nonce = random_bytes_(NONCE_BYTES);
            r.dek = {nonce, seal(new_key, nonce, dek, context)};
            touched += static_cast<i64>(r.dek.blob.size());
        }
        tenant_keys[tenant] = kms_.wrap(new_key, tenant);
        return touched;
    }
    /// What rotation costs without envelopes: decrypt and encrypt every object again (read + write).
    i64 reencrypt_all() {
        i64 touched = 0;
        for (const std::string& id : objects.keys()) {
            const std::string tenant = objects.at(id).tenant, data = get(id);
            put(id, tenant, data);
            touched += 2 * static_cast<i64>(data.size());
        }
        return touched;
    }
    /// Crypto-shredding: delete ONE wrapped key. Every object of the tenant becomes noise, here and in
    /// every backup or replica that holds the same ciphertexts. Returns the number of objects.
    int shred_tenant(const std::string& tenant) {
        tenant_keys.erase(tenant);
        int n = 0;
        for (const auto& [id, r] : objects) n += r.tenant == tenant;
        return n;
    }

    /// The tenant's key in the clear (one KMS call). Created at the tenant's first object.
    std::string unwrapped_tenant_key(const std::string& tenant) {
        if (tenant_keys.contains(tenant)) return kms_.unwrap(tenant_keys[tenant], tenant);
        const std::string key = random_bytes_(KEY_BYTES);
        tenant_keys[tenant] = kms_.wrap(key, tenant);
        return key;
    }

    Dict<std::string, WrappedKey> tenant_keys;
    Dict<std::string, Record> objects;

  private:
    KMS& kms_;
    ByteSource random_bytes_;
};

/// Bytes touched by each way to rotate a key.
struct RotationCost {
    i64 reencrypt_data, rewrap_deks, rewrap_tenant_keys;
};
inline RotationCost rotation_cost(i64 n_objects, i64 object_bytes, i64 n_tenants) {
    const i64 wrapped = KEY_BYTES + TAG_BYTES;  // one wrapped key = the key + its tag
    return {2 * n_objects * object_bytes, n_objects * wrapped, n_tenants * wrapped};
}

}  // namespace security
