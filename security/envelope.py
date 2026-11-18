"""
Envelope encryption from scratch: a DEK per object, wrapped by a KEK that never leaves the KMS;
key rotation by re-wrapping keys instead of re-encrypting data; crypto-shredding for deletion.

    plaintext --(DEK, AEAD)--> ciphertext          stored with the object
    DEK       --(KEK in KMS)--> wrapped DEK         stored next to the ciphertext
    KEK                                             never leaves the KMS / HSM

Why: the KMS is a slow, rate-limited, audited service that should see 32-byte keys, not your
terabytes. Encrypting data locally with a fresh DEK and asking the KMS only to wrap/unwrap the
DEK keeps the bulk crypto local and the master keys in one guarded place. Rotating the KEK means
re-wrapping DEKs (~100 bytes each), not re-encrypting every byte. Deleting a key erases all data
encrypted under it everywhere, including backups you cannot edit: crypto-shredding.

This file adds one more level, as multi-tenant systems do: KMS root key -> tenant key -> object
DEK. Rotating the root re-wraps one key per TENANT; shredding a tenant deletes one wrapped key.

!!! THE CIPHER HERE IS A TOY FOR EDUCATION ONLY !!!
It is a stream cipher built from HMAC-SHA256 in counter mode plus an HMAC tag over (aad, nonce,
ciphertext): encrypt-then-MAC. It shows the STRUCTURE of an AEAD and its failure modes (no MAC ->
malleable; nonce reuse -> plaintext XOR leaks). In production use AES-256-GCM or
ChaCha20-Poly1305 from a vetted library, and a real KMS/HSM for the KEKs.

Run:
    python security/envelope.py
"""
from __future__ import annotations

import hashlib
import hmac
import os
import random
from typing import Callable, Dict, List, Optional, Tuple

TAG_BYTES = 32
NONCE_BYTES = 16
KEY_BYTES = 32


class InvalidTag(Exception):
    pass


# --------------------------------------------------------------------------- the toy AEAD

def _subkeys(key: bytes) -> Tuple[bytes, bytes]:
    """Independent encryption and MAC keys from one key (an HKDF-expand-like step)."""
    return (hmac.new(key, b"toy-aead enc", hashlib.sha256).digest(),
            hmac.new(key, b"toy-aead mac", hashlib.sha256).digest())


def _keystream(enc_key: bytes, nonce: bytes, n: int) -> bytes:
    out = bytearray()
    counter = 0
    while len(out) < n:
        out += hmac.new(enc_key, nonce + counter.to_bytes(8, "big"), hashlib.sha256).digest()
        counter += 1
    return bytes(out[:n])


def _xor(a: bytes, b: bytes) -> bytes:
    return bytes(x ^ y for x, y in zip(a, b))


def _tag(mac_key: bytes, aad: bytes, nonce: bytes, ct: bytes) -> bytes:
    msg = len(aad).to_bytes(8, "big") + aad + nonce + ct + len(ct).to_bytes(8, "big")
    return hmac.new(mac_key, msg, hashlib.sha256).digest()


def seal(key: bytes, nonce: bytes, plaintext: bytes, aad: bytes = b"") -> bytes:
    """Encrypt-then-MAC: ciphertext || tag. `aad` is authenticated but not encrypted (bind the
    ciphertext to its context: object id, tenant, key version, so blobs can't be swapped)."""
    enc_key, mac_key = _subkeys(key)
    ct = _xor(plaintext, _keystream(enc_key, nonce, len(plaintext)))
    return ct + _tag(mac_key, aad, nonce, ct)


def open_(key: bytes, nonce: bytes, sealed: bytes, aad: bytes = b"") -> bytes:
    """Inverse of seal: `sealed` = ciphertext || 32-byte tag; returns the plaintext bytes.
    Encrypt-then-MAC: split, derive (enc_key, mac_key), verify the tag over (aad, nonce, ct) with
    hmac.compare_digest FIRST and raise InvalidTag on any mismatch or short input; only then
    decrypt with the keystream. Never release unauthenticated plaintext. README section 12.
    Graded by security_check.py section 4: "open(seal(x)) == x ...", "every single-bit flip ..."."""
    if len(sealed) < TAG_BYTES:
        raise InvalidTag("too short")
    ct, tag = sealed[:-TAG_BYTES], sealed[-TAG_BYTES:]
    enc_key, mac_key = _subkeys(key)
    if not hmac.compare_digest(tag, _tag(mac_key, aad, nonce, ct)):
        raise InvalidTag("authentication failed")
    return _xor(ct, _keystream(enc_key, nonce, len(ct)))


def encrypt_unauthenticated(key: bytes, nonce: bytes, plaintext: bytes) -> bytes:
    """Negative control: the same stream cipher with no MAC (like AES-CTR alone)."""
    return _xor(plaintext, _keystream(_subkeys(key)[0], nonce, len(plaintext)))


decrypt_unauthenticated = encrypt_unauthenticated


# ------------------------------------------------------------------------------ the KMS

class KMS:
    """Holds root keys (KEKs) by version. Callers never see a KEK: they send a DEK to wrap or a
    wrapped DEK to unwrap. Every call is counted (a real KMS is rate-limited and audited)."""

    def __init__(self, random_bytes: Callable[[int], bytes] = os.urandom) -> None:
        self.random_bytes = random_bytes
        self.versions: Dict[int, Optional[bytes]] = {}
        self.current = 0
        self.calls = 0
        self.rotate()

    def rotate(self) -> int:
        self.current += 1
        self.versions[self.current] = self.random_bytes(KEY_BYTES)
        return self.current

    def destroy(self, version: int) -> None:
        self.versions[version] = None

    def wrap(self, dek: bytes, context: bytes) -> Tuple[int, bytes, bytes]:
        self.calls += 1
        nonce = self.random_bytes(NONCE_BYTES)
        return self.current, nonce, seal(self.versions[self.current], nonce, dek, context)

    def unwrap(self, version: int, nonce: bytes, wrapped: bytes, context: bytes) -> bytes:
        self.calls += 1
        kek = self.versions.get(version)
        if kek is None:
            raise InvalidTag(f"KEK version {version} destroyed")
        return open_(kek, nonce, wrapped, context)


# ---------------------------------------------------------------------- the envelope store

class WrappedKey:
    def __init__(self, version: int, nonce: bytes, blob: bytes) -> None:
        self.version, self.nonce, self.blob = version, nonce, blob


class Record:
    def __init__(self, tenant: str, wrapped_dek: Tuple[bytes, bytes], nonce: bytes,
                 ciphertext: bytes) -> None:
        self.tenant, self.wrapped_dek, self.nonce, self.ciphertext = \
            tenant, wrapped_dek, nonce, ciphertext


class EnvelopeStore:
    """Root KEK (in the KMS) -> tenant key (stored wrapped) -> object DEK (stored wrapped by the
    tenant key) -> object ciphertext. Counts the bytes each maintenance operation touches."""

    def __init__(self, kms: KMS, random_bytes: Callable[[int], bytes] = os.urandom) -> None:
        self.kms, self.random_bytes = kms, random_bytes
        self.tenant_keys: Dict[str, WrappedKey] = {}
        self.objects: Dict[str, Record] = {}
        self.bytes_touched = 0

    def _tenant_key(self, tenant: str) -> bytes:
        if tenant not in self.tenant_keys:
            tk = self.random_bytes(KEY_BYTES)
            self.tenant_keys[tenant] = WrappedKey(*self.kms.wrap(tk, tenant.encode()))
            return tk
        w = self.tenant_keys[tenant]
        return self.kms.unwrap(w.version, w.nonce, w.blob, tenant.encode())

    def put(self, obj_id: str, tenant: str, data: bytes) -> None:
        tk = self._tenant_key(tenant)
        dek = self.random_bytes(KEY_BYTES)
        n1, n2 = self.random_bytes(NONCE_BYTES), self.random_bytes(NONCE_BYTES)
        context = f"{tenant}/{obj_id}".encode()
        self.objects[obj_id] = Record(tenant, (n1, seal(tk, n1, dek, context)), n2,
                                      seal(dek, n2, data, context))

    def get(self, obj_id: str) -> bytes:
        rec = self.objects[obj_id]
        if rec.tenant not in self.tenant_keys:
            raise InvalidTag(f"tenant {rec.tenant} was crypto-shredded")
        tk = self._tenant_key(rec.tenant)
        context = f"{rec.tenant}/{obj_id}".encode()
        dek = open_(tk, rec.wrapped_dek[0], rec.wrapped_dek[1], context)
        return open_(dek, rec.nonce, rec.ciphertext, context)

    def rotate_root(self) -> int:
        """New root KEK version; re-wrap every tenant key (one KMS unwrap + wrap each). No object
        is read. Returns bytes re-wrapped. Afterwards the old root version can be destroyed."""
        self.kms.rotate()
        touched = 0
        for tenant, w in self.tenant_keys.items():
            tk = self.kms.unwrap(w.version, w.nonce, w.blob, tenant.encode())
            self.tenant_keys[tenant] = WrappedKey(*self.kms.wrap(tk, tenant.encode()))
            touched += len(w.blob)
        self.bytes_touched += touched
        return touched

    def rotate_tenant_key(self, tenant: str) -> int:
        """New tenant key; re-wrap that tenant's object DEKs. Ciphertexts untouched."""
        old = self._tenant_key(tenant)
        new = self.random_bytes(KEY_BYTES)
        touched = 0
        for obj_id, rec in self.objects.items():
            if rec.tenant != tenant:
                continue
            context = f"{tenant}/{obj_id}".encode()
            dek = open_(old, rec.wrapped_dek[0], rec.wrapped_dek[1], context)
            n1 = self.random_bytes(NONCE_BYTES)
            rec.wrapped_dek = (n1, seal(new, n1, dek, context))
            touched += len(rec.wrapped_dek[1])
        self.tenant_keys[tenant] = WrappedKey(*self.kms.wrap(new, tenant.encode()))
        self.bytes_touched += touched
        return touched

    def reencrypt_all(self) -> int:
        """The alternative to envelope rotation: decrypt and re-encrypt every object under a new
        DEK. Returns bytes processed (read + written)."""
        touched = 0
        for obj_id in list(self.objects):
            rec = self.objects[obj_id]
            data = self.get(obj_id)
            self.put(obj_id, rec.tenant, data)
            touched += 2 * len(data)
        self.bytes_touched += touched
        return touched

    def shred_tenant(self, tenant: str) -> int:
        """Crypto-shredding: delete ONE wrapped key. Every object of the tenant, in this store
        and in every backup or replica holding the same ciphertexts, becomes noise."""
        del self.tenant_keys[tenant]
        return sum(1 for r in self.objects.values() if r.tenant == tenant)


def rotation_cost(n_objects: int, object_bytes: int, n_tenants: int) -> Dict[str, int]:
    """Closed-form bytes touched by each way to rotate (wrapped key = 32 B key + 32 B tag)."""
    wrapped = KEY_BYTES + TAG_BYTES
    return {"re-encrypt all data": 2 * n_objects * object_bytes,
            "re-wrap object DEKs": n_objects * wrapped,
            "re-wrap tenant keys": n_tenants * wrapped}


def seeded_bytes(seed: int) -> Callable[[int], bytes]:
    rng = random.Random(seed)
    return lambda n: bytes(rng.getrandbits(8) for _ in range(n))


def _demo() -> None:
    print("1. Seal / open with the toy AEAD (EDUCATIONAL: use AES-GCM in production)")
    key, nonce = b"k" * 32, b"n" * 16
    sealed = seal(key, nonce, b"amount=100;to=alice", aad=b"payments/42")
    print("   sealed:", sealed.hex()[:48] + "...", f"({len(sealed)} bytes = 19 + 32 tag)")
    print("   open:  ", open_(key, nonce, sealed, b"payments/42"))
    tampered = bytearray(sealed)
    tampered[7] ^= ord("1") ^ ord("9")
    try:
        open_(key, nonce, bytes(tampered), b"payments/42")
    except InvalidTag as e:
        print("   bit-flipped ciphertext:", type(e).__name__, "-", e)
    ct = bytearray(encrypt_unauthenticated(key, nonce, b"amount=100;to=alice"))
    ct[7] ^= ord("1") ^ ord("9")
    print("   same flip, no MAC:     ", decrypt_unauthenticated(key, nonce, bytes(ct)))

    print("\n2. Envelope store: 3 tenants x 200 objects of 4 KiB")
    kms = KMS(seeded_bytes(1))
    store = EnvelopeStore(kms, seeded_bytes(2))
    for i in range(600):
        store.put(f"obj{i}", f"tenant{i % 3}", bytes([i % 256]) * 4096)
    print(f"   KMS calls so far: {kms.calls}")
    before = {k: r.ciphertext for k, r in store.objects.items()}
    print(f"   rotate root KEK:       {store.rotate_root():>10,} bytes re-wrapped")
    old_version = kms.current - 1
    kms.destroy(old_version)
    print(f"   destroyed root v{old_version}; all objects readable:",
          all(store.get(f"obj{i}") == bytes([i % 256]) * 4096 for i in range(600)))
    print("   ciphertexts unchanged:", all(store.objects[k].ciphertext == v
                                          for k, v in before.items()))
    print(f"   rotate tenant0 key:    {store.rotate_tenant_key('tenant0'):>10,} bytes re-wrapped")
    print(f"   re-encrypt everything: {store.reencrypt_all():>10,} bytes processed")
    n_shredded = store.shred_tenant("tenant1")
    print(f"   shred tenant1: {n_shredded} objects now unreadable")
    try:
        store.get("obj1")
    except InvalidTag as e:
        print("   get(obj1):", e, f"(backup copies of its {n_shredded} ciphertexts: noise)")


if __name__ == "__main__":
    _demo()
